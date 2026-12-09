import esphome.codegen as cg
from esphome.components import binary_sensor
import esphome.config_validation as cv
from esphome.const import DEVICE_CLASS_CONNECTIVITY, DEVICE_CLASS_RUNNING

from . import (
    BATTERY_REF_SCHEMA,
    CONF_BATTERY,
    CONF_FESTOOL_ASI_ID,
    battery_entity_schema,
)

DEPENDENCIES = ["festool_asi"]

CONF_RUNNING = "running"
CONF_CONNECTED = "connected"
CONF_ANY_RUNNING = "any_running"
CONF_PAIRING = "pairing"

PER_BATTERY = (CONF_RUNNING, CONF_CONNECTED)
GLOBAL = (CONF_ANY_RUNNING, CONF_PAIRING)

CONFIG_SCHEMA = cv.All(
    BATTERY_REF_SCHEMA.extend(
        {
            cv.Optional(CONF_RUNNING): binary_sensor.binary_sensor_schema(
                device_class=DEVICE_CLASS_RUNNING, icon="mdi:saw-blade"
            ),
            cv.Optional(CONF_CONNECTED): binary_sensor.binary_sensor_schema(
                device_class=DEVICE_CLASS_CONNECTIVITY,
                entity_category="diagnostic",
            ),
            cv.Optional(CONF_ANY_RUNNING): binary_sensor.binary_sensor_schema(
                device_class=DEVICE_CLASS_RUNNING, icon="mdi:saw-blade"
            ),
            cv.Optional(CONF_PAIRING): binary_sensor.binary_sensor_schema(
                icon="mdi:bluetooth-connect"
            ),
        }
    ),
    battery_entity_schema(PER_BATTERY, GLOBAL),
)


async def to_code(config):
    if CONF_BATTERY in config:
        bat = await cg.get_variable(config[CONF_BATTERY])
        if conf := config.get(CONF_RUNNING):
            sens = await binary_sensor.new_binary_sensor(conf)
            cg.add(bat.set_running_binary_sensor(sens))
        if conf := config.get(CONF_CONNECTED):
            sens = await binary_sensor.new_binary_sensor(conf)
            cg.add(bat.set_connected_binary_sensor(sens))
        return
    hub = await cg.get_variable(config[CONF_FESTOOL_ASI_ID])
    if conf := config.get(CONF_ANY_RUNNING):
        sens = await binary_sensor.new_binary_sensor(conf)
        cg.add(hub.set_any_running_binary_sensor(sens))
    if conf := config.get(CONF_PAIRING):
        sens = await binary_sensor.new_binary_sensor(conf)
        cg.add(hub.set_pairing_binary_sensor(sens))
