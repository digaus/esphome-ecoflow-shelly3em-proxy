import logging

import esphome.codegen as cg
from esphome.components.ef_pro3em_proxy import EfPro3emProxy
import esphome.config_validation as cv
from esphome.const import CONF_ID, CONF_PLATFORM, CONF_SENSORS
import esphome.final_validate as fv

from .source_sensors import SENSORS_SCHEMA, final_validate_sensors, sensors_to_code

_LOGGER = logging.getLogger(__name__)

# Virtual meter backend for ef_pro3em_proxy: the ESP itself answers the Shelly
# RPC (BLE + LAN) from an in-RAM em:0 / emdata:0 model instead of forwarding to
# a real meter. Data sources plug in via EmSource: Gen1 HTTP (PLAN_B2) and
# ESPHome / HA sensors (PLAN_B3, source_sensors.py); the ESP MQTT client via
# MqttLink (PLAN_B4).
DEPENDENCIES = ["ef_pro3em_proxy"]
CODEOWNERS = ["@local"]
MULTI_CONF = False

CONF_EF_PRO3EM_PROXY_ID = "ef_pro3em_proxy_id"
CONF_IDENTITY_MAC = "identity_mac"
CONF_NOMINAL_VOLTAGE = "nominal_voltage"
CONF_FREQUENCY = "frequency"
CONF_STALE_TIMEOUT = "stale_timeout"
CONF_ON_STALE = "on_stale"

ef_pro3em_meter_ns = cg.esphome_ns.namespace("ef_pro3em_meter")
EfPro3emMeter = ef_pro3em_meter_ns.class_("EfPro3emMeter", cg.Component)
StalePolicy = ef_pro3em_meter_ns.enum("StalePolicy", is_class=True)
STALE_POLICIES = {"zero": StalePolicy.ZERO, "hold": StalePolicy.HOLD}


def _identity_mac(value):
    value = cv.string(value)
    mac = value.replace(":", "").replace("-", "").upper()
    if len(mac) != 12 or any(c not in "0123456789ABCDEF" for c in mac):
        raise cv.Invalid(
            "identity_mac must be 12 hex digits, e.g. \"AABBCCDDEEFF\" or "
            "\"AA:BB:CC:DD:EE:FF\" (quote it in YAML)"
        )
    return mac


def _check_update_interval(config):
    sensors = config.get(CONF_SENSORS)
    # Margin (review NB4): at most half of stale_timeout, so one slow main-loop
    # pass cannot let the meter's timeout fire before the next heartbeat.
    if (
        sensors is not None
        and 2 * sensors["update_interval"].total_milliseconds
        > config[CONF_STALE_TIMEOUT].total_milliseconds
    ):
        raise cv.Invalid(
            "sensors: update_interval must be at most half of stale_timeout "
            "(the source re-publishes unchanged values at update_interval)"
        )
    return config


CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(EfPro3emMeter),
            cv.GenerateID(CONF_EF_PRO3EM_PROXY_ID): cv.use_id(EfPro3emProxy),
            cv.Optional(CONF_IDENTITY_MAC): _identity_mac,
            cv.Optional(CONF_NOMINAL_VOLTAGE, default=230.0): cv.float_range(
                min=100.0, max=400.0
            ),
            cv.Optional(CONF_FREQUENCY, default=50.0): cv.float_range(
                min=45.0, max=65.0
            ),
            # min 5s: at least 2s and above the example feed period (2s) with
            # margin, so the state does not flap; 0 would mean "stale forever".
            # max 24h keeps the uint32 ms arithmetic far from its 2^32 wrap.
            cv.Optional(CONF_STALE_TIMEOUT, default="15s"): cv.All(
                cv.positive_time_period_milliseconds,
                cv.Range(
                    min=cv.TimePeriod(seconds=5), max=cv.TimePeriod(hours=24)
                ),
            ),
            cv.Optional(CONF_ON_STALE, default="zero"): cv.enum(
                STALE_POLICIES, lower=True
            ),
            cv.Exclusive(CONF_SENSORS, "source"): SENSORS_SCHEMA,
        }
    ).extend(cv.COMPONENT_SCHEMA),
    cv.only_on_esp32,
    _check_update_interval,
)


def _final_validate(config):
    full = fv.full_config.get()
    for sel in full.get("select") or []:
        if sel.get(CONF_PLATFORM) == "ef_pro3em_proxy":
            raise cv.Invalid(
                "ef_pro3em_meter: remove 'select: - platform: ef_pro3em_proxy'. "
                "It chooses a real meter to forward to; the virtual meter has none."
            )
    proxy = full.get("ef_pro3em_proxy") or {}
    if proxy.get("lan_mode") != "proxy":
        _LOGGER.warning(
            "ef_pro3em_meter: ef_pro3em_proxy 'lan_mode' is not 'proxy', so the "
            "virtual meter answers over BLE only (no HTTP/WebSocket RPC)."
        )
    if CONF_SENSORS in config:
        final_validate_sensors(config[CONF_SENSORS], config[CONF_STALE_TIMEOUT])
    return config


FINAL_VALIDATE_SCHEMA = _final_validate


async def to_code(config):
    # Compiles the RpcBackend seam into ef_pro3em_proxy. Builds without this
    # component never see it (forward build stays size-identical: RAM and Flash).
    cg.add_define("USE_EF_RPC_BACKEND")
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)

    proxy = await cg.get_variable(config[CONF_EF_PRO3EM_PROXY_ID])
    cg.add(var.set_proxy(proxy))
    cg.add(proxy.set_backend(var))

    if CONF_IDENTITY_MAC in config:
        cg.add(var.set_identity_mac(config[CONF_IDENTITY_MAC]))
    cg.add(var.set_nominal_voltage(config[CONF_NOMINAL_VOLTAGE]))
    cg.add(var.set_frequency(config[CONF_FREQUENCY]))
    cg.add(var.set_stale_timeout(config[CONF_STALE_TIMEOUT]))
    cg.add(var.set_on_stale(config[CONF_ON_STALE]))

    if CONF_SENSORS in config:
        await sensors_to_code(var, config[CONF_SENSORS], config[CONF_STALE_TIMEOUT])
