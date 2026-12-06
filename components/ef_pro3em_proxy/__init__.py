import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.const import CONF_ID
from esphome.core import CORE

# Drives ESPHome's built-in Bluedroid BLE server (esp32_ble_server) directly,
# plus mDNS discovery and the network IP for the WiFi stub.
DEPENDENCIES = ["esp32_ble_server", "mdns", "network"]
CODEOWNERS = ["@local"]
MULTI_CONF = False

CONF_RESCAN_INTERVAL = "rescan_interval"
CONF_EF_MODEL = "ef_model"
CONF_EF_FW = "ef_fw"
CONF_EF_VER = "ef_ver"
CONF_EF_APP = "ef_app"

ef_pro3em_proxy_ns = cg.esphome_ns.namespace("ef_pro3em_proxy")
EfPro3emProxy = ef_pro3em_proxy_ns.class_("EfPro3emProxy", cg.Component)

# Defaults are the identity fields captured from a real EcoFlow x Shelly meter.
CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(EfPro3emProxy),
            cv.Optional(
                CONF_RESCAN_INTERVAL, default="30s"
            ): cv.positive_time_period_milliseconds,
            cv.Optional(CONF_EF_MODEL, default="EFPEM-003CEBEU120"): cv.string,
            cv.Optional(
                CONF_EF_FW,
                default="20250314-130719/1.4.4-pro3emefprod0-gaa89aeb",
            ): cv.string,
            cv.Optional(CONF_EF_VER, default="1.4.4-pro3emefprod0"): cv.string,
            cv.Optional(CONF_EF_APP, default="Pro3EMEF"): cv.string,
        }
    ).extend(cv.COMPONENT_SCHEMA),
    cv.only_on_esp32,
)


async def to_code(config):
    from esphome.components import esp32_ble

    esp32_ble.register_bt_logger(esp32_ble.BTLoggers.GATT)

    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)

    cg.add(var.set_rescan_interval(config[CONF_RESCAN_INTERVAL]))
    cg.add(var.set_ef_model(config[CONF_EF_MODEL]))
    cg.add(var.set_ef_fw(config[CONF_EF_FW]))
    cg.add(var.set_ef_ver(config[CONF_EF_VER]))
    cg.add(var.set_ef_app(config[CONF_EF_APP]))
