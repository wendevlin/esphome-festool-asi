#pragma once

// Festool "ASI" battery receiver (role A of docs/PROTOCOL.md).
//
// The ESP32 pretends to be a Festool CT dust extractor:
//  * BLE central: it connects to bonded batteries as soon as they send their connectable tool-on
//    advert burst (A.1/A.4) and accepts the battery's SMP security request (A.3).
//  * GATT server: it hosts primary service 0xFE3A with the three 5f27000x characteristics; the battery
//    (GATT client on the link we opened) writes 01 = tool running and 02 = tool stopped to 5f270001.
//
// Threading: every Bluedroid callback (GAP, GATTC, GATTS, scan results) is copied into esp32_ble's
// lock-free queue on the BT task and dispatched from ESP32BLE::loop() on the main task. All handlers
// below therefore run on the main loop, so they may publish entity states and touch preferences
// directly without locks.

#include "esphome/core/defines.h"

#ifdef USE_ESP32

#include "esphome/core/automation.h"
#include "esphome/core/component.h"
#include "esphome/core/helpers.h"
#include "esphome/core/preferences.h"
#include "esphome/components/esp32_ble/ble.h"
#include "esphome/components/esp32_ble_tracker/esp32_ble_tracker.h"

#ifdef USE_BINARY_SENSOR
#include "esphome/components/binary_sensor/binary_sensor.h"
#endif
#ifdef USE_TEXT_SENSOR
#include "esphome/components/text_sensor/text_sensor.h"
#endif

#include <esp_bt_defs.h>
#include <esp_gap_ble_api.h>
#include <esp_gattc_api.h>
#include <esp_gatts_api.h>

#include <string>
#include <vector>

namespace esphome::festool_asi {

namespace espbt = esphome::esp32_ble_tracker;

class FestoolASI;

/// Link state of one battery slot, as seen by our GATT client app.
enum class LinkState : uint8_t {
  IDLE,     ///< No link; re-armed: the next tool-on advert triggers a connection.
  PENDING,  ///< Advert seen, waiting for the tracker to stop scanning and call connect().
  OPENING,  ///< esp_ble_gattc_open() issued, waiting for OPEN/CONNECT event.
  UP,       ///< Link established.
  CLOSING,  ///< Link going down, waiting for CLOSE_EVT before the slot may connect again.
};

/// Persisted part of a slot (learned during pairing). Stored with ESPPreferences in NVS.
struct SlotStore {
  uint8_t magic;
  uint8_t addr_type;
  uint8_t mac[6];  // MSB first, like esp_bd_addr_t
  uint32_t serial;
  uint32_t material;
} __attribute__((packed));

class FestoolBattery {
 public:
  explicit FestoolBattery(uint8_t index) : index_(index) {}

  void set_label(const char *label) { this->label_ = label; }
  void set_configured_address(uint64_t address) { this->configured_address_ = address; }
  void set_configured_serial(uint32_t serial) { this->configured_serial_ = serial; }

#ifdef USE_BINARY_SENSOR
  void set_running_binary_sensor(binary_sensor::BinarySensor *s) { this->running_bs_ = s; }
  void set_connected_binary_sensor(binary_sensor::BinarySensor *s) { this->connected_bs_ = s; }
#endif
#ifdef USE_TEXT_SENSOR
  void set_serial_text_sensor(text_sensor::TextSensor *s) { this->serial_ts_ = s; }
  void set_material_text_sensor(text_sensor::TextSensor *s) { this->material_ts_ = s; }
  void set_address_text_sensor(text_sensor::TextSensor *s) { this->address_ts_ = s; }
#endif

  uint8_t get_index() const { return this->index_; }
  const char *get_label() const { return this->label_; }
  bool is_running() const { return this->running_; }
  bool is_connected() const { return this->link_ == LinkState::UP; }
  /// Current battery address (configured or learned), 0 if the slot is empty.
  uint64_t get_address() const { return this->address_; }
  /// A battery is assigned to this slot (paired, or its MAC is set in YAML).
  bool is_paired() const { return this->address_ != 0; }

 protected:
  friend class FestoolASI;

  void set_address_(uint64_t address, esp_ble_addr_type_t type);

  // --- configuration ---
  const char *label_{""};
  uint64_t configured_address_{0};
  uint32_t configured_serial_{0};

  // --- entities ---
#ifdef USE_BINARY_SENSOR
  binary_sensor::BinarySensor *running_bs_{nullptr};
  binary_sensor::BinarySensor *connected_bs_{nullptr};
#endif
#ifdef USE_TEXT_SENSOR
  text_sensor::TextSensor *serial_ts_{nullptr};
  text_sensor::TextSensor *material_ts_{nullptr};
  text_sensor::TextSensor *address_ts_{nullptr};
#endif

