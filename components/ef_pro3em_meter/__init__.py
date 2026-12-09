import logging

import esphome.codegen as cg
from esphome.components import socket
from esphome.components.ef_pro3em_proxy import EfPro3emProxy
from esphome.components.esp32 import (
    add_idf_component,
    add_idf_sdkconfig_option,
    allow_insecure_tls,
    idf_version,
    include_builtin_idf_component,
    request_tls,
)
import esphome.config_validation as cv
from esphome.const import (
    CONF_ID,
    CONF_PASSWORD,
    CONF_PLATFORM,
    CONF_PORT,
    CONF_SENSORS,
    CONF_TIMEOUT,
    CONF_UPDATE_INTERVAL,
    CONF_USERNAME,
)
from esphome.core import CORE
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
CONF_SHELLY_GEN1 = "shelly_gen1"
CONF_HOST = "host"  # not in esphome.const (2026.11.2)

ef_pro3em_meter_ns = cg.esphome_ns.namespace("ef_pro3em_meter")
EfPro3emMeter = ef_pro3em_meter_ns.class_("EfPro3emMeter", cg.Component)
StalePolicy = ef_pro3em_meter_ns.enum("StalePolicy", is_class=True)
STALE_POLICIES = {"zero": StalePolicy.ZERO, "hold": StalePolicy.HOLD}
# EmSource implementation (PLAN_B2); not a Component, driven by EfPro3emMeter.
Gen1Source = ef_pro3em_meter_ns.class_("Gen1Source")

CONF_MQTT_CLIENT = "mqtt_client"
CONF_ALLOW_INSECURE_TLS = "allow_insecure_tls"
CONF_EM_NOTIFY_INTERVAL = "em_notify_interval"
CONF_NOTIFY_INTERVAL = "notify_interval"
CONF_MDNS_ANNOUNCE = "mdns_announce"
MqttClientLink = ef_pro3em_meter_ns.class_("MqttClientLink", cg.Component)

# ESP MQTT client to the EcoFlow cloud (PLAN_B4). Broker, credentials and topics
# come from MQTT.SetConfig at runtime, not from YAML.
MQTT_CLIENT_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(MqttClientLink),
        # Test builds only: allow ssl_ca "*" (no certificate check) while NO
        # password is stored. A stored password always forces the EcoFlow CA.
        cv.Optional(CONF_ALLOW_INSECURE_TLS, default=False): cv.boolean,
        # em:0 NotifyStatus minimum cadence (PLAN_B5, Human decisions 2026-12-09): em:0
        # is sent when its values change, at most once per second; with this option also
        # at least every em_notify_interval without a change (1s = the old fixed 1 Hz).
        # Absent = only on change. Set e.g. 15s if the cloud treats silence as offline.
        cv.Optional(CONF_EM_NOTIFY_INTERVAL): cv.All(
            cv.positive_time_period_milliseconds,
            cv.Range(min=cv.TimePeriod(seconds=1), max=cv.TimePeriod(seconds=300)),
        ),
    }
).extend(cv.COMPONENT_SCHEMA)


def _consume_mqtt_sockets(config):
    if CONF_MQTT_CLIENT in config:
        socket.consume_sockets(1, "ef_pro3em_meter.mqtt")(config)
    return config


def _identity_mac(value):
    value = cv.string(value)
    mac = value.replace(":", "").replace("-", "").upper()
    if len(mac) != 12 or any(c not in "0123456789ABCDEF" for c in mac):
        raise cv.Invalid(
            "identity_mac must be 12 hex digits, e.g. \"AABBCCDDEEFF\" or "
            "\"AA:BB:CC:DD:EE:FF\" (quote it in YAML)"
        )
    return mac


def _gen1_username(value):
    value = cv.string_strict(value)
    # Gen1 /settings/login: username length 1..50; ':' would break Basic auth.
    if not 1 <= len(value) <= 50 or ":" in value:
        raise cv.Invalid("username must be 1-50 characters without ':'")
    return value


def _consume_gen1_socket(config):
    # One outbound TCP socket for the poll (worker task, one request at a time).
    socket.consume_sockets(1, "ef_pro3em_meter")(config)
    return config


