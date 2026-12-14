"""Festool ASI battery receiver: the ESP32 acts as a Festool CT dust extractor.

See docs/PROTOCOL.md, role A.
"""

from esphome import automation
import esphome.codegen as cg
from esphome.components import esp32_ble, esp32_ble_tracker
from esphome.components.const import CONF_SCAN_PARAMETERS
from esphome.components.esp32 import add_idf_sdkconfig_option
import esphome.config_validation as cv
from esphome.const import (
    CONF_DURATION,
    CONF_ID,
    CONF_MAC_ADDRESS,
    CONF_NAME,
)
from esphome.core import CORE
import esphome.final_validate as fv

CODEOWNERS = []
DEPENDENCIES = ["esp32"]
AUTO_LOAD = ["esp32_ble", "esp32_ble_tracker"]
MULTI_CONF = False

CONF_FESTOOL_ASI_ID = "festool_asi_id"
CONF_BATTERIES = "batteries"
CONF_BATTERY = "battery"
CONF_SERIAL = "serial"
CONF_PAIRING_TIMEOUT = "pairing_timeout"
CONF_ON_TOOL_START = "on_tool_start"
CONF_ON_TOOL_STOP = "on_tool_stop"
CONF_ON_PAIRED = "on_paired"

MAX_BATTERIES = 8

festool_asi_ns = cg.esphome_ns.namespace("festool_asi")
FestoolASI = festool_asi_ns.class_(
    "FestoolASI", cg.Component, esp32_ble_tracker.ESPBTClient
)
FestoolBattery = festool_asi_ns.class_("FestoolBattery")

StartPairingAction = festool_asi_ns.class_("StartPairingAction", automation.Action)
StopPairingAction = festool_asi_ns.class_("StopPairingAction", automation.Action)
ForgetBatteriesAction = festool_asi_ns.class_(
    "ForgetBatteriesAction", automation.Action
)
ForgetBatteryAction = festool_asi_ns.class_("ForgetBatteryAction", automation.Action)


BATTERY_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(FestoolBattery),
        cv.Optional(CONF_NAME): cv.string_strict,
        cv.Optional(CONF_MAC_ADDRESS): cv.mac_address,
        # Decimal serial number as printed on the battery and sent in the
        # manufacturer data 0x044F.
        cv.Optional(CONF_SERIAL): cv.int_range(min=1, max=0xFFFFFFFF),
    }
)


def _validate_batteries(config):
    batteries = config[CONF_BATTERIES]
    macs = [str(b[CONF_MAC_ADDRESS]) for b in batteries if CONF_MAC_ADDRESS in b]
    if len(macs) != len(set(macs)):
        raise cv.Invalid("Each battery mac_address may only be used once")
    serials = [b[CONF_SERIAL] for b in batteries if CONF_SERIAL in b]
    if len(serials) != len(set(serials)):
        raise cv.Invalid("Each battery serial may only be used once")
    # Every battery needs its own BLE connection slot while its tool runs.
    return esp32_ble.consume_connection_slots(len(batteries), "festool_asi")(config)


CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(FestoolASI),
            cv.GenerateID(esp32_ble.CONF_BLE_ID): cv.use_id(esp32_ble.ESP32BLE),
            cv.Required(CONF_BATTERIES): cv.All(
                cv.ensure_list(BATTERY_SCHEMA), cv.Length(min=1, max=MAX_BATTERIES)
            ),
            cv.Optional(
                CONF_PAIRING_TIMEOUT, default="60s"
            ): cv.positive_time_period_milliseconds,
            cv.Optional(CONF_ON_TOOL_START): automation.validate_automation({}),
            cv.Optional(CONF_ON_TOOL_STOP): automation.validate_automation({}),
            cv.Optional(CONF_ON_PAIRED): automation.validate_automation({}),
        }
    )
    .extend(esp32_ble_tracker.ESP_BLE_DEVICE_SCHEMA)
    .extend(cv.COMPONENT_SCHEMA),
    cv.only_on_esp32,
    _validate_batteries,
)


def _final_validate(config):
    full_config = fv.full_config.get()
    tracker = full_config.get("esp32_ble_tracker", {})
    scan = tracker.get(CONF_SCAN_PARAMETERS, {})
    if scan.get("continuous") is False:
        raise cv.Invalid(
            "festool_asi needs esp32_ble_tracker to scan continuously "
            "(scan_parameters: continuous: true); the battery only advertises "
            "for ~1 s when a tool starts"
        )
    return config


FINAL_VALIDATE_SCHEMA = _final_validate


