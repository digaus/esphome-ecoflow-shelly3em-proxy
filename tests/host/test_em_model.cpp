// Host-side tests for ef_pro3em_meter/em_model. Build + run: see the plan's V1.
#include "em_model.h"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

using namespace esphome::ef_pro3em_meter;

static int g_fail = 0;
#define CHECK_EQ(actual, expected)                                                              \
  do {                                                                                          \
    auto _a = (actual);                                                                         \
    auto _e = (expected);                                                                       \
    if (!(_a == _e)) {                                                                          \
      std::printf("FAIL %s:%d\n  expected: %s\n  actual:   %s\n", __FILE__, __LINE__,          \
                  std::string(_e).c_str(), std::string(_a).c_str());                           \
      g_fail++;                                                                                 \
    }                                                                                           \
  } while (0)
#define CHECK(cond)                                                                             \
  do {                                                                                          \
    if (!(cond)) {                                                                              \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                               \
      g_fail++;                                                                                 \
    }                                                                                           \
  } while (0)

// Top-level keys of a flat-or-nested JSON object, in order (test helper only).
static std::vector<std::string> top_keys(const std::string &j) {
  std::vector<std::string> keys;
  int depth = 0;
  bool expect_key = false;
  for (size_t i = 0; i < j.size(); i++) {
    char c = j[i];
    if (c == '"') {
      size_t e = j.find('"', i + 1);
      if (depth == 1 && expect_key)
        keys.push_back(j.substr(i + 1, e - i - 1));
      expect_key = false;
      i = e;
    } else if (c == '{' || c == '[') {
      depth++;
      expect_key = (c == '{' && depth == 1);
    } else if (c == '}' || c == ']') {
      depth--;
    } else if (c == ',' && depth == 1) {
      expect_key = true;
    }
  }
  return keys;
}
static std::string join(const std::vector<std::string> &v) {
  std::string s;
  for (const auto &k : v)
    s += (s.empty() ? "" : ",") + k;
  return s;
}
// Raw value text of a top-level numeric/null key (test helper only).
static std::string val(const std::string &j, const std::string &key) {
  size_t p = j.find("\"" + key + "\":");
  if (p == std::string::npos)
    return "<none>";
  p += key.size() + 3;
  size_t e = j.find_first_of(",}", p);
  return j.substr(p, e - p);
}

