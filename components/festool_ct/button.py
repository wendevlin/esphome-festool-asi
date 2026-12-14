import esphome.codegen as cg
from esphome.components import button
import esphome.config_validation as cv
from esphome.const import DEVICE_CLASS_IDENTIFY, ENTITY_CATEGORY_CONFIG

from . import CONF_FESTOOL_CT_ID, FESTOOL_CT_REF_SCHEMA, festool_ct_ns

DEPENDENCIES = ["festool_ct"]

CONF_IDENTIFY = "identify"
CONF_PAIR = "pair"

FestoolCTIdentifyButton = festool_ct_ns.class_("FestoolCTIdentifyButton", button.Button)
FestoolCTPairButton = festool_ct_ns.class_("FestoolCTPairButton", button.Button)

CONFIG_SCHEMA = cv.All(
    FESTOOL_CT_REF_SCHEMA.extend(
        {
            cv.Optional(CONF_IDENTIFY): button.button_schema(
                FestoolCTIdentifyButton,
                device_class=DEVICE_CLASS_IDENTIFY,
            ),
            # Pairing mode: forgets the bond, then pairs the next CT in app mode
            # (and learns its address).
            cv.Optional(CONF_PAIR): button.button_schema(
                FestoolCTPairButton,
                icon="mdi:bluetooth-connect",
                entity_category=ENTITY_CATEGORY_CONFIG,
            ),
        }
    ),
    cv.has_at_least_one_key(CONF_IDENTIFY, CONF_PAIR),
)


async def to_code(config):
    hub = await cg.get_variable(config[CONF_FESTOOL_CT_ID])
    for key in (CONF_IDENTIFY, CONF_PAIR):
        if conf := config.get(key):
            btn = await button.new_button(conf)
            await cg.register_parented(btn, hub)
