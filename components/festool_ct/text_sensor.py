import esphome.codegen as cg
from esphome.components import text_sensor
import esphome.config_validation as cv
from esphome.const import CONF_STATUS, ENTITY_CATEGORY_DIAGNOSTIC

from . import CONF_FESTOOL_CT_ID, FESTOOL_CT_REF_SCHEMA

DEPENDENCIES = ["festool_ct"]

CONFIG_SCHEMA = FESTOOL_CT_REF_SCHEMA.extend(
    {
        # Connection/pairing status in plain text, e.g. "Pairing failed: hold the CT's
        # Bluetooth button 3 s (app mode)".
        cv.Required(CONF_STATUS): text_sensor.text_sensor_schema(
            icon="mdi:bluetooth-settings",
            entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
        ),
    }
)


async def to_code(config):
    hub = await cg.get_variable(config[CONF_FESTOOL_CT_ID])
    sens = await text_sensor.new_text_sensor(config[CONF_STATUS])
    cg.add(hub.set_status_text_sensor(sens))
