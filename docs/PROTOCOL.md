# Festool Bluetooth: battery and CT (dust extractor) protocols

This is a reverse-engineered spec from hardware tests (2026-11-29 … 2026-12-08). The test
setup was a Linux laptop with BlueZ 5.88 and an Intel AX210, using bleak, dbus-fast and
btmon. It is self-contained: an implementer (e.g. ESP32 firmware) should need nothing
else.

There are two independent protocols:

- **A. Battery → receiver ("ASI").** Festool Bluetooth batteries report tool start and
  stop to a bonded receiver (normally a CT dust extractor). The receiver must be the BLE
  *central*, and it must also host a GATT *server* with service `0xFE3A`.
- **B. App → CT ("FMP").** Controls a CT (on/off, suction, identify) through its `FE39`
  GATT service. Here the CT is the peripheral/server.

Tested hardware:

| Device | Details |
|---|---|
| Battery 1 | BP 18 Li 4,0 HPC-ASI, material 10570666, serial 12340001 |
| Battery 2 | BP 18 Li 5,2 ASI, material 10031138, serial 12340002, name `BP18 5,2 ASI 12340002` |
| CT | CTLC SYS I, name `CTLC SYS I 12345678`, DIS model `10419326`, FW `13-5-P23253`, SW `10491558-…-IoT-Module-CT-…-7.40` |
| Tools | sander (sends start + stop) and drill DRC 18/4 (sends no stop, see A.5) |

All UUIDs:

```
FE39 / FE3A / FE59          16-bit, Festool (TTS) / Nordic DFU
3734fe01-c847-11e6-9d9d-cec0c932ce01   FMP write (with response; fixed length)
3734fe02-c847-11e6-9d9d-cec0c932ce01   FMP notify
3734fe03-c847-11e6-9d9d-cec0c932ce01   FMP write without response
5f270001-7f6b-452b-bccf-c3f18104389c   CT FE3A char 1  (battery writes 01/02 here)
5f270002-7f6b-452b-bccf-c3f18104389c   CT FE3A char 2  (not used in tests)
5f270003-7f6b-452b-bccf-c3f18104389c   CT FE3A char 3  (not used in tests)
```

---

## A. Battery ↔ receiver

### A.1 Battery advertising

The battery is silent most of the time: no adverts while idle, and none while the tool is
running. It advertises in only two situations.

**1. Pair window.** After the pair button on the battery is pressed, it advertises
connectable for ~15 s (sometimes up to ~40 s), at ~4 adverts/s, often as two interleaved
streams.

- **Service data `FE39`**, 17 bytes, family byte `0x01`. Example:
  `01 62 11 00 00 07 fa d2 ef 13 55 f9 dd 86 6a 57 05`

  | Byte | Meaning |
  |---|---|
  | 0 | family (`01` = this battery type; upstream calls `06` "BatteryV2") |
  | 1 | **state of charge in %** (`0x62` = 98 %, `0x63` = 99 %) |
  | 2… | unknown, constant across a session |

- **Manufacturer data, company `0x044F`**, 9 bytes: `00 | material u32 LE | serial u32 LE`
  - `00 aa4ba100 214bbc00` → material 10570666, serial 12340001
  - `00 22109900 224bbc00` → material 10031138, serial 12340002
- **Name:** `BP18 4,0 ASI` or `BP18 5,2 ASI <serial>`.
- In the last ~0.5–1 s of the pair window, service data `FE3A` is added as well.

**2. Tool-on burst.** 0.2–0.6 s after the tool switch is pressed, the battery sends a
~1 s burst at ~30 adverts/s.

- It is connectable, and carries **service data `FE3A` = 2 bytes**, e.g. `01 f6` or `05 f6`.
  - Byte 0 changed for the same battery over time (`01` → `05`, between 2026-12-05 and
    12-08, in both tools). It is not tool-dependent. A battery paired with a real CT sent
    `05`, and a freshly bonded battery sent `01`. The meaning is unknown, so don't rely
    on it.
  - Byte 1 is always `f6`.
