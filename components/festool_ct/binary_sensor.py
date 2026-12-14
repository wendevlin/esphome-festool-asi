import esphome.codegen as cg
from esphome.components import binary_sensor
import esphome.config_validation as cv
from esphome.const import DEVICE_CLASS_CONNECTIVITY, ENTITY_CATEGORY_DIAGNOSTIC

from . import CONF_FESTOOL_CT_ID, FESTOOL_CT_REF_SCHEMA

DEPENDENCIES = ["festool_ct"]

CONF_CONNECTED = "connected"

CONFIG_SCHEMA = FESTOOL_CT_REF_SCHEMA.extend(
    {
        # On once the link is encrypted and the CT answered the state query.
        cv.Required(CONF_CONNECTED): binary_sensor.binary_sensor_schema(
            device_class=DEVICE_CLASS_CONNECTIVITY,
            entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
        ),
    }
)


async def to_code(config):
    hub = await cg.get_variable(config[CONF_FESTOOL_CT_ID])
    sens = await binary_sensor.new_binary_sensor(config[CONF_CONNECTED])
    cg.add(hub.set_connected_binary_sensor(sens))
