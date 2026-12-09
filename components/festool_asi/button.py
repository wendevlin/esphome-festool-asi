import esphome.codegen as cg
from esphome.components import button
import esphome.config_validation as cv
from esphome.const import ENTITY_CATEGORY_CONFIG

from . import CONF_FESTOOL_ASI_ID, FestoolASI, festool_asi_ns

DEPENDENCIES = ["festool_asi"]

CONF_START_PAIRING = "start_pairing"
CONF_FORGET_BATTERIES = "forget_batteries"

StartPairingButton = festool_asi_ns.class_("StartPairingButton", button.Button)
ForgetBatteriesButton = festool_asi_ns.class_("ForgetBatteriesButton", button.Button)

CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(CONF_FESTOOL_ASI_ID): cv.use_id(FestoolASI),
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
        }
    ),
    cv.has_at_least_one_key(CONF_START_PAIRING, CONF_FORGET_BATTERIES),
)


async def to_code(config):
    hub = await cg.get_variable(config[CONF_FESTOOL_ASI_ID])
    for key in (CONF_START_PAIRING, CONF_FORGET_BATTERIES):
        if conf := config.get(key):
            btn = await button.new_button(conf)
            await cg.register_parented(btn, hub)
