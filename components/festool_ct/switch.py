import esphome.codegen as cg
from esphome.components import switch
import esphome.config_validation as cv

from . import CONF_FESTOOL_CT_ID, FESTOOL_CT_REF_SCHEMA, festool_ct_ns

DEPENDENCIES = ["festool_ct"]

CONF_POWER = "power"

FestoolCTPowerSwitch = festool_ct_ns.class_("FestoolCTPowerSwitch", switch.Switch)

CONFIG_SCHEMA = FESTOOL_CT_REF_SCHEMA.extend(
    {
        # The state always comes from the CT; nothing is restored or sent at boot.
        cv.Required(CONF_POWER): switch.switch_schema(
            FestoolCTPowerSwitch,
            icon="mdi:vacuum",
            block_inverted=True,
            default_restore_mode="DISABLED",
        ),
    }
)


async def to_code(config):
    hub = await cg.get_variable(config[CONF_FESTOOL_CT_ID])
    sw = await switch.new_switch(config[CONF_POWER])
    await cg.register_parented(sw, hub)
    cg.add(hub.set_power_switch(sw))
