import esphome.codegen as cg
from esphome.components import select
import esphome.config_validation as cv
from esphome.const import CONF_ID

from . import EfPro3emProxy, ef_pro3em_proxy_ns

CONF_EF_PRO3EM_PROXY_ID = "ef_pro3em_proxy_id"

EfTargetSelect = ef_pro3em_proxy_ns.class_(
    "EfTargetSelect", select.Select, cg.Component
)

CONFIG_SCHEMA = select.select_schema(EfTargetSelect).extend(
    {
        cv.GenerateID(CONF_EF_PRO3EM_PROXY_ID): cv.use_id(EfPro3emProxy),
    }
)


async def to_code(config):
    # Options are discovered at runtime via mDNS, so start empty.
    var = await select.new_select(config, options=[])
    await cg.register_component(var, config)

    parent = await cg.get_variable(config[CONF_EF_PRO3EM_PROXY_ID])
    cg.add(var.set_parent(parent))
    cg.add(parent.set_target_select(var))