GEN1_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(Gen1Source),
            cv.Required(CONF_HOST): cv.ipv4address,
            cv.Optional(CONF_PORT, default=80): cv.port,
            cv.Optional(CONF_UPDATE_INTERVAL, default="2s"): cv.All(
                cv.positive_time_period_milliseconds,
                cv.Range(min=cv.TimePeriod(milliseconds=500)),
            ),
            cv.Optional(CONF_TIMEOUT, default="3s"): cv.All(
                cv.positive_time_period_milliseconds,
                cv.Range(
                    min=cv.TimePeriod(milliseconds=500), max=cv.TimePeriod(seconds=10)
                ),
            ),
            cv.Inclusive(CONF_USERNAME, "gen1_auth"): _gen1_username,
            cv.Inclusive(CONF_PASSWORD, "gen1_auth"): cv.sensitive(cv.string_strict),
        }
    ),
    _consume_gen1_socket,
)


def _check_gen1_interval(config):
    # Polls run start-to-start and a slow but successful poll can take up to
    # `timeout`, so a healthy source refreshes at least every
    # update_interval + timeout. That must stay below stale_timeout, or a slow
    # Gen1 flaps to stale and the served power drops to 0 (see Failure policy).
    gen1 = config.get(CONF_SHELLY_GEN1)
    if gen1 is None:
        return config
    worst_ms = (
        gen1[CONF_UPDATE_INTERVAL].total_milliseconds
        + gen1[CONF_TIMEOUT].total_milliseconds
    )
    if worst_ms >= config[CONF_STALE_TIMEOUT].total_milliseconds:
        raise cv.Invalid(
            f"shelly_gen1 update_interval + timeout ({worst_ms} ms) must be "
            f"shorter than stale_timeout ({config[CONF_STALE_TIMEOUT]})",
            path=[CONF_SHELLY_GEN1, CONF_UPDATE_INTERVAL],
        )
    return config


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
            cv.Exclusive(CONF_SHELLY_GEN1, "source"): GEN1_SCHEMA,
            cv.Exclusive(CONF_SENSORS, "source"): SENSORS_SCHEMA,
            cv.Optional(CONF_MQTT_CLIENT): MQTT_CLIENT_SCHEMA,
            # PLAN_C1 Task 6: announce the EcoFlow identity via mDNS (_shelly._tcp and
            # _http._tcp). Off by default: Home Assistant's Shelly integration may
            # discover the ESP as a Shelly device.
            cv.Optional(CONF_MDNS_ANNOUNCE, default=False): cv.boolean,
        }
    ).extend(cv.COMPONENT_SCHEMA),
    _check_gen1_interval,
    cv.only_on_esp32,
    _check_update_interval,
    _consume_mqtt_sockets,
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
    if config[CONF_MDNS_ANNOUNCE]:
        if proxy.get("lan_mode") != "proxy":
            raise cv.Invalid(
                "ef_pro3em_meter: mdns_announce needs ef_pro3em_proxy 'lan_mode: proxy' "
                "(the announced port must serve the Shelly RPC)."
            )
        if (full.get("mdns") or {}).get("disabled", False):
            raise cv.Invalid("ef_pro3em_meter: mdns_announce needs mDNS ('mdns: disabled: false').")
    ws_min = proxy.get(CONF_NOTIFY_INTERVAL)
    # Only with a WebSocket (lan_mode proxy); BLE-only builds ignore it (B5 review cycle 1 NB3).
    if (
        proxy.get("lan_mode") == "proxy"
        and ws_min is not None
        and not 1000 <= ws_min.total_milliseconds <= 300000
    ):
        raise cv.Invalid(
            "ef_pro3em_meter: with the virtual meter, ef_pro3em_proxy 'notify_interval' is the "
            "minimum cadence of the WebSocket NotifyStatus (sent on change otherwise); "
            "allowed 1s-300s, or remove it to send on change only."
        )
    if CONF_SENSORS in config:
        final_validate_sensors(config[CONF_SENSORS], config[CONF_STALE_TIMEOUT])
    if CONF_MQTT_CLIENT in config and "mqtt" in full:
        _LOGGER.warning(
            "ef_pro3em_meter: mqtt_client sets CONFIG_MQTT_SKIP_PUBLISH_IF_DISCONNECTED "
            "for the whole build; ESPHome's mqtt: component then also drops "
            "publishes while disconnected."
        )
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
    # PLAN_B5: the virtual WS NotifyStatus is change-driven; ef_pro3em_proxy
    # notify_interval (optional) is its minimum cadence, absent = 0 = off.
    proxy_conf = CORE.config["ef_pro3em_proxy"]
    cg.add(proxy.set_notify_interval(proxy_conf[CONF_NOTIFY_INTERVAL] if CONF_NOTIFY_INTERVAL in proxy_conf else 0))

    if config[CONF_MDNS_ANNOUNCE]:
        # Only with the option: builds without it stay size-identical (PLAN_C1 Task 6).
        cg.add_define("USE_EF_METER_MDNS")
        cg.add(
            var.set_mdns_announce(
                proxy_conf["ef_app"], proxy_conf["ef_ver"], proxy_conf["rpc_port"]
            )
        )
    if CONF_IDENTITY_MAC in config:
        cg.add(var.set_identity_mac(config[CONF_IDENTITY_MAC]))
    cg.add(var.set_nominal_voltage(config[CONF_NOMINAL_VOLTAGE]))
    cg.add(var.set_frequency(config[CONF_FREQUENCY]))
    cg.add(var.set_stale_timeout(config[CONF_STALE_TIMEOUT]))
    cg.add(var.set_on_stale(config[CONF_ON_STALE]))

    if CONF_SHELLY_GEN1 in config:
        gen1 = config[CONF_SHELLY_GEN1]
        cg.add_define("USE_EF_METER_GEN1")
        src = cg.new_Pvariable(gen1[CONF_ID])
        cg.add(src.set_host(str(gen1[CONF_HOST])))
        cg.add(src.set_port(gen1[CONF_PORT]))
        cg.add(src.set_update_interval(gen1[CONF_UPDATE_INTERVAL]))
        cg.add(src.set_timeout(gen1[CONF_TIMEOUT]))
        if CONF_USERNAME in gen1:
            cg.add(src.set_credentials(gen1[CONF_USERNAME], gen1[CONF_PASSWORD]))
        cg.add(var.set_source(src))

    if CONF_SENSORS in config:
        await sensors_to_code(var, config[CONF_SENSORS], config[CONF_STALE_TIMEOUT])

    if CONF_MQTT_CLIENT in config:
        mc = config[CONF_MQTT_CLIENT]
        cg.add_define("USE_EF_METER_MQTT")
        # Same enabling as ESPHome's mqtt component (components/mqtt/__init__.py:665-673).
        if idf_version() >= cv.Version(6, 0, 0):
            add_idf_component(name="espressif/mqtt", ref="1.0.0")
        else:
            include_builtin_idf_component("mqtt")
        request_tls()
        # Drop instead of queueing QoS 1 publishes while disconnected (D4).
        add_idf_sdkconfig_option("CONFIG_MQTT_SKIP_PUBLISH_IF_DISCONNECTED", True)
        # PLAN_B4 Task 5a (A), Human decision 2026-12-08: allocate the TLS record
        # buffers per record instead of 16 KB IN + 4 KB OUT for the whole session,
        # and free the CA / key material after the handshake (the link passes the CA
        # per connection; esp-tls creates a new context per connect).
        add_idf_sdkconfig_option("CONFIG_MBEDTLS_DYNAMIC_BUFFER", True)
        add_idf_sdkconfig_option("CONFIG_MBEDTLS_DYNAMIC_FREE_CONFIG_DATA", True)
        if mc[CONF_ALLOW_INSECURE_TLS]:
            allow_insecure_tls()
        link = cg.new_Pvariable(mc[CONF_ID])
        await cg.register_component(link, mc)
        cg.add(link.set_meter(var))
        cg.add(link.set_proxy(proxy))
        cg.add(link.set_allow_insecure_tls(mc[CONF_ALLOW_INSECURE_TLS]))
        if CONF_EM_NOTIFY_INTERVAL in mc:
            cg.add(link.set_em_notify_interval(mc[CONF_EM_NOTIFY_INTERVAL]))
        cg.add(var.set_mqtt_link(link))