int main() {
  const DeriveOpts opts;  // 230 V, 50 Hz

  // derive_phase_full_inputs: capture phase a (-78.2 W, 226.2 V, 0.399 A, pf 0.84),
  // pf given negative -> unsigned
  {
    PhaseIn in;
    in.power = -78.2f;
    in.voltage = 226.2f;
    in.current = 0.399f;
    in.pf = -0.84f;
    in.freq = 49.9f;
    PhaseOut o = derive_phase(in, opts);
    CHECK_EQ(fmt_num(o.act_power, 1), std::string("-78.2"));
    CHECK_EQ(fmt_num(o.voltage, 1), std::string("226.2"));
    CHECK_EQ(fmt_num(o.current, 3), std::string("0.399"));
    CHECK_EQ(fmt_num(o.aprt_power, 1), std::string("90.3"));  // 226.2 * 0.399 = 90.25
    CHECK_EQ(fmt_num(o.pf, 2), std::string("0.84"));
    CHECK_EQ(fmt_num(o.freq, 1), std::string("49.9"));
  }
  // derive_phase_power_only_nominal: 460 W at nominal 230 V -> 2.000 A, 460.0 VA, pf 1.00, 50.0 Hz
  {
    PhaseIn in;
    in.power = 460.0f;
    PhaseOut o = derive_phase(in, opts);
    CHECK_EQ(fmt_num(o.voltage, 1), std::string("230.0"));
    CHECK_EQ(fmt_num(o.current, 3), std::string("2.000"));
    CHECK_EQ(fmt_num(o.aprt_power, 1), std::string("460.0"));
    CHECK_EQ(fmt_num(o.pf, 2), std::string("1.00"));
    CHECK_EQ(fmt_num(o.freq, 1), std::string("50.0"));
  }
  // derive_phase_power_voltage_only: export -200 W at 250 V -> 0.800 A, 200.0 VA, pf 1.00, sign kept
  {
    PhaseIn in;
    in.power = -200.0f;
    in.voltage = 250.0f;
    PhaseOut o = derive_phase(in, opts);
    CHECK_EQ(fmt_num(o.act_power, 1), std::string("-200.0"));
    CHECK_EQ(fmt_num(o.current, 3), std::string("0.800"));
    CHECK_EQ(fmt_num(o.aprt_power, 1), std::string("200.0"));
    CHECK_EQ(fmt_num(o.pf, 2), std::string("1.00"));
  }
  // derive_phase_pf_clamped: given |pf| > 1 -> 1; derived |P| > V*I -> 1
  {
    PhaseIn in;
    in.power = 100.0f;
    in.pf = -1.3f;
    CHECK_EQ(fmt_num(derive_phase(in, opts).pf, 2), std::string("1.00"));
    PhaseIn in2;
    in2.power = 300.0f;
    in2.voltage = 230.0f;
    in2.current = 1.0f;  // aprt 230 < |P| 300
    CHECK_EQ(fmt_num(derive_phase(in2, opts).pf, 2), std::string("1.00"));
  }
  // derive_phase_zero_power_pf_zero: 0 W -> 0 A, 0 VA, pf 0
  {
    PhaseIn in;
    in.power = 0.0f;
    PhaseOut o = derive_phase(in, opts);
    CHECK_EQ(fmt_num(o.current, 3), std::string("0.000"));
    CHECK_EQ(fmt_num(o.aprt_power, 1), std::string("0.0"));
    CHECK_EQ(fmt_num(o.pf, 2), std::string("0.00"));
  }
  // derive_phase_nan_power_is_zero
  {
    PhaseIn in;  // power NAN
    PhaseOut o = derive_phase(in, opts);
    CHECK_EQ(fmt_num(o.act_power, 1), std::string("0.0"));
    CHECK_EQ(fmt_num(o.pf, 2), std::string("0.00"));
  }
  // derive_phase_nonpositive_voltage_freq_nominal: 0 V / 0 Hz and -5 V / -1 Hz count as missing
  // -> 460 W at nominal 230 V: 2.000 A, 460.0 VA, pf 1.00, 50.0 Hz (same as power-only)
  {
    PhaseIn in;
    in.power = 460.0f;
    in.voltage = 0.0f;
    in.freq = 0.0f;
    PhaseOut o = derive_phase(in, opts);
    CHECK_EQ(fmt_num(o.voltage, 1), std::string("230.0"));
    CHECK_EQ(fmt_num(o.current, 3), std::string("2.000"));
    CHECK_EQ(fmt_num(o.aprt_power, 1), std::string("460.0"));
    CHECK_EQ(fmt_num(o.pf, 2), std::string("1.00"));
    CHECK_EQ(fmt_num(o.freq, 1), std::string("50.0"));
    PhaseIn in2;
    in2.power = 460.0f;
    in2.voltage = -5.0f;
    in2.freq = -1.0f;
    PhaseOut o2 = derive_phase(in2, opts);
    CHECK_EQ(fmt_num(o2.voltage, 1), std::string("230.0"));
    CHECK_EQ(fmt_num(o2.aprt_power, 1), std::string("460.0"));
    CHECK_EQ(fmt_num(o2.freq, 1), std::string("50.0"));
  }
  // derive_em_totals_sum: capture powers -78.2 / -75.9 / -73.6 -> "-227.700"
  {
    SampleIn s;
    s.ph[0].power = -78.2f;
    s.ph[1].power = -75.9f;
    s.ph[2].power = -73.6f;
    EmOut e = derive_em(s, opts);
    CHECK_EQ(fmt_num(e.total_act_power, 3), std::string("-227.700"));
    CHECK_EQ(fmt_num(e.total_aprt_power, 3), std::string("227.700"));
    CHECK_EQ(fmt_num(e.total_current, 3), std::string("0.990"));  // 227.7 / 230
  }
  // em_status_json_24_keys_order (capture order)
  {
    SampleIn s;
    s.ph[0].power = 500.0f;
    std::string j = em_status_json(derive_em(s, opts));
    CHECK_EQ(join(top_keys(j)),
             std::string("id,a_current,a_voltage,a_act_power,a_aprt_power,a_pf,a_freq,"
                         "b_current,b_voltage,b_act_power,b_aprt_power,b_pf,b_freq,"
                         "c_current,c_voltage,c_act_power,c_aprt_power,c_pf,c_freq,"
                         "n_current,total_current,total_act_power,total_aprt_power,user_calibrated_phase"));
    CHECK(top_keys(j).size() == 24);
  }
  // em_status_json_n_current_null_and_calib_empty + decimals
  {
    SampleIn s;
    s.ph[0].power = 500.0f;
    s.ph[0].voltage = 231.0f;
    s.ph[1].power = -200.0f;
    s.ph[2].power = 0.0f;
    std::string j = em_status_json(derive_em(s, opts));
    CHECK_EQ(val(j, "n_current"), std::string("null"));
    CHECK(j.find("\"user_calibrated_phase\":[]}") != std::string::npos);
    CHECK_EQ(val(j, "id"), std::string("0"));
    CHECK_EQ(val(j, "a_act_power"), std::string("500.0"));
    CHECK_EQ(val(j, "a_voltage"), std::string("231.0"));
    CHECK_EQ(val(j, "a_current"), std::string("2.165"));  // 500 / 231
    CHECK_EQ(val(j, "a_pf"), std::string("1.00"));
    CHECK_EQ(val(j, "b_act_power"), std::string("-200.0"));
    CHECK_EQ(val(j, "c_pf"), std::string("0.00"));
    CHECK_EQ(val(j, "c_freq"), std::string("50.0"));
    CHECK_EQ(val(j, "total_act_power"), std::string("300.000"));
  }
  // fmt_num: NaN/inf -> null, negative zero -> no sign
  {
    CHECK_EQ(fmt_num(NAN, 1), std::string("null"));
    CHECK_EQ(fmt_num(INFINITY, 2), std::string("null"));
    CHECK_EQ(fmt_num(-0.04, 1), std::string("0.0"));
    CHECK_EQ(fmt_num(-0.0, 3), std::string("0.000"));
    CHECK_EQ(fmt_num(-0.05, 1), std::string("-0.1"));
    CHECK_EQ(fmt_num(1972008.21, 2), std::string("1972008.21"));
  }
  // derive_emdata_requires_act: any phase without act -> invalid
  {
    SampleIn s;
    s.en[0].act = 1.0;
    s.en[1].act = 2.0;
    CHECK(!derive_emdata(s).valid);
  }
  // derive_emdata_missing_ret_zero + totals
  {
    SampleIn s;
    s.en[0].act = 3245.98;
    s.en[0].act_ret = 1972008.21;
    s.en[1].act = 7186.87;
    s.en[2].act = 3507.57;
    s.en[2].act_ret = 1985794.65;
    EmDataOut d = derive_emdata(s);
    CHECK(d.valid);
    CHECK_EQ(fmt_num(d.ret[1], 2), std::string("0.00"));
    CHECK_EQ(fmt_num(d.total_act, 2), std::string("13940.42"));
    CHECK_EQ(fmt_num(d.total_act_ret, 2), std::string("3957802.86"));
  }
  // emdata_status_json_9_keys (capture order)
  {
    SampleIn s;
    for (auto &e : s.en) {
      e.act = 1000.0;
      e.act_ret = 500.0;
    }
    std::string j = emdata_status_json(derive_emdata(s));
    CHECK_EQ(join(top_keys(j)),
             std::string("id,a_total_act_energy,a_total_act_ret_energy,b_total_act_energy,b_total_act_ret_energy,"
                         "c_total_act_energy,c_total_act_ret_energy,total_act,total_act_ret"));
    CHECK_EQ(val(j, "total_act"), std::string("3000.00"));
    CHECK_EQ(val(j, "total_act_ret"), std::string("1500.00"));
  }
  // stale_zero_keeps_voltage_freq
  {
    SampleIn s;
    s.ph[0].power = 500.0f;
    s.ph[0].voltage = 231.0f;
    s.ph[0].freq = 49.9f;
    EmOut z = stale_zero(derive_em(s, opts), opts);
    CHECK_EQ(fmt_num(z.ph[0].voltage, 1), std::string("231.0"));
    CHECK_EQ(fmt_num(z.ph[0].freq, 1), std::string("49.9"));
    CHECK_EQ(fmt_num(z.ph[0].act_power, 1), std::string("0.0"));
    CHECK_EQ(fmt_num(z.ph[0].current, 3), std::string("0.000"));
    CHECK_EQ(fmt_num(z.ph[0].pf, 2), std::string("0.00"));
    CHECK_EQ(fmt_num(z.total_act_power, 3), std::string("0.000"));
    // no data yet (all-zero EmOut) -> nominal voltage / frequency
    EmOut n = stale_zero(EmOut{}, opts);
    CHECK_EQ(fmt_num(n.ph[2].voltage, 1), std::string("230.0"));
    CHECK_EQ(fmt_num(n.ph[2].freq, 1), std::string("50.0"));
  }

  // stale_zero_nan_voltage_in_last -> nominal
  {
    EmOut last;
    last.ph[1].voltage = NAN;
    last.ph[1].freq = INFINITY;
    EmOut z = stale_zero(last, opts);
    CHECK_EQ(fmt_num(z.ph[1].voltage, 1), std::string("230.0"));
    CHECK_EQ(fmt_num(z.ph[1].freq, 1), std::string("50.0"));
  }

  // derive_phase_infinite_inputs: +-inf behaves like NaN (power 0 W, voltage/freq nominal,
  // current/pf derived)
  {
    PhaseIn in;
    in.power = INFINITY;
    PhaseOut o = derive_phase(in, opts);
    CHECK_EQ(fmt_num(o.act_power, 1), std::string("0.0"));
    CHECK_EQ(fmt_num(o.pf, 2), std::string("0.00"));
    in.power = -INFINITY;
    CHECK_EQ(fmt_num(derive_phase(in, opts).act_power, 1), std::string("0.0"));
    PhaseIn in2;
    in2.power = 460.0f;
    in2.voltage = INFINITY;
    in2.current = -INFINITY;
    in2.pf = INFINITY;
    in2.freq = -INFINITY;
    PhaseOut o2 = derive_phase(in2, opts);
    CHECK_EQ(fmt_num(o2.voltage, 1), std::string("230.0"));
    CHECK_EQ(fmt_num(o2.current, 3), std::string("2.000"));
    CHECK_EQ(fmt_num(o2.aprt_power, 1), std::string("460.0"));
    CHECK_EQ(fmt_num(o2.pf, 2), std::string("1.00"));
    CHECK_EQ(fmt_num(o2.freq, 1), std::string("50.0"));
    in2.voltage = -INFINITY;
    in2.current = INFINITY;
    in2.pf = -INFINITY;
    in2.freq = INFINITY;
    PhaseOut o3 = derive_phase(in2, opts);
    CHECK_EQ(fmt_num(o3.voltage, 1), std::string("230.0"));
    CHECK_EQ(fmt_num(o3.current, 3), std::string("2.000"));
    CHECK_EQ(fmt_num(o3.pf, 2), std::string("1.00"));
    CHECK_EQ(fmt_num(o3.freq, 1), std::string("50.0"));
  }

  // fmt_num_truncation_is_null: a value whose text does not fit the buffer is null, never a
  // silently cut number; the float range still fits
  {
    CHECK_EQ(fmt_num(1e60, 2), std::string("null"));
    CHECK_EQ(fmt_num(-1e60, 2), std::string("null"));
    CHECK(fmt_num(3.4e38, 3) != "null");
    CHECK(fmt_num(-3.4e38, 3) != "null");
    CHECK(fmt_num(-3.4e38, 3).size() == 44);
  }

  // --- PLAN_B5: em_quantize() agrees with fmt_num(): equal text <=> equal quantized value ---
  {
    auto agree = [](float a, float b, int d) {
      return (fmt_num(a, d) == fmt_num(b, d)) == (em_quantize(a, d) == em_quantize(b, d));
    };
    static const float SEEDS[] = {0.0f,   0.05f,   0.125f,  0.25f,   0.0625f, 1.0f,     230.0f,
                                  229.95f, -0.04f, -0.05f,  49.95f,  1234.5f, -800.0f,  0.333f,
                                  2.675f, 1e6f,    -0.0625f, 0.0005f, -0.0005f, 123456.7f};
    int bad = 0;
    for (int d = 1; d <= 3; d++) {
      for (float s : SEEDS) {
        float a = std::nextafterf(s, -INFINITY);
        for (int k = 0; k < 4000; k++) {  // walks across the seed (ties included) ulp by ulp
          const float b = std::nextafterf(a, INFINITY);
          if (!agree(a, b, d))
            bad++;
          a = b;
        }
      }
    }
    uint32_t x = 12345;  // deterministic LCG: random pairs over many magnitudes
    for (long i = 0; i < 200000; i++) {
      x = x * 1664525u + 1013904223u;
      const float a = static_cast<float>(static_cast<int32_t>(x)) / static_cast<float>(1u << ((x >> 27) % 24));
      x = x * 1664525u + 1013904223u;
      const float b =
          a + static_cast<float>(static_cast<int>(x % 2001) - 1000) * 1e-4f * (1.0f + std::fabs(a) * 1e-3f);
      if (!agree(a, b, 1 + static_cast<int>((x >> 30) % 3)))
        bad++;
    }
    CHECK(bad == 0);
    CHECK(fmt_num(0.125, 2) == "0.12");  // tie: half to even on the exact binary value ...
    CHECK(em_quantize(0.125, 2) == 12.0);  // ... and em_quantize() does the same
    CHECK(em_quantize(-0.04, 1) == em_quantize(0.0, 1));  // fmt_num prints "0.0" for both
    CHECK(std::isnan(em_quantize(NAN, 1)));
    CHECK(std::isnan(em_quantize(INFINITY, 3)));
  }

  // --- PLAN_B5: em_fingerprint() follows the em:0 JSON ---
  {
    SampleIn s;
    s.ph[0].power = 500.0f;
    s.ph[0].voltage = 231.0f;
    s.ph[1].power = -200.0f;
    s.ph[2].power = 0.0f;
    const EmOut base = derive_em(s, DeriveOpts{});
    CHECK(em_fingerprint(base) == em_fingerprint(base));
    // below the printed resolution: same JSON, same fingerprint
    EmOut n = base;
    n.ph[0].voltage += 0.01f;
    CHECK(em_notify_json(n) == em_notify_json(base));
    CHECK(em_fingerprint(n) == em_fingerprint(base));
    // each of the 21 numeric values moved by two units of its last printed decimal:
    // both JSON forms (22-key MQTT, 24-key LAN) and the fingerprint change
    auto field = [](EmOut &e, int i) -> float & {
      if (i < 18) {
        PhaseOut &p = e.ph[i / 6];
        switch (i % 6) {
          case 0: return p.act_power;
          case 1: return p.aprt_power;
          case 2: return p.current;
          case 3: return p.freq;
          case 4: return p.pf;
          default: return p.voltage;
        }
      }
      if (i == 18)
        return e.total_act_power;
      if (i == 19)
        return e.total_aprt_power;
      return e.total_current;
    };
    static const float STEP[6] = {0.2f, 0.2f, 0.002f, 0.2f, 0.02f, 0.2f};  // act, aprt, current, freq, pf, voltage
    for (int i = 0; i < 21; i++) {
      EmOut c = base;
      field(c, i) += (i < 18) ? STEP[i % 6] : 0.002f;
      CHECK(em_notify_json(c) != em_notify_json(base));
      CHECK(em_status_json(c) != em_status_json(base));
      CHECK(em_fingerprint(c) != em_fingerprint(base));
    }
    // stale view (on_stale zero) differs from the live values
    CHECK(em_fingerprint(stale_zero(base, DeriveOpts{})) != em_fingerprint(base));
    // every non-finite value prints "null": one fingerprint
    EmOut a = base, b = base;
    a.ph[1].voltage = NAN;
    b.ph[1].voltage = INFINITY;
    CHECK(em_fingerprint(a) == em_fingerprint(b));
    // -0 and 0 print the same
    a = base;
    b = base;
    a.ph[2].act_power = -0.0f;
    b.ph[2].act_power = 0.0f;
    CHECK(em_fingerprint(a) == em_fingerprint(b));
  }

  if (g_fail == 0)
    std::printf("ALL TESTS PASSED\n");
  return g_fail == 0 ? 0 : 1;
}
