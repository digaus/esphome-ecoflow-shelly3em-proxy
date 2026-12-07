import esphome.codegen as cg
from esphome.components import switch
import esphome.config_validation as cv
from esphome.const import CONF_INITIAL_STATE, CONF_RESTORE_MODE, CONF_RESTORE_STATE

from . import EfPro3emProxy, ef_pro3em_proxy_ns

CONF_EF_PRO3EM_PROXY_ID = "ef_pro3em_proxy_id"

# Requests the BLE stack on/off through the proxy (ble_mode on_demand / always).
# The state is published by the proxy (auto-off, external ble.enable/disable), so
# nothing is restored at boot: on_demand always boots with BLE off.
EfBleSwitch = ef_pro3em_proxy_ns.class_("EfBleSwitch", switch.Switch, cg.Component)


def _validate_no_restore(config):
    # EfBleSwitch restores nothing (the boot state comes from ble_mode), so reject
    # options that would otherwise be silently ignored.
    if (
        CONF_INITIAL_STATE in config
        or CONF_RESTORE_STATE in config
        or str(config.get(CONF_RESTORE_MODE, "DISABLED")) != "DISABLED"
    ):
        raise cv.Invalid(
            "The ef_pro3em_proxy BLE switch does not restore a state: 'restore_mode' must be "
            "DISABLED (the default) and 'initial_state' / 'restore_state' are not supported. "
            "For BLE on from boot, set 'ble_mode: always' on ef_pro3em_proxy."
        )
    return config


CONFIG_SCHEMA = cv.All(
    switch.switch_schema(
        EfBleSwitch,
        block_inverted=True,
        default_restore_mode="DISABLED",
        icon="mdi:bluetooth",
    ).extend(
        {
            cv.GenerateID(CONF_EF_PRO3EM_PROXY_ID): cv.use_id(EfPro3emProxy),
        }
    ),
    _validate_no_restore,
)


async def to_code(config):
    var = await switch.new_switch(config)
    await cg.register_component(var, config)

    parent = await cg.get_variable(config[CONF_EF_PRO3EM_PROXY_ID])
    cg.add(var.set_parent(parent))
    cg.add(parent.set_ble_switch(var))
