#include "em_model.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace esphome::ef_pro3em_meter {

PhaseOut derive_phase(const PhaseIn &in, const DeriveOpts &o) {
  PhaseOut out;
  const float p = std::isfinite(in.power) ? in.power : 0.0f;
  const float abs_p = std::fabs(p);
  out.act_power = p;
  // Non-finite or <= 0 counts as missing (same rule as stale_zero()).
  out.voltage = (std::isfinite(in.voltage) && in.voltage > 0.0f) ? in.voltage : o.nominal_voltage;
  if (std::isfinite(in.current))
    out.current = std::fabs(in.current);
  else
    out.current = out.voltage > 0.0f ? abs_p / out.voltage : 0.0f;
  out.aprt_power = out.voltage * out.current;
  if (std::isfinite(in.pf))
    out.pf = std::min(1.0f, std::fabs(in.pf));
  else
    out.pf = out.aprt_power > 0.0f ? std::min(1.0f, abs_p / out.aprt_power) : 0.0f;
  out.freq = (std::isfinite(in.freq) && in.freq > 0.0f) ? in.freq : o.frequency;
  return out;
}

EmOut derive_em(const SampleIn &in, const DeriveOpts &o) {
  EmOut e;
  for (int i = 0; i < 3; i++) {
    e.ph[i] = derive_phase(in.ph[i], o);
    e.total_act_power += e.ph[i].act_power;
    e.total_aprt_power += e.ph[i].aprt_power;
    e.total_current += e.ph[i].current;
  }
  return e;
}

EmDataOut derive_emdata(const SampleIn &in) {
  EmDataOut d;
  for (int i = 0; i < 3; i++) {
    if (!std::isfinite(in.en[i].act))
      return EmDataOut{};
    d.act[i] = in.en[i].act;
    d.ret[i] = std::isfinite(in.en[i].act_ret) ? in.en[i].act_ret : 0.0;
    d.total_act += d.act[i];
    d.total_act_ret += d.ret[i];
  }
  d.valid = true;
  return d;
}

EmOut stale_zero(const EmOut &last, const DeriveOpts &o) {
  EmOut e;
  for (int i = 0; i < 3; i++) {
    const PhaseOut &l = last.ph[i];
    e.ph[i].voltage = (std::isfinite(l.voltage) && l.voltage > 0.0f) ? l.voltage : o.nominal_voltage;
    e.ph[i].freq = (std::isfinite(l.freq) && l.freq > 0.0f) ? l.freq : o.frequency;
  }
  return e;
}

std::string fmt_num(double v, int decimals) {
  if (!std::isfinite(v))
    return "null";
  char buf[48];
  const int n = std::snprintf(buf, sizeof(buf), "%.*f", decimals, v);
  if (n < 0 || n >= (int) sizeof(buf))
    return "null";  // would be truncated -> a wrong number; out of any physical range anyway
  std::string s = buf;
  if (s[0] == '-' && s.find_first_not_of("-0.") == std::string::npos)
    s.erase(0, 1);  // "-0.0" -> "0.0"
  return s;
}

std::string em_status_json(const EmOut &e) {
  static const char *const P[3] = {"a", "b", "c"};
  std::string s = "{\"id\":0";
  for (int i = 0; i < 3; i++) {
    const PhaseOut &p = e.ph[i];
    const std::string x = std::string(",\"") + P[i] + "_";
    s += x + "current\":" + fmt_num(p.current, 3);
    s += x + "voltage\":" + fmt_num(p.voltage, 1);
    s += x + "act_power\":" + fmt_num(p.act_power, 1);
    s += x + "aprt_power\":" + fmt_num(p.aprt_power, 1);
    s += x + "pf\":" + fmt_num(p.pf, 2);
    s += x + "freq\":" + fmt_num(p.freq, 1);
  }
  s += ",\"n_current\":null";
  s += ",\"total_current\":" + fmt_num(e.total_current, 3);
  s += ",\"total_act_power\":" + fmt_num(e.total_act_power, 3);
  s += ",\"total_aprt_power\":" + fmt_num(e.total_aprt_power, 3);
  s += ",\"user_calibrated_phase\":[]}";
  return s;
}