_CALLBACK_AUTOMATIONS = (
    automation.CallbackAutomation(
        CONF_ON_TOOL_START,
        "add_on_tool_start_callback",
        [(cg.uint8, "slot"), (cg.std_string, "name")],
    ),
    automation.CallbackAutomation(
        CONF_ON_TOOL_STOP,
        "add_on_tool_stop_callback",
        [(cg.uint8, "slot"), (cg.std_string, "name")],
    ),
    automation.CallbackAutomation(
        CONF_ON_PAIRED,
        "add_on_paired_callback",
        [(cg.uint8, "slot"), (cg.std_string, "name")],
    ),
)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    # GATT client side: scan results, GAP security events and GATTC events come
    # via the tracker.
    await esp32_ble_tracker.register_client(var, config)

    # GATT server side: our own GATTS app (see the design notes in festool_asi.cpp).
    ble = await cg.get_variable(config[esp32_ble.CONF_BLE_ID])
    esp32_ble.register_gatts_event_handler(ble, var)
    # esp32_ble only dispatches GATTS events when USE_ESP32_BLE_SERVER is defined
    # (normally done by esp32_ble_server, which we deliberately do not use).
    cg.add_define("USE_ESP32_BLE_SERVER")
    # Bluedroid needs the GATT server compiled in (esp32_ble already enables it
    # together with the GATT client; set it explicitly anyway).
    add_idf_sdkconfig_option("CONFIG_BT_GATTS_ENABLE", value=True)
    # We are always the Central. With Bluedroid's default (y), any failed
    # encryption with a bonded battery (link lost while encrypting, SMP timeout,
    # a stray Pairing Failed) erases the bond from NVS, and the battery is then
    # ignored until it is paired again. Keep bonds; re-pairing removes the old
    # bond explicitly (FestoolASI::connect()).
    add_idf_sdkconfig_option(
        "CONFIG_BT_BLE_SMP_REMOVE_BOND_ON_PAIR_FAIL_AS_CENTRAL", value=False
    )
    # Keep Bluedroid's GATT and SMP warnings in the log: pairing problems show up there.
    esp32_ble.register_bt_logger(esp32_ble.BTLoggers.GATT, esp32_ble.BTLoggers.SMP)

    cg.add(var.set_pairing_timeout(config[CONF_PAIRING_TIMEOUT]))
    # Give up on a connection attempt only after Bluedroid would have
    # (esp32_ble connection_timeout).
    if (
        timeout := CORE.config.get("esp32_ble", {}).get("connection_timeout")
    ) is not None:
        cg.add(var.set_connection_timeout(timeout.total_milliseconds))

    for index, bconf in enumerate(config[CONF_BATTERIES]):
        bat = cg.new_Pvariable(bconf[CONF_ID], index)
        cg.add(bat.set_label(bconf.get(CONF_NAME, f"Battery {index + 1}")))
        if CONF_MAC_ADDRESS in bconf:
            cg.add(bat.set_configured_address(bconf[CONF_MAC_ADDRESS].as_hex))
        if CONF_SERIAL in bconf:
            cg.add(bat.set_configured_serial(bconf[CONF_SERIAL]))
        cg.add(var.add_battery(bat))

    await automation.build_callback_automations(var, config, _CALLBACK_AUTOMATIONS)


FESTOOL_ASI_ID_SCHEMA = cv.Schema({cv.GenerateID(): cv.use_id(FestoolASI)})


@automation.register_action(
    "festool_asi.start_pairing",
    StartPairingAction,
    cv.Schema(
        {
            cv.GenerateID(): cv.use_id(FestoolASI),
            # 0 = use pairing_timeout of the component
            cv.Optional(CONF_DURATION, default="0s"): cv.templatable(
                cv.positive_time_period_milliseconds
            ),
        }
    ),
    synchronous=True,
)
async def start_pairing_to_code(config, action_id, template_arg, args):
    var = cg.new_Pvariable(action_id, template_arg)
    await cg.register_parented(var, config[CONF_ID])
    duration = await cg.templatable(config[CONF_DURATION], args, cg.uint32)
    cg.add(var.set_duration(duration))
    return var


@automation.register_action(
    "festool_asi.stop_pairing",
    StopPairingAction,
    automation.maybe_simple_id(FESTOOL_ASI_ID_SCHEMA),
    synchronous=True,
)
async def stop_pairing_to_code(config, action_id, template_arg, args):
    var = cg.new_Pvariable(action_id, template_arg)
    await cg.register_parented(var, config[CONF_ID])
    return var


@automation.register_action(
    "festool_asi.forget_batteries",
    ForgetBatteriesAction,
    automation.maybe_simple_id(FESTOOL_ASI_ID_SCHEMA),
    synchronous=True,
)
async def forget_batteries_to_code(config, action_id, template_arg, args):
    var = cg.new_Pvariable(action_id, template_arg)
    await cg.register_parented(var, config[CONF_ID])
    return var


@automation.register_action(
    "festool_asi.forget_battery",
    ForgetBatteryAction,
    cv.maybe_simple_value(
        {
            cv.GenerateID(): cv.use_id(FestoolASI),
            cv.Required(CONF_BATTERY): cv.use_id(FestoolBattery),
        },
        key=CONF_BATTERY,
    ),
    synchronous=True,
)
async def forget_battery_to_code(config, action_id, template_arg, args):
    var = cg.new_Pvariable(action_id, template_arg)
    await cg.register_parented(var, config[CONF_ID])
    cg.add(var.set_battery(await cg.get_variable(config[CONF_BATTERY])))
    return var


# Shared by the entity platforms.
def battery_entity_schema(per_battery_keys, global_keys):
    """Schema for a platform that offers per-battery and/or global entities.

    Per-battery entities require `battery:` (the id of an entry under `batteries:`);
    global entities must not have it.
    """

    def validate(config):
        has_battery = CONF_BATTERY in config
        per = [k for k in per_battery_keys if k in config]
        glob = [k for k in global_keys if k in config]
        if per and not has_battery:
            raise cv.Invalid(f"{', '.join(per)} need 'battery:' (the id of a battery)")
        if glob and has_battery:
            raise cv.Invalid(f"{', '.join(glob)} are global; remove 'battery:'")
        if has_battery and not per:
            raise cv.Invalid(
                f"With 'battery:' set at least one of: {', '.join(per_battery_keys)}"
            )
        if not has_battery and not glob:
            options = ", ".join(list(per_battery_keys) + list(global_keys))
            raise cv.Invalid(f"Set at least one of: {options}")
        return config

    return validate


BATTERY_REF_SCHEMA = cv.Schema(
    {
        cv.GenerateID(CONF_FESTOOL_ASI_ID): cv.use_id(FestoolASI),
        cv.Optional(CONF_BATTERY): cv.use_id(FestoolBattery),
    }
)
