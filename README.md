# Festool-ASI-Empfänger für ESPHome

> Inoffiziell, nicht mit Festool verbunden. Protokoll per Reverse Engineering ermittelt.

Ein ESP32 gibt sich als Festool-CT-Absaugmobil aus (Rolle A in [`docs/PROTOCOL.md`](docs/PROTOCOL.md)).
Gekoppelte Festool-Bluetooth-Akkus melden ihm „Werkzeug an/aus“. Der ESP32 meldet das über die native
ESPHome-API an Home Assistant und schaltet einen normalen Sauger über ein Relais mit Nachlaufzeit.

- External Component: `components/festool_asi/`
- Beispielkonfiguration: `festool-asi-receiver.yaml` (generisches ESP32-DevKit, ESP-IDF)
- Für Festool-CT-Absaugmobile mit Bluetooth gibt es die Home-Assistant-Integration
  [`wendevlin/ha-festool-ct`](https://github.com/wendevlin/ha-festool-ct).

## Hardware

| ESP32 | Anschluss |
|---|---|
| GPIO26 (Substitution `relay_pin`) | Relaismodul oder SSR, das die Steckdose des Saugers schaltet |
| 5 V / GND | Versorgung des Relaismoduls |

Der Sauger muss nach Rückkehr der Netzspannung von selbst wieder laufen (Schalter auf „Ein“).
Netzspannung nur mit geeignetem, geprüftem Relaismodul bzw. SSR und Gehäuse schalten. Alternativ kann
Home Assistant mit `binary_sensor.…_werkzeug_lauft` eine smarte Steckdose schalten.

Die CI kompiliert für ESP32, ESP32-C3 und ESP32-C5 (Bluedroid). Auf echter Hardware ist noch nichts getestet. Damit passen auch fertige ESPHome-Zwischenstecker mit ESP32-C3/C5 (Relais-Pin aus der Hersteller-Config übernehmen). ESP8266 hat kein Bluetooth und geht nicht.

## Installation

In der eigenen ESPHome-Konfiguration die Komponente direkt aus GitHub laden:

```yaml
external_components:
  - source: github://wendevlin/esphome-festool-asi@main
    components: [festool_asi]
```

Oder das Repo klonen und das Beispiel bauen:

```bash
cp secrets.yaml.example secrets.yaml   # WLAN und API-Key eintragen
esphome run festool-asi-receiver.yaml
```

`secrets.yaml` und `.esphome/` sind per `.gitignore` ausgeschlossen. Mit dem Standard-Toolchain
`esp-idf` bauen (nicht `platformio`, nicht unter Windows): ESPHome bringt nur dort einen Workaround für
ESP-IDF 5.5.6 mit, das sonst die Bond-Schlüssel beim erneuten Verschlüsseln verwirft.

## Akku koppeln

1. In Home Assistant **„Akku koppeln“** drücken (oder Aktion `festool_asi.start_pairing`). Der
   Kopplungsmodus (`binary_sensor` „Kopplungsmodus“) ist 60 s aktiv (`pairing_timeout`).
2. Am Akku die Bluetooth-Taste drücken. Der Akku sendet ~15 s lang Kopplungs-Adverts.
3. Der ESP32 verbindet sich, nimmt die Security-Request des Akkus an (LE Secure Connections,
   Just Works, Bonding), speichert den Bond (Bluedroid/NVS) und trägt den Akku in einen Slot ein.
   Im Log steht dann `Paired and bonded battery C9:00:… (serial …) in slot 0 'Akku 1'`.
4. Nach 2 s trennt der ESP32. Ab jetzt verbindet er sich bei jedem Werkzeugstart.

Slot-Zuordnung: ein Slot mit passender `mac_address`, sonst einer mit passender `serial`, sonst der
Slot, der diese MAC schon hatte, sonst der erste freie Slot (ohne `mac_address`/`serial`). Gelernte
Slots werden in den ESPHome-Preferences (NVS) gespeichert und überstehen Neustarts. Die Zuordnung
hängt an der Reihenfolge unter `batteries:`.

In einem Kopplungsfenster können mehrere Akkus nacheinander gekoppelt werden. Ein Akku, für den der
ESP32 schon einen Bond hat, wird im Kopplungsmodus neu gekoppelt (der alte Bond wird vorher gelöscht).

**„Alle Akkus vergessen“** trennt alle Verbindungen, löscht *alle* BLE-Bonds des ESP32 und leert die
gelernten Slots. Per YAML gesetzte MAC/Seriennummern bleiben.

## Ablauf im Betrieb

| Ereignis | Ergebnis |
|---|---|
| Akku sendet beim Werkzeugstart den ~1-s-Advert-Burst (FE3A) | ESP32 stoppt kurz den Scan und verbindet sich direkt |
| Verbindung steht | `running` = an (`on_tool_start`) |
| Akku schreibt `01` auf `5f270001` | `running` = an |
| Akku schreibt `02` | `running` = aus (`on_tool_stop`) |
| Verbindung weg ohne `02` (z. B. Bohrschrauber) | `running` = aus |

`any_running` ist an, solange irgendein Akku läuft. Das Beispiel schaltet damit das Relais ein und
nach Ende des letzten Werkzeugs nach der Nachlaufzeit („Nachlaufzeit“, `number`, 0–60 s) wieder aus.

## Konfiguration

```yaml
festool_asi:
  id: asi
  pairing_timeout: 60s
  batteries:
    - id: battery_1
      name: "Akku 1"              # Bezeichnung für Log und Automationen
      mac_address: C9:00:00:00:00:01   # optional
      serial: 12340001                 # optional (dezimal, wie im Advert)
  on_tool_start:                  # Variablen: slot (uint8, ab 0), name (std::string)
    - logger.log: { format: "Start %u %s", args: [slot, name.c_str()] }
  on_tool_stop:
    - ...
```

Aktionen: `festool_asi.start_pairing` (optional `duration:`), `festool_asi.stop_pairing`,
`festool_asi.forget_batteries`.

### Entitäten

| Plattform | Schlüssel | pro | Bedeutung |
|---|---|---|---|
| `binary_sensor` | `running` | Akku (`battery: <id>`) | Werkzeug läuft |
| `binary_sensor` | `connected` | Akku | BLE-Verbindung steht (Diagnose) |
| `binary_sensor` | `any_running` | global | irgendein Werkzeug läuft |
| `binary_sensor` | `pairing` | global | Kopplungsmodus aktiv |
| `sensor` | `battery_level` | Akku | Ladestand in %, nur aus Kopplungs-Adverts (FE39 Byte 1) |
| `text_sensor` | `serial`, `material`, `mac_address` | Akku | aus Herstellerdaten 0x044F bzw. Slot |
| `button` | `start_pairing`, `forget_batteries` | global | siehe oben |

Mit der Beispielkonfiguration (Gerätename `festool-asi`, Friendly Name „Festool ASI“) heißen die
Entitäten in Home Assistant z. B. `binary_sensor.festool_asi_werkzeug_lauft`,
`binary_sensor.festool_asi_akku_1_werkzeug_lauft`, `binary_sensor.festool_asi_kopplungsmodus`,
`sensor.festool_asi_akku_1_ladestand`, `switch.festool_asi_sauger`, `button.festool_asi_akku_koppeln`.

## Scan-Parameter und WLAN

BLE und WLAN teilen sich beim ESP32 ein Funkmodul. Der Akku sendet nur ~1 s lang (~30 Adverts/s),
deshalb scannt das Beispiel durchgehend mit `interval: 320ms`, `window: 300ms` (≈94 % Duty Cycle),
passiv. Längere Fenster (> 600 ms) lassen dem WLAN zu wenig Zeit. Ein Burst überspannt damit drei
Scanfenster auf verschiedenen Kanälen und wird praktisch nie verpasst. Während eine Verbindung aufgebaut
wird, setzt `esp32_ble_tracker` die Koexistenz kurz auf Bluetooth-Vorrang.

`esp32_ble: max_connections` muss mindestens der Zahl gleichzeitig laufender Akkus entsprechen
(Beispiel: 3). `connection_timeout: 10s` begrenzt, wie lange ein verpasster Verbindungsversuch den
Scanner blockiert.

## Bekannte Grenzen / offene Punkte

- **Keine echte Hintergrundverbindung.** Bluedroid (ESP-IDF) unterstützt keine Accept-List-
  Auto-Verbindung (`is_direct=false` ist dort nicht implementiert). Der ESP32 verbindet sich stattdessen
  direkt, sobald er den Advert-Burst sieht. Das dauert typischerweise 50–200 ms länger als bei BlueZ.
  Wird der Burst verpasst, gibt es bis zum nächsten Werkzeugstart keine Meldung.
- **Bohrschrauber (DRC 18/4) schreibt weder `01` noch `02`.** Laufen = Verbindung steht; Stopp
  wird erst gemeldet, wenn der Akku ~12,5 s nach dem Ausschalten die Verbindung trennt.
- **Sperrzeit:** Ein neuer Burst kommt nur, wenn das Werkzeug lange genug aus war (11,5 s zu kurz,
  24,5 s ok). Ein Neustart kurz nach dem Ausschalten wird ggf. nicht gemeldet.
- **Ladestand** gibt es nur während des Kopplungsfensters (Taste am Akku), nicht im Betrieb.
- **Ungetestet:** ob ein an diesen ESP32 gebundener Akku weiterhin mit einem echten CT funktioniert
  (der Akku kann mehrere Bonds, ob ein neuer Bond einen alten verdrängt, ist offen).
- Ob nach einer Wiederverbindung mit gespeichertem Schlüssel immer `AUTH_CMPL` kommt, ist für den
  Betrieb egal (nur Log). Kurze Fehlverbindungen (Verbindung steht, Verschlüsselung scheitert)
  erzeugen ein kurzes „läuft“; die Nachlaufzeit glättet das.
- Beim Löschen von Bonds loggt `esp32_ble` eine harmlose Warnung „Ignoring unexpected GAP event type“.
- Die Komponente setzt die Sicherheitsparameter von Bluedroid selbst (SC + Bonding, IO-Capability
  „none“) und überschreibt damit `io_capability`/`auth_req_mode` von `esp32_ble`.
- Sie schaltet `CONFIG_BT_BLE_SMP_REMOVE_BOND_ON_PAIR_FAIL_AS_CENTRAL` ab: Eine gescheiterte
  Verschlüsselung (z. B. Verbindungsabbruch beim Verschlüsseln) löscht den Bond nicht mehr. Hat der
  Akku seinen Bond verloren („Encryption failed … pair it again“ im Log), ihn neu koppeln.
- **Verlorene Disconnect-Events:** Die Event-Queue von `esp32_ble` teilt sich den Platz mit
  Scan-Ergebnissen. Damit ein Akku nicht für immer „läuft“, wenn bei blockiertem Main-Loop das
  Trennungs-Event verloren geht, prüft die Komponente bestehende Verbindungen alle 20 s
  (`esp_ble_gap_read_rssi`); schlägt das fehl, gilt die Verbindung als weg.
- **Burst-Erkennung:** Laut Spec trägt der Tool-on-Burst nur FE3A (2 Byte). Außerhalb des
  Kopplungsmodus wird bei einem gekoppelten Akku jedes FE3A-Advert als Werkzeugstart behandelt, auch
  wenn es zusätzlich Kopplungsdaten (FE39 Familie 01) enthält. Eine so ausgelöste Verbindung zählt
  erst als „läuft“, wenn der Akku `01` schreibt (sonst würde ein Druck auf die Kopplungstaste als
  Werkzeugstart gelten).
- **Seriennummer beim Koppeln:** FE39-Servicedaten und 0x044F-Herstellerdaten passen nicht zusammen
  in ein 31-Byte-Advert. Kommt die Herstellerdaten-Hälfte nur in der Scan Response, sieht ein
  passiver Scan keine Seriennummer; Slots mit `serial:` werden dann nicht zugeordnet. In dem Fall
  `mac_address:` verwenden oder zum Koppeln `active: true` scannen.
- Schreibvorgänge auf dem Kopplungs-Link werden ignoriert (kein kurzes „läuft“ beim Koppeln).

## Lizenz

MIT, siehe [LICENSE](LICENSE).
