#pragma once

#include "esphome/core/defines.h"

#if defined(USE_ESP32) && defined(USE_BUTTON)

#include "esphome/components/button/button.h"
#include "esphome/core/helpers.h"
#include "festool_asi.h"

namespace esphome::festool_asi {

class StartPairingButton : public button::Button, public Parented<FestoolASI> {
 protected:
  void press_action() override { this->parent_->start_pairing(); }
};

class ForgetBatteriesButton : public button::Button, public Parented<FestoolASI> {
 protected:
  void press_action() override { this->parent_->forget_batteries(); }
};

class ForgetBatteryButton : public button::Button, public Parented<FestoolASI> {
 public:
  void set_battery(FestoolBattery *battery) { this->battery_ = battery; }

 protected:
  void press_action() override { this->parent_->forget_battery(this->battery_); }
  FestoolBattery *battery_{nullptr};
};

}  // namespace esphome::festool_asi

#endif
