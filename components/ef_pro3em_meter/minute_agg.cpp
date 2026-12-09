#include "minute_agg.h"

#include <algorithm>
#include <cmath>

namespace esphome::ef_pro3em_meter {

void MinuteAggregator::reset(const EmDataOut &energy) {
  // Carry the last sample across the boundary: the interval from the last sample of
  // the closing window to the first sample of the new one is integrated in the new
  // window (shifted by at most one sample period, nothing lost).
  const bool has_prev = this->has_prev_;
  const uint32_t last_ms = this->last_ms_;
  float last_p[3];
  std::copy(this->last_p_, this->last_p_ + 3, last_p);
  *this = MinuteAggregator{};
  this->start_ = energy;
  this->has_prev_ = has_prev;
  this->last_ms_ = last_ms;
  std::copy(last_p, last_p + 3, this->last_p_);
}

// Min/max over the finite values only; NaN in a slot means "no finite value yet".
static void upd_max(float &m, float v) {
  if (std::isfinite(v) && !(m >= v))
    m = v;
}
static void upd_min(float &m, float v) {
  if (std::isfinite(v) && !(m <= v))
    m = v;
}

void MinuteAggregator::add(const EmOut &e, uint32_t now_ms) {
  // Integrate the interval since the previous sample: within the window always, from
  // the carried sample of the previous window only if the gap is <= 60 s (L1: no
  // credit for hours of old power after a stale period or a reconnect).
  const uint32_t gap_ms = now_ms - this->last_ms_;  // wrap-safe
  const bool integrate = this->n_ > 0 || (this->has_prev_ && gap_ms <= 60000);
  const double dt_h = integrate ? static_cast<double>(gap_ms) / 3600000.0 : 0.0;
  if (this->n_ == 0) {
    for (Ph &a : this->ph_)
      a.pmax = a.pmin = a.smax = a.smin = a.vmax = a.vmin = a.imax = a.imin = NAN;
  }
  for (int i = 0; i < 3; i++) {
    const PhaseOut &p = e.ph[i];
    Ph &a = this->ph_[i];
    upd_max(a.pmax, p.act_power);
    upd_min(a.pmin, p.act_power);
    upd_max(a.smax, p.aprt_power);
    upd_min(a.smin, p.aprt_power);
    upd_max(a.vmax, p.voltage);
    upd_min(a.vmin, p.voltage);
    upd_max(a.imax, p.current);
    upd_min(a.imin, p.current);
    // previous power held over the interval (left rectangle)
    if (integrate) {
      const double prev = this->last_p_[i];
      if (prev > 0)
        a.imp_wh += prev * dt_h;
      else
        a.exp_wh += -prev * dt_h;
    }
    if (std::isfinite(p.voltage)) {
      a.vsum += p.voltage;
      a.nv++;
    }
    if (std::isfinite(p.current)) {
      a.isum += p.current;
      a.ni++;
    }
    if (std::isfinite(p.act_power))
      this->last_p_[i] = p.act_power;  // non-finite: keep holding the previous power
  }
  this->last_ms_ = now_ms;
  this->has_prev_ = true;
  this->n_++;
}

bool MinuteAggregator::values_json(const EmDataOut &end, std::string *out) const {
  if (this->n_ == 0)
    return false;
  const bool counters = this->start_.valid && end.valid;
  std::string s;
  s.reserve(16 + 51 * 12);
  s += "[[";
  auto add = [&s](double v, int dp) {
    if (s.size() > 2)
      s += ',';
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
    add(a.nv ? a.vsum / a.nv : NAN, 3);
    add(a.imax, 3);
    add(a.imin, 3);
    add(a.ni ? a.isum / a.ni : NAN, 3);
  }
  add(0, 3);
  add(0, 3);
  add(0, 3);
  s += "]]";
  *out = std::move(s);
  return true;
}

std::string emdata_data_event_json(int64_t minute_start_unix, const std::string &values) {
  const std::string t = std::to_string(minute_start_unix);
  std::string s;
  s.reserve(110 + 2 * t.size() + values.size());
  s += "{\"component\":\"emdata:0\",\"id\":0,\"event\":\"data\",\"ts\":";
  s += t;
  s += ".00,\"data\":{\"ts\": ";
  s += t;
  s += ",\"period\": 60,\"values\":";
  s += values;
  s += "}}";
  return s;
}

}  // namespace esphome::ef_pro3em_meter
