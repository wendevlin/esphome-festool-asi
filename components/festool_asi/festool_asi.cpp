#include "festool_asi.h"

#ifdef USE_ESP32

#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <algorithm>
#include <cinttypes>
#include <cstring>
#include <memory>

namespace esphome::festool_asi {

ESPHOME_LOG_TAG(TAG, "festool_asi");

// ---------------------------------------------------------------------------------------------
// Design notes
//
// Central role / "pending connection": the spec (A.4) asks for a permanent background connection
// (accept-list auto-connect) per bonded battery. Bluedroid in ESP-IDF does not support that:
// esp_ble_gattc_open() documents "background auto connection is not supported, please always pass
// True", and the whole tGATT_BG_CONN_DEV code path is compiled out. So we do the next best thing:
// esp32_ble_tracker scans continuously, and as soon as a bonded battery sends its connectable FE3A
// tool-on burst (~1 s at ~30 adverts/s) we ask the tracker to stop scanning and open a *direct*
// connection to it. That typically connects within the burst. "Re-arming" after a disconnect just
// means the slot goes back to IDLE so the next burst triggers a new connection.
//
// GATT server: we register our own GATTS app instead of reusing esp32_ble_server. esp32_ble_server
// always pulls in advertising (and wants to advertise for any non-DIS service), keeps its own client
// bookkeeping meant for the peripheral role, and adds a Device Information Service; the battery only
// needs FE3A on a link *we* initiated as central, and we must not advertise. Owning the app also lets
// us map every write to the battery by the link's remote address. The characteristics use
// ESP_GATT_AUTO_RSP so Bluedroid sends the ATT Write Response immediately on the BT task, without
// waiting for the ESPHome main loop. Note: esp_ble_gatts_create_attr_tab() can't be used here because
// ESPHome dispatches GATTS events later from its main loop, and Bluedroid clears the handle array of
// ESP_GATTS_CREAT_ATTR_TAB_EVT right after the callback returns. So the service is built step by step
// (create service, add 3 characteristics one by one, start).
// ---------------------------------------------------------------------------------------------

static constexpr uint16_t FESTOOL_COMPANY_ID = 0x044F;
static constexpr uint16_t UUID_FE39 = 0xFE39;
static constexpr uint16_t UUID_FE3A = 0xFE3A;

// GATT app ids share one namespace in Bluedroid (client and server apps both go through
// GATT_Register with the app id as 16-bit UUID). esp32_ble_tracker hands out small ids (1, 2, ...)
// to its clients, so use something far away from those.
static constexpr uint16_t GATTS_APP_ID = 0x4641;  // "FA"

// Service declaration + 3 x (characteristic declaration + value) = 7, plus one spare.
static constexpr uint16_t SERVICE_NUM_HANDLES = 8;
static constexpr uint16_t CHAR_MAX_LEN = 64;

// 5f270001-7f6b-452b-bccf-c3f18104389c, little endian as Bluedroid expects. Byte 12 is the 01/02/03.
static constexpr uint8_t CHAR_UUID_LE[16] = {0x9c, 0x38, 0x04, 0x81, 0xf1, 0xc3, 0xcf, 0xbc,
                                             0x2b, 0x45, 0x6b, 0x7f, 0x01, 0x00, 0x27, 0x5f};
static constexpr uint8_t CHAR_UUID_INDEX_BYTE = 12;

// Initial characteristic values; Bluedroid copies them into its own attribute storage, but they are
// kept static so the pointer handed to esp_ble_gatts_add_char() never dangles.
static uint8_t char_initial_values[3] = {0x00, 0x00, 0x00};  // NOLINT

static constexpr uint8_t WRITE_TOOL_RUNNING = 0x01;
static constexpr uint8_t WRITE_TOOL_STOPPED = 0x02;

static constexpr uint8_t SLOT_STORE_MAGIC = 0xA5;
static constexpr uint16_t UNSET_CONN_ID = 0xFFFF;

// Timeouts (ms)
static constexpr uint32_t PENDING_TIMEOUT = 3000;         // tool-on burst lasts ~1 s
static constexpr uint32_t CLOSING_TIMEOUT = 10000;        // wait for CLOSE_EVT
static constexpr uint32_t LINK_SETUP_PHASE = 5000;        // SMP + discovery + first write after link-up
static constexpr uint32_t PAIR_ENCRYPT_FALLBACK = 3000;   // battery should send a Security Request itself
static constexpr uint32_t PAIR_LINK_TIMEOUT = 15000;      // give up pairing on a link without auth result
static constexpr uint32_t PAIR_CLOSE_DELAY = 2000;        // keep the freshly bonded link briefly
static constexpr uint32_t PAIR_RETRY_COOLDOWN = 3000;
static constexpr uint32_t LOG_THROTTLE = 10000;
// Safety net for lost DISCONNECT/CLOSE events (the esp32_ble queue is shared with scan results and
// can overflow while the main loop is blocked): check that UP links still exist.
static constexpr uint32_t LINK_CHECK_INTERVAL = 20000;

static void uint64_to_bda(uint64_t address, esp_bd_addr_t bda) {
  for (int i = 0; i < 6; i++)
    bda[i] = (address >> ((5 - i) * 8)) & 0xFF;
}

static const char *link_state_str(LinkState s) {
  switch (s) {
    case LinkState::IDLE:
      return "idle (armed)";
    case LinkState::PENDING:
      return "pending";
    case LinkState::OPENING:
      return "connecting";
    case LinkState::UP:
      return "connected";
    case LinkState::CLOSING:
      return "disconnecting";
    default:
      return "?";
  }
}

// ---------------------------------------------------------------------------------------------
// FestoolBattery

void FestoolBattery::set_address_(uint64_t address, esp_ble_addr_type_t type) {
  this->address_ = address;
  this->addr_type_ = type;
  uint64_to_bda(address, this->bda_);
}

// ---------------------------------------------------------------------------------------------
// Setup / loop

void FestoolASI::setup() {
  for (auto *bat : this->batteries_)
    this->load_slot_(bat);
  // A learned address that another slot now has pinned in YAML belongs to that slot.
  for (auto *bat : this->batteries_) {
    if (!bat->learned_)
      continue;
    for (auto *other : this->batteries_) {
      if (other != bat && other->configured_address_ == bat->address_) {
        ESP_LOGW(TAG, "[%s] Its learned battery is now configured for %s; clearing this slot", bat->label_,
                 other->label_);
        bat->set_address_(0, BLE_ADDR_TYPE_RANDOM);
        bat->learned_ = false;
        bat->serial_ = bat->configured_serial_;
        bat->material_ = 0;
        this->save_slot_(bat);
        break;
      }
    }
  }
  for (auto *bat : this->batteries_) {
#ifdef USE_BINARY_SENSOR
    if (bat->running_bs_ != nullptr)
      bat->running_bs_->publish_initial_state(false);
    if (bat->connected_bs_ != nullptr)
      bat->connected_bs_->publish_initial_state(false);
#endif
    this->publish_slot_info_(bat);
  }
#ifdef USE_BINARY_SENSOR
  if (this->any_running_bs_ != nullptr)
    this->any_running_bs_->publish_initial_state(false);
  if (this->pairing_bs_ != nullptr)
    this->pairing_bs_->publish_initial_state(false);
#endif
}

void FestoolASI::loop() {
  if (esp32_ble::global_ble == nullptr || !esp32_ble::global_ble->is_active())
    return;

  if (!this->security_configured_) {
    this->configure_security_();
    this->security_configured_ = true;
  }

  if (this->gattc_if_ == ESP_GATT_IF_NONE && !this->gattc_registering_) {
    esp_err_t err = esp_ble_gattc_app_register(this->app_id);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "esp_ble_gattc_app_register failed: %d", err);
      this->mark_failed();
      return;
    }
    this->gattc_registering_ = true;
  }

  if (this->gatts_if_ == ESP_GATT_IF_NONE && !this->gatts_registering_ && !this->gatts_failed_) {
    esp_err_t err = esp_ble_gatts_app_register(GATTS_APP_ID);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "esp_ble_gatts_app_register failed: %d", err);
      this->gatts_failed_ = true;
    } else {
      this->gatts_registering_ = true;
    }
  }

  this->housekeeping_(App.get_loop_component_start_time());
}