  ESPPreferenceObject pref_;

  // --- runtime state ---
  uint64_t address_{0};
  uint32_t serial_{0};
  uint32_t material_{0};
  uint32_t state_since_{0};    ///< millis() of the last link_ change
  uint32_t link_up_since_{0};  ///< millis() when the link came up
  uint32_t last_unbonded_log_{0};
  uint32_t last_link_check_{0};  ///< millis() of the last link liveness check
  uint8_t link_check_failures_{0};
  bool running_on_write_only_{false};  ///< link-up alone does not mean running
  // Saved slot contents while a pairing attempt is in flight, restored if it fails.
  uint64_t pairing_prev_address_{0};
  uint32_t pairing_prev_serial_{0};
  uint32_t pairing_prev_material_{0};
  esp_ble_addr_type_t pairing_prev_addr_type_{BLE_ADDR_TYPE_RANDOM};
  uint16_t conn_id_{0xFFFF};  ///< GATTC conn_id of the current link
  esp_bd_addr_t bda_{};       ///< address_ as esp_bd_addr_t (MSB first)
  esp_ble_addr_type_t addr_type_{BLE_ADDR_TYPE_RANDOM};
  LinkState link_{LinkState::IDLE};
  uint8_t index_;
  bool running_{false};
  bool pairing_{false};             ///< This slot is the target of the pairing attempt in flight
  bool link_for_pairing_{false};    ///< Current link was opened for pairing (link-up does not mean "running")
  bool paired_in_window_{false};    ///< Paired during the current pairing window; do not pair it again
  bool encryption_requested_{false};
  bool learned_{false};             ///< address_ was learned (persisted) rather than configured
};

class FestoolASI : public Component, public espbt::ESPBTClient {
 public:
  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::AFTER_BLUETOOTH; }

  void add_battery(FestoolBattery *battery) { this->batteries_.push_back(battery); }
  void set_pairing_timeout(uint32_t timeout_ms) { this->pairing_timeout_ = timeout_ms; }
  /// esp32_ble connection_timeout: Bluedroid gives up a connection attempt after this.
  void set_connection_timeout(uint32_t timeout_ms) { this->opening_timeout_ = timeout_ms + 5000; }

#ifdef USE_BINARY_SENSOR
  void set_any_running_binary_sensor(binary_sensor::BinarySensor *s) { this->any_running_bs_ = s; }
  void set_pairing_binary_sensor(binary_sensor::BinarySensor *s) { this->pairing_bs_ = s; }
#endif

  /// Open the pairing window. duration_ms == 0 uses the configured pairing_timeout.
  void start_pairing(uint32_t duration_ms = 0);
  void stop_pairing();
  /// Close all links, remove all BLE bonds of this ESP and clear the learned slots.
  void forget_batteries();
  /// Close the link of one slot, remove its bond and clear what the slot learned.
  void forget_battery(FestoolBattery *bat);

  bool is_pairing() const { return this->pairing_active_; }
  bool any_running() const;

  template<typename F> void add_on_tool_start_callback(F &&callback) {
    this->tool_start_callback_.add(std::forward<F>(callback));
  }
  template<typename F> void add_on_tool_stop_callback(F &&callback) {
    this->tool_stop_callback_.add(std::forward<F>(callback));
  }
  template<typename F> void add_on_paired_callback(F &&callback) {
    this->paired_callback_.add(std::forward<F>(callback));
  }

  // --- ESPBTClient (called by esp32_ble_tracker on the main loop) ---
  bool parse_device(const espbt::ESPBTDevice &device) override;
  bool gattc_event_handler(esp_gattc_cb_event_t event, esp_gatt_if_t gattc_if,
                           esp_ble_gattc_cb_param_t *param) override;
  void gap_event_handler(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param) override;
  void connect() override;
  void disconnect() override;
  void ble_before_disabled_event_handler() override;

  // --- GATT server (registered with esp32_ble via register_gatts_event_handler) ---
  void gatts_event_handler(esp_gatts_cb_event_t event, esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param);

 protected:
  struct AdvInfo {
    bool has_fe39{false};
    bool has_fe3a{false};
    bool has_mfr{false};
    uint8_t fe39_family{0};
    uint8_t fe3a_len{0};
    uint8_t fe3a_first{0};
    int8_t soc{-1};
    uint8_t mfr_prefix{0xFF};
    uint32_t serial{0};
    uint32_t material{0};
  };

