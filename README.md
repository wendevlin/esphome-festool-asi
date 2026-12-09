# Festool ASI receiver for ESPHome

> [!WARNING]
> **Alpha.** This project is at an early stage and has not been tested on real hardware yet.
> Expect bugs and breaking changes.
>
> **AI-generated.** The code and documentation were largely written by an AI (Claude) and have
> not been reviewed by a human yet. Check the code before you rely on it.
>
> Unofficial and not affiliated with Festool. The protocol was reverse engineered.

An ESP32 poses as a Festool CT dust extractor (role A in [`docs/PROTOCOL.md`](docs/PROTOCOL.md)).
Paired Festool Bluetooth batteries report "tool on/off" to it. The ESP32 reports this to Home
Assistant over the native ESPHome API and switches a plain vacuum through a relay with a run-on
delay.

- External component: `components/festool_asi/`
- Example configuration: `festool-asi-receiver.yaml` (generic ESP32 DevKit, ESP-IDF)
- For Festool CT dust extractors with Bluetooth there is the Home Assistant integration
  [`wendevlin/ha-festool-ct`](https://github.com/wendevlin/ha-festool-ct).

## Hardware

| ESP32 | Connection |
|---|---|
| GPIO26 (substitution `relay_pin`) | Relay module or SSR that switches the vacuum's outlet |
| 5 V / GND | Relay module supply |

The vacuum must start by itself when power returns (switch left on). Only switch mains voltage with
a suitable, certified relay module or SSR in a proper enclosure. Alternatively, Home Assistant can
switch a smart plug with `binary_sensor.…_tool_running`.

CI compiles for ESP32, ESP32-C3 and ESP32-C5 (Bluedroid). Nothing has been tested on real hardware
yet. Ready-made ESPHome smart plugs with an ESP32-C3/C5 work as well (take the relay pin from the
vendor's configuration). The ESP8266 has no Bluetooth and does not work.

## Installation

Load the component from GitHub in your own ESPHome configuration:

```yaml
external_components:
  - source: github://wendevlin/esphome-festool-asi@main
    components: [festool_asi]
```

Or clone the repository and build the example:

```bash
cp secrets.yaml.example secrets.yaml   # fill in Wi-Fi and API key
esphome run festool-asi-receiver.yaml
```

`secrets.yaml` and `.esphome/` are ignored by git. Build with the default `esp-idf` toolchain (not
`platformio`, not on Windows): only there does ESPHome ship a workaround for ESP-IDF 5.5.6, which
otherwise drops the bond keys when re-encrypting.

## Pairing a battery

1. In Home Assistant press **"Pair battery"** (or run the action `festool_asi.start_pairing`). Pairing
   mode (`binary_sensor` "Pairing mode") stays active for 60 s (`pairing_timeout`).
2. Press the Bluetooth button on the battery. It sends pairing adverts for ~15 s.
3. The ESP32 connects, accepts the battery's security request (LE Secure Connections, Just Works,
   bonding), stores the bond (Bluedroid/NVS) and assigns the battery to a slot. The log then shows
   `Paired and bonded battery C9:00:… (serial …) in slot 0 'Battery 1'`.
4. The ESP32 disconnects after 2 s. From then on it connects on every tool start.

Slot assignment: a slot with a matching `mac_address`, otherwise one with a matching `serial`,
otherwise the slot that already had this MAC, otherwise the first free slot (without
`mac_address`/`serial`). Learned slots are stored in the ESPHome preferences (NVS) and survive
reboots. The assignment depends on the order under `batteries:`.

Several batteries can be paired one after another in one pairing window. A battery the ESP32
already has a bond for is paired again in pairing mode (the old bond is removed first).

**"Forget all batteries"** drops all connections, removes *all* BLE bonds of the ESP32 and clears
the learned slots. MAC addresses and serials set in YAML stay.

## Operation

| Event | Result |
|---|---|
| Battery sends the ~1 s advert burst (FE3A) on tool start | ESP32 briefly stops scanning and connects directly |
| Connection established | `running` = on (`on_tool_start`) |
| Battery writes `01` to `5f270001` | `running` = on |
| Battery writes `02` | `running` = off (`on_tool_stop`) |
| Connection lost without `02` (e.g. drill driver) | `running` = off |

`any_running` is on while any battery is running. The example switches the relay on with it and,
after the last tool stops, off again after the run-on delay ("Run-on delay", `number`, 0–60 s).

## Configuration

```yaml
festool_asi:
  id: asi
  pairing_timeout: 60s
  batteries:
    - id: battery_1
      name: "Battery 1"                # label for logs and automations
      mac_address: C9:00:00:00:00:01   # optional
      serial: 12340001                 # optional (decimal, as in the advert)
  on_tool_start:                  # variables: slot (uint8, from 0), name (std::string)
    - logger.log: { format: "Start %u %s", args: [slot, name.c_str()] }
  on_tool_stop:
    - ...
```

Actions: `festool_asi.start_pairing` (optional `duration:`), `festool_asi.stop_pairing`,
`festool_asi.forget_batteries`.

### Entities

| Platform | Key | Per | Meaning |
|---|---|---|---|
| `binary_sensor` | `running` | battery (`battery: <id>`) | tool running |
| `binary_sensor` | `connected` | battery | BLE link up (diagnostic) |
| `binary_sensor` | `any_running` | global | any tool running |
| `binary_sensor` | `pairing` | global | pairing mode active |
| `sensor` | `battery_level` | battery | state of charge in %, only from pairing adverts (FE39 byte 1) |
| `text_sensor` | `serial`, `material`, `mac_address` | battery | from manufacturer data 0x044F or the slot |
| `button` | `start_pairing`, `forget_batteries` | global | see above |

With the example configuration (device name `festool-asi`, friendly name "Festool ASI") the entities
in Home Assistant are called e.g. `binary_sensor.festool_asi_tool_running`,
`binary_sensor.festool_asi_battery_1_tool_running`, `binary_sensor.festool_asi_pairing_mode`,
`sensor.festool_asi_battery_1_level`, `switch.festool_asi_vacuum`, `button.festool_asi_pair_battery`.

## Scan parameters and Wi-Fi

BLE and Wi-Fi share one radio on the ESP32. The battery only advertises for ~1 s (~30 adverts/s), so
the example scans continuously with `interval: 320ms`, `window: 300ms` (≈94 % duty cycle), passive.
Longer windows (> 600 ms) leave too little time for Wi-Fi. A burst then spans three scan windows on
different channels and is practically never missed. While a connection is being established,
`esp32_ble_tracker` briefly gives Bluetooth priority in the coexistence arbiter.

`esp32_ble: max_connections` must be at least the number of batteries running at the same time
(example: 3). `connection_timeout: 10s` limits how long a missed connection attempt blocks the
scanner.

## Known limitations / open points

- **No real background connection.** Bluedroid (ESP-IDF) does not support accept-list
  auto-connect (`is_direct=false` is not implemented there). Instead the ESP32 connects directly as
  soon as it sees the advert burst. This typically takes 50–200 ms longer than with BlueZ. If the
  burst is missed, nothing is reported until the next tool start.
- **The drill driver (DRC 18/4) writes neither `01` nor `02`.** Running = connection up; the stop is
  only reported when the battery drops the connection ~12.5 s after switching off.
- **Lockout:** a new burst only comes if the tool was off long enough (11.5 s too short, 24.5 s ok).
  A restart shortly after switching off may not be reported.
- **State of charge** is only available during the pairing window (button on the battery), not in
  operation.
- **Untested:** whether a battery bonded to this ESP32 still works with a real CT (the battery
  accepts several bonds; whether a new bond evicts an old one is open).
- Whether a reconnection with stored keys always produces `AUTH_CMPL` does not matter for operation
  (log only). Short failed connections (link up, encryption fails) cause a short "running"; the
  run-on delay smooths this out.
- When bonds are removed, `esp32_ble` logs a harmless warning "Ignoring unexpected GAP event type".
- The component sets Bluedroid's security parameters itself (SC + bonding, IO capability "none")
  and overrides `io_capability`/`auth_req_mode` of `esp32_ble`.
- It disables `CONFIG_BT_BLE_SMP_REMOVE_BOND_ON_PAIR_FAIL_AS_CENTRAL`: a failed encryption (e.g. a
  link loss while encrypting) no longer removes the bond. If the battery lost its bond ("Encryption
  failed … pair it again" in the log), pair it again.
- **Lost disconnect events:** the `esp32_ble` event queue shares its space with scan results. So that
  a battery does not stay "running" forever when a disconnect event is lost while the main loop is
  blocked, the component checks existing connections every 20 s (`esp_ble_gap_read_rssi`); if that
  fails twice, the connection counts as gone.
- **Burst detection:** according to the spec, the tool-on burst only carries FE3A (2 bytes). Outside
  pairing mode every FE3A advert of a paired battery counts as a tool start, even if it also carries
  pairing data (FE39 family 01). A connection triggered that way only counts as "running" once the
  battery writes `01` (otherwise a press of the pairing button would count as a tool start).
- **Serial number when pairing:** FE39 service data and 0x044F manufacturer data do not fit together
  in one 31-byte advert. If the manufacturer data only comes in the scan response, a passive scan
  sees no serial; slots with `serial:` are then not matched. Use `mac_address:` in that case, or scan
  with `active: true` for pairing.
- Writes on the pairing link are ignored (no short "running" while pairing).

## License

MIT, see [LICENSE](LICENSE).