void FestoolASI::configure_security_() {
  // The battery pairs with LE Secure Connections, Just Works (no MITM, NoInputNoOutput) and bonds
  // (A.3). This overrides io_capability / auth_req_mode of the esp32_ble component.
  esp_ble_auth_req_t auth_req = ESP_LE_AUTH_REQ_SC_BOND;
  esp_ble_io_cap_t iocap = ESP_IO_CAP_NONE;
  uint8_t init_key = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
  uint8_t rsp_key = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
  esp_err_t err = esp_ble_gap_set_security_param(ESP_BLE_SM_AUTHEN_REQ_MODE, &auth_req, sizeof(auth_req));
  err |= esp_ble_gap_set_security_param(ESP_BLE_SM_IOCAP_MODE, &iocap, sizeof(iocap));
  err |= esp_ble_gap_set_security_param(ESP_BLE_SM_SET_INIT_KEY, &init_key, sizeof(init_key));
  err |= esp_ble_gap_set_security_param(ESP_BLE_SM_SET_RSP_KEY, &rsp_key, sizeof(rsp_key));
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "Setting BLE security parameters failed");
  } else {
    ESP_LOGD(TAG, "BLE security: LE Secure Connections, bonding, no MITM, IO capability none");
  }
}

void FestoolASI::housekeeping_(uint32_t now) {
  if (this->pairing_active_ && static_cast<int32_t>(now - this->pairing_until_) >= 0) {
    ESP_LOGI(TAG, "Pairing window closed");
    this->stop_pairing();
  }

  for (auto *bat : this->batteries_) {
    const uint32_t age = now - bat->state_since_;
    switch (bat->link_) {
      case LinkState::PENDING:
        if (age > PENDING_TIMEOUT) {
          ESP_LOGD(TAG, "[%s] Advert burst over before a connection could be started", bat->label_);
          this->set_link_(bat, LinkState::IDLE);
          this->pairing_failed_(bat, "no connection attempt possible");
        }
        break;
      case LinkState::OPENING:
        if (age > this->opening_timeout_) {
          ESP_LOGW(TAG, "[%s] No result for the connection attempt, giving up", bat->label_);
          this->set_link_(bat, LinkState::IDLE);
          this->pairing_failed_(bat, "connection attempt timed out");
        }
        break;
      case LinkState::CLOSING:
        if (age > CLOSING_TIMEOUT) {
          ESP_LOGW(TAG, "[%s] No CLOSE event after disconnect, re-arming anyway", bat->label_);
          // The link events may have been lost (or not matched any more after a forget): settle the
          // entities, a tool must not stay "running".
          this->settle_link_down_(bat, "no close event");
          bat->conn_id_ = UNSET_CONN_ID;
          this->set_link_(bat, LinkState::IDLE);
        }
        break;
      case LinkState::UP:
        if (!bat->pairing_ && now - bat->last_link_check_ > LINK_CHECK_INTERVAL) {
          bat->last_link_check_ = now;
          // Answered with ESP_GAP_BLE_READ_RSSI_COMPLETE_EVT; a failure means the link is gone.
          esp_ble_gap_read_rssi(bat->bda_);
        }
        if (bat->pairing_) {
          const uint32_t up_for = now - bat->link_up_since_;
          if (!bat->encryption_requested_ && up_for > PAIR_ENCRYPT_FALLBACK) {
            // The battery normally sends an SMP Security Request right after the connection; if it
            // didn't, start pairing from our side.
            bat->encryption_requested_ = true;
            ESP_LOGI(TAG, "[%s] No security request from the battery yet, starting pairing ourselves", bat->label_);
            esp_err_t err = esp_ble_set_encryption(bat->bda_, ESP_BLE_SEC_ENCRYPT_NO_MITM);
            if (err != ESP_OK)
              ESP_LOGW(TAG, "[%s] esp_ble_set_encryption failed: %d", bat->label_, err);
          } else if (up_for > PAIR_LINK_TIMEOUT) {
            this->pairing_failed_(bat, "no pairing result");
          }
        }
        break;
      default:
        break;
    }
  }
  // Re-evaluate: the post-link-up setup phase (reported to the tracker as an active connection so it
  // keeps the coexistence preference on Bluetooth) ends by time.
  this->update_client_state_();
}

void FestoolASI::dump_config() {
  ESP_LOGCONFIG(TAG,
                "Festool ASI receiver:\n"
                "  Pairing timeout: %" PRIu32 " s\n"
                "  GATT server FE3A: %s (handles %u/%u/%u)",
                this->pairing_timeout_ / 1000, this->server_ready_ ? "running" : "not started",
                this->char_handles_[0], this->char_handles_[1], this->char_handles_[2]);
  const bool ble_active = esp32_ble::global_ble != nullptr && esp32_ble::global_ble->is_active();
  for (auto *bat : this->batteries_) {
    char mac[MAC_ADDRESS_PRETTY_BUFFER_SIZE] = "-";
    if (bat->address_ != 0)
      format_mac_addr_upper(bat->bda_, mac);
    const char *bonded = "?";
    if (ble_active && bat->address_ != 0)
      bonded = is_bonded_(bat->bda_) ? "yes" : "NO (pair it)";
    ESP_LOGCONFIG(TAG,
                  "  Slot %u '%s':\n"
                  "    MAC: %s (%s)\n"
                  "    Serial: %" PRIu32 ", material: %" PRIu32 "\n"
                  "    Bonded: %s, link: %s",
                  bat->index_, bat->label_, mac,
                  bat->configured_address_ != 0 ? "configured" : (bat->learned_ ? "learned" : "empty"), bat->serial_,
                  bat->material_, bonded, link_state_str(bat->link_));
  }
}

// ---------------------------------------------------------------------------------------------
// Pairing mode

void FestoolASI::start_pairing(uint32_t duration_ms) {
  if (duration_ms == 0)
    duration_ms = this->pairing_timeout_;
  this->pairing_active_ = true;
  this->pairing_until_ = millis() + duration_ms;
  for (auto *bat : this->batteries_)
    bat->paired_in_window_ = false;
  ESP_LOGI(TAG, "Pairing mode on for %" PRIu32 " s: press the pair button on the battery now", duration_ms / 1000);
#ifdef USE_BINARY_SENSOR
  if (this->pairing_bs_ != nullptr)
    this->pairing_bs_->publish_state(true);
#endif
}

void FestoolASI::stop_pairing() {
  // A pairing attempt already in flight is allowed to finish.
  if (this->pairing_active_)
    ESP_LOGD(TAG, "Pairing mode off");
  this->pairing_active_ = false;
#ifdef USE_BINARY_SENSOR
  if (this->pairing_bs_ != nullptr)
    this->pairing_bs_->publish_state(false);
#endif
}

