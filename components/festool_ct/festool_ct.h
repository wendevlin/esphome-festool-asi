#pragma once

#include <array>

// Festool CT dust extractor control over Bluetooth LE (role B / "FMP" of docs/PROTOCOL.md).
//
// Built on ESPHome's ble_client: the BLEClient owns the GATT client app, the connection slot, the
// advert-triggered direct connect (auto_connect) and service discovery. This class is a node of that
// client and adds what ble_client does not do: it encrypts the link (with the stored bond, or by
// pairing Just Works if there is none), subscribes to the FMP notifications only once the link is
// encrypted, and speaks the FMP protocol (fmp.h). It is also an advert listener for the CT's battery
// levels (manufacturer data 0x044F).
//
// Threading: Bluedroid callbacks are queued by esp32_ble and dispatched on the main loop, so all
// handlers below run on the main loop.

#include "esphome/core/defines.h"

#ifdef USE_ESP32

#include "esphome/core/automation.h"
#include "esphome/core/component.h"
#include "esphome/core/helpers.h"
#include "esphome/core/preferences.h"
#include "esphome/core/string_ref.h"
#include "esphome/components/ble_client/ble_client.h"
#include "esphome/components/esp32_ble_tracker/esp32_ble_tracker.h"

#ifdef USE_BINARY_SENSOR
#include "esphome/components/binary_sensor/binary_sensor.h"
#endif
#ifdef USE_SENSOR
#include "esphome/components/sensor/sensor.h"
#endif
#ifdef USE_TEXT_SENSOR
#include "esphome/components/text_sensor/text_sensor.h"
#endif
#ifdef USE_SWITCH
#include "esphome/components/switch/switch.h"
#endif
#ifdef USE_NUMBER
#include "esphome/components/number/number.h"
#endif

#include <esp_gap_ble_api.h>
#include <esp_gattc_api.h>

#include "fmp.h"

namespace esphome::festool_ct {

namespace espbt = esphome::esp32_ble_tracker;

/// Progress of one connection, on top of the ble_client state.
enum class Phase : uint8_t {
  IDLE,         ///< no link (ble_client connects on the next advert, unless backing off)
  ENCRYPTING,   ///< link up: waiting for encryption/pairing and service discovery
  SUBSCRIBING,  ///< registered for fe02 notifications, waiting for the CCCD write
  HANDSHAKE,    ///< state query sent, waiting for the answer
  READY,        ///< CT answers; commands are sent
};

/// Why the last connection attempts failed (shown in the status text sensor).
enum class Problem : uint8_t {
  NONE,
  PAIRING_REJECTED,   ///< no bond, Just Works pairing failed: CT not in app mode
  KEY_REJECTED,       ///< bond exists, but the CT rejected our key (re-pair needed)
  NO_FMP_SERVICE,     ///< not a CT, or a CT without the FE39 service
  NOT_RESPONDING,     ///< link up, but no (valid) answer to the state query
};

class FestoolCT : public Component, public ble_client::BLEClientNode, public espbt::ESPBTDeviceListener {
 public:
  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::AFTER_BLUETOOTH; }

  void set_poll_interval(uint32_t ms) { this->poll_interval_ = ms; }
  void set_pairing_timeout(uint32_t ms) { this->pairing_timeout_ = ms; }
  /// Preference key for the learned CT address (unique per festool_ct entry).
  void set_address_pref_hash(uint32_t hash) { this->address_pref_hash_ = hash; }

#ifdef USE_BINARY_SENSOR
  void set_connected_binary_sensor(binary_sensor::BinarySensor *s) { this->connected_bs_ = s; }
#endif
#ifdef USE_SENSOR
  void set_battery_level_sensor(uint8_t index, sensor::Sensor *s) { this->battery_sensors_[index & 1] = s; }
#endif
#ifdef USE_TEXT_SENSOR
  void set_status_text_sensor(text_sensor::TextSensor *s) { this->status_ts_ = s; }
#endif
#ifdef USE_SWITCH
  void set_power_switch(switch_::Switch *s) { this->power_switch_ = s; }
#endif
#ifdef USE_NUMBER
  void set_suction_number(number::Number *n) { this->suction_number_ = n; }
#endif

