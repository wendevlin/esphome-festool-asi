import esphome.codegen as cg
from esphome.components import number
import esphome.config_validation as cv
from esphome.const import UNIT_PERCENT

from . import CONF_FESTOOL_CT_ID, CONF_SUCTION, FESTOOL_CT_REF_SCHEMA, festool_ct_ns

DEPENDENCIES = ["festool_ct"]

FestoolCTSuctionNumber = festool_ct_ns.class_("FestoolCTSuctionNumber", number.Number)

CONFIG_SCHEMA = FESTOOL_CT_REF_SCHEMA.extend(
    {
        # Untested on real hardware (docs/PROTOCOL.md, open points).
        cv.Required(CONF_SUCTION): number.number_schema(
            FestoolCTSuctionNumber,
            icon="mdi:fan",
            unit_of_measurement=UNIT_PERCENT,
        ),
    }
)


async def to_code(config):
    hub = await cg.get_variable(config[CONF_FESTOOL_CT_ID])
    num = await number.new_number(
        config[CONF_SUCTION], min_value=20, max_value=100, step=1
    )
    await cg.register_parented(num, hub)
    cg.add(hub.set_suction_number(num))
