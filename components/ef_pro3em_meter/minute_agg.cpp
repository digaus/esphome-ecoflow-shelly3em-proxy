#include "minute_agg.h"

#include <algorithm>
#include <cmath>

namespace esphome::ef_pro3em_meter {

void MinuteAggregator::reset(const EmDataOut &energy) {
  *this = MinuteAggregator{};
  this->start_ = energy;
}

void MinuteAggregator::add(const EmOut &e, uint32_t now_ms) {
  const double dt_h = this->n_ == 0 ? 0.0 : static_cast<double>(now_ms - this->last_ms_) / 3600000.0;  // wrap-safe
  for (int i = 0; i < 3; i++) {
    const PhaseOut &p = e.ph[i];
    Ph &a = this->ph_[i];
    if (this->n_ == 0) {
      a.pmax = a.pmin = p.act_power;
      a.smax = a.smin = p.aprt_power;
      a.vmax = a.vmin = p.voltage;
      a.imax = a.imin = p.current;
    } else {
      a.pmax = std::max(a.pmax, p.act_power);
      a.pmin = std::min(a.pmin, p.act_power);
      a.smax = std::max(a.smax, p.aprt_power);
      a.smin = std::min(a.smin, p.aprt_power);
      a.vmax = std::max(a.vmax, p.voltage);
      a.vmin = std::min(a.vmin, p.voltage);
      a.imax = std::max(a.imax, p.current);
      a.imin = std::min(a.imin, p.current);
      // previous power held over the interval (left rectangle)
      const double prev = this->last_p_[i];
      if (prev > 0)
        a.imp_wh += prev * dt_h;
      else
        a.exp_wh += -prev * dt_h;
    }
    a.vsum += p.voltage;
    a.isum += p.current;
    this->last_p_[i] = p.act_power;
  }
  this->last_ms_ = now_ms;
  this->n_++;
}

bool MinuteAggregator::values_json(const EmDataOut &end, std::string *out) const {
  if (this->n_ == 0)
    return false;
  const bool counters = this->start_.valid && end.valid;
  std::string s = "[[";
  auto add = [&s](double v, int dp) {
    if (s.size() > 2)
      s += ",";
    s += fmt_num(v, dp);
  };
  for (int i = 0; i < 3; i++) {
    const Ph &a = this->ph_[i];
    const double imp = counters ? std::max(0.0, end.act[i] - this->start_.act[i]) : a.imp_wh;
    const double exp = counters ? std::max(0.0, end.ret[i] - this->start_.ret[i]) : a.exp_wh;
    add(imp, 4);
    add(imp, 4);
    add(exp, 4);
    add(exp, 4);
    add(0, 4);
    add(0, 4);
    add(a.pmax, 1);
    add(a.pmin, 1);
    add(a.smax, 1);
    add(a.smin, 1);
    add(a.vmax, 3);
    add(a.vmin, 3);
    add(a.vsum / this->n_, 3);
    add(a.imax, 3);
    add(a.imin, 3);
    add(a.isum / this->n_, 3);
  }
  add(0, 3);
  add(0, 3);
  add(0, 3);
  *out = s + "]]";
  return true;
}

std::string emdata_data_event_json(int64_t minute_start_unix, const std::string &values) {
  const std::string t = std::to_string(minute_start_unix);
  return "{\"component\":\"emdata:0\",\"id\":0,\"event\":\"data\",\"ts\":" + t + ".00,\"data\":{\"ts\": " + t +
         ",\"period\": 60,\"values\":" + values + "}}";
}

}  // namespace esphome::ef_pro3em_meter
