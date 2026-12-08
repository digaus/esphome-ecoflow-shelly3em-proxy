// Host-side tests for ef_pro3em_meter/meter_rpc_util. Build + run: see the plan's V1.
#include "meter_rpc_util.h"
#include "em_model.h"
#include "rpc_util.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace esphome::ef_pro3em_meter;
using esphome::ef_pro3em_proxy::build_notify_status;
using esphome::ef_pro3em_proxy::extract_raw_value;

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

// Capture-shaped MQTT.SetConfig (identifiers shortened, dummy password).
static const char *const SETCONFIG =
    R"({"id":7,"src":"app","method":"MQTT.SetConfig","params":{"config":{"enable":true,)"
    R"("server":"mqtt-e.ecoflow.com:8893","client_id":"SM3A8CBFEA9A1B90","user":"device-test",)"
    R"("pass":"S3cretXYZ","ssl_ca":"ca.pem","topic_prefix":"/shelly/thing/property/post/SM3A8CBFEA9A1B90",)"
    R"("rpc_ntf":true,"status_ntf":false,"use_client_cert":false,"enable_rpc":true,"enable_control":true}}})";

int main() {
  // --- envelopes ---
  CHECK_EQ(result_envelope("7", "ecoflowpro3em-aabbccddeeff", "{}"),
           std::string(R"({"id":7,"src":"ecoflowpro3em-aabbccddeeff","result":{}})"));
  CHECK_EQ(result_envelope("\"x\"", "s", "null"), std::string(R"({"id":"x","src":"s","result":null})"));
  CHECK_EQ(error_envelope("3", "s", 404, "No handler for A\"B"),
           std::string(R"({"id":3,"src":"s","error":{"code":404,"message":"No handler for A\"B"}})"));

  // --- json_unescape ---
  {
    bool ok = false;
    CHECK_EQ(json_unescape(R"(a\"b\\c\/d\nAé)", &ok), std::string("a\"b\\c/d\nA\xC3\xA9"));
    CHECK(ok);
    json_unescape(R"(bad\x)", &ok);
    CHECK(!ok);
    json_unescape(R"(\u12)", &ok);
    CHECK(!ok);
    json_unescape(R"(\ud83d)", &ok);  // lone surrogate
    CHECK(!ok);
    json_unescape("trailing\\", &ok);
    CHECK(!ok);
    // U+0000 would make the in-RAM value differ from the NUL-terminated stored one
    CHECK_EQ(json_unescape(R"(ab\u0000cd)", &ok), std::string(""));
    CHECK(!ok);
    json_unescape(R"(\u0001)", &ok);
    CHECK(ok);
  }

  // --- mqtt_setconfig_full ---
  {
    MqttConfig c;
    std::string err;
    CHECK(parse_mqtt_setconfig(SETCONFIG, &c, &err) == 0);
    CHECK(c.enable);
    CHECK_EQ(c.server, std::string("mqtt-e.ecoflow.com:8893"));
    CHECK_EQ(c.client_id, std::string("SM3A8CBFEA9A1B90"));
    CHECK_EQ(c.user, std::string("device-test"));
    CHECK_EQ(c.pass, std::string("S3cretXYZ"));
    CHECK_EQ(c.ssl_ca, std::string("ca.pem"));
    CHECK_EQ(c.topic_prefix, std::string("/shelly/thing/property/post/SM3A8CBFEA9A1B90"));
    CHECK(c.rpc_ntf && !c.status_ntf && !c.use_client_cert && c.enable_rpc && c.enable_control);
  }
  // --- mqtt_setconfig_merge_keeps_absent (+ null clears a string) ---
  {
    MqttConfig c;
    std::string err;
    CHECK(parse_mqtt_setconfig(SETCONFIG, &c, &err) == 0);
    CHECK(parse_mqtt_setconfig(R"({"id":8,"method":"MQTT.SetConfig","params":{"config":{"enable":false,"ssl_ca":null}}})",
                               &c, &err) == 0);
    CHECK(!c.enable);
    CHECK_EQ(c.ssl_ca, std::string(""));
    CHECK_EQ(c.pass, std::string("S3cretXYZ"));
    CHECK_EQ(c.server, std::string("mqtt-e.ecoflow.com:8893"));
  }
  // --- mqtt_setconfig_no_config_rejected / wrong types; *inout untouched ---
  {
    MqttConfig c;
    c.server = "keep";
    std::string err;
    CHECK(parse_mqtt_setconfig(R"({"id":1,"method":"MQTT.SetConfig","params":{}})", &c, &err) == -103);
    CHECK_EQ(err, std::string("Missing required argument 'config'!"));
    CHECK(parse_mqtt_setconfig(R"({"id":1,"method":"MQTT.SetConfig"})", &c, &err) == -103);
    CHECK(parse_mqtt_setconfig(R"({"id":1,"params":{"config":"x"}})", &c, &err) == -103);
    CHECK(parse_mqtt_setconfig(R"({"id":1,"params":{"config":{"server":"new","enable":1}}})", &c, &err) == -103);
    CHECK_EQ(err, std::string("Invalid argument 'config.enable'"));
    CHECK(parse_mqtt_setconfig(R"({"id":1,"params":{"config":{"server":5}}})", &c, &err) == -103);
    CHECK_EQ(c.server, std::string("keep"));
  }
  // --- mqtt_setconfig_nul_rejected: \u0000 -> -103, *inout untouched ---
  {
    MqttConfig c;
    c.pass = "keep";
    std::string err;
    CHECK(parse_mqtt_setconfig(R"({"id":1,"params":{"config":{"pass":"ab\u0000cd"}}})", &c, &err) == -103);
    CHECK_EQ(err, std::string("Invalid argument 'config.pass'"));
    CHECK_EQ(c.pass, std::string("keep"));
  }
  // --- mqtt_setconfig_whitespace: around ':' , values and ',' ---
  {
    MqttConfig c;
    std::string err;
    CHECK(parse_mqtt_setconfig(R"({"id":1,"params":{"config":{ "enable" : true , "server" : "h:1" , "rpc_ntf" :false }}})",
                               &c, &err) == 0);
    CHECK(c.enable);
    CHECK(!c.rpc_ntf);
    CHECK_EQ(c.server, std::string("h:1"));
  }
  // --- mqtt_setconfig_empty_config: 0, nothing changes ---
  {
    MqttConfig c;
    std::string err;
    CHECK(parse_mqtt_setconfig(SETCONFIG, &c, &err) == 0);
    const std::string before = mqtt_config_json(c);
    CHECK(parse_mqtt_setconfig(R"({"id":1,"params":{"config":{}}})", &c, &err) == 0);
    CHECK_EQ(mqtt_config_json(c), before);
    CHECK_EQ(c.pass, std::string("S3cretXYZ"));
  }
  // --- mqtt_setconfig_value_equal_to_key: "user":"pass" sets user, not pass ---
  {
    MqttConfig c;
    c.pass = "keep";
    std::string err;
    CHECK(parse_mqtt_setconfig(R"({"id":1,"params":{"config":{"user":"pass"}}})", &c, &err) == 0);
    CHECK_EQ(c.user, std::string("pass"));
    CHECK_EQ(c.pass, std::string("keep"));
  }
  // --- mqtt_setconfig_unescapes_pass ---
  {
    MqttConfig c;
    std::string err;
    CHECK(parse_mqtt_setconfig(R"({"id":1,"params":{"config":{"pass":"a\"b\\c"}}})", &c, &err) == 0);
    CHECK_EQ(c.pass, std::string("a\"b\\c"));
  }
  // --- mqtt_setconfig_duplicate_key_first_wins (pins R5: first textual occurrence, not depth-aware) ---
  {
    MqttConfig c;
    std::string err;
    CHECK(parse_mqtt_setconfig(
              R"({"id":1,"params":{"config":{"server":"first:1","server":"second:2","enable":true,"enable":false}}})",
              &c, &err) == 0);
    CHECK_EQ(c.server, std::string("first:1"));
    CHECK(c.enable);
    // a nested object that repeats a key wins as well, because it comes first
    CHECK(parse_mqtt_setconfig(R"({"id":1,"params":{"config":{"x":{"user":"nested"},"user":"top"}}})", &c, &err) == 0);
    CHECK_EQ(c.user, std::string("nested"));
  }
  // --- mqtt_setconfig_too_long_rejected (pass slot 64 -> max 63), error text without the value ---
  {
    MqttConfig c;
    std::string err;
    const std::string p63(63, 'p'), p64(64, 'q');
    CHECK(parse_mqtt_setconfig("{\"params\":{\"config\":{\"pass\":\"" + p63 + "\"}}}", &c, &err) == 0);
    CHECK(parse_mqtt_setconfig("{\"params\":{\"config\":{\"pass\":\"" + p64 + "\"}}}", &c, &err) == -103);
    CHECK_EQ(err, std::string("Invalid argument 'config.pass': too long (max 63)"));
    CHECK_EQ(c.pass, p63);
  }
  // --- mqtt_config_json_omits_pass (key order of the captured MQTT.GetConfig) ---
  {
    MqttConfig c;
    std::string err;
    parse_mqtt_setconfig(SETCONFIG, &c, &err);
    const std::string j = mqtt_config_json(c);
    CHECK(j.find("pass") == std::string::npos);
    CHECK(j.find("S3cretXYZ") == std::string::npos);
    CHECK_EQ(j, std::string(R"({"enable":true,"server":"mqtt-e.ecoflow.com:8893","client_id":"SM3A8CBFEA9A1B90",)"
                            R"("user":"device-test","ssl_ca":"ca.pem","topic_prefix":"/shelly/thing/property/post/)"
                            R"(SM3A8CBFEA9A1B90","rpc_ntf":true,"status_ntf":false,"use_client_cert":false,)"
                            R"("enable_rpc":true,"enable_control":true})"));
    CHECK_EQ(mqtt_config_json(MqttConfig{}),
             std::string(R"({"enable":false,"server":null,"client_id":null,"user":null,"ssl_ca":null,)"
                         R"("topic_prefix":null,"rpc_ntf":true,"status_ntf":false,"use_client_cert":false,)"
                         R"("enable_rpc":true,"enable_control":true})"));
  }
  // --- mqtt_pref_roundtrip + version mismatch ---
  {
    MqttConfig c;
    std::string err;
    parse_mqtt_setconfig(SETCONFIG, &c, &err);
    MqttPref p{};
    CHECK(mqtt_to_pref(c, "AABBCCDDEEFF", &p));
    MqttConfig r;
    std::string mac;
    CHECK(mqtt_from_pref(p, &r, &mac));
    CHECK_EQ(mac, std::string("AABBCCDDEEFF"));
    CHECK_EQ(mqtt_config_json(r), mqtt_config_json(c));
    CHECK_EQ(r.pass, c.pass);
    p.version = MQTT_PREF_VERSION + 1;
    CHECK(!mqtt_from_pref(p, &r, &mac));
    c.topic_prefix = std::string(128, 't');  // does not fit (max 127)
    CHECK(!mqtt_to_pref(c, "AABBCCDDEEFF", &p));
  }
  // --- mqtt_from_pref_unterminated_slot: a full slot without NUL is read bounded ---
  {
    MqttPref p{};
    p.version = MQTT_PREF_VERSION;
    std::memset(p.pass, 'x', sizeof(p.pass));
    std::memset(p.identity_mac, 'A', sizeof(p.identity_mac));
    MqttConfig r;
    std::string mac;
    CHECK(mqtt_from_pref(p, &r, &mac));
    CHECK_EQ(r.pass, std::string(64, 'x'));
    CHECK_EQ(mac, std::string(13, 'A'));
    CHECK_EQ(r.topic_prefix, std::string(""));
  }
  // --- PLAN_B4 Task 5a: armed = flags bit 6; a pre-B4 record loads unarmed but complete ---
  {
    MqttConfig c;
    std::string err;
    CHECK(!c.armed);
    CHECK(parse_mqtt_setconfig(SETCONFIG, &c, &err) == 0);
    CHECK(!c.armed);  // not a Shelly key: parsing never arms
    CHECK(mqtt_config_json(c).find("armed") == std::string::npos);
    c.armed = true;
    CHECK(parse_mqtt_setconfig(R"({"id":1,"method":"MQTT.SetConfig","params":{"config":{"armed":false}}})", &c, &err) == 0);
    CHECK(c.armed);  // an "armed" key in a request is ignored
    MqttPref p{};
    CHECK(mqtt_to_pref(c, "AABBCCDDEEFF", &p));
    CHECK((p.flags & 64) != 0);
    CHECK(p.version == 1);  // same layout, no version bump
    MqttConfig r;
    std::string mac;
    CHECK(mqtt_from_pref(p, &r, &mac));
    CHECK(r.armed);
    p.flags = static_cast<uint8_t>(p.flags & ~64);  // what pre-B4 firmware wrote
    CHECK(mqtt_from_pref(p, &r, &mac));
    CHECK(!r.armed);
    CHECK(r.enable);  // the config itself is kept (MQTT.GetConfig reports it)
    CHECK_EQ(r.server, std::string("mqtt-e.ecoflow.com:8893"));
    CHECK_EQ(r.pass, std::string("S3cretXYZ"));
    // MQTT.SetConfig arms only with a client; a build without one keeps the flag as it is
    CHECK(mqtt_next_armed(true, false));
    CHECK(mqtt_next_armed(true, true));
    CHECK(!mqtt_next_armed(false, false));
    CHECK(mqtt_next_armed(false, true));
  }

  // --- WiFi ---
  {
    const uint8_t b[6] = {0xb4, 0xfb, 0xe4, 0x47, 0xc5, 0x0e};
    CHECK_EQ(format_bssid(b), std::string("b4:fb:e4:47:c5:0e"));
    CHECK_EQ(wifi_status_json(true, "192.168.3.221", "Home \"Net\"", 6, -64, "b4:fb:e4:47:c5:0e"),
             std::string(R"({"sta_ip":"192.168.3.221","status":"got ip","ssid":"Home \"Net\"","channel":6,"rssi":-64,)"
                         R"("bssid":"b4:fb:e4:47:c5:0e","sta_ip6":null})"));
    CHECK_EQ(wifi_status_json(false, "", "", 0, 0, ""),
             std::string(R"({"sta_ip":null,"status":"disconnected","ssid":null,"channel":0,"rssi":0,"bssid":null,)"
                         R"("sta_ip6":null})"));
    CHECK_EQ(wifi_scan_json(true, "Home", 6, -64, "b4:fb:e4:47:c5:0e"),
             std::string(R"({"results":[{"ssid":"Home","bssid":"b4:fb:e4:47:c5:0e","auth":3,"channel":6,"rssi":-64}]})"));
    CHECK_EQ(wifi_scan_json(false, "", 0, 0, ""), std::string(R"({"results":[]})"));
    // backslash and control char are escaped
    CHECK_EQ(extract_raw_value(wifi_status_json(true, "1.2.3.4", "a\\b\x01", 1, -1, "x"), "ssid").value_or("<none>"),
             std::string(R"("a\\b\u0001")"));
    // non-UTF-8 SSID bytes become U+FFFD (EF BF BD), valid UTF-8 is kept
    CHECK_EQ(extract_raw_value(wifi_status_json(true, "1.2.3.4", "Caf\xE9", 1, -1, "x"), "ssid").value_or("<none>"),
             std::string("\"Caf\xEF\xBF\xBD\""));
    CHECK_EQ(extract_raw_value(wifi_scan_json(true, "Caf\xE9", 1, -1, "x"), "ssid").value_or("<none>"),
             std::string("\"Caf\xEF\xBF\xBD\""));
    CHECK_EQ(extract_raw_value(wifi_status_json(true, "1.2.3.4", "Caf\xC3\xA9", 1, -1, "x"), "ssid").value_or("<none>"),
             std::string("\"Caf\xC3\xA9\""));
  }
  // --- sanitize_utf8 ---
  {
    const std::string R = "\xEF\xBF\xBD";
    CHECK_EQ(sanitize_utf8("plain"), std::string("plain"));
    CHECK_EQ(sanitize_utf8(""), std::string(""));
    CHECK_EQ(sanitize_utf8("\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80"), std::string("\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80"));
    CHECK_EQ(sanitize_utf8("ab\xC3"), "ab" + R);                    // truncated 2-byte sequence at the end
    CHECK_EQ(sanitize_utf8("\xC3x"), R + "x");                      // lead byte without continuation
    CHECK_EQ(sanitize_utf8("\xE2\x82x"), R + R + "x");              // truncated 3-byte sequence
    CHECK_EQ(sanitize_utf8("\x80"), R);                             // stray continuation byte
    CHECK_EQ(sanitize_utf8("\xC0\x80"), R + R);                     // overlong NUL
    CHECK_EQ(sanitize_utf8("\xE0\x80\xAF"), R + R + R);             // overlong '/'
    CHECK_EQ(sanitize_utf8("\xED\xA0\x80"), R + R + R);             // UTF-16 surrogate
    CHECK_EQ(sanitize_utf8("\xF4\x90\x80\x80"), R + R + R + R);     // > U+10FFFF
    CHECK_EQ(sanitize_utf8("\xFF"), R);
  }

  // --- Shelly.GetStatus composite ---
  {
    SampleIn s;
    s.ph[0].power = 500.0f;
    for (auto &e : s.en)
      e.act = 1000.0;
    StatusParts p;
    p.mac = "AABBCCDDEEFF";
    p.em_json = em_status_json(derive_em(s, DeriveOpts{}));
    p.emdata_json = emdata_status_json(derive_emdata(s));
    p.unixtime = 1796652653;
    p.time_hhmm = "15:10";
    p.uptime_s = 42;
    p.ram_size = 300000;
    p.ram_free = 100000;
    p.wifi_json = wifi_status_json(false, "", "", 0, 0, "");
    const std::string j = shelly_status_json(p);
    // shelly_status_has_em_mqtt_false
    CHECK_EQ(extract_raw_value(j, "mqtt").value_or("<none>"), std::string(R"({"connected":false})"));
    CHECK_EQ(extract_raw_value(j, "em:0").value_or("<none>"), p.em_json);
    CHECK_EQ(extract_raw_value(j, "emdata:0").value_or("<none>"), p.emdata_json);
    CHECK_EQ(extract_raw_value(j, "sys").value_or("<none>"),
             std::string(R"({"mac":"AABBCCDDEEFF","restart_required":false,"time":"15:10","unixtime":1796652653,)"
                         R"("uptime":42,"ram_size":300000,"ram_free":100000,"available_updates":{}})"));
    CHECK_EQ(extract_raw_value(j, "ws").value_or("<none>"), std::string(R"({"connected":false})"));
    // the base NotifyStatus builder accepts it: ts = sys.unixtime, em:0 + emdata:0 embedded
    auto n = build_notify_status(j, "ecoflowpro3em-aabbccddeeff", "cli");
    CHECK(n.has_value());
    CHECK_EQ(extract_raw_value(n.value_or(""), "ts").value_or("<none>"), std::string("1796652653"));
    CHECK(n.value_or("").find("\"emdata:0\":") != std::string::npos);
    // mqtt connected flag
    p.mqtt_connected = true;
    CHECK_EQ(extract_raw_value(shelly_status_json(p), "mqtt").value_or("<none>"), std::string(R"({"connected":true})"));
    // shelly_status_without_emdata + shelly_status_unixtime_null_gives_ts0
    p.emdata_json.clear();
    p.unixtime = -1;
    p.time_hhmm.clear();
    const std::string j2 = shelly_status_json(p);
    CHECK(!extract_raw_value(j2, "emdata:0").has_value());
    CHECK_EQ(extract_raw_value(j2, "unixtime").value_or("<none>"), std::string("null"));
    CHECK_EQ(extract_raw_value(j2, "time").value_or("<none>"), std::string("null"));
    auto n2 = build_notify_status(j2, "ecoflowpro3em-aabbccddeeff", "cli");
    CHECK_EQ(extract_raw_value(n2.value_or(""), "ts").value_or("<none>"), std::string("0"));
    CHECK(n2.value_or("").find("emdata:0") == std::string::npos);
  }

  // --- em_id_param_cases ---
  CHECK(em_id_param(R"({"id":5,"method":"EM.GetStatus"})") == 0);
  CHECK(em_id_param(R"({"id":5,"method":"EM.GetStatus","params":{}})") == 0);
  CHECK(em_id_param(R"({"id":5,"method":"EM.GetStatus","params":{"id":0}})") == 0);
  CHECK(em_id_param(R"({"id":5,"method":"EM.GetStatus","params":{"id":2}})") == 2);
  CHECK(em_id_param(R"({"id":5,"method":"EM.GetStatus","params":{"id":"0"}})") == -1);
  CHECK(em_id_param(R"({"id":5,"method":"EM.GetStatus","params":{"id":-1}})") == -1);
  CHECK(em_id_param(R"({"id":5,"method":"EM.GetStatus","params":7})") == -1);
  CHECK(em_id_param(R"({"id":5,"method":"EM.GetStatus","params":{"id": 2 }})") == 2);
  CHECK(em_id_param(R"({"id":5,"method":"EM.GetStatus","params":{"id":123456789}})") == 123456789);
  CHECK(em_id_param(R"({"id":5,"method":"EM.GetStatus","params":{"id":1234567890}})") == -1);

  // --- list_methods_json ---
  CHECK_EQ(list_methods_json({"EM.GetStatus", "Shelly.GetStatus"}),
           std::string(R"({"methods":["EM.GetStatus","Shelly.GetStatus"]})"));
  CHECK_EQ(list_methods_json({}), std::string(R"({"methods":[]})"));

  if (g_fail == 0)
    std::printf("ALL TESTS PASSED\n");
  return g_fail == 0 ? 0 : 1;
}
