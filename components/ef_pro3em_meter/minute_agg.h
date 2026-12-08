#pragma once
// Framework-free 1-minute aggregate for the MQTT NotifyEvent "emdata:0" "data"
// record (PLAN_B4). Record layout derived from the capture (51 values: 16 per
// phase a, b, c, then 3 neutral-current values); field names follow the Shelly
// EMData record order (conjecture, values fit the captured magnitudes):
//   per phase: total_act, fund_act, total_act_ret, fund_act_ret, lag_react, lead_react
//              [Wh, 4 dp], max_act_power, min_act_power, max_aprt_power, min_aprt_power
//              [W, 1 dp], max_voltage, min_voltage, avg_voltage [V, 3 dp],
//              max_current, min_current, avg_current [A, 3 dp]
//   neutral:   max, min, avg current [A, 3 dp]
// We have no harmonics, reactive energy or neutral current: fund_* = total_*,
// react = 0, neutral = 0 (conjecture: acceptable to the cloud).
// Known limitations (PLAN_B4 L1/L2): a window without samples yields no record
// (values_json() == false); without counters the energy is integrated with the
// left-rectangle rule, so the pre-gap power is held across a gap between samples.
// Window boundary: reset() keeps the last sample, and the first add() of the new
// window integrates from it if the gap is <= 60 s (else that interval is skipped), so
// the boundary interval counts in the new window and no energy is lost between windows.
// Non-finite fields (NaN/inf) in a sample are skipped: they enter neither min/max/avg
// nor the integration (the previous finite power is held). A field without any finite
// value in the window is written as null.
// No ESPHome / ESP-IDF includes: compiled on the host by tests/host/test_minute_agg.cpp.
#include "em_model.h"

#include <cstdint>
#include <string>

namespace esphome::ef_pro3em_meter {

class MinuteAggregator {
 public:
  // Start a new window. `energy` = counters at the window start (valid=false: none).
  void reset(const EmDataOut &energy);
  // One accepted sample at monotonic time now_ms (main loop, from the meter's
  // on-sample callback). Energy is integrated from power as a fallback; non-finite
  // fields are skipped (see above).
  void add(const EmOut &e, uint32_t now_ms);
  size_t samples() const { return this->n_; }
  // The record's "values" array: "[[v0,...,v50]]". Energy per phase from the
  // counter delta (start/end both valid, negative deltas -> 0), else from the
  // integrated power. false if the window has no sample.
  bool values_json(const EmDataOut &energy_end, std::string *out) const;

 protected:
  struct Ph {
    float pmax, pmin, smax, smin, vmax, vmin, imax, imin;  // NaN = no finite value yet
    double vsum, isum, imp_wh, exp_wh;
    uint32_t nv, ni;  // finite voltage / current values in vsum / isum
  };
  Ph ph_[3]{};
  size_t n_{0};
  // Last sample (kept across reset() for the boundary interval).
  bool has_prev_{false};
  uint32_t last_ms_{0};
  float last_p_[3]{};
  EmDataOut start_{};
};

// One element of NotifyEvent "events": {"component":"emdata:0","id":0,"event":"data",
// "ts":<minute>.00,"data":{"ts": <minute>,"period": 60,"values":<values>}}
// (spaces after "ts": / "period": exactly as captured 15:11:00.663).
std::string emdata_data_event_json(int64_t minute_start_unix, const std::string &values);

}  // namespace esphome::ef_pro3em_meter
