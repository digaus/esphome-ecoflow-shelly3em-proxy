// Host-side tests for ef_pro3em_meter/minute_agg. Build + run: see PLAN_B4 V1.
#include "minute_agg.h"
#include "mqtt_proto.h"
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

  if (g_fail == 0)
    std::printf("ALL TESTS PASSED\n");
  return g_fail == 0 ? 0 : 1;
}