- **Lockout:** a new burst only comes if the tool was off long enough. 11.5 s off was
  too short (no burst), 24.5 s off worked. Every tool start seems to retrigger it.
- There is **nothing at tool-off** and nothing while running. Unbonded observers only
  ever learn "tool started".

### A.2 Battery GATT server (not needed for start/stop)

| Service | Characteristics |
|---|---|
| 1800, 1801, 180A | standard |
| FE59 | Nordic buttonless DFU |
| FE39 | `3734fe01` write (fixed length, other lengths → ATT error 0x0D), `3734fe02` notify, `3734fe03` write-without-response |

FMP queries (see B) written to the battery's `fe03` never got any answer (70+ frames,
routes 0x41/0x21). The battery data only comes from the advertising.

### A.3 Bonding a battery to the receiver

1. Press the pair button on the battery → it advertises connectable (A.1, pair window).
2. The receiver connects and pairs. This is LE Secure Connections, **Just Works**
   (no MITM, NoInputNoOutput). The battery sends an SMP Security Request itself right
   after the connection.
3. Store the LTK/IRK and mark the device as bonded/trusted.

Notes:

- The battery accepts more than one bond: it is bonded to the laptop and could still be
  used with the CT. Whether pairing with a CT later evicts the laptop bond was not tested.
- The battery's address is static (e.g. `C9:00:00:00:00:01`, `E7:00:00:00:00:02`).

### A.4 Start/stop sequence (the core of A)

Preconditions on the receiver:

- It is bonded with the battery.
- It **always has a pending connection to the battery** (accept list / auto-connect /
  BlueZ `Device1.Connect` on the bonded device).
- It **hosts a GATT server** with:

```
Primary Service 0xFE3A (16-bit UUID)
  Characteristic 5f270001-7f6b-452b-bccf-c3f18104389c  props: read, write, write-without-response
  Characteristic 5f270002-7f6b-452b-bccf-c3f18104389c  props: read, write, write-without-response
  Characteristic 5f270003-7f6b-452b-bccf-c3f18104389c  props: read, write, write-without-response
```

The real CT exposes exactly these three, with no notify and no CCCD needed. The fake
server also tolerated CCCDs.

Sequence (btmon-verified; timestamps relative to pressing the tool switch):

| t | Who | What |
|---|---|---|
| +0.2–0.6 s | battery | connectable `FE3A` advert burst |
| immediately | receiver | the pending connection fires (link up within ~0.1 s of the first advert) |
| | battery | SMP Security Request → encryption with the stored LTK |
| | battery (GATT client) | `Find By Type Value Request`: Primary Service = `0xFE3A`, range 0x0001–0xFFFF |
| | battery | `Read By Type 0x2803` over the service range, one characteristic per response (MTU 23, 128-bit UUIDs); discovers at most 6 characteristics |
| | battery | `Find Information` per characteristic (descriptor discovery) |
| ~+1.5–2 s | battery | **ATT Write Request to `5f270001`, value `01`** → tool running |
| running | — | link stays up, no traffic |
| off +0.2–3 s | battery | **ATT Write Request to `5f270001`, value `02`** → tool stopped (the ~3 s case was a sander running down after a 3 s run) |
| +0.15 s | battery | disconnect (reason 0x13) |

It reproduced 3/3 with battery 1 and 1/1 with battery 2, in the sander. The receiver
should answer the writes normally (Write Response). `5f270002/3` were never read or
written.

Failure modes seen:

- No `0xFE3A` service on the central → the battery disconnects ~180 ms after the
  Find By Type Value gets "Attribute Not Found".
- `FE3A` present but without `5f270001…` → it discovers the characteristics and
  descriptors, then disconnects ~130 ms later without writing. Brute-forcing the
  `3734XXXX` base never matched, because the CT uses a different base.

### A.5 Tool differences

- **Sander:** writes `01` at start and `02` at stop. Clean.
- **Drill DRC 18/4:** connects at start (~2 s) but **writes nothing**. The link drops
  **~12.5 s after tool-off** (12.5 / 12.4 / 12.8 s, independent of run length).
  - For such tools: running = link up, stopped = link lost (delayed ~12.5 s).
  - A real CT never stops after the drill; it apparently ignores the link loss.