  // advert handling
  static bool parse_adv_(const espbt::ESPBTDevice &device, AdvInfo &info);
  void apply_adv_info_(FestoolBattery *bat, const AdvInfo &info);
  void try_start_pairing_(uint64_t address, esp_ble_addr_type_t type, const AdvInfo &info);
  FestoolBattery *select_pairing_slot_(uint64_t address, uint32_t serial);

  // link handling
  void request_connect_(FestoolBattery *bat, bool for_pairing);
  void on_link_up_(FestoolBattery *bat, uint16_t conn_id);
  void on_link_down_(FestoolBattery *bat, int reason);
  void close_link_(FestoolBattery *bat);
  void set_link_(FestoolBattery *bat, LinkState state);
  void update_client_state_();
  void housekeeping_(uint32_t now);

  // pairing
  void pairing_succeeded_(FestoolBattery *bat, const esp_ble_auth_cmpl_t &auth);
  void pairing_failed_(FestoolBattery *bat, const char *why);

  // tool state
  /// Publish "connected: off" and "running: off" without waiting for link events.
  void settle_link_down_(FestoolBattery *bat, const char *why);
  void set_running_(FestoolBattery *bat, bool running, const char *why);
  void publish_any_running_();
  void publish_slot_info_(FestoolBattery *bat);

  // persistence
  void load_slot_(FestoolBattery *bat);
  void save_slot_(FestoolBattery *bat);

  // GATT server
  void gatts_add_next_char_();
  void handle_gatts_write_(esp_gatt_if_t gatts_if, const esp_ble_gatts_cb_param_t::gatts_write_evt_param &write);

  // helpers
  FestoolBattery *find_by_address_(uint64_t address) const;
  FestoolBattery *find_by_bda_(const uint8_t *bda) const;
  FestoolBattery *find_by_conn_id_(uint16_t conn_id) const;
  static bool is_bonded_(const esp_bd_addr_t bda);
  void configure_security_();

  std::vector<FestoolBattery *> batteries_;
  CallbackManager<void(uint8_t, std::string)> tool_start_callback_;
  CallbackManager<void(uint8_t, std::string)> tool_stop_callback_;
  CallbackManager<void(uint8_t, std::string)> paired_callback_;

#ifdef USE_BINARY_SENSOR
  binary_sensor::BinarySensor *any_running_bs_{nullptr};
  binary_sensor::BinarySensor *pairing_bs_{nullptr};
#endif

  FestoolBattery *pairing_slot_{nullptr};  ///< Slot of the pairing attempt in flight
  uint64_t pair_retry_address_{0};         ///< Address whose pairing just failed (short cool-down)
  uint32_t pair_retry_after_{0};
  uint32_t pairing_timeout_{60000};
  uint32_t opening_timeout_{35000};  ///< connection_timeout + margin
  uint32_t pairing_until_{0};
  uint32_t last_no_slot_log_{0};

  // GATT client app
  esp_gatt_if_t gattc_if_{ESP_GATT_IF_NONE};
  // GATT server app
  esp_gatt_if_t gatts_if_{ESP_GATT_IF_NONE};
  uint16_t service_handle_{0};
  uint16_t char_handles_[3]{0, 0, 0};
  uint8_t chars_added_{0};

  bool gattc_registering_{false};
  bool gatts_registering_{false};
  bool server_ready_{false};
  bool security_configured_{false};
  bool pairing_active_{false};
  bool gatts_failed_{false};
};

template<typename... Ts> class StartPairingAction : public Action<Ts...>, public Parented<FestoolASI> {
 public:
  TEMPLATABLE_VALUE(uint32_t, duration)
  void play(const Ts &...x) override { this->parent_->start_pairing(this->duration_.value(x...)); }
};

template<typename... Ts> class StopPairingAction : public Action<Ts...>, public Parented<FestoolASI> {
 public:
  void play(const Ts &...x) override { this->parent_->stop_pairing(); }
};

template<typename... Ts> class ForgetBatteryAction : public Action<Ts...>, public Parented<FestoolASI> {
 public:
  void set_battery(FestoolBattery *battery) { this->battery_ = battery; }
  void play(const Ts &...x) override { this->parent_->forget_battery(this->battery_); }

 protected:
  FestoolBattery *battery_{nullptr};
};

template<typename... Ts> class ForgetBatteriesAction : public Action<Ts...>, public Parented<FestoolASI> {
 public:
  void play(const Ts &...x) override { this->parent_->forget_batteries(); }
};

}  // namespace esphome::festool_asi

#endif  // USE_ESP32