std::string emdata_status_json(const EmDataOut &d) {
  static const char *const P[3] = {"a", "b", "c"};
  std::string s = "{\"id\":0";
  for (int i = 0; i < 3; i++) {
    s += std::string(",\"") + P[i] + "_total_act_energy\":" + fmt_num(d.act[i], 2);
    s += std::string(",\"") + P[i] + "_total_act_ret_energy\":" + fmt_num(d.ret[i], 2);
  }
  s += ",\"total_act\":" + fmt_num(d.total_act, 2);
  s += ",\"total_act_ret\":" + fmt_num(d.total_act_ret, 2) + "}";
  return s;
}

// Appends ,"<ph>_<key>":<value> (append-only, no temporaries besides fmt_num's result).
static void append_kv(std::string &s, char ph, const char *key, double v, int dp) {
  s += ",\"";
  s += ph;
  s += '_';
  s += key;
  s += "\":";
  s += fmt_num(v, dp);
}

std::string em_notify_json(const EmOut &e) {
  static const char P[3] = {'a', 'b', 'c'};
  std::string s;
  s.reserve(640);  // a typical frame body is ~480 B; one allocation on the 1 Hz path
  for (int i = 0; i < 3; i++) {
    const PhaseOut &p = e.ph[i];
    append_kv(s, P[i], "act_power", p.act_power, 1);
    append_kv(s, P[i], "aprt_power", p.aprt_power, 1);
    append_kv(s, P[i], "current", p.current, 3);
    append_kv(s, P[i], "freq", p.freq, 1);
    append_kv(s, P[i], "pf", p.pf, 2);
    append_kv(s, P[i], "voltage", p.voltage, 1);
  }
  s += ",\"n_current\":null";
  s += ",\"total_act_power\":";
  s += fmt_num(e.total_act_power, 3);
  s += ",\"total_aprt_power\":";
  s += fmt_num(e.total_aprt_power, 3);
  s += ",\"total_current\":";
  s += fmt_num(e.total_current, 3);
  s += '}';
  s[0] = '{';  // replace the leading ','
  return s;
}

std::string emdata_notify_json(const EmDataOut &d) {
  static const char P[3] = {'a', 'b', 'c'};
  std::string s;
  s.reserve(320);
  for (int i = 0; i < 3; i++) {
    append_kv(s, P[i], "total_act_energy", d.act[i], 2);
    append_kv(s, P[i], "total_act_ret_energy", d.ret[i], 2);
  }
  s += ",\"total_act\":";
  s += fmt_num(d.total_act, 2);
  s += ",\"total_act_ret\":";
  s += fmt_num(d.total_act_ret, 2);
  s += '}';
  s[0] = '{';
  return s;
}

double em_quantize(double v, int decimals) {
  static const double SCALE[4] = {1.0, 10.0, 100.0, 1000.0};
  if (!std::isfinite(v))
    return NAN;
  const int d = decimals < 0 ? 0 : (decimals > 3 ? 3 : decimals);
  const double q = std::nearbyint(v * SCALE[d]);
  return q == 0.0 ? 0.0 : q;  // -0 -> +0
}

// One FNV-1a step per byte of the quantized value's bit pattern.
static uint32_t fnv_add(uint32_t h, double q) {
  uint64_t bits = 0x7FF8000000000001ull;  // one pattern for every non-finite value ("null")
  if (!std::isnan(q))
    std::memcpy(&bits, &q, sizeof(bits));
  for (int i = 0; i < 8; i++) {
    h ^= static_cast<uint8_t>(bits >> (8 * i));
    h *= 16777619u;
  }
  return h;
}

uint32_t em_fingerprint(const EmOut &e) {
  uint32_t h = 2166136261u;
  for (const PhaseOut &p : e.ph) {  // decimals as in em_notify_json() / em_status_json()
    h = fnv_add(h, em_quantize(p.act_power, 1));
    h = fnv_add(h, em_quantize(p.aprt_power, 1));
    h = fnv_add(h, em_quantize(p.current, 3));
    h = fnv_add(h, em_quantize(p.freq, 1));
    h = fnv_add(h, em_quantize(p.pf, 2));
    h = fnv_add(h, em_quantize(p.voltage, 1));
  }
  h = fnv_add(h, em_quantize(e.total_act_power, 3));
  h = fnv_add(h, em_quantize(e.total_aprt_power, 3));
  h = fnv_add(h, em_quantize(e.total_current, 3));
  return h;
}

}  // namespace esphome::ef_pro3em_meter