  // --- commands (queued; sent once the CT answers; power commands wait up to 2 min, others 10 s) ---
  void turn_on() { this->set_power(true); }
  void turn_off() { this->set_power(false); }
  void set_power(bool on);
  /// Suction in percent, 20..100 (untested on real hardware).
  void set_suction(int percent);
  /// Light the CT's Bluetooth LED steadily for 10 s.
  void identify();
  /// Pairing mode for pairing_timeout: tries the first CT that advertises (put it in app mode) and pairs
  /// with it; a stored bond the CT rejects is replaced. Only a successful connection stores the address
  /// (it replaces the ble_client mac_address from then on); otherwise the previous CT is kept.
  void pair();
  bool is_pairing() const { return this->pairing_; }

  bool is_connected() const { return this->phase_ == Phase::READY; }
  bool is_on() const { return this->state_.is_on(); }
  /// Last reported power value: 1 on, 2 "auto" (unverified), 3 off; -1 unknown.
  int get_power() const { return this->state_.power; }
  /// Last reported suction in percent, -1 unknown.
  int get_suction() const { return this->state_.suction; }

  // --- BLEClientNode (events of our ble_client, main loop) ---
  void gattc_event_handler(esp_gattc_cb_event_t event, esp_gatt_if_t gattc_if,
                           esp_ble_gattc_cb_param_t *param) override;
  void gap_event_handler(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param) override;

  // --- ESPBTDeviceListener (adverts, main loop) ---
  bool parse_device(const espbt::ESPBTDevice &device) override;

 protected:
  enum RequestKind : uint8_t { REQ_HANDSHAKE, REQ_POLL, REQ_POWER, REQ_SUCTION, REQ_IDENTIFY };
  struct Request {
    uint32_t field{0};
    uint32_t created{0};
    uint8_t body[12]{};
    uint8_t body_len{0};
    RequestKind kind{REQ_POLL};
  };
  static constexpr size_t QUEUE_SIZE = 4;

  // connection steps
  void on_link_up_();
  void on_link_down_(const char *why);
  void request_encryption_();
  bool find_handles_();
  void try_subscribe_();
  void on_subscribed_();
  void on_ready_();
  void fail_auth_(const char *why, bool key_rejected);
  void fail_setup_(Problem problem, const char *why);
  /// Drop the link (if any) and treat it as down right away.
  void disconnect_(const char *why);
  /// Count a failed connection attempt (once per attempt); holds off after a few in a row.
  void count_failure_();
  /// Ignore the CT's adverts until `quiet_ms` after the last link-down (skips its post-disconnect
  /// advertising); the first advert after that ends the hold-off.
  void start_backoff_(uint32_t quiet_ms);
  void stop_backoff_();

  // requests
  void enqueue_(RequestKind kind, uint32_t field, const uint8_t *body, size_t body_len);
  void send_next_();
  bool send_(const Request &req);
  void on_request_timeout_();

  // receiving
  void on_notify_(const uint8_t *data, size_t len);
  void on_block_(const uint8_t *block, size_t len);
  void on_message_(const fmp::Message &msg);
  void apply_state_(const fmp::CTState &state);

  // publishing
  void publish_state_();
  void publish_connected_(bool connected);
  void update_status_();

  /// The advert comes from a Festool CT (manufacturer data 044F prefix 06 or FE39 family 07).
  static bool is_ct_advert_(const espbt::ESPBTDevice &device);
  /// Pairing mode: switch the ble_client to this CT and store its address.
  void learn_address_(uint64_t address, const StringRef &name);
  void stop_pairing_(const char *why);
  void set_pairing_scan_(bool active);
  void restart_scan_();
  void log_pairing_advert_(const espbt::ESPBTDevice &device);
  /// Another festool_ct entry already uses this address.
  bool used_by_other_ct_(uint64_t address) const;
  /// Drop queued commands that waited too long (also while the CT is not connected).
  void expire_queue_(uint32_t now);
  void remove_bond_(uint64_t address);

  void configure_security_();
  bool is_bonded_();
  bool is_our_address_(const uint8_t *bda);

#ifdef USE_BINARY_SENSOR
  binary_sensor::BinarySensor *connected_bs_{nullptr};
#endif
#ifdef USE_SENSOR
  sensor::Sensor *battery_sensors_[2]{nullptr, nullptr};
#endif
#ifdef USE_TEXT_SENSOR
  text_sensor::TextSensor *status_ts_{nullptr};
#endif
#ifdef USE_SWITCH
  switch_::Switch *power_switch_{nullptr};
#endif
#ifdef USE_NUMBER
  number::Number *suction_number_{nullptr};
#endif

