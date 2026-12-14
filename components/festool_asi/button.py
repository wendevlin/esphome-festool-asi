import esphome.codegen as cg
from esphome.components import button
import esphome.config_validation as cv
from esphome.const import ENTITY_CATEGORY_CONFIG

from . import (
    BATTERY_REF_SCHEMA,
    CONF_BATTERY,
    CONF_FESTOOL_ASI_ID,
    battery_entity_schema,
    festool_asi_ns,
)

DEPENDENCIES = ["festool_asi"]

CONF_START_PAIRING = "start_pairing"
CONF_FORGET_BATTERIES = "forget_batteries"
CONF_FORGET = "forget"

StartPairingButton = festool_asi_ns.class_("StartPairingButton", button.Button)
ForgetBatteriesButton = festool_asi_ns.class_("ForgetBatteriesButton", button.Button)
ForgetBatteryButton = festool_asi_ns.class_("ForgetBatteryButton", button.Button)

CONFIG_SCHEMA = cv.All(
    BATTERY_REF_SCHEMA.extend(
        {
            cv.Optional(CONF_START_PAIRING): button.button_schema(
                StartPairingButton,
                icon="mdi:bluetooth-connect",
                entity_category=ENTITY_CATEGORY_CONFIG,
            ),
            cv.Optional(CONF_FORGET_BATTERIES): button.button_schema(
                ForgetBatteriesButton,
                icon="mdi:delete-forever",
                entity_category=ENTITY_CATEGORY_CONFIG,
            ),
            # Per battery: forget only this slot (close the link, remove its bond).
            cv.Optional(CONF_FORGET): button.button_schema(
                ForgetBatteryButton,
                icon="mdi:link-variant-off",
                entity_category=ENTITY_CATEGORY_CONFIG,
            ),
        }
    ),
    battery_entity_schema((CONF_FORGET,), (CONF_START_PAIRING, CONF_FORGET_BATTERIES)),
)


async def to_code(config):
    hub = await cg.get_variable(config[CONF_FESTOOL_ASI_ID])
    if CONF_BATTERY in config:
        bat = await cg.get_variable(config[CONF_BATTERY])
        if conf := config.get(CONF_FORGET):
            btn = await button.new_button(conf)
            await cg.register_parented(btn, hub)
            cg.add(btn.set_battery(bat))
        return
    for key in (CONF_START_PAIRING, CONF_FORGET_BATTERIES):
        if conf := config.get(key):
            btn = await button.new_button(conf)
            await cg.register_parented(btn, hub)
