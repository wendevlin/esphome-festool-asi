# Festool ASI receiver and CT control for ESPHome

> [!WARNING]
> **Alpha.** This project is at an early stage. `festool_asi` (battery pairing and tool start/stop)
> works on an ESP32-C5; `festool_ct` has not been tested on a real CT yet. Expect bugs and breaking
> changes.
>
> **AI-generated.** The code and documentation were largely written by an AI (Claude). Check the
> code before you rely on it.
>
> Unofficial and not affiliated with Festool. The protocol was reverse engineered.

Two ESPHome external components for Festool Bluetooth devices (see [`docs/PROTOCOL.md`](docs/PROTOCOL.md)):

- **`festool_asi`** (role A): the ESP32 poses as a Festool CT dust extractor. Paired Festool
  Bluetooth batteries report "tool on/off" to it. The ESP32 reports this to Home Assistant over the
  native ESPHome API and switches a plain vacuum through a relay with a run-on delay.
- **`festool_ct`** (role B): the ESP32 controls a real Festool CT dust extractor with Bluetooth
  (on/off, suction, identify) over BLE and keeps the connection itself. Together with `festool_asi`
  the CT starts with any paired battery tool and stops after a run-on delay. See
  [Festool CT control](#festool-ct-control-festool_ct).

Example configurations (generic ESP32 DevKit, ESP-IDF):

- `festool-asi-receiver.yaml`: batteries → relay that switches a plain vacuum
- `festool-ct.yaml`: batteries → Festool CT over Bluetooth (no relay)

The Home Assistant integration [`wendevlin/ha-festool-ct`](https://github.com/wendevlin/ha-festool-ct)
does the CT part through Home Assistant's Bluetooth stack. Through an ESPHome Bluetooth proxy it
could not reconnect to a paired CT, which is why `festool_ct` keeps the link on a dedicated ESP32.

## Hardware

`festool-ct.yaml` needs nothing but the ESP32 board. For `festool-asi-receiver.yaml`:

| ESP32 | Connection |
|---|---|
| GPIO26 (substitution `relay_pin`) | Relay module or SSR that switches the vacuum's outlet |
| 5 V / GND | Relay module supply |

The vacuum must start by itself when power returns (switch left on). Only switch mains voltage with
a suitable, certified relay module or SSR in a proper enclosure. Alternatively, Home Assistant can
switch a smart plug with `binary_sensor.…_tool_running`.

CI compiles `festool-ct.yaml` for ESP32, ESP32-C3 and ESP32-C5 (Bluedroid) and
`festool-asi-receiver.yaml` for ESP32. `festool_asi` runs on a real ESP32-C5 (smart plug);
`festool_ct` is untested on hardware. Ready-made ESPHome smart plugs with an ESP32-C3/C5 work as well (take the relay pin from the
vendor's configuration). The ESP8266 has no Bluetooth and does not work.

## Installation

Load the component from GitHub in your own ESPHome configuration:

```yaml
external_components:
  - source: github://wendevlin/esphome-festool-asi@main
    components: [festool_asi, festool_ct]
    refresh: 1h  # ESPHome caches the download for a day by default; this picks up fixes sooner
```

Or clone the repository and build an example:

```bash
cp secrets.yaml.example secrets.yaml   # fill in Wi-Fi and API key
esphome run festool-asi-receiver.yaml  # or festool-ct.yaml (set ct_mac first)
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

**"Forget all batteries"** drops all battery connections, removes the BLE bonds of the batteries
the component knows (learned and configured slots, plus a battery that is being paired) and clears
the learned slots. Other bonds of the ESP32, e.g. the one of a Festool CT (`festool_ct`), are
kept. MAC addresses and serials set in YAML stay.

To remove a single battery (sold, or to free its slot for another one) use the per-battery `forget`
button or the action `festool_asi.forget_battery: battery_1`. It drops that battery's connection,
removes its bond and clears the learned slot; the next battery paired goes into the first free slot.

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
  on_paired:                      # a battery was paired and bonded; same variables
    - festool_asi.stop_pairing: asi   # e.g. one battery per pairing window
```

Actions: `festool_asi.start_pairing` (optional `duration:`), `festool_asi.stop_pairing`,
`festool_asi.forget_batteries`, `festool_asi.forget_battery` (`battery: <id>`).

In lambdas, `id(battery_1)->is_running()` and `id(battery_1)->is_paired()` give the state of a slot.

### Entities

| Platform | Key | Per | Meaning |
|---|---|---|---|
| `binary_sensor` | `running` | battery (`battery: <id>`) | tool running |
| `binary_sensor` | `connected` | battery | BLE link up (diagnostic) |
| `binary_sensor` | `any_running` | global | any tool running |
| `binary_sensor` | `pairing` | global | pairing mode active |
| `text_sensor` | `serial`, `material`, `mac_address` | battery | from manufacturer data 0x044F or the slot |
| `button` | `start_pairing`, `forget_batteries` | global | see above |
| `button` | `forget` | battery | forget only this battery |

With the example configuration (device name `festool-asi`, friendly name "Festool ASI") the entities
in Home Assistant are called e.g. `binary_sensor.festool_asi_tool_running`,
`binary_sensor.festool_asi_battery_1_tool_running`, `binary_sensor.festool_asi_pairing_mode`,
`switch.festool_asi_vacuum`, `button.festool_asi_pair_battery`.

## Scan parameters and Wi-Fi

BLE and Wi-Fi share one radio on the ESP32. The battery only advertises for ~1 s (~30 adverts/s), so
the example scans continuously with `interval: 320ms`, `window: 300ms` (≈94 % duty cycle), passive.
Longer windows (> 600 ms) leave too little time for Wi-Fi. A burst then spans three scan windows on
different channels and is practically never missed. While a connection is being established,
`esp32_ble_tracker` briefly gives Bluetooth priority in the coexistence arbiter.

`esp32_ble: max_connections` must be at least the number of batteries running at the same time
(example: 3). `connection_timeout: 10s` limits how long a missed connection attempt blocks the
scanner.

## Known limitations / open points (batteries)

- **No real background connection.** Bluedroid (ESP-IDF) does not support accept-list
  auto-connect (`is_direct=false` is not implemented there). Instead the ESP32 connects directly as
  soon as it sees the advert burst. This typically takes 50–200 ms longer than with BlueZ. If the
  burst is missed, nothing is reported until the next tool start.
- **The drill driver (DRC 18/4) writes neither `01` nor `02`.** Running = connection up; the stop is
  only reported when the battery drops the connection ~12.5 s after switching off.
- **Lockout:** a new burst only comes if the tool was off long enough (11.5 s too short, 24.5 s ok).
  A restart shortly after switching off may not be reported.
- **No state of charge sensor.** The battery only sends it in its pairing window (after its button is
  pressed), never in operation, so it is only shown in the log when pairing.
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

## Festool CT control (`festool_ct`)

The ESP32 connects to a Festool CT dust extractor with Bluetooth (tested protocol: CTLC SYS I, see
[`docs/PROTOCOL.md`](docs/PROTOCOL.md) part B) and keeps the connection. It reconnects on its own
after each power-on of the CT. **Nothing of this has been tested on real hardware yet.**

### Setup

1. Flash the ESP32 (`esphome run festool-ct.yaml`). The `ct_mac` substitution can stay
   `00:00:00:00:00:00`.
2. **Pair once:** press **"Pair CT"** (action `festool_ct.pair`), then hold the CT's Bluetooth
   button `((•))` for 3 s (fast blue blink = app mode, 60 s). Within `pairing_timeout` (60 s) the
   ESP32 takes the first CT that advertises (manufacturer data 0x044F prefix `06` or FE39 family
   `07`), stores its address, connects, pairs (LE Secure Connections, Just Works, bonding) and
   stores the bond. During the pairing mode the ESP32 scans actively (so it also gets the scan
   responses, which may carry the CT's name and data) and logs every Festool-looking device it hears
   as `Pairing mode: saw <MAC> '<name>' … -> CT / not a CT`. The log shows `Pairing mode: found CT 'CTLC SYS I …'`,
   `Link encrypted (paired and bonded …)` and `Connected (power 3, suction 33 %)`; "CT status"
   shows "Connected".
3. From then on no button is needed: the CT advertises for ~15 s after each power-on, and the ESP32
   connects and encrypts with the stored bond.

Alternatively put the CT's MAC address into `ct_mac` (e.g. from the nRF Connect app; the CT
advertises as `CTLC SYS I <serial>` in app mode) and only hold the CT's Bluetooth button for 3 s
after flashing. An address learned with "Pair CT" is stored on the ESP32 and takes precedence over
`ct_mac`.

If the CT does not accept the stored key any more (e.g. it was reset), "CT status" shows "CT
rejected the stored pairing: press 'Pair CT' …". Press **"Pair CT"** and hold the CT's Bluetooth
button for 3 s (app mode): the ESP32 tries the stored bond first and, when the CT rejects it,
removes it and pairs again. The same switches the ESP32 to another CT. The address is stored only
once the CT answers; if the pairing mode ends without that, the previous CT and its bond stay as
they were. The ESP32 never removes a bond by itself: timeouts or a lost link
during encryption are only retried, so a good bond is not lost to a transient failure.

### How it works

`festool_ct` is a node of ESPHome's [`ble_client`](https://esphome.io/components/ble_client/), one
`ble_client` per CT:

| Step | Who |
|---|---|
| CT advertises (power-on ~15 s, ~4 s after a disconnect, 60 s in app mode) | `ble_client` (`auto_connect`) stops the scan and connects directly; Bluedroid has no background connect, and nothing is attempted while the CT is off |
| Link up | `festool_ct` calls `esp_ble_set_encryption(…, ESP_BLE_SEC_ENCRYPT_NO_MITM)`: with a bond Bluedroid encrypts with the stored key, without one it pairs (the CT only accepts that in app mode). `ble_client` itself never encrypts a link. |
| Service discovery (open on the CT) | `ble_client`, in parallel |
| Encrypted + discovered | subscribe to `3734fe02` (notify) |
| Subscribed | state query (`AA 01 00`, also the handshake) on `3734fe03` (write without response, ≤ 20-byte chunks) |
| Answer | "connected"; power/suction published. Every 30 s (`poll_interval`) the state is queried again as a liveness check; two unanswered queries drop the link. |

Commands are queued and sent one at a time (request ids 1…127, answer matched by id, 5 s timeout).
A command given while the CT is not connected is kept until the next connection: a power command
(on/off, latest wins) for up to 2 minutes, other commands for 10 s. So a tool start right after the
CT was switched on still starts it, and a turn-off at the end of the run-on is not lost if the link
was down at that moment. State answers within 1.5 s after a command are ignored (the CT may
still report the old state there).

Failed attempts: each failed connection makes the CT advertise again for ~4 s. After a pairing
failure (no bond, CT not in app mode) and after three other failures in a row, the ESP32 ignores
the CT's adverts for the first 6 s after the disconnect, i.e. that ~4 s burst, instead of
connecting again and again. Any later advert can only come from a power-on or app mode (a user
action) and is connected right away. So switching the CT off and on, or putting it in app mode,
always gives a new attempt. (A device without the FMP service, e.g. a wrong MAC, is ignored for
60 s after each attempt.)

### Configuration

```yaml
ble_client:
  - id: ct_client
    mac_address: C0:00:00:00:00:03   # the CT, or 00:00:00:00:00:00 and learn it with "Pair CT"
    auto_connect: true               # required (festool_ct switches it off while pausing)

festool_ct:
  - id: ct
    ble_client_id: ct_client
    poll_interval: 30s               # optional
    pairing_timeout: 60s             # optional, how long "Pair CT" waits for a CT in app mode

esp32_ble:
  max_connections: 4                 # batteries (festool_asi) + 1 per CT
```

Several CTs: one `ble_client` and one `festool_ct` entry each; set `festool_ct_id:` on the entity
platforms.

Actions: `festool_ct.turn_on`, `festool_ct.turn_off`, `festool_ct.set_suction` (`suction: 20…100`,
templatable), `festool_ct.identify`, `festool_ct.pair`. Conditions: `festool_ct.is_connected`,
`festool_ct.is_on`.

Battery tool → CT with run-on delay (from `festool-ct.yaml`):

```yaml
binary_sensor:
  - platform: festool_asi
    any_running:
      id: any_running
      name: "Tool running"
      on_press:
        - script.stop: ct_run_on
        # Only a CT that is not already running (e.g. started by hand) is taken over by the tools.
        # A CT the tools still own (its run-on "off" may be queued) is switched on again.
        - if:
            condition:
              or:
                - not:
                    festool_ct.is_on: ct
                - lambda: "return id(ct_started_by_tools);"
            then:
              - globals.set:
                  id: ct_started_by_tools
                  value: "true"
              - festool_ct.turn_on: ct
      on_release:
        - script.execute: ct_run_on

globals:
  - id: ct_started_by_tools
    type: bool
    initial_value: "false"

script:
  - id: ct_run_on
    mode: restart
    then:
      - delay: !lambda "return id(run_on_delay).state * 1000;"
      - if:
          condition:
            and:
              - binary_sensor.is_off: any_running
              - lambda: "return id(ct_started_by_tools);"
          then:
            - festool_ct.turn_off: ct

switch:
  - platform: festool_ct
    power:
      name: "CT"
      on_turn_off:
        # The CT reported "off" (not just a lost link): the tools no longer own it.
        - if:
            condition:
              festool_ct.is_connected: ct
            then:
              - globals.set:
                  id: ct_started_by_tools
                  value: "false"
```

The CT is only switched off by the automation if the automation switched it on; a CT started by
hand keeps running. A power command that was sent but not answered before the link dropped is sent
again after the reconnect (within its 2 minutes).

### Entities

| Platform | Key | Meaning |
|---|---|---|
| `switch` | `power` | motor on/off; the state comes from the CT (power `1` = on, `3` = off, `2` "auto" (unverified) is shown as off). Off while not connected. |
| `number` | `suction` | suction in % (20–100). **The suction command is untested.** |
| `button` | `identify` | lights the CT's Bluetooth LED for 10 s |
| `button` | `pair` | pairing mode: pairs the next CT in app mode and learns its address (config) |
| `binary_sensor` | `connected` | link encrypted and the CT answers (diagnostic) |
| `text_sensor` | `status` | e.g. "Connected", "Pairing", "Not paired: hold the CT's Bluetooth button 3 s (app mode)", "Pairing failed: …", "CT rejected the stored pairing: press 'Pair CT' …", "Connection failed: switch the CT off and on again" (diagnostic) |
| `sensor` | `battery_1`, `battery_2` | cordless CTs (CTLC) only: bytes 8/9 of the CT's manufacturer data 0x044F, believed to be the charge of its two batteries (**unverified**). Only updated while the CT advertises, i.e. at power-on and after disconnects, not while connected. |

### Coexistence with `festool_asi`

Both components can run on one ESP32 (`festool-ct.yaml`). They set the same Bluedroid security
parameters (LE Secure Connections + bonding, no MITM, IO capability "none") and both disable
`CONFIG_BT_BLE_SMP_REMOVE_BOND_ON_PAIR_FAIL_AS_CENTRAL`. `festool_asi` uses its own GATT client app
and GATT server; the CT uses the GATT client app of its `ble_client`. Each component only handles
events of its own devices. `ble_client` reserves one connection slot per CT, `festool_asi` one per
battery; `esp32_ble: max_connections` must cover both.

### Known limitations / open points (CT)

- **Untested on real hardware**: pairing from an ESP32, reconnect after power-on, the encryption
  flow, the suction command, the meaning of the battery bytes.
- Whether the CT encrypts with a bond made by Bluedroid exactly as with BlueZ, and whether Bluedroid
  always reports `AUTH_CMPL` when re-encrypting: if nothing arrives within 5 s the component
  subscribes anyway, and the CT's answer to the CCCD write decides.
- The CT's MAC must be stable. If the CT used a resolvable private address, a fixed `mac_address`
  would not work (the tested CT used a fixed one).
- While the CT is connected, `esp32_ble_tracker` keeps the Wi-Fi/BT coexistence preference on
  Bluetooth (as for any active BLE connection). Wi-Fi throughput may be lower.
- While the ESP32 connects to the CT (at most `connection_timeout`, 10 s), the scanner is stopped and
  a battery's tool-on burst can be missed. This only happens when the CT has just been switched on.
- The CT itself also acts as a battery receiver. Batteries paired with the CT start it directly;
  `festool-ct.yaml` is meant for batteries paired with the ESP32 (any number, permanently).
- After repeated failures (see above) the CT is only reconnected at its next power-on or app mode.
  This relies on the documented advertising behaviour (~15 s after power-on, ~4 s after a
  disconnect, 60 s in app mode). A CT that advertised permanently would be retried about every 6 s.
- A power command waits up to 2 minutes for the next connection. If the CT is switched on by hand
  within that time, a pending turn-off from the run-on still switches it off.

## License

MIT, see [LICENSE](LICENSE).