  ESPPreferenceObject address_pref_;
  fmp::FrameDecoder decoder_;
  fmp::CTState state_;
  Request queue_[QUEUE_SIZE];
  Request pending_req_;  ///< the request in flight (a power command is re-queued if the link drops)
  const char *last_status_{nullptr};

  uint32_t poll_interval_{30000};
  uint32_t pairing_timeout_{60000};
  uint32_t address_pref_hash_{0};
  uint64_t pairing_prev_address_{0};  ///< CT address before the pairing mode (restored if it fails)
  uint32_t link_since_{0};     ///< millis() of the link-up
  uint32_t pending_since_{0};  ///< millis() the pending request was sent
  uint32_t last_poll_{0};
  uint32_t last_control_{0};  ///< millis() of the last control command (stale-state guard)
  uint32_t last_adv_log_{0};
  /// Throttles the pairing-mode advert log: when each of the last few devices was logged.
  struct PairingLog {
    uint64_t address{0};
    uint32_t time{0};
  };
  std::array<PairingLog, 8> pairing_log_{};
  uint32_t last_link_down_{0};  ///< millis() of the end of the last link / connection attempt
  uint32_t backoff_quiet_{0};   ///< adverts within this time after last_link_down_ are ignored

  uint16_t notify_handle_{0};  ///< 3734fe02
  uint16_t cccd_handle_{0};    ///< its client characteristic configuration descriptor
  uint16_t write_handle_{0};   ///< 3734fe03

  Phase phase_{Phase::IDLE};
  Problem problem_{Problem::NONE};
  RequestKind pending_kind_{REQ_POLL};
  uint8_t queue_len_{0};
  uint8_t next_req_id_{1};
  uint8_t pending_id_{0};
  uint8_t failures_{0};  ///< consecutive failed connection setups (saturating)
  uint8_t poll_failures_{0};
  int8_t battery_levels_[2]{-1, -1};

  bool pending_{false};
  bool encrypted_{false};
  bool encryption_requested_{false};
  bool services_ok_{false};
  bool subscribe_requested_{false};
  bool had_bond_{false};          ///< a bond existed when the link came up
  bool failure_counted_{false};   ///< this link's failure was already counted
  bool backoff_{false};
  bool connect_attempt_{false};  ///< ble_client was seen CONNECTING and the attempt has no outcome yet
  bool security_configured_{false};
  bool have_state_{false};
  bool pairing_{false};            ///< pairing mode: learn the address of the next CT that advertises
  bool pairing_candidate_{false};
  bool pairing_scan_{false};  ///< we switched the scanner to active scanning for the pairing mode  ///< the ble_client address is a CT found in pairing mode, not yet paired
};

// ---------------------------------------------------------------------------------------------
// Actions and conditions

template<typename... Ts> class TurnOnAction : public Action<Ts...>, public Parented<FestoolCT> {
 public:
  void play(const Ts &...x) override { this->parent_->turn_on(); }
};

template<typename... Ts> class TurnOffAction : public Action<Ts...>, public Parented<FestoolCT> {
 public:
  void play(const Ts &...x) override { this->parent_->turn_off(); }
};

template<typename... Ts> class IdentifyAction : public Action<Ts...>, public Parented<FestoolCT> {
 public:
  void play(const Ts &...x) override { this->parent_->identify(); }
};

template<typename... Ts> class PairAction : public Action<Ts...>, public Parented<FestoolCT> {
 public:
  void play(const Ts &...x) override { this->parent_->pair(); }
};

template<typename... Ts> class SetSuctionAction : public Action<Ts...>, public Parented<FestoolCT> {
 public:
  TEMPLATABLE_VALUE(int, suction)
  void play(const Ts &...x) override { this->parent_->set_suction(this->suction_.value(x...)); }
};

template<typename... Ts> class IsConnectedCondition : public Condition<Ts...>, public Parented<FestoolCT> {
 public:
  bool check(const Ts &...x) override { return this->parent_->is_connected(); }
};

template<typename... Ts> class IsOnCondition : public Condition<Ts...>, public Parented<FestoolCT> {
 public:
  bool check(const Ts &...x) override { return this->parent_->is_on(); }
};

}  // namespace esphome::festool_ct

#endif  // USE_ESP32
