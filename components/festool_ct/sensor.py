import esphome.codegen as cg
from esphome.components import sensor
import esphome.config_validation as cv
from esphome.const import DEVICE_CLASS_BATTERY, STATE_CLASS_MEASUREMENT, UNIT_PERCENT

from . import CONF_FESTOOL_CT_ID, FESTOOL_CT_REF_SCHEMA

DEPENDENCIES = ["festool_ct"]

CONF_BATTERY_1 = "battery_1"
CONF_BATTERY_2 = "battery_2"

# Cordless models (CTLC) only. Bytes 8/9 of the CT's manufacturer data 0x044F; believed
# to be the state of charge of its two 18 V batteries (unverified). Only updated while
# the CT advertises, i.e. not while it is connected.
_BATTERY_SCHEMA = sensor.sensor_schema(
    unit_of_measurement=UNIT_PERCENT,
    accuracy_decimals=0,
    device_class=DEVICE_CLASS_BATTERY,
    state_class=STATE_CLASS_MEASUREMENT,
)

CONFIG_SCHEMA = cv.All(
    FESTOOL_CT_REF_SCHEMA.extend(
        {
            cv.Optional(CONF_BATTERY_1): _BATTERY_SCHEMA,
            cv.Optional(CONF_BATTERY_2): _BATTERY_SCHEMA,
        }
    ),
    cv.has_at_least_one_key(CONF_BATTERY_1, CONF_BATTERY_2),
)


async def to_code(config):
    hub = await cg.get_variable(config[CONF_FESTOOL_CT_ID])
    for index, key in enumerate((CONF_BATTERY_1, CONF_BATTERY_2)):
        if conf := config.get(key):
            cg.add(hub.set_battery_level_sensor(index, await sensor.new_sensor(conf)))
