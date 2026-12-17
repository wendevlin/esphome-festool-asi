#include "festool_ct.h"

#ifdef USE_ESP32

#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <cinttypes>
#include <cstring>
#include <memory>

namespace esphome::festool_ct {

ESPHOME_LOG_TAG(TAG, "festool_ct");

// ---------------------------------------------------------------------------------------------
// Design notes
//
// Connection: ble_client (auto_connect) opens a direct connection as soon as it sees an advert of the
// CT. That is exactly what the CT needs: it only advertises for ~15 s after power-on, ~4 s after a
// disconnect and 60 s in app mode, and Bluedroid has no background connect. While the CT is off,
// nothing is attempted, so other BLE devices are not disturbed.
//
// Encryption: ble_client never encrypts a link by itself (it only accepts the peer's security
// request), and the CT only allows the FMP notifications on an encrypted link. So on CONNECT_EVT we
// call esp_ble_set_encryption(ESP_BLE_SEC_ENCRYPT_NO_MITM): with a stored bond Bluedroid encrypts
// with the LTK; without one it pairs (LE Secure Connections, Just Works, bonding), which the CT only
// accepts in app mode (hold its Bluetooth button 3 s). Service discovery (open on the CT) runs in
// parallel; we subscribe to fe02 only once both are done (AUTH_CMPL success + SEARCH_CMPL), then send
// the state query. The node reports ESTABLISHED to ble_client only after the CCCD write, so the GATT
// cache ble_client needs for that write is not released early.
//
// Failures: every attempt that fails makes the CT advertise again for ~4 s, which could give an
// endless connect/fail loop (and disturb other BLE devices). Retrying right away is still what
// recovers from a transient failure. So: a failed pairing (no bond: the CT is not in app mode) holds
// off at once, other failures after three in a row. A hold-off only ignores the adverts of the first
// BURST_QUIET after our disconnect (the CT's own post-disconnect advertising); the first advert after
// that can only come from a power-on or app mode, i.e. from the user, and ends the hold-off. So the
// CT is never left unreachable when it is switched on or put in app mode. A bond is never removed
// automatically (a transient failure must not cost a good bond); if the CT rejects our key, the
// status asks for "Pair CT" + app mode.
//
// Pairing mode ("Pair CT"): for pairing_timeout, the first CT that advertises (the user puts it in app
// mode) becomes the candidate: the ble_client is switched to it. Listeners see an advert before
// ble_client does, so ble_client connects on that very advert. A stored bond of the candidate is used
// first and only removed if the CT rejects it. The address is stored in the preferences (and replaces the
// ble_client mac_address from then on, so the YAML can leave it at 00:00:00:00:00:00) only once the CT
// answers; if the pairing mode ends without that, the previous CT and its bond stay as they were.
// ---------------------------------------------------------------------------------------------

static constexpr uint16_t FESTOOL_COMPANY_ID = 0x044F;
static constexpr uint8_t CT_MANUFACTURER_PREFIX = 0x06;
static constexpr uint16_t SERVICE_FMP = 0xFE39;
static constexpr uint8_t CT_FMP_FAMILY = 0x07;  // first byte of the CT's FE39 service data (batteries: 0x01)
static const char *const CHAR_NOTIFY = "3734fe02-c847-11e6-9d9d-cec0c932ce01";
static const char *const CHAR_WRITE_NR = "3734fe03-c847-11e6-9d9d-cec0c932ce01";
static constexpr uint16_t CCCD_UUID = 0x2902;

// Manufacturer data of a CT: 06 01 02 00 00 21 00 00 XX YY. Bytes 8/9 are believed to be the state
// of charge of the two 18 V batteries of cordless models (unverified).
static constexpr size_t MFR_BATTERY_1 = 8;
static constexpr size_t MFR_BATTERY_2 = 9;

// Timeouts (ms)
static constexpr uint32_t REQUEST_TIMEOUT = 5000;
static constexpr uint32_t STALE_STATE = 1500;     // state query answers right after a command may be old
static constexpr uint32_t COMMAND_EXPIRY = 10000;  // a queued command is dropped after this
// A power command waits longer for the CT: e.g. a turn-off at the end of the run-on while the link
// is down is still sent when the CT reconnects (latest command wins).
static constexpr uint32_t POWER_COMMAND_EXPIRY = 120000;
// From link-up to the answer of the state query. Longer than the SMP timeout (30 s), so a pairing
// attempt the CT ignores ends with AUTH_CMPL rather than with this timeout.
static constexpr uint32_t SETUP_TIMEOUT = 40000;
// Re-encryption with a stored bond is instant. If no AUTH_CMPL arrived by then, try to subscribe
// anyway: the CCCD write tells whether the link is encrypted.
static constexpr uint32_t ENCRYPT_FALLBACK = 5000;
// During a hold-off, adverts within this time after our disconnect are the CT's ~4 s of
// post-disconnect advertising and are ignored; a later advert means power-on or app mode.
static constexpr uint32_t BURST_QUIET = 6000;
// A device without the FMP service (wrong MAC?) is retried less often; a power-cycled CT that hit a
// discovery glitch is reconnected at its next power-on after this time.
static constexpr uint32_t WRONG_DEVICE_QUIET = 60000;
static constexpr uint8_t FAILURES_BEFORE_BACKOFF = 3;
static constexpr uint8_t POLL_FAILURES_BEFORE_DISCONNECT = 2;
static constexpr uint32_t ADV_LOG_THROTTLE = 60000;

// AUTH_CMPL failure reasons that mean the CT refused our key / the pairing (as opposed to timeouts,
// a lost link or a busy SMP, which say nothing about the bond).
static bool is_key_rejection(uint8_t reason) {
  switch (reason) {
    case ESP_AUTH_SMP_ENC_FAIL:
    case ESP_AUTH_SMP_PAIR_AUTH_FAIL:
    case ESP_AUTH_SMP_CONFIRM_VALUE_FAIL:
    case ESP_AUTH_SMP_CONFIRM_FAIL:
    case ESP_AUTH_SMP_PAIR_NOT_SUPPORT:
    case ESP_AUTH_SMP_DHKEY_CHK_FAIL:
      return true;
    default:
      return false;
  }
}

static const char *phase_str(Phase phase) {
  switch (phase) {
    case Phase::IDLE:
      return "idle";
    case Phase::ENCRYPTING:
      return "encrypting";
    case Phase::SUBSCRIBING:
      return "subscribing";
    case Phase::HANDSHAKE:
      return "handshake";
    case Phase::READY:
      return "ready";
    default:
      return "?";
  }
}

// ---------------------------------------------------------------------------------------------
// Setup / loop

static std::vector<FestoolCT *> &ct_instances() {
  static std::vector<FestoolCT *> instances;  // NOLINT
  return instances;
}

void FestoolCT::setup() {
  ct_instances().push_back(this);
  if (this->address_pref_hash_ != 0) {
    this->address_pref_ = global_preferences->make_preference<uint64_t>(this->address_pref_hash_);
    uint64_t stored = 0;
    if (this->address_pref_.load(&stored) && stored != 0 && stored != this->parent()->get_address()) {
      this->parent()->set_address(stored);
      ESP_LOGI(TAG, "[%s] Using the CT address learned in pairing mode", this->parent()->address_str());
    }
  }
  this->publish_connected_(false);
  this->update_status_();
}

void FestoolCT::loop() {
  // Called by the application and, while the link is active, also by the BLEClient (node loop). All
  // work below is time based and idempotent, so the second call is harmless.
  if (esp32_ble::global_ble == nullptr || !esp32_ble::global_ble->is_active()) {
    if (this->phase_ != Phase::IDLE)
      this->on_link_down_("BLE disabled");
    this->security_configured_ = false;
    return;
  }
  if (!this->security_configured_) {
    this->configure_security_();
    this->security_configured_ = true;
    this->update_status_();  // the bond list is readable now
  }

  const uint32_t now = millis();
  const auto st = this->parent()->state();

  // Remember that ble_client started a connection attempt, so a failed OPEN is counted only for a real
  // attempt (and once): see ESP_GATTC_OPEN_EVT.
  if (st == espbt::ClientState::CONNECTING) {
    this->connect_attempt_ = true;
  } else if (st == espbt::ClientState::IDLE && this->phase_ == Phase::IDLE) {
    this->connect_attempt_ = false;
  }

  // Safety net for lost DISCONNECT/CLOSE events: ble_client's own state machine is authoritative.
  if (this->phase_ != Phase::IDLE) {
    if (st == espbt::ClientState::IDLE || st == espbt::ClientState::DISCONNECTING ||
        st == espbt::ClientState::INIT) {
      this->on_link_down_("link closed");
      return;
    }
  }

  if (this->phase_ != Phase::IDLE && this->phase_ != Phase::READY) {
    const uint32_t up_for = now - this->link_since_;
    if (this->phase_ == Phase::ENCRYPTING && this->had_bond_ && !this->encrypted_ && this->services_ok_ &&
        !this->subscribe_requested_ && up_for > ENCRYPT_FALLBACK) {
      ESP_LOGD(TAG, "[%s] No encryption result yet, subscribing anyway", this->parent()->address_str());
      this->encrypted_ = true;  // optimistic; a failing CCCD write reports the real state
      this->try_subscribe_();
    }
    if (up_for > SETUP_TIMEOUT) {
      if (!this->encrypted_) {
        this->fail_auth_("no pairing/encryption result", false);
      } else {
        this->fail_setup_(Problem::NOT_RESPONDING, "connection setup timed out");
      }
      return;
    }
  }

  if (this->pending_ && now - this->pending_since_ > REQUEST_TIMEOUT)
    this->on_request_timeout_();
  if (this->phase_ != Phase::READY)
    this->expire_queue_(now);

  if (this->phase_ == Phase::READY) {
    if (!this->pending_ && this->queue_len_ == 0 && now - this->last_poll_ >= this->poll_interval_) {
      // Liveness check and state refresh, like the Python client.
      this->last_poll_ = now;
      this->enqueue_(REQ_POLL, fmp::FIELD_STATE, nullptr, 0);
    }
    if (!this->pending_)
      this->send_next_();
  }
}

void FestoolCT::configure_security_() {
  // Same parameters as festool_asi sets (LE Secure Connections, bonding, no MITM, IO capability
  // none), so the two components can share one ESP32 without fighting. Overrides io_capability /
  // auth_req_mode of esp32_ble.
  esp_ble_auth_req_t auth_req = ESP_LE_AUTH_REQ_SC_BOND;
  esp_ble_io_cap_t iocap = ESP_IO_CAP_NONE;
  uint8_t init_key = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
  uint8_t rsp_key = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
  esp_err_t err = esp_ble_gap_set_security_param(ESP_BLE_SM_AUTHEN_REQ_MODE, &auth_req, sizeof(auth_req));
  err |= esp_ble_gap_set_security_param(ESP_BLE_SM_IOCAP_MODE, &iocap, sizeof(iocap));
  err |= esp_ble_gap_set_security_param(ESP_BLE_SM_SET_INIT_KEY, &init_key, sizeof(init_key));
  err |= esp_ble_gap_set_security_param(ESP_BLE_SM_SET_RSP_KEY, &rsp_key, sizeof(rsp_key));
  if (err != ESP_OK)
    ESP_LOGW(TAG, "Setting BLE security parameters failed");
}

void FestoolCT::dump_config() {
  const bool ble_active = esp32_ble::global_ble != nullptr && esp32_ble::global_ble->is_active();
  ESP_LOGCONFIG(TAG,
                "Festool CT:\n"
                "  MAC: %s\n"
                "  Bonded: %s\n"
                "  Phase: %s\n"
                "  Poll interval: %" PRIu32 " s\n"
                "  Pairing timeout: %" PRIu32 " s",
                this->parent()->address_str(), ble_active ? YESNO(this->is_bonded_()) : "?",
                phase_str(this->phase_), this->poll_interval_ / 1000, this->pairing_timeout_ / 1000);
  if (this->parent()->get_address() == 0)
    ESP_LOGW(TAG, "  No CT yet: press 'Pair CT' (festool_ct.pair) and hold the CT's Bluetooth button for 3 s");
#ifdef USE_SWITCH
  LOG_SWITCH("  ", "Power", this->power_switch_);
#endif
#ifdef USE_NUMBER
  LOG_NUMBER("  ", "Suction", this->suction_number_);
#endif
#ifdef USE_BINARY_SENSOR
  LOG_BINARY_SENSOR("  ", "Connected", this->connected_bs_);
#endif
#ifdef USE_SENSOR
  LOG_SENSOR("  ", "Battery 1", this->battery_sensors_[0]);
  LOG_SENSOR("  ", "Battery 2", this->battery_sensors_[1]);
#endif
#ifdef USE_TEXT_SENSOR
  LOG_TEXT_SENSOR("  ", "Status", this->status_ts_);
#endif
}

// ---------------------------------------------------------------------------------------------
// Commands

void FestoolCT::set_power(bool on) {
  uint8_t body[12];
  const size_t len = fmp::ct_control_body(on ? fmp::POWER_ON : fmp::POWER_OFF, 0, body, sizeof(body));
  ESP_LOGD(TAG, "[%s] Power %s requested", this->parent()->address_str(), on ? "on" : "off");
  this->enqueue_(REQ_POWER, fmp::FIELD_CT_CONTROL, body, len);
}

void FestoolCT::set_suction(int percent) {
  if (percent < fmp::SUCTION_MIN || percent > fmp::SUCTION_MAX) {
    ESP_LOGW(TAG, "[%s] Suction %d %% out of range (%d..%d)", this->parent()->address_str(), percent,
             fmp::SUCTION_MIN, fmp::SUCTION_MAX);
    this->publish_state_();
    return;
  }
  uint8_t body[12];
  const size_t len = fmp::ct_control_body(0, percent, body, sizeof(body));
  ESP_LOGD(TAG, "[%s] Suction %d %% requested", this->parent()->address_str(), percent);
  this->enqueue_(REQ_SUCTION, fmp::FIELD_CT_CONTROL, body, len);
}

void FestoolCT::identify() {
  uint8_t body[12];
  const size_t len = fmp::identify_body(true, body, sizeof(body));
  this->enqueue_(REQ_IDENTIFY, fmp::FIELD_IDENTIFY, body, len);
}

void FestoolCT::pair() {
  if (esp32_ble::global_ble == nullptr || !esp32_ble::global_ble->is_active()) {
    ESP_LOGW(TAG, "BLE is not active, cannot pair");
    return;
  }
  ESP_LOGI(TAG,
           "Pairing mode for %" PRIu32 " s: hold the CT's Bluetooth button for 3 s now (fast blue blink = app "
           "mode). The first CT that advertises is paired.",
           this->pairing_timeout_ / 1000);
  const bool was_connected = this->phase_ != Phase::IDLE;
  if (was_connected)
    this->disconnect_("pairing requested");
  this->problem_ = Problem::NONE;
  this->failures_ = 0;
  if (was_connected) {
    // Do not reconnect to the CT on its advertising right after this disconnect; its app mode (a later
    // advert) is taken.
    this->start_backoff_(BURST_QUIET);
  } else {
    this->stop_backoff_();
  }
  if (!this->pairing_) {
    this->pairing_prev_address_ = this->parent()->get_address();
    this->pairing_candidate_ = false;
  }
  this->pairing_ = true;
  this->set_pairing_scan_(true);
  this->set_timeout("pairing", this->pairing_timeout_, [this]() { this->stop_pairing_("timed out"); });
  this->update_status_();
}

// ---------------------------------------------------------------------------------------------
// GATT client events of our ble_client (already filtered by gattc_if / address / conn_id there)

void FestoolCT::gattc_event_handler(esp_gattc_cb_event_t event, esp_gatt_if_t gattc_if,
                                    esp_ble_gattc_cb_param_t *param) {
  switch (event) {
    case ESP_GATTC_CONNECT_EVT: {
      // The link layer is up (before OPEN_EVT). ble_client already started the MTU exchange. A
      // CONNECT_EVT while ble_client is not connecting (e.g. a late event of an abandoned attempt) is
      // not a link of ours.
      const auto st = this->parent()->state();
      if (st == espbt::ClientState::CONNECTING || st == espbt::ClientState::CONNECTED) {
        this->on_link_up_();
      } else {
        ESP_LOGD(TAG, "[%s] CONNECT_EVT while ble_client is %s, ignoring", this->parent()->address_str(),
                 espbt::client_state_to_string(st));
      }
      break;
    }

    case ESP_GATTC_OPEN_EVT:
      if (param->open.status != ESP_GATT_OK && param->open.status != ESP_GATT_ALREADY_OPEN) {
        ESP_LOGD(TAG, "[%s] Connection failed, status 0x%02x", this->parent()->address_str(), param->open.status);
        if (this->phase_ != Phase::IDLE) {
          this->on_link_down_("connection failed");  // counts the failure (once per link)
        } else if (this->connect_attempt_) {
          // ble_client was CONNECTING: a real failed attempt (OPEN events forwarded while it is IDLE
          // are stale). Counted once: the flag is cleared here and on link-up.
          this->connect_attempt_ = false;
          this->last_link_down_ = millis();
          this->count_failure_();
          this->update_status_();
        }
        break;
      }
      // An open on a link that was already up sends no CONNECT_EVT. ble_client is CONNECTED now unless
      // it is closing the link again (disconnect requested while opening).
      if (this->phase_ == Phase::IDLE && this->parent()->state() == espbt::ClientState::CONNECTED)
        this->on_link_up_();
      break;

    case ESP_GATTC_SEARCH_CMPL_EVT:
      if (this->phase_ != Phase::ENCRYPTING)
        break;
      if (param->search_cmpl.status != ESP_GATT_OK) {
        this->fail_setup_(Problem::NOT_RESPONDING, "service discovery failed");
        break;
      }
      if (!this->find_handles_()) {
        this->fail_setup_(Problem::NO_FMP_SERVICE, "FMP service FE39 / 3734fe02 / 3734fe03 not found");
        break;
      }
      this->services_ok_ = true;
      this->try_subscribe_();
      break;

    case ESP_GATTC_REG_FOR_NOTIFY_EVT:
      if (this->phase_ != Phase::SUBSCRIBING || param->reg_for_notify.handle != this->notify_handle_)
        break;
      if (param->reg_for_notify.status != ESP_GATT_OK) {
        char why[48];
        snprintf(why, sizeof(why), "notify registration failed (0x%02x)", param->reg_for_notify.status);
        this->fail_setup_(Problem::NOT_RESPONDING, why);
        break;
      }
      // ble_client writes the CCCD itself on this event (before the nodes see it). Wait for the result
      // of that write; without a known CCCD handle there is nothing to wait for.
      if (this->cccd_handle_ == 0) {
        ESP_LOGW(TAG, "[%s] No CCCD found for 3734fe02, notifications may not work", this->parent()->address_str());
        this->on_subscribed_();
      }
      break;

    case ESP_GATTC_WRITE_DESCR_EVT:
      if (this->phase_ != Phase::SUBSCRIBING || param->write.handle != this->cccd_handle_)
        break;
      if (param->write.status == ESP_GATT_OK) {
        this->on_subscribed_();
      } else if (param->write.status == ESP_GATT_INSUF_AUTHENTICATION ||
                 param->write.status == ESP_GATT_INSUF_ENCRYPTION) {
        this->fail_auth_("the CT refused the subscription on an unencrypted link", false);
      } else {
        char why[48];
        snprintf(why, sizeof(why), "enabling notifications failed (0x%02x)", param->write.status);
        this->fail_setup_(Problem::NOT_RESPONDING, why);
      }
      break;

    case ESP_GATTC_NOTIFY_EVT:
      if (param->notify.handle != this->notify_handle_ || this->notify_handle_ == 0)
        break;
      if (this->phase_ != Phase::HANDSHAKE && this->phase_ != Phase::READY)
        break;
      this->on_notify_(param->notify.value, param->notify.value_len);
      break;

    case ESP_GATTC_WRITE_CHAR_EVT:
      if (param->write.handle == this->write_handle_ && param->write.status != ESP_GATT_OK)
        ESP_LOGW(TAG, "[%s] Write to 3734fe03 failed, status 0x%02x", this->parent()->address_str(),
                 param->write.status);
      break;

    case ESP_GATTC_DISCONNECT_EVT:
      if (this->phase_ != Phase::IDLE) {
        char why[40];
        snprintf(why, sizeof(why), "disconnected, reason 0x%02x", static_cast<int>(param->disconnect.reason));
        this->on_link_down_(why);
      }
      break;

    case ESP_GATTC_CLOSE_EVT:
      if (this->phase_ != Phase::IDLE)
        this->on_link_down_("closed");
      break;

    default:
      break;
  }
}

// ---------------------------------------------------------------------------------------------
// GAP events (BLEClient forwards every GAP event to its nodes: check the address)

void FestoolCT::gap_event_handler(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param) {
  if (event != ESP_GAP_BLE_AUTH_CMPL_EVT)
    return;
  const esp_ble_auth_cmpl_t &auth = param->ble_security.auth_cmpl;
  if (!this->is_our_address_(auth.bd_addr) || this->phase_ == Phase::IDLE)
    return;
  if (auth.success) {
    ESP_LOGI(TAG, "[%s] Link encrypted (%s, auth mode 0x%02x)", this->parent()->address_str(),
             this->had_bond_ ? "stored bond" : "paired and bonded", auth.auth_mode);
    this->encrypted_ = true;
    this->try_subscribe_();
    return;
  }
  char why[64];
  snprintf(why, sizeof(why), "%s failed (reason 0x%02x)", this->had_bond_ ? "encryption" : "pairing",
           auth.fail_reason);
  this->fail_auth_(why, is_key_rejection(auth.fail_reason));
}

// ---------------------------------------------------------------------------------------------
// Connection steps

void FestoolCT::on_link_up_() {
  // A link we already gave up on (disconnect requested while it was still opening) does not count.
  if (this->phase_ != Phase::IDLE || this->parent()->disconnect_pending())
    return;
  this->connect_attempt_ = false;  // the attempt has its outcome; failures are counted per link now
  this->phase_ = Phase::ENCRYPTING;
  this->link_since_ = millis();
  this->encrypted_ = false;
  this->encryption_requested_ = false;
  this->services_ok_ = false;
  this->subscribe_requested_ = false;
  this->failure_counted_ = false;
  this->pending_ = false;
  this->poll_failures_ = 0;
  this->notify_handle_ = this->cccd_handle_ = this->write_handle_ = 0;
  this->decoder_.reset();
  this->had_bond_ = this->is_bonded_();
  ESP_LOGI(TAG, "[%s] Link up, %s", this->parent()->address_str(),
           this->had_bond_ ? "encrypting with the stored bond" : "no bond yet: pairing (CT must be in app mode)");
  this->request_encryption_();
  this->update_status_();
}

void FestoolCT::request_encryption_() {
  if (this->encryption_requested_)
    return;
  this->encryption_requested_ = true;
  // With a bond: LL encryption with the stored LTK. Without: SMP pairing with the security parameters
  // set above (Secure Connections, Just Works, bonding).
  esp_err_t err = esp_ble_set_encryption(this->parent()->get_remote_bda(), ESP_BLE_SEC_ENCRYPT_NO_MITM);
  if (err != ESP_OK) {
    // E.g. busy because the CT's own security request already started it; AUTH_CMPL still follows.
    ESP_LOGD(TAG, "[%s] esp_ble_set_encryption: %d", this->parent()->address_str(), err);
  }
}

bool FestoolCT::find_handles_() {
  auto *notify = this->parent()->get_characteristic(espbt::ESPBTUUID::from_uint16(SERVICE_FMP),
                                                    espbt::ESPBTUUID::from_raw(CHAR_NOTIFY));
  auto *write = this->parent()->get_characteristic(espbt::ESPBTUUID::from_uint16(SERVICE_FMP),
                                                   espbt::ESPBTUUID::from_raw(CHAR_WRITE_NR));
  if (notify == nullptr || write == nullptr)
    return false;
  this->notify_handle_ = notify->handle;
  this->write_handle_ = write->handle;
  auto *cccd = notify->get_descriptor(CCCD_UUID);
  this->cccd_handle_ = cccd != nullptr ? cccd->handle : 0;
  ESP_LOGD(TAG, "[%s] FMP handles: notify 0x%04x (CCCD 0x%04x), write 0x%04x", this->parent()->address_str(),
           this->notify_handle_, this->cccd_handle_, this->write_handle_);
  return true;
}

void FestoolCT::try_subscribe_() {
  if (this->phase_ != Phase::ENCRYPTING || !this->encrypted_ || !this->services_ok_ || this->subscribe_requested_)
    return;
  this->subscribe_requested_ = true;
  this->phase_ = Phase::SUBSCRIBING;
  esp_err_t err = this->parent()->register_for_notify(this->notify_handle_);
  if (err != ESP_OK) {
    char why[48];
    snprintf(why, sizeof(why), "register_for_notify failed (%d)", err);
    this->fail_setup_(Problem::NOT_RESPONDING, why);
    return;
  }
  this->update_status_();
}

void FestoolCT::on_subscribed_() {
  // We no longer need ble_client's GATT cache (handles are stored); let it release the services.
  this->node_state = espbt::ClientState::ESTABLISHED;
  this->phase_ = Phase::HANDSHAKE;
  this->decoder_.reset();
  // The state query doubles as the handshake; it is sent ahead of any queued command.
  Request req;
  req.kind = REQ_HANDSHAKE;
  req.field = fmp::FIELD_STATE;
  req.created = millis();
  if (!this->send_(req)) {
    this->fail_setup_(Problem::NOT_RESPONDING, "sending the state query failed");
    return;
  }
  this->update_status_();
}

void FestoolCT::on_ready_() {
  this->phase_ = Phase::READY;
  this->failures_ = 0;
  this->problem_ = Problem::NONE;
  this->poll_failures_ = 0;
  this->connect_attempt_ = false;
  this->last_poll_ = millis();
  this->stop_backoff_();
  if (this->pairing_ && this->pairing_candidate_) {
    const uint64_t address = this->parent()->get_address();
    if (this->address_pref_hash_ != 0) {
      this->address_pref_.save(&address);
      global_preferences->sync();
    }
    // A CT that was replaced keeps no bond on this ESP32.
    if (this->pairing_prev_address_ != 0 && this->pairing_prev_address_ != address)
      this->remove_bond_(this->pairing_prev_address_);
    this->pairing_candidate_ = false;
    this->pairing_prev_address_ = address;
    this->stop_pairing_("paired");
  }
  ESP_LOGI(TAG, "[%s] Connected (power %d, suction %d %%)", this->parent()->address_str(), this->state_.power,
           this->state_.suction);
  this->publish_connected_(true);
  this->publish_state_();
  this->update_status_();
}

void FestoolCT::on_link_down_(const char *why) {
  if (this->phase_ == Phase::IDLE)
    return;
  const Phase was = this->phase_;
  const bool was_encrypted = this->encrypted_;
  this->phase_ = Phase::IDLE;
  this->last_link_down_ = millis();
  // A power command in flight may not have reached the CT: send it again after the reconnect (unless a
  // newer one is queued). It keeps its creation time, so it still expires.
  if (this->pending_ && this->pending_req_.kind == REQ_POWER) {
    bool newer = false;
    for (uint8_t i = 0; i < this->queue_len_; i++)
      newer |= this->queue_[i].kind == REQ_POWER;
    if (!newer) {
      if (this->queue_len_ >= QUEUE_SIZE)
        this->queue_len_--;
      for (uint8_t i = this->queue_len_; i > 0; i--)
        this->queue_[i] = this->queue_[i - 1];
      this->queue_[0] = this->pending_req_;
      this->queue_len_++;
    }
  }
  this->pending_ = false;
  this->decoder_.reset();
  this->encrypted_ = false;
  this->services_ok_ = false;
  this->subscribe_requested_ = false;
  // Polls belong to a link; commands stay queued until they expire (a reconnect may follow quickly).
  uint8_t kept = 0;
  for (uint8_t i = 0; i < this->queue_len_; i++) {
    if (this->queue_[i].kind != REQ_POLL)
      this->queue_[kept++] = this->queue_[i];
  }
  this->queue_len_ = kept;

  if (was == Phase::READY) {
    ESP_LOGI(TAG, "[%s] Link down (%s)", this->parent()->address_str(), why);
  } else {
    ESP_LOGW(TAG, "[%s] Connection setup failed (%s, phase %s)", this->parent()->address_str(), why,
             phase_str(was));
    if (!this->failure_counted_) {
      this->failure_counted_ = true;
      if (was == Phase::ENCRYPTING && !was_encrypted && !this->had_bond_) {
        // The CT dropped the link while we tried to pair: most likely not in app mode.
        this->problem_ = Problem::PAIRING_REJECTED;
        ESP_LOGW(TAG, "[%s] Pairing did not complete. Put the CT in app mode: hold its Bluetooth button for 3 s "
                 "until the LED blinks blue fast.", this->parent()->address_str());
        this->start_backoff_(BURST_QUIET);
      } else {
        this->count_failure_();
      }
    }
  }
  this->publish_connected_(false);
  // The CT cannot be controlled now; show it as off rather than with a stale "on".
  this->state_.power = -1;
#ifdef USE_SWITCH
  if (this->power_switch_ != nullptr && this->power_switch_->state)
    this->power_switch_->publish_state(false);
#endif
  this->update_status_();
}

void FestoolCT::fail_auth_(const char *why, bool key_rejected) {
  if (!this->had_bond_) {
    // Without a bond the CT only pairs in app mode. Retrying right away would only make it advertise
    // and fail again: ignore its ~4 s of advertising after the disconnect; app mode (a new advert
    // after that) is connected right away.
    this->problem_ = Problem::PAIRING_REJECTED;
    this->failure_counted_ = true;
    ESP_LOGW(TAG,
             "[%s] %s. Put the CT in app mode to pair: hold its Bluetooth button for 3 s until the LED blinks "
             "blue fast.",
             this->parent()->address_str(), why);
    this->start_backoff_(BURST_QUIET);
    this->disconnect_(why);
    return;
  }

  // With a bond. Outside the pairing mode the bond is never removed here: a transient failure must not
  // cost a good bond.
  if (key_rejected && this->pairing_) {
    // The user is pairing: the CT forgot us (reset, or paired elsewhere). Pair fresh on the next advert
    // (the CT is in app mode for 60 s).
    ESP_LOGW(TAG, "[%s] %s: the CT rejected the stored pairing, removing it and pairing again",
             this->parent()->address_str(), why);
    this->remove_bond_(this->parent()->get_address());
    this->failure_counted_ = true;
  } else if (key_rejected) {
    // The CT refused our key (it was reset, or paired with something else). Only a new pairing helps.
    this->problem_ = Problem::KEY_REJECTED;
    ESP_LOGW(TAG,
             "[%s] %s: the CT rejected the stored pairing. Press 'Pair CT' (festool_ct.pair) and hold the CT's "
             "Bluetooth button for 3 s.",
             this->parent()->address_str(), why);
  } else {
    // Timeout, lost link, busy SMP, ...: says nothing about the bond. Retry normally.
    ESP_LOGW(TAG, "[%s] %s with the stored bond; retrying", this->parent()->address_str(), why);
  }
  this->disconnect_(why);  // on_link_down_() counts the failure
}

void FestoolCT::fail_setup_(Problem problem, const char *why) {
  this->problem_ = problem;
  if (problem == Problem::NO_FMP_SERVICE) {
    // Not going to change by retrying quickly.
    this->failure_counted_ = true;
    this->start_backoff_(WRONG_DEVICE_QUIET);
  }
  this->disconnect_(why);  // on_link_down_() counts the failure
}

void FestoolCT::disconnect_(const char *why) {
  const auto st = this->parent()->state();
  if (st != espbt::ClientState::IDLE && st != espbt::ClientState::DISCONNECTING)
    this->parent()->disconnect();
  // From our side the link is over now: later events of this link (AUTH_CMPL, OPEN, ...) are ignored
  // because the phase is IDLE, and a new link only starts with the next CONNECT_EVT.
  this->on_link_down_(why);
}

void FestoolCT::count_failure_() {
  if (this->failures_ < UINT8_MAX)
    this->failures_++;
  if (this->failures_ >= FAILURES_BEFORE_BACKOFF && !this->backoff_) {
    // Retrying right away catches the CT's ~4 s of advertising after a disconnect. After a few failures
    // in a row, skip that advertising; the CT is reconnected at its next power-on or app mode.
    ESP_LOGW(TAG, "[%s] %u failed connection attempts in a row; waiting for the CT's next power-on or app mode",
             this->parent()->address_str(), this->failures_);
    this->start_backoff_(BURST_QUIET);
  }
}

void FestoolCT::start_backoff_(uint32_t quiet_ms) {
  ESP_LOGD(TAG, "[%s] Ignoring the CT's adverts for %" PRIu32 " s after the disconnect",
           this->parent()->address_str(), quiet_ms / 1000);
  this->backoff_ = true;
  this->backoff_quiet_ = quiet_ms;
  this->parent()->set_auto_connect(false);
  this->update_status_();
}

void FestoolCT::stop_backoff_() {
  if (this->backoff_)
    ESP_LOGD(TAG, "[%s] Connecting again on the next advert", this->parent()->address_str());
  this->backoff_ = false;
  // auto_connect is validated to be true in the ble_client config.
  this->parent()->set_auto_connect(true);
  this->update_status_();
}

// ---------------------------------------------------------------------------------------------
// Requests

void FestoolCT::enqueue_(RequestKind kind, uint32_t field, const uint8_t *body, size_t body_len) {
  Request req;
  req.kind = kind;
  req.field = field;
  req.created = millis();
  if (body_len > sizeof(req.body))
    return;
  if (body_len > 0)
    memcpy(req.body, body, body_len);
  req.body_len = static_cast<uint8_t>(body_len);

  if (this->phase_ != Phase::READY && kind != REQ_POLL) {
    ESP_LOGW(TAG, "[%s] CT not connected; the command is sent if it connects within %" PRIu32 " s",
             this->parent()->address_str(), (kind == REQ_POWER ? POWER_COMMAND_EXPIRY : COMMAND_EXPIRY) / 1000);
  }
  // The latest power/suction command replaces a queued one of the same kind.
  if (kind == REQ_POWER || kind == REQ_SUCTION || kind == REQ_POLL) {
    for (uint8_t i = 0; i < this->queue_len_; i++) {
      if (this->queue_[i].kind == kind) {
        this->queue_[i] = req;
        return;
      }
    }
  }
  if (this->queue_len_ >= QUEUE_SIZE) {
    ESP_LOGW(TAG, "[%s] Command queue full, dropping the oldest command", this->parent()->address_str());
    for (uint8_t i = 1; i < QUEUE_SIZE; i++)
      this->queue_[i - 1] = this->queue_[i];
    this->queue_len_--;
  }
  this->queue_[this->queue_len_++] = req;
}

void FestoolCT::send_next_() {
  const uint32_t now = millis();
  while (this->queue_len_ > 0 && !this->pending_) {
    const Request req = this->queue_[0];
    for (uint8_t i = 1; i < this->queue_len_; i++)
      this->queue_[i - 1] = this->queue_[i];
    this->queue_len_--;
    if (now - req.created > (req.kind == REQ_POWER ? POWER_COMMAND_EXPIRY : COMMAND_EXPIRY)) {
      ESP_LOGW(TAG, "[%s] Dropping a command that waited too long for the CT", this->parent()->address_str());
      this->publish_state_();  // revert switch/number in the UI
      continue;
    }
    if (!this->send_(req))
      this->publish_state_();
  }
}

void FestoolCT::expire_queue_(uint32_t now) {
  uint8_t kept = 0;
  for (uint8_t i = 0; i < this->queue_len_; i++) {
    const Request &req = this->queue_[i];
    if (now - req.created > (req.kind == REQ_POWER ? POWER_COMMAND_EXPIRY : COMMAND_EXPIRY)) {
      ESP_LOGW(TAG, "[%s] Dropping a command that waited too long for the CT", this->parent()->address_str());
      continue;
    }
    this->queue_[kept++] = req;
  }
  if (kept != this->queue_len_) {
    this->queue_len_ = kept;
    this->publish_state_();  // revert switch/number in the UI
  }
}

bool FestoolCT::send_(const Request &req) {
  const int gattc_if = this->parent()->get_gattc_if();
  const uint16_t conn_id = this->parent()->get_conn_id();
  if (this->write_handle_ == 0 || gattc_if == ESP_GATT_IF_NONE || conn_id == esp32_ble_client::UNSET_CONN_ID)
    return false;

  uint8_t frame[fmp::MAX_TX_FRAME];
  const uint8_t req_id = this->next_req_id_;
  const size_t len = fmp::encode_request_frame(req_id, req.field, req.body, req.body_len, frame, sizeof(frame));
  if (len == 0) {
    ESP_LOGE(TAG, "Encoding request %u failed", req_id);
    return false;
  }
  this->next_req_id_ = fmp::next_req_id(req_id);

  if (ESPHOME_LOG_LEVEL >= ESPHOME_LOG_LEVEL_VERBOSE) {
    char hex[fmp::MAX_TX_FRAME * 3 + 1];
    format_hex_pretty_to(hex, frame, len, ' ');
    ESP_LOGV(TAG, "[%s] TX req %u field %" PRIu32 ": %s", this->parent()->address_str(), req_id, req.field, hex);
  }
  // Chunks of <= 20 bytes, write without response. Bluedroid queues the writes in order.
  for (size_t off = 0; off < len; off += fmp::MAX_CHUNK) {
    const size_t n = std::min(fmp::MAX_CHUNK, len - off);
    esp_err_t err = esp_ble_gattc_write_char(static_cast<esp_gatt_if_t>(gattc_if), conn_id, this->write_handle_,
                                             static_cast<uint16_t>(n), frame + off, ESP_GATT_WRITE_TYPE_NO_RSP,
                                             ESP_GATT_AUTH_REQ_NONE);
    if (err != ESP_OK) {
      // A partial frame is harmless: the CT resynchronises on the next 0x00 delimiter.
      ESP_LOGW(TAG, "[%s] esp_ble_gattc_write_char failed: %d", this->parent()->address_str(), err);
      return false;
    }
  }
  this->pending_ = true;
  this->pending_req_ = req;
  this->pending_id_ = req_id;
  this->pending_kind_ = req.kind;
  this->pending_since_ = millis();
  if (req.kind == REQ_POWER || req.kind == REQ_SUCTION)
    this->last_control_ = this->pending_since_;
  return true;
}

void FestoolCT::on_request_timeout_() {
  this->pending_ = false;
  switch (this->pending_kind_) {
    case REQ_HANDSHAKE:
      this->fail_setup_(Problem::NOT_RESPONDING, "no answer to the state query");
      break;
    case REQ_POLL:
      if (++this->poll_failures_ >= POLL_FAILURES_BEFORE_DISCONNECT) {
        this->disconnect_("the CT stopped answering");
      } else {
        ESP_LOGD(TAG, "[%s] No answer to the state query", this->parent()->address_str());
        this->last_poll_ = millis() - this->poll_interval_ + REQUEST_TIMEOUT;  // retry soon
      }
      break;
    default:
      ESP_LOGW(TAG, "[%s] No answer to the command (request %u)", this->parent()->address_str(), this->pending_id_);
      this->publish_state_();  // revert switch/number in the UI
      break;
  }
}

// ---------------------------------------------------------------------------------------------
// Receiving

void FestoolCT::on_notify_(const uint8_t *data, size_t len) {
  if (data == nullptr || len == 0)
    return;
  this->decoder_.feed(data, len, [this](const uint8_t *block, size_t n) { this->on_block_(block, n); });
}

void FestoolCT::on_block_(const uint8_t *block, size_t len) {
  uint8_t scratch[fmp::MAX_BLOCK];
  fmp::Frame frame;
  const fmp::DecodeResult res = fmp::decode_frame(block, len, scratch, sizeof(scratch), frame);
  if (ESPHOME_LOG_LEVEL >= ESPHOME_LOG_LEVEL_VERBOSE) {
    char hex[64 * 3 + 1];
    format_hex_pretty_to(hex, block, std::min<size_t>(len, 64), ' ');
    ESP_LOGV(TAG, "[%s] RX block (%u bytes): %s", this->parent()->address_str(), static_cast<unsigned>(len), hex);
  }
  if (res != fmp::DecodeResult::OK) {
    ESP_LOGD(TAG, "[%s] Dropping frame: %s", this->parent()->address_str(), fmp::decode_result_str(res));
    return;
  }
  fmp::Message msgs[fmp::MAX_MESSAGES];
  const int count = fmp::parse_messages(frame, msgs, fmp::MAX_MESSAGES);
  if (count < 0) {
    ESP_LOGD(TAG, "[%s] Dropping frame: %s", this->parent()->address_str(),
             fmp::decode_result_str(fmp::DecodeResult::BAD_PROTOBUF));
    return;
  }
  for (int i = 0; i < count; i++)
    this->on_message_(msgs[i]);
}

void FestoolCT::on_message_(const fmp::Message &msg) {
  ESP_LOGV(TAG, "[%s] %s req %d route 0x%02x state %d/%d", this->parent()->address_str(),
           msg.kind == fmp::TOP_EVENT ? "event" : "response", msg.has_req_id ? msg.req_id : -1, msg.route,
           msg.has_state ? msg.state.power : -2, msg.has_state ? msg.state.suction : -2);
  if (msg.has_state) {
    // Right after a control command the CT can still report the old state in answers to state
    // queries (seen by other implementations).
    const bool stale = msg.state_from_query && millis() - this->last_control_ < STALE_STATE;
    if (!stale)
      this->apply_state_(msg.state);
  }
  if (msg.kind != fmp::TOP_RESPONSE || !msg.has_req_id || !this->pending_ || msg.req_id != this->pending_id_)
    return;

  this->pending_ = false;
  switch (this->pending_kind_) {
    case REQ_HANDSHAKE:
      if (this->phase_ == Phase::HANDSHAKE)
        this->on_ready_();
      break;
    case REQ_POLL:
      this->poll_failures_ = 0;
      break;
    case REQ_POWER:
    case REQ_SUCTION:
      // The answer normally carries the new state; publish anyway so the UI never stays stale.
      this->publish_state_();
      break;
    default:
      break;
  }
  // Send the next queued command right away instead of on the next loop.
  if (this->phase_ == Phase::READY)
    this->send_next_();
}

void FestoolCT::apply_state_(const fmp::CTState &state) {
  if (state.empty())
    return;
  const fmp::CTState merged = this->state_.merged(state);
  const bool changed = merged != this->state_ || !this->have_state_;
  if (merged.power != this->state_.power) {
    ESP_LOGI(TAG, "[%s] Power %s (%d)", this->parent()->address_str(),
             merged.is_on() ? "on" : (merged.power == fmp::POWER_AUTO ? "auto (shown as off)" : "off"), merged.power);
  }
  this->state_ = merged;
  this->have_state_ = true;
  if (changed)
    this->publish_state_();
}

// ---------------------------------------------------------------------------------------------
// Adverts

bool FestoolCT::parse_device(const espbt::ESPBTDevice &device) {
  if (this->pairing_)
    this->log_pairing_advert_(device);
  // Pairing mode: adopt the first other CT that advertises, as long as no attempt is under way (the
  // current CT's own failed attempts are handled by the backoff below).
  // The CT that was just disconnected for the pairing mode advertises for a few seconds; that is not the
  // user's app mode, so it is skipped then.
  if (this->pairing_ && this->phase_ == Phase::IDLE && this->parent()->state() == espbt::ClientState::IDLE) {
    const uint64_t candidate = device.address_uint64();
    const bool current = candidate == this->parent()->get_address();
    const bool just_dropped =
        candidate == this->pairing_prev_address_ && millis() - this->last_link_down_ < BURST_QUIET;
    if (!(current && this->pairing_candidate_) && !just_dropped && is_ct_advert_(device) &&
        !this->used_by_other_ct_(candidate))
      this->learn_address_(candidate, device.get_name());
  }
  const uint64_t address = this->parent()->get_address();
  if (address == 0 || device.address_uint64() != address)
    return false;
  // Listeners see an advert before ble_client does, so ending the hold-off here lets ble_client connect
  // on this very advert.
  if (this->backoff_ && this->phase_ == Phase::IDLE && millis() - this->last_link_down_ > this->backoff_quiet_) {
    ESP_LOGI(TAG, "[%s] The CT advertises again (switched on or app mode): connecting", this->parent()->address_str());
    this->stop_backoff_();
  }
  for (const auto &md : device.get_manufacturer_datas()) {
    if (md.uuid.type() != ble_device_base::ESPBTUUID::Type::UUID16 || md.uuid.uuid16() != FESTOOL_COMPANY_ID ||
        md.data.empty() || md.data[0] != CT_MANUFACTURER_PREFIX)
      continue;
    const uint32_t now = millis();
    if (now - this->last_adv_log_ > ADV_LOG_THROTTLE) {
      this->last_adv_log_ = now;
      char hex[16 * 3 + 1];
      format_hex_pretty_to(hex, md.data.data(), std::min<size_t>(md.data.size(), 16), ' ');
      ESP_LOGD(TAG, "[%s] Advert, manufacturer data 044F: %s (rssi %d)", this->parent()->address_str(), hex,
               device.get_rssi());
    }
    const size_t idx[2] = {MFR_BATTERY_1, MFR_BATTERY_2};
    for (int i = 0; i < 2; i++) {
      if (md.data.size() <= idx[i] || md.data[idx[i]] > 100)
        continue;
      const int8_t level = static_cast<int8_t>(md.data[idx[i]]);
      if (level == this->battery_levels_[i])
        continue;
      this->battery_levels_[i] = level;
#ifdef USE_SENSOR
      if (this->battery_sensors_[i] != nullptr)
        this->battery_sensors_[i]->publish_state(level);
#endif
    }
  }
  return true;
}

// ---------------------------------------------------------------------------------------------
// Publishing

void FestoolCT::publish_state_() {
#ifdef USE_SWITCH
  if (this->power_switch_ != nullptr)
    this->power_switch_->publish_state(this->phase_ == Phase::READY && this->state_.is_on());
#endif
#ifdef USE_NUMBER
  if (this->suction_number_ != nullptr && this->state_.has_suction())
    this->suction_number_->publish_state(this->state_.suction);
#endif
}

void FestoolCT::publish_connected_(bool connected) {
#ifdef USE_BINARY_SENSOR
  if (this->connected_bs_ != nullptr)
    this->connected_bs_->publish_state(connected);
#endif
}

void FestoolCT::update_status_() {
#ifdef USE_TEXT_SENSOR
  if (this->status_ts_ == nullptr)
    return;
  const char *status;
  switch (this->phase_) {
    case Phase::READY:
      status = "Connected";
      break;
    case Phase::ENCRYPTING:
      status = this->had_bond_ ? "Encrypting" : "Pairing";
      break;
    case Phase::SUBSCRIBING:
    case Phase::HANDSHAKE:
      status = "Connecting";
      break;
    default:
      if (this->pairing_) {
        status = "Pairing mode: hold the CT's Bluetooth button 3 s (app mode)";
        break;
      }
      if (this->parent()->get_address() == 0) {
        status = "No CT: press 'Pair CT', then hold the CT's Bluetooth button 3 s";
        break;
      }
      switch (this->problem_) {
        case Problem::PAIRING_REJECTED:
          status = "Pairing failed: hold the CT's Bluetooth button 3 s (app mode)";
          break;
        case Problem::KEY_REJECTED:
          status = "CT rejected the stored pairing: press 'Pair CT' and hold the CT's Bluetooth button 3 s";
          break;
        case Problem::NO_FMP_SERVICE:
          status = "Not a CT: FMP service missing (check the MAC address)";
          break;
        case Problem::NOT_RESPONDING:
          status = this->backoff_ ? "CT not responding: switch it off and on again" : "CT not responding (retrying)";
          break;
        default: {
          const bool ble_active = esp32_ble::global_ble != nullptr && esp32_ble::global_ble->is_active();
          if (ble_active && this->security_configured_ && !this->is_bonded_()) {
            status = "Not paired: hold the CT's Bluetooth button 3 s (app mode)";
          } else if (this->backoff_) {
            status = "Connection failed: switch the CT off and on again";
          } else {
            status = "Waiting for the CT (switch it on)";
          }
          break;
        }
      }
      break;
  }
  if (status != this->last_status_) {
    this->last_status_ = status;
    this->status_ts_->publish_state(status);
  }
#endif
}

// ---------------------------------------------------------------------------------------------
// Pairing mode

// Scan responses are only requested by an active scan. A passive scan (as in the examples, to save
// airtime for the batteries' short bursts) may miss the part of the CT's advertising that identifies it,
// so the pairing mode scans actively and switches back afterwards.
void FestoolCT::set_pairing_scan_(bool active) {
  auto *tracker = espbt::global_esp32_ble_tracker;
  if (tracker == nullptr)
    return;
  if (active) {
    if (this->pairing_scan_ || tracker->get_scan_active())
      return;
    this->pairing_scan_ = true;
  } else {
    if (!this->pairing_scan_)
      return;
    this->pairing_scan_ = false;
    for (auto *other : ct_instances()) {
      if (other != this && other->pairing_) {
        other->pairing_scan_ = true;  // another CT is still pairing: it switches back when it is done
        return;
      }
    }
  }
  ESP_LOGD(TAG, "Pairing mode: scanning %s", active ? "actively" : "passively again");
  tracker->set_scan_active(active);
  this->restart_scan_();
}

// The scan mode is only applied when a scan starts, so restart a running scan.
void FestoolCT::restart_scan_() {
  auto *tracker = espbt::global_esp32_ble_tracker;
  if (tracker == nullptr)
    return;
  switch (tracker->get_scanner_state()) {
    case espbt::ScannerState::RUNNING:
    case espbt::ScannerState::FAILED:
      tracker->stop_scan();
      tracker->set_scan_continuous(true);  // starts again in the new mode once it has stopped
      break;
    case espbt::ScannerState::STARTING:
      // Cannot be stopped while starting; try again shortly.
      this->set_timeout("pairing_scan", 100, [this]() { this->restart_scan_(); });
      break;
    default:
      // Idle or already stopping (e.g. for a connection): the next start uses the new mode.
      break;
  }
}

// In pairing mode, log every advert that looks like Festool so a CT that is not recognised shows up.
void FestoolCT::log_pairing_advert_(const espbt::ESPBTDevice &device) {
  bool festool = false;
  for (const auto &md : device.get_manufacturer_datas()) {
    if (md.uuid.type() == ble_device_base::ESPBTUUID::Type::UUID16 && md.uuid.uuid16() == FESTOOL_COMPANY_ID)
      festool = true;
  }
  for (const auto &sd : device.get_service_datas()) {
    if (sd.uuid.type() == ble_device_base::ESPBTUUID::Type::UUID16 && sd.uuid.uuid16() == SERVICE_FMP)
      festool = true;
  }
  const StringRef name = device.get_name();
  if (!festool && !(name.size() >= 2 && name.c_str()[0] == 'C' && name.c_str()[1] == 'T'))
    return;
  // At most one line per device every 2 s (the oldest entry is reused for a new device).
  const uint32_t now = millis();
  const uint64_t address = device.address_uint64();
  PairingLog *slot = &this->pairing_log_[0];
  for (auto &entry : this->pairing_log_) {
    if (entry.address == address) {
      slot = &entry;
      break;
    }
    if (now - entry.time > now - slot->time)
      slot = &entry;
  }
  if (slot->address == address && now - slot->time < 2000)
    return;
  slot->address = address;
  slot->time = now;
  char mfr[16 * 3 + 1] = "-";
  char fmp[16 * 3 + 1] = "-";
  for (const auto &md : device.get_manufacturer_datas()) {
    if (md.uuid.type() == ble_device_base::ESPBTUUID::Type::UUID16 && md.uuid.uuid16() == FESTOOL_COMPANY_ID)
      format_hex_pretty_to(mfr, md.data.data(), std::min<size_t>(md.data.size(), 16), ' ');
  }
  for (const auto &sd : device.get_service_datas()) {
    if (sd.uuid.type() == ble_device_base::ESPBTUUID::Type::UUID16 && sd.uuid.uuid16() == SERVICE_FMP)
      format_hex_pretty_to(fmp, sd.data.data(), std::min<size_t>(sd.data.size(), 16), ' ');
  }
  char addr[espbt::ESPBTDevice::MAC_ADDRESS_PRETTY_BUFFER_SIZE];
  ESP_LOGI(TAG, "Pairing mode: saw %s '%.*s' rssi %d, 044F: %s, FE39: %s -> %s", device.address_str_to(addr),
           (int) name.size(), name.c_str(), device.get_rssi(), mfr, fmp,
           is_ct_advert_(device) ? "CT" : "not a CT");
}

bool FestoolCT::is_ct_advert_(const espbt::ESPBTDevice &device) {
  for (const auto &md : device.get_manufacturer_datas()) {
    if (md.uuid.type() == ble_device_base::ESPBTUUID::Type::UUID16 && md.uuid.uuid16() == FESTOOL_COMPANY_ID &&
        !md.data.empty() && md.data[0] == CT_MANUFACTURER_PREFIX)
      return true;
  }
  for (const auto &sd : device.get_service_datas()) {
    if (sd.uuid.type() == ble_device_base::ESPBTUUID::Type::UUID16 && sd.uuid.uuid16() == SERVICE_FMP &&
        !sd.data.empty() && sd.data[0] == CT_FMP_FAMILY)
      return true;
  }
  // The name (often only in the scan response): CTL…, CTM…, CTH… (CTLC, CTMC are the cordless ones).
  const StringRef name = device.get_name();
  if (name.size() >= 3 && name.c_str()[0] == 'C' && name.c_str()[1] == 'T') {
    const char series = name.c_str()[2];
    return series == 'L' || series == 'M' || series == 'H';
  }
  return false;
}

void FestoolCT::learn_address_(uint64_t address, const StringRef &name) {
  this->parent()->set_address(address);
  this->pairing_candidate_ = true;
  this->problem_ = Problem::NONE;
  this->failures_ = 0;
  this->stop_backoff_();
  ESP_LOGI(TAG, "[%s] Pairing mode: found CT '%.*s', connecting", this->parent()->address_str(), (int) name.size(),
           name.c_str());
  this->update_status_();
}

void FestoolCT::stop_pairing_(const char *why) {
  if (!this->pairing_)
    return;
  if (this->pairing_candidate_) {
    // Timed out with a candidate that never answered: wait for an attempt under way to finish (setup
    // has its own timeout), then go back to the previous CT.
    if (this->phase_ != Phase::IDLE || this->parent()->state() != espbt::ClientState::IDLE) {
      this->set_timeout("pairing", 2000, [this, why]() { this->stop_pairing_(why); });
      return;
    }
    this->parent()->set_address(this->pairing_prev_address_);
    this->pairing_candidate_ = false;
    this->problem_ = Problem::NONE;
    this->failures_ = 0;
    this->stop_backoff_();
    if (this->pairing_prev_address_ != 0)
      ESP_LOGI(TAG, "[%s] No new CT paired, keeping the previous one", this->parent()->address_str());
  }
  this->pairing_ = false;
  this->set_pairing_scan_(false);
  this->cancel_timeout("pairing");
  ESP_LOGI(TAG, "Pairing mode ended (%s)", why);
  this->update_status_();
}

bool FestoolCT::used_by_other_ct_(uint64_t address) const {
  for (auto *other : ct_instances()) {
    if (other != this && other->parent()->get_address() == address)
      return true;
  }
  return false;
}

void FestoolCT::remove_bond_(uint64_t address) {
  esp_bd_addr_t bda;
  for (int i = 0; i < 6; i++)
    bda[i] = static_cast<uint8_t>(address >> (40 - 8 * i));
  int num = esp_ble_get_bond_device_num();
  if (num <= 0)
    return;
  auto list = std::make_unique<esp_ble_bond_dev_t[]>(num);
  if (esp_ble_get_bond_device_list(&num, list.get()) != ESP_OK)
    return;
  for (int i = 0; i < num; i++) {
    if (memcmp(list[i].bd_addr, bda, sizeof(bda)) == 0) {
      char mac[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
      format_mac_addr_upper(bda, mac);
      ESP_LOGI(TAG, "Removing bond %s", mac);
      esp_ble_remove_bond_device(bda);
      // The bond list changes asynchronously after the removal.
      this->set_timeout("status", 1000, [this]() { this->update_status_(); });
      return;
    }
  }
}

// ---------------------------------------------------------------------------------------------
// Helpers

bool FestoolCT::is_our_address_(const uint8_t *bda) {
  return memcmp(bda, this->parent()->get_remote_bda(), sizeof(esp_bd_addr_t)) == 0;
}

bool FestoolCT::is_bonded_() {
  int num = esp_ble_get_bond_device_num();
  if (num <= 0)
    return false;
  auto list = std::make_unique<esp_ble_bond_dev_t[]>(num);
  if (esp_ble_get_bond_device_list(&num, list.get()) != ESP_OK)
    return false;
  for (int i = 0; i < num; i++) {
    if (this->is_our_address_(list[i].bd_addr))
      return true;
  }
  return false;
}

}  // namespace esphome::festool_ct

#endif  // USE_ESP32
