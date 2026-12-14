#pragma once

#include "esphome/core/defines.h"

#ifdef USE_ESP32

#include "esphome/core/helpers.h"
#include "festool_ct.h"

#ifdef USE_BUTTON
#include "esphome/components/button/button.h"
#endif

namespace esphome::festool_ct {

#ifdef USE_SWITCH
/// Motor on/off. The state comes from the CT (power 1 = on; 2 "auto" and 3 = off), never optimistic.
class FestoolCTPowerSwitch : public switch_::Switch, public Parented<FestoolCT> {
 protected:
  void write_state(bool state) override { this->parent_->set_power(state); }
};
#endif

#ifdef USE_NUMBER
/// Suction power in percent (20..100). The state comes from the CT.
class FestoolCTSuctionNumber : public number::Number, public Parented<FestoolCT> {
 protected:
  void control(float value) override { this->parent_->set_suction(static_cast<int>(value + 0.5f)); }
};
#endif

#ifdef USE_BUTTON
class FestoolCTIdentifyButton : public button::Button, public Parented<FestoolCT> {
 protected:
  void press_action() override { this->parent_->identify(); }
};

class FestoolCTPairButton : public button::Button, public Parented<FestoolCT> {
 protected:
  void press_action() override { this->parent_->pair(); }
};
#endif

}  // namespace esphome::festool_ct

#endif  // USE_ESP32
