// Host-side tests for ef_pro3em_meter/mqtt_proto + the B4 em_model notify
// builders. Expected strings are copied from docs/research/capture/capture.jsonl.
// Build + run: see PLAN_B4 V1.
#include "em_model.h"
#include "em_cadence.h"
#include "mqtt_proto.h"
#include <algorithm>
#include <cstdint>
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

static PhaseOut ph(float p, float s, float i, float f, float pf, float v) {
  PhaseOut o;
  o.act_power = p;
  o.aprt_power = s;
  o.current = i;
  o.freq = f;
  o.pf = pf;
  o.voltage = v;
  return o;
}

// PLAN_B5: simulates MqttClientLink::em_tick_() with a 16 ms loop. Session up at t0
// (NotifyFullStatus pending, carries the placeholder em:0), first sample at t0 + first_ms,
// values(rel_ms) from then on. Counts the em:0 NotifyStatus frames (not the full status).
// queued(rel_ms), if set, returns false when publish_() could not queue the frame (tx queue
// full); such a frame is not counted and marks the cadence skipped (review cycle 1 NB1).
// The fingerprint is skipped inside the min gap unless the full status is pending (NB2).
struct EmSim {
  int em = 0;
  uint32_t first_rel = 0, min_gap = UINT32_MAX, max_gap = 0;
};
static EmSim sim_em(uint32_t t0, uint32_t dur_ms, uint32_t min_cadence, uint32_t first_ms, EmOut (*values)(uint32_t),
                    bool (*queued)(uint32_t) = nullptr) {
  EmSim r;
  esphome::ef_pro3em_proxy::EmCadence c;
  bool full = true, have_last = false;
  uint32_t last = 0;
  for (uint32_t rel = 0; rel <= dur_ms; rel += 16) {
    const uint32_t now = t0 + rel;  // wraps when t0 is close to UINT32_MAX
    const bool valid = rel >= first_ms;
    uint32_t fp = 0;
    bool due = false;
    if (full || !c.gap_open(now)) {
      const EmOut e = valid ? values(rel) : stale_zero(EmOut{}, DeriveOpts{});
      fp = em_fingerprint(e);
      due = c.due(now, fp, min_cadence);
    }
    const EmAction a = em_action(true, valid, false, full, due);
    const bool ok = a == EmAction::NONE || queued == nullptr || queued(rel);
    if (a != EmAction::NONE && !ok) {
      full = full && a != EmAction::FULL_STATUS;
      c.mark_skipped(now);
    } else if (a == EmAction::FULL_STATUS) {
      full = false;
      c.mark_sent(now, fp);
    } else if (a == EmAction::EM) {
      c.mark_sent(now, fp);
      if (r.em == 0)
        r.first_rel = rel;
      r.em++;
      if (have_last) {
        const uint32_t g = now - last;
        r.min_gap = g < r.min_gap ? g : r.min_gap;
        r.max_gap = g > r.max_gap ? g : r.max_gap;
      }
      have_last = true;
      last = now;
    }
  }
  return r;
}
static EmOut em_const(uint32_t) {
  SampleIn s;
  s.ph[0].power = 500.0f;
  s.ph[1].power = -200.0f;
  s.ph[2].power = 0.0f;
  return derive_em(s, DeriveOpts{});
}
static EmOut em_ramp(uint32_t rel) {  // a new power value every 100 ms
  SampleIn s;
  s.ph[0].power = static_cast<float>(rel / 100);
  s.ph[1].power = 0.0f;
  s.ph[2].power = 0.0f;
  return derive_em(s, DeriveOpts{});
}
static EmOut em_stale_at_30s(uint32_t rel) {
  return rel < 30000 ? em_const(rel) : stale_zero(em_const(rel), DeriveOpts{});
}
static bool queue_full_until_3s(uint32_t rel) { return rel >= 3000; }