Receiver logic suggestion:

- `01` or link-up → **running**.
- `02` → **stopped** (with an optional run-on delay).
- Link lost without `02` → **stopped**.
- Re-arm the pending connection after every disconnect.

---

## B. App ↔ CT: FMP control

### B.1 CT advertising and reachability

- **Service data `FE39`**, 15 bytes, family `0x07`:
  `07 7e fc 9e 00 b8 f1 65 02 05 00 02 01 0e 65`
  - Byte 13 varies (`0c`, `0e`, `2c`).
- **Manufacturer data `0x044F`**: `06 01 02 00 00 21 00 00 XX YY`. XX/YY vary (`55 57`,
  `67 67`, `54 56`) and are possibly the SoC of the CT's two 18 V batteries. Unverified.
- **Name:** `CTLC SYS I <serial>`.

The CT only advertises in these cases:

- ~15 s after it is switched on
- ~4 s after a central disconnects (fast, ~13/s)
- 60 s in **app mode**

In standby with no link it is silent, so **a controller must keep the link up
permanently** and reconnect right after each CT power-on.

CT button procedures (manual, section 9):

- Power-on → the BT LED blinks briefly once.
- Short press `((•))` → slow blue blink: 60 s battery-tool pairing. That bond lasts until
  the CT is switched off; one tool at a time.
- Hold `((•))` 3 s → **fast blue blink: 60 s app/remote mode** (needed for the first
  bond).
- Up to 5 CT-F I remotes can be paired. A remote is reset by holding its BT + MAN buttons
  for 10 s.

### B.2 CT GATT table (dumped without pairing; service discovery is open)

| Handle | Service | Characteristics |
|---|---|---|
| 0x0001 | 1800 GAP | 2a00 name, 2a01, 2a04, 2aa6 |
| 0x000a | 1801 GATT | 2a05 service changed (indicate) |
| 0x000e | FE59 | `8ec90003-f315-4f60-9fb8-838830daea50` write, indicate (Nordic DFU) |
| 0x0012 | **FE3A** | `5f270001/2/3-7f6b-452b-bccf-c3f18104389c` read, write, write-without-response |
| 0x0019 | **FE39** | `3734fe01` write (h 0x1a), `3734fe02` notify (h 0x1c, CCCD 0x1e), `3734fe03` write-without-response (h 0x1f) |
| 0x0021 | 180A DIS | 2a29 "Festool", 2a24 model, 2a25 serial, 2a26 FW, 2a27 HW "0", 2a28 SW |

Reading the `5f27000x` values blocked (probably needs encryption) and was not pursued.

### B.3 Bonding

1. Put the CT in app mode (hold 3 s).
2. Connect and pair: **Just Works**, nothing to confirm on the CT.
3. Store the bond.

Afterwards no button is needed: keep a pending connection, and it connects ~2 s after
the CT is powered on.

### B.4 Framing

```
payload  = 0x02, route, <protobuf bytes>
frame    = COBS( payload + CRC16(payload) as 2 bytes big-endian ) + 0x00
CRC16    = Modbus: init 0x0000(!), reflected poly 0xA001, over [0x02, route, protobuf...]
TX       : write frame to 3734fe03 (write without response) in chunks of ≤20 bytes
RX       : notifications on 3734fe02 (enable the CCCD); split the stream on 0x00, COBS-decode, check the CRC
routes   : 0x41 = app → main controller (use this), 0x21 = app → BLE module; replies came on route 0x14
```

Note: the CRC init is 0x0000, not Modbus's usual 0xFFFF. It matches the working
implementation:
`crc=0; for b: crc^=b; 8×: crc = (crc>>1)^0xA001 if crc&1 else crc>>1`.

The request protobuf is field 3 (`0x1A`, length-delimited), containing
`{ field 1 = reqId (varint 1..127), <command field> }`:

```
1A <len> 08 <reqId> <command bytes...>        len = 2 + len(command bytes)
```

