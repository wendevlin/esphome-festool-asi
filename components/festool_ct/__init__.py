"""Festool CT dust extractor control over Bluetooth LE (FMP).

See docs/PROTOCOL.md, part B. Each CT needs its own `ble_client`; `festool_ct` is a node
of that client. The CT's MAC address can be set there or learned with "Pair CT".
"""

from esphome import automation
import esphome.codegen as cg
from esphome.components import ble_client, esp32_ble, esp32_ble_tracker
from esphome.components.esp32 import add_idf_sdkconfig_option
import esphome.config_validation as cv
from esphome.const import CONF_ID
import esphome.final_validate as fv
from esphome.helpers import fnv1_hash

CODEOWNERS = []
DEPENDENCIES = ["esp32", "ble_client"]
AUTO_LOAD = ["esp32_ble_tracker"]
MULTI_CONF = True

CONF_FESTOOL_CT_ID = "festool_ct_id"
CONF_POLL_INTERVAL = "poll_interval"
CONF_PAIRING_TIMEOUT = "pairing_timeout"
CONF_SUCTION = "suction"
CONF_AUTO_CONNECT = "auto_connect"

festool_ct_ns = cg.esphome_ns.namespace("festool_ct")
FestoolCT = festool_ct_ns.class_(
    "FestoolCT",
    cg.Component,
    ble_client.BLEClientNode,
    esp32_ble_tracker.ESPBTDeviceListener,
)

TurnOnAction = festool_ct_ns.class_("TurnOnAction", automation.Action)
TurnOffAction = festool_ct_ns.class_("TurnOffAction", automation.Action)
IdentifyAction = festool_ct_ns.class_("IdentifyAction", automation.Action)
PairAction = festool_ct_ns.class_("PairAction", automation.Action)
SetSuctionAction = festool_ct_ns.class_("SetSuctionAction", automation.Action)
IsConnectedCondition = festool_ct_ns.class_(
    "IsConnectedCondition", automation.Condition
)
IsOnCondition = festool_ct_ns.class_("IsOnCondition", automation.Condition)

CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(FestoolCT),
            # State query while connected: liveness check and state refresh.
            cv.Optional(CONF_POLL_INTERVAL, default="30s"): cv.All(
                cv.positive_time_period_milliseconds,
                cv.Range(min=cv.TimePeriod(seconds=5)),
            ),
            # How long "Pair CT" waits for a CT in app mode (app mode lasts 60 s).
            cv.Optional(CONF_PAIRING_TIMEOUT, default="60s"): cv.All(
                cv.positive_time_period_milliseconds,
                cv.Range(min=cv.TimePeriod(seconds=10)),
            ),
        }
    )
    .extend(ble_client.BLE_CLIENT_SCHEMA)
    .extend(esp32_ble_tracker.ESP_BLE_DEVICE_SCHEMA)
    .extend(cv.COMPONENT_SCHEMA),
    cv.only_on_esp32,
)


def _final_validate(config):
    full_config = fv.full_config.get()
    scan = full_config.get("esp32_ble_tracker", {}).get("scan_parameters", {})
    if scan.get("continuous") is False:
        raise cv.Invalid(
            "festool_ct needs esp32_ble_tracker to scan continuously "
            "(scan_parameters: continuous: true); the CT only advertises for a few "
            "seconds after power-on and in app mode"
        )
    client_id = config[ble_client.CONF_BLE_CLIENT_ID]
    for client in full_config.get("ble_client", []):
        if client[CONF_ID] == client_id and not client.get(CONF_AUTO_CONNECT, True):
            raise cv.Invalid(
                f"festool_ct needs 'auto_connect: true' on ble_client '{client_id}': "
                "the CT only advertises for a few seconds, and festool_ct switches "
                "auto_connect off and on itself to back off after failures"
            )
    users = [
        c
        for c in full_config.get("festool_ct", [])
        if c[ble_client.CONF_BLE_CLIENT_ID] == client_id
    ]
    if len(users) > 1:
        raise cv.Invalid(
            f"ble_client '{client_id}' is used by more than one festool_ct; "
            "give every CT its own ble_client"
        )
    return config


FINAL_VALIDATE_SCHEMA = _final_validate


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await ble_client.register_ble_node(var, config)
    # Adverts of the CT (battery levels in the manufacturer data).
    await esp32_ble_tracker.register_ble_device(var, config)
    cg.add(var.set_poll_interval(config[CONF_POLL_INTERVAL]))
    cg.add(var.set_pairing_timeout(config[CONF_PAIRING_TIMEOUT]))
    # The CT address learned in pairing mode is stored per festool_ct entry.
    cg.add(
        var.set_address_pref_hash(fnv1_hash(f"festool_ct_address_{config[CONF_ID].id}"))
    )
    # Keep the bond when an encryption attempt fails (Bluedroid's default as central
    # removes it, and the CT then needs app mode again). festool_asi sets the same; the
    # component removes a bond itself after repeated rejections (festool_ct.cpp).
    add_idf_sdkconfig_option(
        "CONFIG_BT_BLE_SMP_REMOVE_BOND_ON_PAIR_FAIL_AS_CENTRAL", value=False
    )
    esp32_ble.register_bt_logger(esp32_ble.BTLoggers.GATT, esp32_ble.BTLoggers.SMP)


FESTOOL_CT_ACTION_SCHEMA = automation.maybe_simple_id(
    {cv.GenerateID(): cv.use_id(FestoolCT)}
)

for _name, _action in (
    ("festool_ct.turn_on", TurnOnAction),
    ("festool_ct.turn_off", TurnOffAction),
    ("festool_ct.identify", IdentifyAction),
    ("festool_ct.pair", PairAction),
):
    automation.register_parented_action(
        _name, _action, FESTOOL_CT_ACTION_SCHEMA, synchronous=True
    )

automation.register_parented_condition(
    "festool_ct.is_connected", IsConnectedCondition, FESTOOL_CT_ACTION_SCHEMA
)
automation.register_parented_condition(
    "festool_ct.is_on", IsOnCondition, FESTOOL_CT_ACTION_SCHEMA
)


@automation.register_action(
    "festool_ct.set_suction",
    SetSuctionAction,
    cv.Schema(
        {
            cv.GenerateID(): cv.use_id(FestoolCT),
            cv.Required(CONF_SUCTION): cv.templatable(cv.int_range(min=20, max=100)),
        }
    ),
    synchronous=True,
)
async def set_suction_to_code(config, action_id, template_arg, args):
    var = cg.new_Pvariable(action_id, template_arg)
    await cg.register_parented(var, config[CONF_ID])
    suction = await cg.templatable(config[CONF_SUCTION], args, cg.int_)
    cg.add(var.set_suction(suction))
    return var


# Shared by the entity platforms.
FESTOOL_CT_REF_SCHEMA = cv.Schema(
    {cv.GenerateID(CONF_FESTOOL_CT_ID): cv.use_id(FestoolCT)}
)