int main() {
  const std::string SRC = "shelly3em63g3-8cbfea9a1b90";
  const std::string PFX = "/shelly/thing/property/post/SM3A8CBFEA9A1B90";

  // --- em_notify_json + notify_status_frame == captured NotifyStatus em:0 (15:11:08.185) ---
  {
    EmOut e;
    e.ph[0] = ph(-78.0f, 88.7f, 0.392f, 50.0f, 0.86f, 226.2f);
    e.ph[1] = ph(-75.3f, 86.4f, 0.383f, 50.0f, 0.85f, 226.2f);
    e.ph[2] = ph(-73.0f, 84.3f, 0.372f, 50.0f, 0.84f, 226.5f);
    e.total_act_power = -226.229f;
    e.total_aprt_power = 259.438f;
    e.total_current = 1.146f;
    const Topics t = make_topics(PFX);
    CHECK_EQ(notify_status_frame(SRC, t.events_dst, format_ts(1796652650220LL), "em:0", em_notify_json(e)),
             std::string(R"({"src":"shelly3em63g3-8cbfea9a1b90","dst":"/shelly/thing/property/post/SM3A8CBFEA9A1B90/events","method":"NotifyStatus","params":{"ts":1796652650.22,"em:0":{"a_act_power":-78.0,"a_aprt_power":88.7,"a_current":0.392,"a_freq":50.0,"a_pf":0.86,"a_voltage":226.2,"b_act_power":-75.3,"b_aprt_power":86.4,"b_current":0.383,"b_freq":50.0,"b_pf":0.85,"b_voltage":226.2,"c_act_power":-73.0,"c_aprt_power":84.3,"c_current":0.372,"c_freq":50.0,"c_pf":0.84,"c_voltage":226.5,"n_current":null,"total_act_power":-226.229,"total_aprt_power":259.438,"total_current":1.146}}})"));
  }
  // --- emdata_notify_json == captured NotifyStatus emdata:0 (15:11:00.638) ---
  {
    EmDataOut d;
    d.valid = true;
    d.act[0] = 3245.98; d.ret[0] = 1972008.42;
    d.act[1] = 7186.87; d.ret[1] = 1971302.18;
    d.act[2] = 3507.57; d.ret[2] = 1985794.85;
    d.total_act = 13940.42;
    d.total_act_ret = 5929105.45;
    CHECK_EQ(notify_status_frame(SRC, PFX + "/events", format_ts(1796652660150LL), "emdata:0", emdata_notify_json(d)),
             std::string(R"({"src":"shelly3em63g3-8cbfea9a1b90","dst":"/shelly/thing/property/post/SM3A8CBFEA9A1B90/events","method":"NotifyStatus","params":{"ts":1796652660.15,"emdata:0":{"a_total_act_energy":3245.98,"a_total_act_ret_energy":1972008.42,"b_total_act_energy":7186.87,"b_total_act_ret_energy":1971302.18,"c_total_act_energy":3507.57,"c_total_act_ret_energy":1985794.85,"total_act":13940.42,"total_act_ret":5929105.45}}})"));
  }
  // --- other envelopes ---
  CHECK_EQ(notify_status_frame("d", "p/events", "1796652653.11", "mqtt", "{\"connected\":true}"),
           std::string(R"({"src":"d","dst":"p/events","method":"NotifyStatus","params":{"ts":1796652653.11,"mqtt":{"connected":true}}})"));
  CHECK_EQ(notify_full_status_frame("d", "p/events", "5.00", R"({"ble":{},"mqtt":{"connected":true}})"),
           std::string(R"({"src":"d","dst":"p/events","method":"NotifyFullStatus","params":{"ts":5.00,"ble":{},"mqtt":{"connected":true}}})"));
  CHECK_EQ(notify_full_status_frame("d", "e", "0", "{}"),
           std::string(R"({"src":"d","dst":"e","method":"NotifyFullStatus","params":{"ts":0}})"));
  CHECK_EQ(notify_full_status_frame("d", "e", "0", "garbage"),
           std::string(R"({"src":"d","dst":"e","method":"NotifyFullStatus","params":{"ts":0}})"));
  // malformed / truncated objects never produce invalid JSON: params fall back to {"ts":..}
  for (const char *bad : {R"({"a":1)", R"({"a":"}")", R"({"a":1}})", R"({"a":[1})", "{ x"}) {
    CHECK_EQ(notify_full_status_frame("d", "e", "0", bad),
             std::string(R"({"src":"d","dst":"e","method":"NotifyFullStatus","params":{"ts":0}})"));
  }
  CHECK_EQ(notify_full_status_frame("d", "e", "0", "{\"a\":{\"b\":[1,\"}\"]}} \n"),
           std::string(R"({"src":"d","dst":"e","method":"NotifyFullStatus","params":{"ts":0,"a":{"b":[1,"}"]}}})"));
  CHECK_EQ(notify_event_frame("d", "e", "1.00", "[]"),
           std::string(R"({"src":"d","dst":"e","method":"NotifyEvent","params":{"ts":1.00,"events":[]}})"));
  // --- format_ts ---
  CHECK_EQ(format_ts(-1), std::string("0"));
  CHECK_EQ(format_ts(1796652653005LL), std::string("1796652653.00"));
  CHECK_EQ(format_ts(1796652653999LL), std::string("1796652653.99"));
  // --- topics ---
  {
    const Topics t = make_topics("/p/x");
    CHECK_EQ(t.online, std::string("/p/x/online"));
    CHECK_EQ(t.rpc, std::string("/p/x/rpc"));
    CHECK_EQ(t.events, std::string("/p/x/events/rpc"));
    CHECK_EQ(t.events_dst, std::string("/p/x/events"));
  }
  CHECK_EQ(reply_topic("/shelly/SM3A8CBFEA9A1B90/thing/property/set_reply"),
           std::string("/shelly/SM3A8CBFEA9A1B90/thing/property/set_reply/rpc"));
  CHECK_EQ(reply_topic(""), std::string(""));
  CHECK_EQ(reply_topic(R"(a\"b)"), std::string(""));
  CHECK_EQ(reply_topic("a/+/b"), std::string(""));
  CHECK_EQ(reply_topic("a/#"), std::string(""));
  CHECK_EQ(reply_topic(std::string(253, 'x')), std::string(""));
  CHECK_EQ(reply_topic(std::string(252, 'x')), std::string(252, 'x') + "/rpc");  // exact boundary: 256 B topic
  // --- back-off ladder ---
  CHECK(backoff_ms(0) == 0);
  CHECK(backoff_ms(1) == 5000);
  CHECK(backoff_ms(2) == 10000);
  CHECK(backoff_ms(6) == 160000);
  CHECK(backoff_ms(7) == 300000);
  CHECK(backoff_ms(1000) == 300000);
  // --- back-off reset only after a stable session (D5, Human decision 2026-12-08) ---
  CHECK(MIN_STABLE_SESSION_MS == 60000);
  CHECK(failures_after_disconnect(0, false, 0) == 1);           // first failed attempt
  CHECK(failures_after_disconnect(3, false, 999999) == 4);      // failed attempt: up time ignored
  CHECK(failures_after_disconnect(0, true, 10000) == 1);        // fresh client, up 10 s, drop
  CHECK(failures_after_disconnect(3, true, 10000) == 4);        // up 10 s then drop: ladder continues
  CHECK(backoff_ms(failures_after_disconnect(3, true, 10000)) == 40000);
  CHECK(failures_after_disconnect(3, true, 59999) == 4);        // just below the threshold
  CHECK(failures_after_disconnect(3, true, 60000) == 1);        // exactly 60 s: stable
  CHECK(failures_after_disconnect(6, true, 61000) == 1);        // up 61 s then drop: reset -> 5 s
  CHECK(backoff_ms(failures_after_disconnect(6, true, 61000)) == 5000);
  CHECK(failures_after_disconnect(UINT32_MAX, false, 0) == UINT32_MAX);  // saturates
  {
    // millis() wrap between connect and drop: the caller's uint32_t difference stays correct
    const uint32_t connected_at = 0xFFFFF000u;
    const uint32_t up61 = connected_at + 61000u;  // wrapped
    const uint32_t up10 = connected_at + 10000u;  // wrapped
    CHECK(failures_after_disconnect(5, true, up61 - connected_at) == 1);
    CHECK(failures_after_disconnect(5, true, up10 - connected_at) == 6);
  }

  // --- plan_connection: security contract ---
  {
    MqttConfig c;
    c.enable = true;
    c.server = "mqtt-e.ecoflow.com:8893";
    c.client_id = "SM3AAABBCCDDEEFF";
    c.user = "device-x";
    c.topic_prefix = "/shelly/thing/property/post/SM3AAABBCCDDEEFF";
    c.ssl_ca = "ca.pem";
    c.pass = "secret";
    c.armed = true;
    ConnPlan p = plan_connection(c, true, "ecoflowpro3em-aabbccddeeff");
    CHECK(p.ok);
    CHECK(p.tls == TlsMode::VERIFY_ECOFLOW_CA);
    CHECK_EQ(p.host, std::string("mqtt-e.ecoflow.com"));
    CHECK(p.port == 8893);
    CHECK_EQ(p.client_id, std::string("SM3AAABBCCDDEEFF"));
    CHECK_EQ(p.prefix, std::string("/shelly/thing/property/post/SM3AAABBCCDDEEFF"));
    // a stored pass forces CA verification, whatever ssl_ca and allow_insecure say
    for (const char *ca : {"", "*", "user_ca.pem", "ca.pem"}) {
      c.ssl_ca = ca;
      c.server = "attacker.example:8893";
      p = plan_connection(c, true, "dev");
      CHECK(p.ok);
      CHECK(p.tls == TlsMode::VERIFY_ECOFLOW_CA);
    }
    // without a pass: null -> plain, "*" -> insecure only when allowed
    c.pass.clear();
    c.ssl_ca = "";
    c.server = "192.168.1.241";
    p = plan_connection(c, false, "dev");
    CHECK(p.ok && p.tls == TlsMode::PLAIN && p.port == 1883);
    c.ssl_ca = "*";
    p = plan_connection(c, false, "dev");
    CHECK(p.ok && p.tls == TlsMode::VERIFY_ECOFLOW_CA && p.port == 8883);
    p = plan_connection(c, true, "dev");
    CHECK(p.ok && p.tls == TlsMode::INSECURE);
    // defaults: client_id / topic_prefix fall back to the device id
    c.client_id.clear();
    c.topic_prefix.clear();
    p = plan_connection(c, true, "ecoflowpro3em-aabbccddeeff");
    CHECK_EQ(p.client_id, std::string("ecoflowpro3em-aabbccddeeff"));
    CHECK_EQ(p.prefix, std::string("ecoflowpro3em-aabbccddeeff"));
    // rejects
    c.enable = false;
    CHECK_EQ(plan_connection(c, true, "d").err, std::string("disabled"));
    c.enable = true;
    for (const char *bad : {"", "mqtts://h:8883", "h:", "h:0", "h:65536", "h:12a", ":8883", "fe80::1", "h x:1", "h/p"}) {
      c.server = bad;
      p = plan_connection(c, true, "d");
      CHECK(!p.ok);
      CHECK_EQ(p.err, std::string("invalid server"));
    }
    c.server = "h";
    c.topic_prefix = "a/#";
    CHECK_EQ(plan_connection(c, true, "d").err, std::string("invalid topic_prefix"));
    c.topic_prefix = "a/+/b";
    CHECK_EQ(plan_connection(c, true, "d").err, std::string("invalid topic_prefix"));
    c.topic_prefix = std::string(201, 'p');
    CHECK_EQ(plan_connection(c, true, "d").err, std::string("invalid topic_prefix"));
    c.topic_prefix = std::string(200, 'p');
    CHECK(plan_connection(c, true, "d").ok);
    // empty client_id and empty device id -> no client id
    c.client_id.clear();
    c.topic_prefix = "ok";
    CHECK_EQ(plan_connection(c, true, "").err, std::string("no client_id"));
    c.client_id = "cid";
    // the reason never contains a config value
    c.topic_prefix = "ok";
    c.server = "secret-host:99999";
    CHECK(plan_connection(c, true, "d").err.find("secret") == std::string::npos);
  }
  // --- PLAN_B4 Task 5a: a config that is not armed (stored before B4) never connects ---
  {
    MqttConfig c;
    c.enable = true;
    c.server = "mqtt-e.ecoflow.com:8893";
    c.client_id = "SM3AAABBCCDDEEFF";
    c.pass = "secret";
    c.ssl_ca = "ca.pem";
    CHECK(!c.armed);  // default: fail closed
    ConnPlan p = plan_connection(c, true, "d");
    CHECK(!p.ok);
    CHECK_EQ(p.err, std::string("not armed"));
    CHECK(p.host.empty());  // nothing planned
    c.enable = false;
    CHECK_EQ(plan_connection(c, true, "d").err, std::string("disabled"));  // disabled wins
    c.enable = true;
    c.armed = true;
    CHECK(plan_connection(c, true, "d").ok);
  }

  // --- ChunkAssembler ---
  {
    ChunkAssembler a(16);
    std::string t, p;
    CHECK(a.feed("tp", 2, "hello", 5, 0, 5, &t, &p));
    CHECK_EQ(t, std::string("tp"));
    CHECK_EQ(p, std::string("hello"));
    // two chunks, the second without a topic (as esp-mqtt delivers them)
    CHECK(!a.feed("tp", 2, "abc", 3, 0, 6, &t, &p));
    CHECK(a.feed(nullptr, 0, "def", 3, 3, 6, &t, &p));
    CHECK_EQ(t, std::string("tp"));
    CHECK_EQ(p, std::string("abcdef"));
    // too large -> dropped incl. its tail
    CHECK(!a.feed("tp", 2, "0123456789", 10, 0, 20, &t, &p));
    CHECK(!a.feed(nullptr, 0, "0123456789", 10, 10, 20, &t, &p));
    CHECK(a.dropped() == 1);
    // offset gap -> dropped
    CHECK(!a.feed("tp", 2, "ab", 2, 0, 6, &t, &p));
    CHECK(!a.feed(nullptr, 0, "ef", 2, 4, 6, &t, &p));
    CHECK(a.dropped() == 2);
    // an unfinished message followed by a new one: old dropped, new delivered
    CHECK(!a.feed("tp", 2, "ab", 2, 0, 4, &t, &p));
    CHECK(a.feed("t2", 2, "xy", 2, 0, 2, &t, &p));
    CHECK_EQ(p, std::string("xy"));
    CHECK(a.dropped() == 3);
    // a chunk that overruns the announced total -> dropped
    CHECK(!a.feed("tp", 2, "abc", 3, 0, 5, &t, &p));
    CHECK(!a.feed(nullptr, 0, "def", 3, 3, 5, &t, &p));
    CHECK(a.dropped() == 4);
    // zero-length message -> delivered with an empty payload
    CHECK(a.feed("tz", 2, "", 0, 0, 0, &t, &p));
    CHECK_EQ(t, std::string("tz"));
    CHECK(p.empty());
    CHECK(a.dropped() == 4);
    // exactly max_total -> accepted
    CHECK(a.feed("tm", 2, "0123456789abcdef", 16, 0, 16, &t, &p));
    CHECK_EQ(p, std::string("0123456789abcdef"));
  }
  // --- MQTT_RX_MAX: a PutCode frame with 4096 code chars all escaped to 2 bytes fits ---
  {
    const std::string code(4096, '"');
    std::string esc;
    for (char ch : code) {
      esc += '\\';
      esc += ch;
    }
    const std::string frame = "{\"id\":1,\"src\":\"" + std::string(200, 's') +
                              "\",\"method\":\"Script.PutCode\",\"params\":{\"id\":1,\"code\":\"" + esc +
                              "\",\"append\":false}}";
    CHECK(frame.size() <= MQTT_RX_MAX);
    ChunkAssembler a(MQTT_RX_MAX);
    std::string t, p;
    bool done = false;
    for (size_t off = 0; off < frame.size(); off += 1024) {
      const size_t n = std::min<size_t>(1024, frame.size() - off);
      done = a.feed(off == 0 ? "tp" : nullptr, off == 0 ? 2 : 0, frame.data() + off, n, off, frame.size(), &t, &p);
    }
    CHECK(done);
    CHECK(p == frame);
  }

  // --- PLAN_B5: em_action (BLE quiet, held-back NotifyFullStatus, change-driven em:0) ---
  {
    // no session / rpc_ntf off: nothing, whatever else holds
    CHECK(em_action(false, true, false, true, true) == EmAction::NONE);
    // BLE in use: nothing, also no pending NotifyFullStatus and no due em:0
    CHECK(em_action(true, true, true, true, true) == EmAction::NONE);
    CHECK(em_action(true, true, true, false, true) == EmAction::NONE);
    // pending NotifyFullStatus first, also before the first sample; not gated by the cadence
    CHECK(em_action(true, false, false, true, false) == EmAction::FULL_STATUS);
    CHECK(em_action(true, true, false, true, false) == EmAction::FULL_STATUS);
    // em:0 only with a sample and when the cadence says due
    CHECK(em_action(true, false, false, false, true) == EmAction::NONE);
    CHECK(em_action(true, true, false, false, false) == EmAction::NONE);
    CHECK(em_action(true, true, false, false, true) == EmAction::EM);
  }

  // --- PLAN_B5: link loop simulation (EmCadence + em_fingerprint + em_action, 16 ms loop) ---
  {
    // constant values, min cadence off: exactly one em:0 after the first sample (60 s)
    EmSim r = sim_em(1000, 60000, 0, 200, em_const);
    CHECK(r.em == 1);
    CHECK(r.first_rel >= 1000);  // >= 1 s after the NotifyFullStatus at rel 0
    // constant values, min cadence 5 s: 12 frames, every 5008 ms (first loop pass >= 5000 ms)
    r = sim_em(1000, 60000, 5000, 200, em_const);
    CHECK(r.em == 12);
    CHECK(r.min_gap == 5008 && r.max_gap == 5008);
    // min cadence 1 s = the old fixed 1 Hz stream
    r = sim_em(1000, 60000, 1000, 200, em_const);
    CHECK(r.em >= 58 && r.em <= 60);
    CHECK(r.min_gap >= 1000 && r.max_gap <= 1016);
    // values change every 100 ms: capped by the 1 s minimum gap
    r = sim_em(1000, 60000, 0, 200, em_ramp);
    CHECK(r.em >= 58 && r.em <= 60);
    CHECK(r.min_gap >= 1000 && r.max_gap <= 1016);
    // stale at 30 s with on_stale zero: one frame for the first sample, one for the stale view
    r = sim_em(1000, 60000, 0, 200, em_stale_at_30s);
    CHECK(r.em == 2);
    // tx queue full for the first 3 s (NotifyFullStatus and the first em:0 dropped): the
    // drop counts as skipped, so the constant values still go out once, >= 1 s after a drop
    r = sim_em(1000, 60000, 0, 200, em_const, queue_full_until_3s);
    CHECK(r.em == 1);
    CHECK(r.first_rel >= 3000 && r.first_rel < 4016);
    // millis() wraps 30 s into the run: same result as without the wrap
    r = sim_em(0xFFFFFFFFu - 30000u, 60000, 0, 200, em_ramp);
    CHECK(r.em >= 58 && r.em <= 60);
    CHECK(r.min_gap >= 1000 && r.max_gap <= 1016);
  }

  if (g_fail == 0)
    std::printf("ALL TESTS PASSED\n");
  return g_fail == 0 ? 0 : 1;
}