### B.5 Commands (from core237/BLE-Dust-Bridge, all verified on the CTLC SYS I)

| Command | Command bytes |
|---|---|
| handshake / state query | `AA 01 00` |
| identify on (LED steady) | `D2 02 04 08 01 10 0A` |
| identify off | `D2 02 00` |
| CT control | `F2 03 <n> [08 <power>] [22 02 08 <suction%>] [30 <origin>]` with power `1` = ON, `3` = OFF; suction 20..100; origin `1` |
| telemetry (bridge poll, not verified here) | `6A 00` (FW), `2A 00` (device info, route 0x21), `8A 02 04 0A 00 72 00`, `62 00`, `AA 02 00`, `92 02 00` (faults) |

Verified frames (TX on fe03, RX on fe02; hex is the full frame, or the COBS-decoded
frame for RX):

```
handshake   TX 09 02 41 1a 05 08 01 aa 01 03 85 a6 00
            RX 02 14 22 0b 08 01 aa 01 06 08 03 22 02 08 21 | 0a 78
               → field 4 {1: reqId=1, field 21 {1: power=3 (off), 4 {1: suction=0x21=33}}}
identify on TX 10 02 41 1a 09 08 02 d2 02 04 08 01 10 0a d8 64 00
            RX 02 14 22 05 08 02 d2 02 00 | e8 5a      (ack)
power ON    TX 10 02 41 1a 09 08 04 f2 03 04 08 01 30 01 e6 9c 00
            RX 02 14 22 0d 08 04 f2 03 08 08 01 22 02 08 21 30 01 | c6 98   → CT runs
power OFF   TX 10 02 41 1a 09 08 05 f2 03 04 08 03 30 01 ea fc 00
            RX 02 14 22 0d 08 05 f2 03 08 08 03 22 02 08 21 30 01 | c5 46   → CT stops
```

Responses are field 4 (`0x22`) containing `{1: reqId, <same command field>: state}`.
Inside the CT-control state: field 1 = power, field 4 = `{1: suction%}`, field 6 = origin.
The bridge also parses unsolicited events (field 7) and telemetry (field 21).

---

## C. Suggested ESP32 receiver (what the user wants to build)

The ESP32 sits inside a plain (non-Festool) vacuum, which restarts by itself after the
power comes back, so it can be switched by a relay/SSR or a smart plug. It reports to
Home Assistant.

1. **Role A (battery receiver).**
   - Host the GATT server from A.4 (NimBLE or Bluedroid).
   - Bond batteries via a "pair" button or web UI (A.3).
   - Keep accept-list auto-connect to all bonded batteries.
   - On `01`/link-up → vacuum ON. On `02`/link-loss → OFF after a configurable run-on.
2. **Optional role B (CT control, a CTLC SYS).**
   - Bond once in app mode, then hold a permanent client connection, reconnecting after
     each power-on.
   - Send `F2 03` power commands.
3. **Expose to HA** (ESPHome custom component or MQTT), per battery:
   - running / stopped, last start / last stop
   - SoC and material / serial (from adverts; SoC only updates in pair window / tool-on
     bursts)
   - plus the vacuum state

Open points:

- Whether the battery needs the receiver to also be its CT bond (a battery bonded to
  both laptop and CT was not tested side by side).
- Meaning of FE3A advert byte 0 (`01` vs `05`).
- CT 044F bytes 8/9 (battery SoC?).
- Suction command untested.
- Reading `5f27000x` values.
- Whether ESPHome's stock `bluetooth_proxy` can do role A. Probably not: it has no GATT
  server, so it needs custom firmware.

Reference implementation in this repo (Python, BlueZ):

- `tools/fe3a_server.py`: role A GATT server via BlueZ `GattManager1`
- `tools/fmp_probe.py`: battery bonding and pending connect (`BONDED_ADDR`)
- `tools/ct_control.py`: FMP framing and CT control, with `--bonded` for a pending
  connect
- `tools/ct_dump.py`: GATT dump
- `NOTES.md`: the full research log
