// Host-side tests for ef_pro3em_meter/minute_agg. Build + run: see PLAN_B4 V1.
#include "minute_agg.h"
#include "mqtt_proto.h"
#include <cmath>
#include <cstdio>
#include <string>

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

static EmOut sample(float pa, float va, float ia, float sa) {
  EmOut e;
  e.ph[0].act_power = pa;
  e.ph[0].voltage = va;
  e.ph[0].current = ia;
  e.ph[0].aprt_power = sa;
  for (int i = 1; i < 3; i++) {
    e.ph[i].voltage = 230.0f;
  }
  return e;
}

// The first value of a record (phase a import energy).
static double first_value(const std::string &v) { return std::stod(v.substr(2)); }
// The n-th (0-based) value of a record.
static std::string nth_value(const std::string &v, size_t n) {
  size_t b = 2;
  for (size_t k = 0; k < n; k++)
    b = v.find(',', b) + 1;
  const size_t e = v.find_first_of(",]", b);
  return v.substr(b, e - b);
}

int main() {
  // --- envelope == captured NotifyEvent (15:11:00.663) for the captured values ---
  {
    const std::string values =
        "[[0.0000,0.0000,0.2173,0.2090,0.0003,0.0044,-77.7,-78.6,92.8,89.5,226.261,225.123,225.994,0.411,0.397,0.402,"
        "0.0000,0.0000,0.2100,0.2032,0.0072,0.0000,-74.8,-76.5,91.2,87.9,226.151,225.760,225.879,0.404,0.390,0.395,"
        "0.0000,0.0000,0.2044,0.1987,0.0004,0.0044,-72.7,-73.9,88.6,85.2,227.169,226.816,226.939,0.390,0.375,0.381,"
        "0.045,0.013,0.016]]";
    CHECK_EQ(notify_event_frame("shelly3em63g3-8cbfea9a1b90", "/shelly/thing/property/post/SM3A8CBFEA9A1B90/events",
                                format_ts(1796652660150LL), "[" + emdata_data_event_json(1796652600, values) + "]"),
             std::string(R"({"src":"shelly3em63g3-8cbfea9a1b90","dst":"/shelly/thing/property/post/SM3A8CBFEA9A1B90/events","method":"NotifyEvent","params":{"ts":1796652660.15,"events":[{"component":"emdata:0","id":0,"event":"data","ts":1796652600.00,"data":{"ts": 1796652600,"period": 60,"values":[[0.0000,0.0000,0.2173,0.2090,0.0003,0.0044,-77.7,-78.6,92.8,89.5,226.261,225.123,225.994,0.411,0.397,0.402,0.0000,0.0000,0.2100,0.2032,0.0072,0.0000,-74.8,-76.5,91.2,87.9,226.151,225.760,225.879,0.404,0.390,0.395,0.0000,0.0000,0.2044,0.1987,0.0004,0.0044,-72.7,-73.9,88.6,85.2,227.169,226.816,226.939,0.390,0.375,0.381,0.045,0.013,0.016]]}}]}})"));
  }
  // --- empty window ---
  {
    MinuteAggregator a;
    a.reset(EmDataOut{});
    std::string v;
    CHECK(!a.values_json(EmDataOut{}, &v));
  }
  // --- integrated energy (no counters), min/max/avg ---
  {
    MinuteAggregator a;
    a.reset(EmDataOut{});
    a.add(sample(-60.0f, 230.0f, 0.3f, 69.0f), 1000);
    a.add(sample(-60.0f, 232.0f, 0.5f, 116.0f), 31000);   // +30 s at -60 W -> +0.5 Wh export
    a.add(sample(120.0f, 228.0f, 0.4f, 91.2f), 61000);    // +30 s at -60 W -> +0.5 Wh export
    CHECK(a.samples() == 3);
    std::string v;
    CHECK(a.values_json(EmDataOut{}, &v));
    CHECK_EQ(v.substr(0, 109), std::string("[[0.0000,0.0000,1.0000,1.0000,0.0000,0.0000,120.0,-60.0,116.0,69.0,232.000,228.000,230.000,0.500,0.300,0.400,"));
    CHECK(v.size() > 4 && v.compare(v.size() - 19, 19, "0.000,0.000,0.000]]") == 0);
    // 51 numbers
    size_t commas = 0;
    for (char c : v)
      commas += c == ',';
    CHECK(commas == 50);
  }
  // --- counter deltas win when both ends are valid; negative delta -> 0 ---
  {
    EmDataOut s0, s1;
    s0.valid = s1.valid = true;
    s0.act[0] = 1000.0; s1.act[0] = 1001.25;
    s0.ret[0] = 500.0;  s1.ret[0] = 499.0;
    MinuteAggregator a;
    a.reset(s0);
    a.add(sample(10.0f, 230.0f, 0.1f, 23.0f), 0);
    std::string v;
    CHECK(a.values_json(s1, &v));
    CHECK_EQ(v.substr(0, 30), std::string("[[1.2500,1.2500,0.0000,0.0000,"));
  }

  // --- window boundary carry (review cycle 1, Blocking 1): constant 600 W, 10 s
  //     sampling, two windows; the sum equals power x elapsed time ---
  {
    MinuteAggregator a;
    a.reset(EmDataOut{});
    uint32_t t = 5000;
    for (int k = 0; k < 6; k++, t += 10000)  // 5 s .. 55 s
      a.add(sample(600.0f, 230.0f, 2.6f, 600.0f), t);
    std::string v1, v2;
    CHECK(a.values_json(EmDataOut{}, &v1));
    a.reset(EmDataOut{});  // :60 boundary
    CHECK(a.samples() == 0);
    for (int k = 0; k < 6; k++, t += 10000)  // 65 s .. 115 s
      a.add(sample(600.0f, 230.0f, 2.6f, 600.0f), t);
    CHECK(a.values_json(EmDataOut{}, &v2));
    // first window: 5..55 s = 50 s; second: 55..115 s = 60 s (boundary interval carried)
    CHECK_EQ(nth_value(v1, 0), std::string("8.3333"));
    CHECK_EQ(nth_value(v2, 0), std::string("10.0000"));
    // elapsed time from the first to the last sample: 110 s at 600 W = 18.3333 Wh
    CHECK(std::fabs(first_value(v1) + first_value(v2) - 600.0 * 110.0 / 3600.0) < 1e-3);
    // reset() cleared the previous window: min/max/avg come from the new window only
    CHECK(a.samples() == 6);
    a.reset(EmDataOut{});
    a.add(sample(100.0f, 240.0f, 1.0f, 240.0f), t);  // gap 10 s, carried power 600 W
    std::string v3;
    CHECK(a.values_json(EmDataOut{}, &v3));
    CHECK_EQ(nth_value(v3, 0), std::string("1.6667"));  // 10 s at 600 W
    CHECK_EQ(nth_value(v3, 6), std::string("100.0"));   // max_act_power of the new window only
    CHECK_EQ(nth_value(v3, 7), std::string("100.0"));
    CHECK_EQ(nth_value(v3, 12), std::string("240.000"));  // avg_voltage
  }
  // --- boundary carry skipped after a gap > 60 s (stale period / reconnect, L1) ---
  {
    MinuteAggregator a;
    a.reset(EmDataOut{});
    a.add(sample(600.0f, 230.0f, 2.6f, 600.0f), 0);
    a.reset(EmDataOut{});
    a.add(sample(600.0f, 230.0f, 2.6f, 600.0f), 60001);  // 60.001 s later: not credited
    a.add(sample(600.0f, 230.0f, 2.6f, 600.0f), 70001);
    std::string v;
    CHECK(a.values_json(EmDataOut{}, &v));
    CHECK_EQ(nth_value(v, 0), std::string("1.6667"));
    a.reset(EmDataOut{});
    a.add(sample(600.0f, 230.0f, 2.6f, 600.0f), 130001);  // exactly 60 s: credited
    CHECK(a.values_json(EmDataOut{}, &v));
    CHECK_EQ(nth_value(v, 0), std::string("10.0000"));
  }
  // --- add() across a millis() wrap ---
  {
    MinuteAggregator a;
    a.reset(EmDataOut{});
    a.add(sample(600.0f, 230.0f, 2.6f, 600.0f), 0xFFFFF000u);
    a.add(sample(600.0f, 230.0f, 2.6f, 600.0f), 0x00000F00u);  // 7936 ms later
    std::string v;
    CHECK(a.values_json(EmDataOut{}, &v));
    CHECK_EQ(nth_value(v, 0), std::string("1.3227"));
  }
  // --- start counters valid, end invalid -> integration fallback ---
  {
    EmDataOut s0;
    s0.valid = true;
    s0.act[0] = 1000.0;
    MinuteAggregator a;
    a.reset(s0);
    a.add(sample(360.0f, 230.0f, 1.6f, 360.0f), 0);
    a.add(sample(360.0f, 230.0f, 1.6f, 360.0f), 10000);  // 10 s at 360 W = 1 Wh
    std::string v;
    CHECK(a.values_json(EmDataOut{}, &v));
    CHECK_EQ(nth_value(v, 0), std::string("1.0000"));
  }
  // --- non-finite fields are skipped (review cycle 1, NB 6) ---
  {
    MinuteAggregator a;
    a.reset(EmDataOut{});
    a.add(sample(NAN, NAN, NAN, INFINITY), 0);       // first sample entirely non-finite
    a.add(sample(360.0f, 230.0f, 1.0f, 400.0f), 10000);  // nothing integrated over 0..10 s (held 0 W)
    a.add(sample(NAN, 232.0f, NAN, NAN), 20000);     // 10 s at 360 W = 1 Wh
    a.add(sample(-360.0f, NAN, 3.0f, 380.0f), 30000);  // 10 s at the held 360 W = 1 Wh
    std::string v;
    CHECK(a.values_json(EmDataOut{}, &v));
    CHECK(v.find("null") == std::string::npos);
    CHECK(v.find("nan") == std::string::npos);
    CHECK_EQ(nth_value(v, 0), std::string("2.0000"));
    CHECK_EQ(nth_value(v, 2), std::string("0.0000"));
    CHECK_EQ(nth_value(v, 6), std::string("360.0"));    // max_act_power
    CHECK_EQ(nth_value(v, 7), std::string("-360.0"));   // min_act_power
    CHECK_EQ(nth_value(v, 8), std::string("400.0"));    // max_aprt_power
    CHECK_EQ(nth_value(v, 9), std::string("380.0"));    // min_aprt_power
    CHECK_EQ(nth_value(v, 12), std::string("231.000"));  // avg over the finite voltages
    CHECK_EQ(nth_value(v, 15), std::string("2.000"));    // avg over the finite currents
    // a field without any finite value in the window is null
    MinuteAggregator b;
    b.reset(EmDataOut{});
    b.add(sample(NAN, 230.0f, 1.0f, 1.0f), 0);
    CHECK(b.values_json(EmDataOut{}, &v));
    CHECK_EQ(nth_value(v, 6), std::string("null"));
    CHECK_EQ(nth_value(v, 0), std::string("0.0000"));
  }

  if (g_fail == 0)
    std::printf("ALL TESTS PASSED\n");
  return g_fail == 0 ? 0 : 1;
}
