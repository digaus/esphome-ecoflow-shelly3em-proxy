import esphome.codegen as cg
from esphome.components import switch
import esphome.config_validation as cv

from . import EfPro3emProxy, ef_pro3em_proxy_ns

CONF_EF_PRO3EM_PROXY_ID = "ef_pro3em_proxy_id"

# Requests the BLE stack on/off through the proxy (ble_mode on_demand / always).
# The state is published by the proxy (auto-off, external ble.enable/disable), so
# nothing is restored at boot: on_demand always boots with BLE off.
EfBleSwitch = ef_pro3em_proxy_ns.class_("EfBleSwitch", switch.Switch, cg.Component)

CONFIG_SCHEMA = switch.switch_schema(
    EfBleSwitch,
    block_inverted=True,
    default_restore_mode="DISABLED",
    icon="mdi:bluetooth",
).extend(
    {
        cv.GenerateID(CONF_EF_PRO3EM_PROXY_ID): cv.use_id(EfPro3emProxy),
    }
)


async def to_code(config):
    var = await switch.new_switch(config)
    await cg.register_component(var, config)

    parent = await cg.get_variable(config[CONF_EF_PRO3EM_PROXY_ID])
    cg.add(var.set_parent(parent))
    cg.add(parent.set_ble_switch(var))
