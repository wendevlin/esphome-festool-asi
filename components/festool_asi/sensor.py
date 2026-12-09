import esphome.codegen as cg
from esphome.components import sensor
import esphome.config_validation as cv
from esphome.const import (
    CONF_BATTERY_LEVEL,
    DEVICE_CLASS_BATTERY,
    STATE_CLASS_MEASUREMENT,
    UNIT_PERCENT,
)

from . import BATTERY_REF_SCHEMA, CONF_BATTERY, battery_entity_schema

DEPENDENCIES = ["festool_asi"]

CONFIG_SCHEMA = cv.All(
    BATTERY_REF_SCHEMA.extend(
        {
            # Only updated while the battery is in its pair window
            # (FE39 service data, A.1).
            cv.Optional(CONF_BATTERY_LEVEL): sensor.sensor_schema(
                unit_of_measurement=UNIT_PERCENT,
                accuracy_decimals=0,
                device_class=DEVICE_CLASS_BATTERY,
                state_class=STATE_CLASS_MEASUREMENT,
            ),
        }
    ),
    battery_entity_schema((CONF_BATTERY_LEVEL,), ()),
)


async def to_code(config):
    bat = await cg.get_variable(config[CONF_BATTERY])
    if conf := config.get(CONF_BATTERY_LEVEL):
        cg.add(bat.set_battery_level_sensor(await sensor.new_sensor(conf)))