void FestoolASI::forget_batteries() {
  ESP_LOGW(TAG, "Forgetting all batteries: closing links, removing their BLE bonds, clearing learned slots");
  this->stop_pairing();
  // Collect the battery addresses before the pairing attempt (if any) restores its slot: the address
  // being paired may already have a bond. Only bonds of these addresses are removed; other bonds of
  // the ESP32 (e.g. a Festool CT of the festool_ct component) are kept.
  std::vector<uint64_t> known;
  auto add_known = [&known](uint64_t address) {
    if (address != 0 && std::find(known.begin(), known.end(), address) == known.end())
      known.push_back(address);
  };
  for (auto *bat : this->batteries_) {
    add_known(bat->address_);
    add_known(bat->configured_address_);
    if (bat->pairing_)
      add_known(bat->pairing_prev_address_);
  }
  add_known(this->pair_retry_address_);

  if (this->pairing_slot_ != nullptr)
    this->pairing_failed_(this->pairing_slot_, "forget requested");
  for (auto *bat : this->batteries_) {
    // The link events can no longer be matched once the address is cleared: report the tool as stopped
    // and the link as down now.
    if (bat->configured_address_ == 0)
      this->settle_link_down_(bat, "battery forgotten");
    this->close_link_(bat);
    // A connection attempt cannot be cancelled; its OPEN event (unmatched then) closes the link. A
    // configured slot keeps its address: its late link-up must not report a tool start.
    if (bat->link_ == LinkState::OPENING) {
      if (bat->configured_address_ == 0) {
        this->set_link_(bat, LinkState::IDLE);
      } else {
        bat->running_on_write_only_ = true;
      }
    }
  }

  if (esp32_ble::global_ble != nullptr && esp32_ble::global_ble->is_active()) {
    int num = esp_ble_get_bond_device_num();
    if (num > 0) {
      auto list = std::make_unique<esp_ble_bond_dev_t[]>(num);
      if (esp_ble_get_bond_device_list(&num, list.get()) == ESP_OK) {
        for (int i = 0; i < num; i++) {
          bool is_battery = false;
          for (size_t k = 0; k < known.size() && !is_battery; k++) {
            esp_bd_addr_t bda;
            uint64_to_bda(known[k], bda);
            is_battery = memcmp(bda, list[i].bd_addr, sizeof(esp_bd_addr_t)) == 0;
          }
          if (!is_battery)
            continue;
          char mac[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
          format_mac_addr_upper(list[i].bd_addr, mac);
          ESP_LOGI(TAG, "Removing bond %s", mac);
          esp_ble_remove_bond_device(list[i].bd_addr);
        }
      }
    }
  } else {
    ESP_LOGW(TAG, "BLE is not active, bonds were not removed");
  }

  for (auto *bat : this->batteries_) {
    if (bat->configured_address_ == 0)
      bat->set_address_(0, BLE_ADDR_TYPE_RANDOM);
    bat->learned_ = false;
    bat->serial_ = bat->configured_serial_;
    bat->material_ = 0;
    bat->paired_in_window_ = false;
    this->save_slot_(bat);
    this->publish_slot_info_(bat);
  }
  global_preferences->sync();
}

void FestoolASI::forget_battery(FestoolBattery *bat) {
  char mac[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
  format_mac_addr_upper(bat->bda_, mac);
  ESP_LOGW(TAG, "[%s] Forgetting battery %s: closing the link, removing its bond, clearing the slot", bat->label_,
           bat->address_ != 0 ? mac : "(none)");
  // Collect the addresses before a pairing attempt on this slot restores the previous one: the address
  // being paired may already have a bond. Only these bonds are removed (other batteries and e.g. a
  // Festool CT of the festool_ct component keep theirs).
  std::vector<uint64_t> addresses;
  auto add = [&addresses](uint64_t address) {
    if (address != 0 && std::find(addresses.begin(), addresses.end(), address) == addresses.end())
      addresses.push_back(address);
  };
  add(bat->address_);
  if (bat->pairing_)
    add(bat->pairing_prev_address_);

  if (bat->pairing_)
    this->pairing_failed_(bat, "forget requested");
  // The link events can no longer be matched to the slot once its address is cleared, so report the
  // tool as stopped and the link as down now.
  if (bat->configured_address_ == 0)
    this->settle_link_down_(bat, "battery forgotten");
  this->close_link_(bat);
  // A connection attempt cannot be cancelled; its OPEN event (unmatched then) closes the link. A
  // configured slot keeps its address: its late link-up must not report a tool start.
  if (bat->link_ == LinkState::OPENING) {
    if (bat->configured_address_ == 0) {
      this->set_link_(bat, LinkState::IDLE);
    } else {
      bat->running_on_write_only_ = true;
    }
  }

  const bool ble_active = esp32_ble::global_ble != nullptr && esp32_ble::global_ble->is_active();
  for (uint64_t address : addresses) {
    // Another slot may hold the same address (configured MAC); keep its bond then.
    bool other_slot = false;
    for (auto *other : this->batteries_) {
      if (other != bat && other->address_ == address)
        other_slot = true;
    }
    if (other_slot)
      continue;
    esp_bd_addr_t bda;
    uint64_to_bda(address, bda);
    format_mac_addr_upper(bda, mac);
    if (!ble_active) {
      ESP_LOGW(TAG, "BLE is not active, the bond of %s was not removed", mac);
    } else if (is_bonded_(bda)) {
      ESP_LOGI(TAG, "Removing bond %s", mac);
      esp_ble_remove_bond_device(bda);
    }
  }

  if (bat->configured_address_ == 0)
    bat->set_address_(0, BLE_ADDR_TYPE_RANDOM);
  bat->learned_ = false;
  bat->serial_ = bat->configured_serial_;
  bat->material_ = 0;
  bat->paired_in_window_ = false;
  this->save_slot_(bat);
  global_preferences->sync();
  this->publish_slot_info_(bat);
}

FestoolBattery *FestoolASI::select_pairing_slot_(uint64_t address, uint32_t serial) {
  // 1. a slot configured with this MAC
  for (auto *bat : this->batteries_) {
    if (bat->configured_address_ == address)
      return bat;
  }
  // 2. a slot configured with this serial (and no MAC)
  if (serial != 0) {
    for (auto *bat : this->batteries_) {
      if (bat->configured_address_ == 0 && bat->configured_serial_ == serial)
        return bat;
    }
  }
  // 3. a slot that already learned this MAC (re-pair)
  for (auto *bat : this->batteries_) {
    if (bat->learned_ && bat->address_ == address)
      return bat;
  }
  // 4. the first free slot
  for (auto *bat : this->batteries_) {
    if (bat->configured_address_ == 0 && bat->configured_serial_ == 0 && bat->address_ == 0)
      return bat;
  }
  return nullptr;
}

void FestoolASI::try_start_pairing_(uint64_t address, esp_ble_addr_type_t type, const AdvInfo &info) {
  if (this->pairing_slot_ != nullptr)
    return;  // one pairing at a time
  if (this->gattc_if_ == ESP_GATT_IF_NONE)
    return;
  const uint32_t now = millis();
  if (address == this->pair_retry_address_ && static_cast<int32_t>(now - this->pair_retry_after_) < 0)
    return;

  FestoolBattery *existing = this->find_by_address_(address);
  if (existing != nullptr && (existing->paired_in_window_ || existing->link_ != LinkState::IDLE))
    return;

  FestoolBattery *slot = this->select_pairing_slot_(address, info.serial);
  char mac[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
  esp_bd_addr_t bda;
  uint64_to_bda(address, bda);
  format_mac_addr_upper(bda, mac);
  if (slot == nullptr) {
    if (now - this->last_no_slot_log_ > LOG_THROTTLE) {
      this->last_no_slot_log_ = now;
      ESP_LOGW(TAG, "Battery %s (serial %" PRIu32 ") is in its pair window, but there is no free slot. "
               "Add a slot under 'batteries:' or forget the batteries first.", mac, info.serial);
    }
    return;
  }
  if (slot->link_ != LinkState::IDLE)
    return;

  ESP_LOGI(TAG, "Pairing: battery %s (serial %" PRIu32 ", material %" PRIu32 ", SoC %d %%) -> slot %u '%s', connecting",
           mac, info.serial, info.material, info.soc, slot->index_, slot->label_);
  slot->pairing_prev_address_ = slot->address_;
  slot->pairing_prev_serial_ = slot->serial_;
  slot->pairing_prev_material_ = slot->material_;
  slot->pairing_prev_addr_type_ = slot->addr_type_;
  slot->set_address_(address, type);
  if (info.serial != 0) {
    slot->serial_ = info.serial;
    slot->material_ = info.material;
  }
  slot->pairing_ = true;
  this->pairing_slot_ = slot;
  this->request_connect_(slot, true);
}

void FestoolASI::pairing_succeeded_(FestoolBattery *bat, const esp_ble_auth_cmpl_t &auth) {
  bat->pairing_ = false;
  bat->paired_in_window_ = true;
  bat->learned_ = bat->configured_address_ == 0;
  if (this->pairing_slot_ == bat)
    this->pairing_slot_ = nullptr;

  // The same battery must not live in two slots.
  for (auto *other : this->batteries_) {
    if (other != bat && other->learned_ && other->address_ == bat->address_) {
      ESP_LOGI(TAG, "Slot %u '%s' no longer holds this battery", other->index_, other->label_);
      other->set_address_(0, BLE_ADDR_TYPE_RANDOM);
      other->learned_ = false;
      other->serial_ = other->configured_serial_;
      other->material_ = 0;
      this->save_slot_(other);
      this->publish_slot_info_(other);
    }
  }

  this->save_slot_(bat);
  global_preferences->sync();
  this->publish_slot_info_(bat);

  char mac[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
  format_mac_addr_upper(bat->bda_, mac);
  ESP_LOGI(TAG,
           "Paired and bonded battery %s (serial %" PRIu32 ", material %" PRIu32 ") in slot %u '%s' "
           "(auth mode 0x%02x). It will now report tool start/stop.",
           mac, bat->serial_, bat->material_, bat->index_, bat->label_, auth.auth_mode);

  this->paired_callback_.call(bat->index_, std::string(bat->label_));

  // Drop the pairing link shortly; the next tool-on burst connects again (A.3 -> A.4).
  this->set_timeout(1000u + bat->index_, PAIR_CLOSE_DELAY, [this, bat]() {
    if (bat->link_ == LinkState::UP && bat->link_for_pairing_)
      this->close_link_(bat);
  });
}

void FestoolASI::pairing_failed_(FestoolBattery *bat, const char *why) {
  if (!bat->pairing_)
    return;
  char mac[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
  format_mac_addr_upper(bat->bda_, mac);
  ESP_LOGW(TAG, "Pairing with %s for slot %u '%s' failed: %s. Press the pair button on the battery again "
           "while pairing mode is on.", mac, bat->index_, bat->label_, why);
  bat->pairing_ = false;
  if (this->pairing_slot_ == bat)
    this->pairing_slot_ = nullptr;
  this->pair_retry_address_ = bat->address_;
  this->pair_retry_after_ = millis() + PAIR_RETRY_COOLDOWN;

  if (bat->link_ == LinkState::UP)
    this->close_link_(bat);  // CLOSE_EVT is matched by conn_id, so restoring the address below is safe
  if (bat->link_ == LinkState::PENDING || bat->link_ == LinkState::OPENING)
    this->set_link_(bat, LinkState::IDLE);  // an OPEN that still arrives is closed in the OPEN handler

  // Restore the slot as it was before the attempt.
  // An attempt that is still OPENING cannot be cancelled; should it connect anyway, the OPEN event no
  // longer matches a slot and the link is closed there.
  if (bat->pairing_prev_address_ != bat->address_ || bat->pairing_prev_addr_type_ != bat->addr_type_)
    bat->set_address_(bat->pairing_prev_address_, bat->pairing_prev_addr_type_);
  bat->serial_ = bat->pairing_prev_serial_;
  bat->material_ = bat->pairing_prev_material_;
  this->publish_slot_info_(bat);
}

// ---------------------------------------------------------------------------------------------
// Advertisements (main loop, via esp32_ble_tracker)

bool FestoolASI::parse_adv_(const espbt::ESPBTDevice &device, AdvInfo &info) {
  for (const auto &sd : device.get_service_datas()) {
    if (sd.uuid.type() != ble_device_base::ESPBTUUID::Type::UUID16)
      continue;
    if (sd.uuid.uuid16() == UUID_FE39) {
      info.has_fe39 = true;
      if (!sd.data.empty())
        info.fe39_family = sd.data[0];
      // Family 0x01 (this battery type): byte 1 is the state of charge in %.
      if (info.fe39_family == 0x01 && sd.data.size() >= 2 && sd.data[1] <= 100)
        info.soc = static_cast<int8_t>(sd.data[1]);
    } else if (sd.uuid.uuid16() == UUID_FE3A) {
      info.has_fe3a = true;
      info.fe3a_len = static_cast<uint8_t>(std::min<size_t>(sd.data.size(), 255));
      if (!sd.data.empty())
        info.fe3a_first = sd.data[0];
    }
  }
  for (const auto &md : device.get_manufacturer_datas()) {
    if (md.uuid.type() != ble_device_base::ESPBTUUID::Type::UUID16 || md.uuid.uuid16() != FESTOOL_COMPANY_ID ||
        md.data.empty())
      continue;
    info.has_mfr = true;
    info.mfr_prefix = md.data[0];
    // Battery: 00 | material u32 LE | serial u32 LE (A.1). The CT uses prefix 06.
    if (md.data[0] == 0x00 && md.data.size() >= 9) {
      info.material = encode_uint32(md.data[4], md.data[3], md.data[2], md.data[1]);
      info.serial = encode_uint32(md.data[8], md.data[7], md.data[6], md.data[5]);
    }
  }
  return (info.has_fe39 && info.fe39_family == 0x01) || info.has_fe3a || (info.has_mfr && info.mfr_prefix == 0x00);
}

bool FestoolASI::parse_device(const espbt::ESPBTDevice &device) {
  AdvInfo info;
  if (!parse_adv_(device, info))
    return false;

  const uint64_t address = device.address_uint64();
  FestoolBattery *bat = this->find_by_address_(address);

  // Pair window: FE39 family 01 (with SoC) and/or 044F manufacturer data starting with 00. The last
  // ~1 s of the pair window also carries FE3A, so FE39 decides. The tool-on burst only has the
  // 2-byte FE3A service data.
  const bool tool_burst_shape = info.has_fe3a && info.fe3a_len == 2;
  const bool pair_window =
      (info.has_fe39 && info.fe39_family == 0x01) || (info.has_mfr && info.mfr_prefix == 0x00 && !tool_burst_shape);
  // Outside pairing mode a bonded battery's FE3A advert is treated as a tool start even if it also
  // carries pair-window data (the spec is not sure the tool-on burst never has FE39). Such an
  // ambiguous link only counts as running once the battery writes 01.
  const bool tool_burst = info.has_fe3a && (!pair_window || !this->pairing_active_);
  const bool ambiguous_burst = tool_burst && pair_window;

  if (ESPHOME_LOG_LEVEL >= ESPHOME_LOG_LEVEL_VERBOSE) {
    char mac[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
    ESP_LOGV(TAG, "Advert %s rssi %d: %s%s soc=%d serial=%" PRIu32 " fe3a_len=%u fe3a0=%02x slot=%d",
             device.address_str_to(mac), device.get_rssi(), pair_window ? "pair-window" : "",
             tool_burst ? "tool-on" : "", info.soc, info.serial, info.fe3a_len, info.fe3a_first,
             bat != nullptr ? bat->index_ : -1);
  }

  if (bat != nullptr)
    this->apply_adv_info_(bat, info);

  if (pair_window && this->pairing_active_) {
    this->try_start_pairing_(address, device.get_address_type(), info);
    return true;
  }

  if (bat == nullptr || !tool_burst || bat->link_ != LinkState::IDLE || bat->pairing_)
    return true;

  const uint32_t now = millis();
  if (!is_bonded_(bat->bda_)) {
    if (now - bat->last_unbonded_log_ > LOG_THROTTLE) {
      bat->last_unbonded_log_ = now;
      ESP_LOGW(TAG, "[%s] Tool-on advert, but this ESP has no bond with the battery. Turn on pairing mode and "
               "press the battery's pair button.", bat->label_);
    }
    return true;
  }
  ESP_LOGD(TAG, "[%s] Tool-on advert (FE3A %02x, rssi %d), connecting", bat->label_, info.fe3a_first,
           device.get_rssi());
  bat->addr_type_ = device.get_address_type();
  this->request_connect_(bat, false);
  bat->running_on_write_only_ = ambiguous_burst;
  return true;
}

void FestoolASI::apply_adv_info_(FestoolBattery *bat, const AdvInfo &info) {
  if (info.serial != 0 && !bat->pairing_ && (info.serial != bat->serial_ || info.material != bat->material_)) {
    bat->serial_ = info.serial;
    bat->material_ = info.material;
    if (bat->learned_)
      this->save_slot_(bat);
    this->publish_slot_info_(bat);
  }
}

// ---------------------------------------------------------------------------------------------
// Links

void FestoolASI::set_link_(FestoolBattery *bat, LinkState state) {
  bat->link_ = state;
  bat->state_since_ = millis();
  this->update_client_state_();
}

void FestoolASI::update_client_state_() {
  // esp32_ble_tracker sees this component as one client. Its state tells the tracker when to stop
  // scanning and call connect() (DISCOVERED), and when not to restart scanning (CONNECTING,
  // DISCONNECTING). Links that are simply up are reported as IDLE so that scanning continues at full
  // duty and the next battery's tool-on burst is not missed; only the first seconds after a link-up
  // (security + the battery's GATT discovery + the 01 write) count as an active connection, which
  // keeps the Wi-Fi/BT coexistence preference on Bluetooth for that phase.
  bool opening = false, pending = false, closing = false, setup = false;
  const uint32_t now = millis();
  for (auto *bat : this->batteries_) {
    switch (bat->link_) {
      case LinkState::OPENING:
        opening = true;
        break;
      case LinkState::PENDING:
        pending = true;
        break;
      case LinkState::CLOSING:
        closing = true;
        break;
      case LinkState::UP:
        if (now - bat->link_up_since_ < LINK_SETUP_PHASE)
          setup = true;
        break;
      default:
        break;
    }
  }
  espbt::ClientState want = espbt::ClientState::IDLE;
  if (opening) {
    want = espbt::ClientState::CONNECTING;
  } else if (pending) {
    want = espbt::ClientState::DISCOVERED;
  } else if (closing) {
    want = espbt::ClientState::DISCONNECTING;
  } else if (setup) {
    want = espbt::ClientState::ESTABLISHED;
  }
  if (this->state() != want)
    this->set_state(want);
}

void FestoolASI::request_connect_(FestoolBattery *bat, bool for_pairing) {
  if (this->gattc_if_ == ESP_GATT_IF_NONE) {
    ESP_LOGD(TAG, "[%s] GATT client not registered yet, cannot connect", bat->label_);
    this->pairing_failed_(bat, "BLE not ready");
    return;
  }
  bat->link_for_pairing_ = for_pairing;
  this->set_link_(bat, LinkState::PENDING);
}

void FestoolASI::connect() {
  // Called by esp32_ble_tracker after it stopped scanning because we reported DISCOVERED.
  FestoolBattery *bat = nullptr;
  for (auto *b : this->batteries_) {
    if (b->link_ != LinkState::PENDING)
      continue;
    if (bat == nullptr || b->pairing_)
      bat = b;
  }
  if (bat == nullptr) {
    this->update_client_state_();
    return;
  }
  if (this->gattc_if_ == ESP_GATT_IF_NONE) {
    this->set_link_(bat, LinkState::IDLE);
    this->pairing_failed_(bat, "GATT client not registered");
    return;
  }
  char mac[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
  format_mac_addr_upper(bat->bda_, mac);
  if (bat->link_for_pairing_ && is_bonded_(bat->bda_)) {
    // Start from a clean slate so Bluedroid does not try to re-encrypt with a stale key.
    ESP_LOGI(TAG, "[%s] Removing the old bond of %s before pairing again", bat->label_, mac);
    esp_ble_remove_bond_device(bat->bda_);
  }
  ESP_LOGD(TAG, "[%s] Connecting to %s%s", bat->label_, mac, bat->link_for_pairing_ ? " for pairing" : "");
  bat->conn_id_ = UNSET_CONN_ID;
  esp_err_t err = esp_ble_gattc_open(this->gattc_if_, bat->bda_, bat->addr_type_, true);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "[%s] esp_ble_gattc_open failed: %d", bat->label_, err);
    this->set_link_(bat, LinkState::IDLE);
    this->pairing_failed_(bat, "connect call failed");
    return;
  }
  this->set_link_(bat, LinkState::OPENING);
}

void FestoolASI::close_link_(FestoolBattery *bat) {
  switch (bat->link_) {
    case LinkState::PENDING:
      this->set_link_(bat, LinkState::IDLE);
      break;
    case LinkState::UP:
      if (this->gattc_if_ != ESP_GATT_IF_NONE && bat->conn_id_ != UNSET_CONN_ID) {
        esp_err_t err = esp_ble_gattc_close(this->gattc_if_, bat->conn_id_);
        if (err != ESP_OK) {
          ESP_LOGW(TAG, "[%s] esp_ble_gattc_close failed: %d, disconnecting the link", bat->label_, err);
          esp_ble_gap_disconnect(bat->bda_);
        }
      } else {
        esp_ble_gap_disconnect(bat->bda_);
      }
      this->set_link_(bat, LinkState::CLOSING);
      break;
    default:
      // OPENING cannot be cancelled with the Bluedroid API (the open finishes or times out);
      // IDLE / CLOSING need nothing.
      break;
  }
}

void FestoolASI::disconnect() {
  // Called by esp32_ble_tracker, e.g. when an OTA update starts.
  for (auto *bat : this->batteries_)
    this->close_link_(bat);
}

void FestoolASI::on_link_up_(FestoolBattery *bat, uint16_t conn_id) {
  bat->conn_id_ = conn_id;
  if (bat->link_ == LinkState::UP)
    return;
  bat->link_up_since_ = millis();
  bat->last_link_check_ = bat->link_up_since_;
  bat->link_check_failures_ = 0;
  bat->encryption_requested_ = false;
  this->set_link_(bat, LinkState::UP);
  char mac[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
  format_mac_addr_upper(bat->bda_, mac);
  ESP_LOGI(TAG, "[%s] Link up with %s (conn_id %u)%s", bat->label_, mac, conn_id,
           bat->link_for_pairing_ ? " for pairing" : "");
#ifdef USE_BINARY_SENSOR
  if (bat->connected_bs_ != nullptr)
    bat->connected_bs_->publish_state(true);
#endif
  // A.5: link-up means running (tools like the DRC 18/4 never write 01). Not for a pairing link, and
  // not if the advert that triggered the connection also looked like a pair window (then only a
  // written 01 counts).
  if (!bat->link_for_pairing_ && !bat->running_on_write_only_)
    this->set_running_(bat, true, "link up");
}

void FestoolASI::on_link_down_(FestoolBattery *bat, int reason) {
  if (bat->link_ == LinkState::IDLE)
    return;
  const bool was_up = bat->link_ == LinkState::UP || bat->link_ == LinkState::CLOSING;
  if (bat->link_ == LinkState::OPENING || bat->link_ == LinkState::PENDING) {
    // An attempt that never came up: Bluedroid reports DISCONNECT, then a failed OPEN, and no CLOSE.
    // Re-arm now. Waiting in CLOSING would block the scanner (DISCONNECTING) until CLOSING_TIMEOUT,
    // and for a pairing attempt the failed OPEN no longer matches the slot once its address is restored.
    this->set_link_(bat, LinkState::IDLE);
  } else if (bat->link_ != LinkState::CLOSING) {
    this->set_link_(bat, LinkState::CLOSING);  // wait for CLOSE_EVT before connecting again
  }
  if (was_up) {
    ESP_LOGI(TAG, "[%s] Link down (reason 0x%02x)", bat->label_, reason);
#ifdef USE_BINARY_SENSOR
    if (bat->connected_bs_ != nullptr)
      bat->connected_bs_->publish_state(false);
#endif
  }
  // A.5: link lost without 02 -> stopped (drill case, ~12.5 s after tool-off).
  if (bat->running_)
    this->set_running_(bat, false, "link lost");
  this->pairing_failed_(bat, "link lost before pairing completed");
  bat->link_for_pairing_ = false;
  bat->running_on_write_only_ = false;
}

void FestoolASI::settle_link_down_(FestoolBattery *bat, const char *why) {
#ifdef USE_BINARY_SENSOR
  if (bat->connected_bs_ != nullptr && bat->connected_bs_->state)
    bat->connected_bs_->publish_state(false);
#endif
  if (bat->running_)
    this->set_running_(bat, false, why);
}

// ---------------------------------------------------------------------------------------------
// Tool state

void FestoolASI::set_running_(FestoolBattery *bat, bool running, const char *why) {
  if (bat->running_ == running)
    return;
  bat->running_ = running;
  ESP_LOGI(TAG, "[%s] Tool %s (%s)", bat->label_, running ? "started" : "stopped", why);
#ifdef USE_BINARY_SENSOR
  if (bat->running_bs_ != nullptr)
    bat->running_bs_->publish_state(running);
#endif
  this->publish_any_running_();
  const std::string label(bat->label_);
  if (running) {
    this->tool_start_callback_.call(bat->index_, label);
  } else {
    this->tool_stop_callback_.call(bat->index_, label);
  }
}

bool FestoolASI::any_running() const {
  for (auto *bat : this->batteries_) {
    if (bat->running_)
      return true;
  }
  return false;
}

void FestoolASI::publish_any_running_() {
#ifdef USE_BINARY_SENSOR
  if (this->any_running_bs_ != nullptr)
    this->any_running_bs_->publish_state(this->any_running());
#endif
}

void FestoolASI::publish_slot_info_(FestoolBattery *bat) {
#ifdef USE_TEXT_SENSOR
  char buf[16];
  if (bat->serial_ts_ != nullptr) {
    if (bat->serial_ != 0) {
      snprintf(buf, sizeof(buf), "%" PRIu32, bat->serial_);
      bat->serial_ts_->publish_state(buf);
    } else {
      bat->serial_ts_->publish_state("");
    }
  }
  if (bat->material_ts_ != nullptr) {
    if (bat->material_ != 0) {
      snprintf(buf, sizeof(buf), "%" PRIu32, bat->material_);
      bat->material_ts_->publish_state(buf);
    } else {
      bat->material_ts_->publish_state("");
    }
  }
  if (bat->address_ts_ != nullptr) {
    if (bat->address_ != 0) {
      char mac[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
      format_mac_addr_upper(bat->bda_, mac);
      bat->address_ts_->publish_state(mac);
    } else {
      bat->address_ts_->publish_state("");
    }
  }
#endif
}

// ---------------------------------------------------------------------------------------------
// Persistence

void FestoolASI::load_slot_(FestoolBattery *bat) {
  const uint32_t hash = fnv1_hash_extend(fnv1_hash("festool_asi_slot"), static_cast<uint32_t>(bat->index_));
  bat->pref_ = global_preferences->make_preference<SlotStore>(hash, true);

  if (bat->configured_address_ != 0)
    bat->set_address_(bat->configured_address_, BLE_ADDR_TYPE_RANDOM);
  bat->serial_ = bat->configured_serial_;

  SlotStore store{};
  if (!bat->pref_.load(&store) || store.magic != SLOT_STORE_MAGIC)
    return;
  uint64_t address = 0;
  for (int i = 0; i < 6; i++)
    address = (address << 8) | store.mac[i];
  if (bat->configured_address_ != 0 && address != bat->configured_address_)
    return;  // the configuration changed; YAML wins
  if (bat->configured_serial_ != 0 && store.serial != 0 && store.serial != bat->configured_serial_)
    return;
  if (address != 0) {
    bat->set_address_(address, static_cast<esp_ble_addr_type_t>(store.addr_type));
    bat->learned_ = bat->configured_address_ == 0;
  }
  if (store.serial != 0) {
    bat->serial_ = store.serial;
    bat->material_ = store.material;
  }
}

void FestoolASI::save_slot_(FestoolBattery *bat) {
  SlotStore store{};
  store.magic = SLOT_STORE_MAGIC;
  store.addr_type = static_cast<uint8_t>(bat->addr_type_);
  memcpy(store.mac, bat->bda_, sizeof(store.mac));
  store.serial = bat->serial_;
  store.material = bat->material_;
  if (!bat->pref_.save(&store))
    ESP_LOGW(TAG, "[%s] Saving the slot failed", bat->label_);
}

// ---------------------------------------------------------------------------------------------
// GAP (security) events, forwarded by esp32_ble_tracker on the main loop

void FestoolASI::gap_event_handler(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param) {
  switch (event) {
    case ESP_GAP_BLE_SEC_REQ_EVT: {
      // The battery asks for security right after the connection. For a bonded battery Bluedroid
      // encrypts with the stored LTK on its own and this event does not reach us.
      FestoolBattery *bat = this->find_by_bda_(param->ble_security.ble_req.bd_addr);
      if (bat == nullptr)
        return;
      ESP_LOGD(TAG, "[%s] Security request from the battery, accepting", bat->label_);
      bat->encryption_requested_ = true;
      esp_ble_gap_security_rsp(param->ble_security.ble_req.bd_addr, true);
      break;
    }
    case ESP_GAP_BLE_NC_REQ_EVT: {
      // Only seen if the local IO capability was changed to one with a display; confirm (Just Works).
      FestoolBattery *bat = this->find_by_bda_(param->ble_security.key_notif.bd_addr);
      if (bat == nullptr)
        return;
      esp_ble_confirm_reply(param->ble_security.key_notif.bd_addr, true);
      break;
    }
    case ESP_GAP_BLE_READ_RSSI_COMPLETE_EVT: {
      FestoolBattery *bat = this->find_by_bda_(param->read_rssi_cmpl.remote_addr);
      if (bat == nullptr || bat->link_ != LinkState::UP)
        return;
      const esp_bt_status_t status = param->read_rssi_cmpl.status;
      if (status == ESP_BT_STATUS_SUCCESS) {
        bat->link_check_failures_ = 0;
        return;
      }
      // BUSY (another RSSI read pending, e.g. a second battery or a ble_client RSSI sensor) and NOMEM
      // say nothing about the link. Anything else twice in a row means the link is gone.
      if (status == ESP_BT_STATUS_BUSY || status == ESP_BT_STATUS_NOMEM) {
        // Retry soon, staggered per slot: two slots on the same cadence would keep colliding.
        bat->last_link_check_ = millis() - LINK_CHECK_INTERVAL + 1000 + 300 * bat->index_;
        return;
      }
      if (++bat->link_check_failures_ < 2) {
        bat->last_link_check_ = millis() - LINK_CHECK_INTERVAL + 2000;  // re-check in ~2 s
        return;
      }
      ESP_LOGW(TAG, "[%s] Link check failed (status %d): the link is gone but no disconnect event arrived",
               bat->label_, status);
      this->on_link_down_(bat, -1);
      bat->conn_id_ = UNSET_CONN_ID;
      this->set_link_(bat, LinkState::IDLE);
      break;
    }
    case ESP_GAP_BLE_AUTH_CMPL_EVT: {
      const esp_ble_auth_cmpl_t &auth = param->ble_security.auth_cmpl;
      FestoolBattery *bat = this->find_by_bda_(auth.bd_addr);
      if (bat == nullptr)
        return;
      if (auth.success) {
        ESP_LOGD(TAG, "[%s] Link encrypted (auth mode 0x%02x)", bat->label_, auth.auth_mode);
        if (bat->pairing_)
          this->pairing_succeeded_(bat, auth);
      } else if (bat->pairing_) {
        char why[48];
        snprintf(why, sizeof(why), "authentication failed (reason 0x%02x)", auth.fail_reason);
        this->pairing_failed_(bat, why);
      } else {
        ESP_LOGW(TAG, "[%s] Encryption failed (reason 0x%02x). The battery may have lost its bond with this ESP; "
                 "pair it again.", bat->label_, auth.fail_reason);
      }
      break;
    }
    default:
      break;
  }
}

// ---------------------------------------------------------------------------------------------
// GATT client events (our central links), forwarded by esp32_ble_tracker on the main loop

bool FestoolASI::gattc_event_handler(esp_gattc_cb_event_t event, esp_gatt_if_t gattc_if,
                                     esp_ble_gattc_cb_param_t *param) {
  if (event == ESP_GATTC_REG_EVT) {
    if (param->reg.app_id != this->app_id)
      return false;
    this->gattc_registering_ = false;
    if (param->reg.status == ESP_GATT_OK) {
      this->gattc_if_ = gattc_if;
      ESP_LOGD(TAG, "GATT client registered (app %u, if %u)", this->app_id, gattc_if);
    } else {
      ESP_LOGE(TAG, "GATT client registration failed: %d", param->reg.status);
      this->mark_failed();
    }
    return true;
  }
  if (this->gattc_if_ == ESP_GATT_IF_NONE || gattc_if != this->gattc_if_)
    return false;

  switch (event) {
    case ESP_GATTC_OPEN_EVT: {
      const bool opened = param->open.status == ESP_GATT_OK || param->open.status == ESP_GATT_ALREADY_OPEN;
      FestoolBattery *bat = this->find_by_bda_(param->open.remote_bda);
      if (bat == nullptr || (opened && bat->link_ == LinkState::IDLE)) {
        // OPEN events only go to the app that called esp_ble_gattc_open(), so this is one of ours that
        // is no longer wanted (pairing aborted, batteries forgotten, attempt timed out): drop the link.
        if (opened)
          esp_ble_gattc_close(gattc_if, param->open.conn_id);
        return true;
      }
      if (!opened) {
        ESP_LOGD(TAG, "[%s] Connection failed, status 0x%02x", bat->label_, param->open.status);
        // CLOSING with no conn_id: a DISCONNECT for the failed attempt came first; no CLOSE will follow.
        if (bat->link_ == LinkState::OPENING || bat->link_ == LinkState::PENDING ||
            (bat->link_ == LinkState::CLOSING && bat->conn_id_ == UNSET_CONN_ID))
          this->set_link_(bat, LinkState::IDLE);
        this->pairing_failed_(bat, "connection failed");
        return true;
      }
      this->on_link_up_(bat, param->open.conn_id);
      return true;
    }
    case ESP_GATTC_CONNECT_EVT: {
      // Delivered to every GATT client app; only a link we are opening (or already have) counts. An
      // unwanted one is closed when its OPEN event arrives.
      FestoolBattery *bat = this->find_by_bda_(param->connect.remote_bda);
      if (bat == nullptr || (bat->link_ != LinkState::OPENING && bat->link_ != LinkState::UP))
        return false;
      this->on_link_up_(bat, param->connect.conn_id);
      return true;
    }
    case ESP_GATTC_DISCONNECT_EVT: {
      FestoolBattery *bat = this->find_by_conn_id_(param->disconnect.conn_id);
      if (bat == nullptr)
        bat = this->find_by_bda_(param->disconnect.remote_bda);
      if (bat == nullptr)
        return false;
      this->on_link_down_(bat, param->disconnect.reason);
      return true;
    }
    case ESP_GATTC_CLOSE_EVT: {
      FestoolBattery *bat = this->find_by_conn_id_(param->close.conn_id);
      if (bat == nullptr)
        bat = this->find_by_bda_(param->close.remote_bda);
      if (bat == nullptr || bat->link_ == LinkState::IDLE)
        return false;
      this->on_link_down_(bat, param->close.reason);
      bat->conn_id_ = UNSET_CONN_ID;
      this->set_link_(bat, LinkState::IDLE);
      ESP_LOGD(TAG, "[%s] Closed, waiting for the next tool-on advert", bat->label_);
      return true;
    }
    default:
      return false;
  }
}

// ---------------------------------------------------------------------------------------------
// GATT server (FE3A), registered via esp32_ble.register_gatts_event_handler, main loop

void FestoolASI::gatts_event_handler(esp_gatts_cb_event_t event, esp_gatt_if_t gatts_if,
                                     esp_ble_gatts_cb_param_t *param) {
  if (event == ESP_GATTS_REG_EVT) {
    if (param->reg.app_id != GATTS_APP_ID)
      return;
    this->gatts_registering_ = false;
    if (param->reg.status != ESP_GATT_OK) {
      ESP_LOGE(TAG, "GATT server registration failed: %d", param->reg.status);
      this->gatts_failed_ = true;
      return;
    }
    this->gatts_if_ = gatts_if;
    esp_gatt_srvc_id_t service_id{};
    service_id.is_primary = true;
    service_id.id.inst_id = 0;
    service_id.id.uuid.len = ESP_UUID_LEN_16;
    service_id.id.uuid.uuid.uuid16 = UUID_FE3A;
    esp_err_t err = esp_ble_gatts_create_service(gatts_if, &service_id, SERVICE_NUM_HANDLES);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "esp_ble_gatts_create_service failed: %d", err);
      this->gatts_failed_ = true;
    }
    return;
  }
  if (this->gatts_if_ == ESP_GATT_IF_NONE || gatts_if != this->gatts_if_)
    return;

  switch (event) {
    case ESP_GATTS_CREATE_EVT:
      if (param->create.status != ESP_GATT_OK) {
        ESP_LOGE(TAG, "Creating service FE3A failed: %d", param->create.status);
        this->gatts_failed_ = true;
        return;
      }
      this->service_handle_ = param->create.service_handle;
      this->chars_added_ = 0;
      this->gatts_add_next_char_();
      break;

    case ESP_GATTS_ADD_CHAR_EVT:
      if (param->add_char.service_handle != this->service_handle_ || this->chars_added_ >= 3)
        return;
      if (param->add_char.status != ESP_GATT_OK) {
        ESP_LOGE(TAG, "Adding characteristic 5f27000%u failed: %d", this->chars_added_ + 1, param->add_char.status);
        this->gatts_failed_ = true;
        return;
      }
      this->char_handles_[this->chars_added_++] = param->add_char.attr_handle;
      if (this->chars_added_ < 3) {
        this->gatts_add_next_char_();
      } else {
        esp_err_t err = esp_ble_gatts_start_service(this->service_handle_);
        if (err != ESP_OK) {
          ESP_LOGE(TAG, "esp_ble_gatts_start_service failed: %d", err);
          this->gatts_failed_ = true;
        }
      }
      break;

    case ESP_GATTS_START_EVT:
      if (param->start.service_handle != this->service_handle_)
        return;
      if (param->start.status != ESP_GATT_OK) {
        ESP_LOGE(TAG, "Starting service FE3A failed: %d", param->start.status);
        this->gatts_failed_ = true;
        return;
      }
      this->server_ready_ = true;
      ESP_LOGI(TAG, "GATT server ready: service FE3A, 5f270001/2/3 at handles 0x%04x/0x%04x/0x%04x",
               this->char_handles_[0], this->char_handles_[1], this->char_handles_[2]);
      break;

    case ESP_GATTS_CONNECT_EVT: {
      char mac[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
      format_mac_addr_upper(param->connect.remote_bda, mac);
      ESP_LOGV(TAG, "GATT server: link with %s (conn_id %u, role %u)", mac, param->connect.conn_id,
               param->connect.link_role);
      break;
    }

    case ESP_GATTS_WRITE_EVT:
      this->handle_gatts_write_(gatts_if, param->write);
      break;

    case ESP_GATTS_READ_EVT:
      ESP_LOGD(TAG, "GATT server: read of handle 0x%04x", param->read.handle);
      break;

    default:
      break;
  }
}

void FestoolASI::gatts_add_next_char_() {
  const uint8_t idx = this->chars_added_;
  esp_bt_uuid_t uuid{};
  uuid.len = ESP_UUID_LEN_128;
  memcpy(uuid.uuid.uuid128, CHAR_UUID_LE, sizeof(CHAR_UUID_LE));
  uuid.uuid.uuid128[CHAR_UUID_INDEX_BYTE] = idx + 1;

  esp_attr_value_t value{};
  value.attr_max_len = CHAR_MAX_LEN;
  value.attr_len = 1;
  value.attr_value = &char_initial_values[idx];

  // Bluedroid answers reads and Write Requests itself (no detour through the main loop).
  esp_attr_control_t control{};
  control.auto_rsp = ESP_GATT_AUTO_RSP;

  const auto perm = static_cast<esp_gatt_perm_t>(ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE);
  const auto props = static_cast<esp_gatt_char_prop_t>(ESP_GATT_CHAR_PROP_BIT_READ | ESP_GATT_CHAR_PROP_BIT_WRITE |
                                                       ESP_GATT_CHAR_PROP_BIT_WRITE_NR);
  esp_err_t err = esp_ble_gatts_add_char(this->service_handle_, &uuid, perm, props, &value, &control);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_ble_gatts_add_char failed: %d", err);
    this->gatts_failed_ = true;
  }
}

void FestoolASI::handle_gatts_write_(esp_gatt_if_t gatts_if,
                                     const esp_ble_gatts_cb_param_t::gatts_write_evt_param &write) {
  // With ESP_GATT_AUTO_RSP the stack already sent the Write Response. Should an attribute ever need an
  // application response, answer it here so the battery always gets a normal Write Response.
  if (write.need_rsp) {
    esp_gatt_rsp_t rsp{};
    rsp.attr_value.handle = write.handle;
    rsp.attr_value.offset = write.offset;
    esp_err_t err = esp_ble_gatts_send_response(gatts_if, write.conn_id, write.trans_id, ESP_GATT_OK, &rsp);
    if (err != ESP_OK)
      ESP_LOGW(TAG, "esp_ble_gatts_send_response failed: %d", err);
  }

  int char_idx = -1;
  for (int i = 0; i < 3; i++) {
    if (this->char_handles_[i] != 0 && this->char_handles_[i] == write.handle)
      char_idx = i;
  }
  FestoolBattery *bat = this->find_by_bda_(write.bda);
  const char *who = bat != nullptr ? bat->label_ : "unknown device";

  char hex[3 * 8 + 1];
  format_hex_pretty_to(hex, write.value, std::min<uint16_t>(write.len, 8), ' ');
  if (char_idx < 0) {
    ESP_LOGD(TAG, "[%s] Write to handle 0x%04x: %s", who, write.handle, hex);
    return;
  }
  ESP_LOGD(TAG, "[%s] Write 5f27000%d%s: %s", who, char_idx + 1, write.need_rsp ? " (request)" : " (command)", hex);

  if (char_idx != 0) {
    // 5f270002/3 were never written in the tests; log them prominently for research.
    ESP_LOGI(TAG, "[%s] Unexpected write to 5f27000%d: %s", who, char_idx + 1, hex);
    return;
  }
  if (bat == nullptr) {
    char mac[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
    format_mac_addr_upper(write.bda, mac);
    ESP_LOGW(TAG, "Tool state write from %s, which is not in a battery slot; ignored", mac);
    return;
  }
  if (write.len < 1 || write.value == nullptr)
    return;
  if (bat->link_for_pairing_) {
    ESP_LOGD(TAG, "[%s] Ignoring tool state write on the pairing link", bat->label_);
    return;
  }
  if (write.is_prep || write.offset != 0) {
    // A fragment of a (long) prepared write: its first byte is not the tool state.
    ESP_LOGD(TAG, "[%s] Ignoring prepared write fragment at offset %u", bat->label_, write.offset);
    return;
  }
  switch (write.value[0]) {
    case WRITE_TOOL_RUNNING:
      this->set_running_(bat, true, "write 01");
      break;
    case WRITE_TOOL_STOPPED:
      this->set_running_(bat, false, "write 02");
      break;
    default:
      ESP_LOGI(TAG, "[%s] Unknown value written to 5f270001: %s", bat->label_, hex);
      break;
  }
}

// ---------------------------------------------------------------------------------------------
// BLE stack going down (ble.disable / OTA): nothing in flight will complete.

void FestoolASI::ble_before_disabled_event_handler() {
  if (this->pairing_slot_ != nullptr) {
    FestoolBattery *bat = this->pairing_slot_;
    bat->link_ = LinkState::IDLE;  // no events will come; do not try to close
    this->pairing_failed_(bat, "BLE disabled");
  }
  for (auto *bat : this->batteries_) {
    if (bat->link_ == LinkState::UP) {
#ifdef USE_BINARY_SENSOR
      if (bat->connected_bs_ != nullptr)
        bat->connected_bs_->publish_state(false);
#endif
    }
    if (bat->running_)
      this->set_running_(bat, false, "BLE disabled");
    bat->link_ = LinkState::IDLE;
    bat->state_since_ = millis();
    bat->conn_id_ = UNSET_CONN_ID;
    bat->link_for_pairing_ = false;
    bat->pairing_ = false;
  }
  this->gattc_if_ = ESP_GATT_IF_NONE;
  this->gatts_if_ = ESP_GATT_IF_NONE;
  this->gattc_registering_ = false;
  this->gatts_registering_ = false;
  this->gatts_failed_ = false;
  this->server_ready_ = false;
  this->service_handle_ = 0;
  this->chars_added_ = 0;
  for (auto &h : this->char_handles_)
    h = 0;
  this->security_configured_ = false;
  this->update_client_state_();
}

// ---------------------------------------------------------------------------------------------
// Helpers

FestoolBattery *FestoolASI::find_by_address_(uint64_t address) const {
  if (address == 0)
    return nullptr;
  for (auto *bat : this->batteries_) {
    if (bat->address_ == address)
      return bat;
  }
  return nullptr;
}

FestoolBattery *FestoolASI::find_by_bda_(const uint8_t *bda) const {
  for (auto *bat : this->batteries_) {
    if (bat->address_ != 0 && memcmp(bat->bda_, bda, sizeof(esp_bd_addr_t)) == 0)
      return bat;
  }
  return nullptr;
}

FestoolBattery *FestoolASI::find_by_conn_id_(uint16_t conn_id) const {
  for (auto *bat : this->batteries_) {
    if (bat->conn_id_ != UNSET_CONN_ID && bat->conn_id_ == conn_id && bat->link_ != LinkState::IDLE)
      return bat;
  }
  return nullptr;
}

bool FestoolASI::is_bonded_(const esp_bd_addr_t bda) {
  int num = esp_ble_get_bond_device_num();
  if (num <= 0)
    return false;
  auto list = std::make_unique<esp_ble_bond_dev_t[]>(num);
  if (esp_ble_get_bond_device_list(&num, list.get()) != ESP_OK)
    return false;
  for (int i = 0; i < num; i++) {
    if (memcmp(list[i].bd_addr, bda, sizeof(esp_bd_addr_t)) == 0)
      return true;
  }
  return false;
}

}  // namespace esphome::festool_asi

#endif  // USE_ESP32
