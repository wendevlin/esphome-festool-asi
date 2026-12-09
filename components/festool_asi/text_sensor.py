import esphome.codegen as cg
from esphome.components import text_sensor
import esphome.config_validation as cv
from esphome.const import CONF_MAC_ADDRESS

from . import BATTERY_REF_SCHEMA, CONF_BATTERY, CONF_SERIAL, battery_entity_schema

DEPENDENCIES = ["festool_asi"]

CONF_MATERIAL = "material"

CONFIG_SCHEMA = cv.All(
    BATTERY_REF_SCHEMA.extend(
        {
            cv.Optional(CONF_SERIAL): text_sensor.text_sensor_schema(
                entity_category="diagnostic", icon="mdi:identifier"
            ),
            cv.Optional(CONF_MATERIAL): text_sensor.text_sensor_schema(
                entity_category="diagnostic", icon="mdi:package-variant"
            ),
            cv.Optional(CONF_MAC_ADDRESS): text_sensor.text_sensor_schema(
                entity_category="diagnostic", icon="mdi:bluetooth"
            ),
        }
    ),
    battery_entity_schema((CONF_SERIAL, CONF_MATERIAL, CONF_MAC_ADDRESS), ()),
)


async def to_code(config):
    bat = await cg.get_variable(config[CONF_BATTERY])
    if conf := config.get(CONF_SERIAL):
        cg.add(bat.set_serial_text_sensor(await text_sensor.new_text_sensor(conf)))
    if conf := config.get(CONF_MATERIAL):
        cg.add(bat.set_material_text_sensor(await text_sensor.new_text_sensor(conf)))
    if conf := config.get(CONF_MAC_ADDRESS):
        cg.add(bat.set_address_text_sensor(await text_sensor.new_text_sensor(conf)))
