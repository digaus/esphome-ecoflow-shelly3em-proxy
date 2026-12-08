// Host-side tests for ef_pro3em_meter/script_emu. The script code and the
// expected heartbeat payload are copied from docs/research/capture/capture.jsonl
// (Script.PutCode 15:23:36.531, /post 15:23:39.075; client id replaced by a
// placeholder in the code). Build + run: see PLAN_B4 V1.
#include "script_emu.h"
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

// Captured EcoFlow heartbeat script, version 1 (2000 ms), 804 characters.
static const std::string CODE_2000 =
    "Timer.set(\n"
    "    2000, \n"
    "    true, \n"
    "    function() { \n"
    "        let device_info = Shelly.getDeviceInfo();\n"
    "        let switch_status = Shelly.getComponentStatus(\"Switch\", 0);\n"
    "        let wifi_config = Shelly.getComponentConfig(\"WiFi\");\n"
    "        let src = device_info.id;\n"
    "        let dst = device_info.id + \"/events\";\n"
    "        let obj = {\n"
    "            \"src\": src,\n"
    "            \"dst\": dst,\n"
    "            \"method\": \"NotifyStatus\",\n"
    "            \"params\": {\n"
    "                \"switch:0\": switch_status,\n"
    "                \"deviceInfo\": device_info,\n"
    "                \"wifiConfig\": wifi_config,\n"
    "                \"wifi\": wifi_config.sta\n"
    "            }\n"
    "        };\n"
    "        MQTT.publish(\n"
    "            \"/shelly/thing/property/SM3AAABBCCDDEEFF/post\", \n"
    "            JSON.stringify(obj), \n"
    "            0, \n"
    "            false\n"
    "        );\n"
    "    }\n"
    ");";

static std::string json_quote(const std::string &s) {  // minimal JSON string encoder for the test frames
  std::string o = "\"";
  for (char c : s) {
    if (c == '"' || c == '\\') {
      o += '\\';
      o += c;
    } else if (c == '\n') {
      o += "\\n";
    } else {
      o += c;
    }
  }
  return o + "\"";
}
static std::string put_frame(const std::string &code, bool append = false) {
  return std::string(R"({"method":"Script.PutCode","src":"/shelly/X/thing/property/set_reply","id":2421652170631544843,"params":{"code":)") +
         json_quote(code) + R"(,"id":1)" + (append ? R"(,"append":true)" : "") + "}}";
}
static const std::string F_ID1 = R"({"method":"Script.Start","src":"r","id":2421652171101306904,"params":{"id":1}})";

int main() {
  CHECK(CODE_2000.size() == 804);
  std::string code_180000 = CODE_2000;
  code_180000.replace(code_180000.find("2000,"), 4, "180000");
  CHECK(code_180000.size() == 806);

  // --- parse_heartbeat_script ---
  {
    HeartbeatScript h = parse_heartbeat_script(CODE_2000);
    CHECK(h.ok);
    CHECK(h.known_shape);
    CHECK(h.interval_ms == 2000);
    CHECK_EQ(h.topic, std::string("/shelly/thing/property/SM3AAABBCCDDEEFF/post"));
    h = parse_heartbeat_script(code_180000);
    CHECK(h.ok && h.known_shape && h.interval_ms == 180000);
    // other topic: still known shape (topic is normalised)
    std::string other = CODE_2000;
    other.replace(other.find("SM3AAABBCCDDEEFF"), 16, "SM3A112233445566");
    h = parse_heartbeat_script(other);
    CHECK(h.ok && h.known_shape);
    CHECK_EQ(h.topic, std::string("/shelly/thing/property/SM3A112233445566/post"));
    // changed body: parsed, but not the known shape
    std::string changed = CODE_2000;
    changed.replace(changed.find("\"wifi\": wifi_config.sta"), 23, "\"wifi\": null");
    h = parse_heartbeat_script(changed);
    CHECK(h.ok && !h.known_shape);
    // invalid variants
    CHECK(!parse_heartbeat_script("").ok);
    CHECK(!parse_heartbeat_script("Timer.set(500, true, function(){ MQTT.publish('t', 'x', 0, false); });").ok);
    CHECK(!parse_heartbeat_script("Timer.set(2000, false, function(){ MQTT.publish('t', 'x', 0, false); });").ok);
    CHECK(!parse_heartbeat_script("Timer.set(2000, true, function(){ MQTT.publish('a/#', 'x'); });").ok);
    CHECK(!parse_heartbeat_script("Timer.set(2000, true, function(){ print(1); });").ok);
    h = parse_heartbeat_script("Timer.set( 60000 ,true,function(){MQTT.publish('a/b',\"x\");});");
    CHECK(h.ok && !h.known_shape && h.interval_ms == 60000);
    CHECK_EQ(h.topic, std::string("a/b"));
  }

  // --- RPC flow as captured (List -> Stop -> PutCode -> Start, twice) ---
  {
    ScriptSlot s;
    CHECK_EQ(script_list(s).json, std::string(R"({"scripts":[]})"));
    CHECK(script_stop(&s, F_ID1).code == -105);
    ScriptResult r = script_create(&s, R"({"id":1,"method":"Script.Create","params":{"name":"3"}})");
    CHECK(r.code == 0);
    CHECK_EQ(r.json, std::string(R"({"id":1})"));
    CHECK(script_create(&s, R"({"id":1,"method":"Script.Create","params":{"name":"x"}})").code == -103);
    CHECK_EQ(script_list(s).json, std::string(R"({"scripts":[{"id":1,"name":"3","enable":false,"running":false}]})"));
    CHECK_EQ(script_stop(&s, F_ID1).json, std::string(R"({"was_running":false})"));
    r = script_put_code(&s, put_frame(CODE_2000));
    CHECK(r.code == 0);
    CHECK_EQ(r.json, std::string(R"({"len": 804})"));
    CHECK(!s.hb.ok);  // parsed on Start only
    CHECK_EQ(script_start(&s, F_ID1).json, std::string(R"({"was_running":false})"));
    CHECK(s.running && s.hb.ok && s.hb.interval_ms == 2000);
    CHECK(s.starts == 1);
    CHECK(s.transitions == 1);
    CHECK_EQ(script_list(s).json, std::string(R"({"scripts":[{"id":1,"name":"3","enable":false,"running":true}]})"));
    CHECK_EQ(script_stop(&s, F_ID1).json, std::string(R"({"was_running":true})"));
    CHECK_EQ(script_put_code(&s, put_frame(code_180000)).json, std::string(R"({"len": 806})"));
    CHECK_EQ(script_start(&s, F_ID1).json, std::string(R"({"was_running":false})"));
    CHECK(s.hb.interval_ms == 180000);
    CHECK(s.starts == 2);
    CHECK(s.transitions == 3);  // start, stop, start
    // Start on a running script: restarts (starts++) but no running change
    CHECK_EQ(script_start(&s, F_ID1).json, std::string(R"({"was_running":true})"));
    CHECK(s.starts == 3 && s.transitions == 3);
    // append
    CHECK_EQ(script_put_code(&s, put_frame("ab")).json, std::string(R"({"len": 2})"));
    CHECK_EQ(script_put_code(&s, put_frame("cd", true)).json, std::string(R"({"len": 4})"));
    CHECK_EQ(s.code, std::string("abcd"));
    // errors
    CHECK(script_start(&s, R"({"method":"Script.Start","params":{"id":2}})").code == -105);
    CHECK(script_put_code(&s, R"({"method":"Script.PutCode","params":{"id":1}})").code == -103);
    CHECK(script_put_code(&s, R"({"method":"Script.PutCode","params":{"id":1,"code":5}})").code == -103);
    CHECK(script_put_code(&s, put_frame(std::string(SCRIPT_MAX_CODE + 1, 'x'))).code == -103);
    CHECK_EQ(script_status_json(true), std::string(R"({"error_msg":null,"errors":[],"running":true})"));
  }

  // --- implicit slot creation by PutCode / Start {id:1} (no Script.Create seen) ---
  {
    ScriptSlot s;
    CHECK(script_stop(&s, F_ID1).code == -105);  // Stop never creates
    CHECK(!s.exists);
    CHECK(script_put_code(&s, R"({"method":"Script.PutCode","params":{"id":2,"code":"x"}})").code == -105);
    CHECK(script_put_code(&s, R"({"method":"Script.PutCode","params":{"id":1}})").code == -103);
    CHECK(!s.exists);  // invalid arguments do not create the slot
    CHECK(script_put_code(&s, put_frame(std::string(SCRIPT_MAX_CODE + 1, 'x'))).code == -103);
    CHECK(!s.exists);  // a too-long code does not create the slot either (review NB1)
    CHECK_EQ(script_list(s).json, std::string(R"({"scripts":[]})"));
    CHECK(script_put_code(&s, put_frame(std::string(SCRIPT_MAX_CODE + 1, 'x'), true)).code == -103);
    CHECK(!s.exists);
    ScriptResult r = script_put_code(&s, put_frame(CODE_2000));
    CHECK(r.code == 0 && r.created);
    CHECK_EQ(r.json, std::string(R"({"len": 804})"));
    CHECK_EQ(script_list(s).json, std::string(R"({"scripts":[{"id":1,"name":null,"enable":false,"running":false}]})"));
    r = script_put_code(&s, put_frame(CODE_2000));
    CHECK(r.code == 0 && !r.created);
    CHECK(script_create(&s, R"({"id":1,"method":"Script.Create","params":{"name":"3"}})").code == -103);
    ScriptSlot s2;
    CHECK(script_start(&s2, R"({"method":"Script.Start","params":{"id":2}})").code == -105);
    r = script_start(&s2, F_ID1);
    CHECK(r.code == 0 && r.created && s2.exists && s2.running && !s2.hb.ok);  // no code: nothing to parse
    CHECK(s2.transitions == 1);
  }

  // --- code limits, append overflow, heap (review NB5c / NB4) ---
  {
    ScriptSlot s;
    ScriptResult r = script_put_code(&s, put_frame(std::string(SCRIPT_MAX_CODE, 'x')));
    CHECK(r.code == 0 && r.created);
    CHECK_EQ(r.json, std::string(R"({"len": 4096})"));
    CHECK(script_put_code(&s, put_frame("y", true)).code == -103);  // append overflow
    CHECK(s.code == std::string(SCRIPT_MAX_CODE, 'x'));             // unchanged
    CHECK(script_put_code(&s, put_frame(std::string(SCRIPT_MAX_CODE - 1, 'x'))).code == 0);
    CHECK_EQ(script_put_code(&s, put_frame("y", true)).json, std::string(R"({"len": 4096})"));
    // escaped code: the stored buffer does not keep the escaped size as capacity
    CHECK_EQ(script_put_code(&s, put_frame(std::string(4000, '\n'))).json, std::string(R"({"len": 4000})"));
    CHECK(s.code.capacity() < 4100);
  }

  // --- parser boundaries (review NB5c) ---
  {
    auto script = [](const std::string &ms, const std::string &topic) {
      return "Timer.set(" + ms + ", true, function(){ MQTT.publish('" + topic + "', 'x'); });";
    };
    CHECK(!parse_heartbeat_script(script("999", "a")).ok);
    CHECK(parse_heartbeat_script(script("1000", "a")).ok);
    CHECK(parse_heartbeat_script(script("86400000", "a")).ok);
    CHECK(!parse_heartbeat_script(script("86400001", "a")).ok);
    CHECK(!parse_heartbeat_script(script("99999999999", "a")).ok);  // > 10 digits / > UINT32
    HeartbeatScript h = parse_heartbeat_script(script("1000", std::string(127, 't')));
    CHECK(h.ok && h.topic.size() == 127);
    CHECK(!parse_heartbeat_script(script("1000", std::string(128, 't'))).ok);
    CHECK(!parse_heartbeat_script(script("1000", "a/+/b")).ok);
    CHECK(!parse_heartbeat_script(script("1000", "")).ok);
  }

  // --- Start after a pref restore keeps hb; an empty PutCode clears it (review NB2 / NB5a) ---
  {
    ScriptSlot src;
    src.exists = true;
    src.hb = parse_heartbeat_script(CODE_2000);
    ScriptSlot s;
    CHECK(script_from_pref(script_to_pref(src), &s));
    CHECK(s.code.empty() && !s.code_set && s.hb.ok);
    ScriptResult r = script_start(&s, F_ID1);
    CHECK(r.code == 0 && !r.created);
    CHECK(s.running && s.hb.ok && s.hb.interval_ms == 2000);  // restored hb survives Start without PutCode
    CHECK(script_stop(&s, F_ID1).code == 0);
    CHECK_EQ(script_put_code(&s, put_frame("")).json, std::string(R"({"len": 0})"));
    CHECK(script_start(&s, F_ID1).code == 0);
    CHECK(s.running && !s.hb.ok);  // explicitly empty script: no heartbeat
    CHECK(s.hb.topic.empty());
  }

  // --- pref round trip (code and running are not persisted) ---
  {
    ScriptSlot s;
    s.exists = true;
    s.name = "3";
    s.running = true;
    s.code = "x";
    s.hb = parse_heartbeat_script(CODE_2000);
    ScriptPref p = script_to_pref(s);
    ScriptSlot r;
    CHECK(script_from_pref(p, &r));
    CHECK(r.exists && !r.running && r.code.empty());
    CHECK_EQ(r.name, std::string("3"));
    CHECK(r.hb.ok && r.hb.known_shape && r.hb.interval_ms == 2000);
    CHECK_EQ(r.hb.topic, s.hb.topic);
    p.version = SCRIPT_PREF_VERSION + 1;
    CHECK(!script_from_pref(p, &r));
  }

  // --- heartbeat payload == captured /post (982 bytes) ---
  {
    const std::string di =
        R"({"name":null,"id":"shelly3em63g3-8cbfea9a1b90","mac":"8CBFEA9A1B90","slot":1,"model":"S3EM-003CXCEU63","gen":3,"fw_id":"20261109-150709/2.2.0-g7968dca","ver":"2.2.0","app":"S3EMG3","auth_en":false,"auth_domain":null,"profile":"triphase","provision":"complete","enhanced_security":false})";
    const std::string got =
        heartbeat_payload_json("shelly3em63g3-8cbfea9a1b90", di, "Shelly3EM63G3-8CBFEA9A1B90", "Unifi-Smart-Home");
    CHECK_EQ(got, std::string(R"({"src":"shelly3em63g3-8cbfea9a1b90","dst":"shelly3em63g3-8cbfea9a1b90/events","method":"NotifyStatus","params":{"switch:0":null,"deviceInfo":{"name":null,"id":"shelly3em63g3-8cbfea9a1b90","mac":"8CBFEA9A1B90","slot":1,"model":"S3EM-003CXCEU63","gen":3,"fw_id":"20261109-150709/2.2.0-g7968dca","ver":"2.2.0","app":"S3EMG3","auth_en":false,"auth_domain":null,"profile":"triphase","provision":"complete","enhanced_security":false},"wifiConfig":{"ap":{"ssid":"Shelly3EM63G3-8CBFEA9A1B90","is_open":true,"enable":false,"range_extender":{"enable":false}},"sta":{"ssid":"Unifi-Smart-Home","is_open":false,"enable":true,"ipv4mode":"dhcp","ip":null,"netmask":null,"gw":null,"nameserver":null},"sta1":{"ssid":null,"is_open":true,"enable":false,"ipv4mode":"dhcp","ip":null,"netmask":null,"gw":null,"nameserver":null},"roam":{"rssi_thr":-80,"interval":60}},"wifi":{"ssid":"Unifi-Smart-Home","is_open":false,"enable":true,"ipv4mode":"dhcp","ip":null,"netmask":null,"gw":null,"nameserver":null}}})"));
    CHECK(got.size() == 982);
    CHECK(wifi_config_json("A", "").find(R"("sta":{"ssid":null,)") != std::string::npos);
    // non-ASCII SSIDs (review NB3 / NB5d): valid UTF-8 passes, Latin-1 bytes become U+FFFD
    const std::string hb2 = heartbeat_payload_json("x", "{}", "AP\xE9", "Caf\xE9");
    CHECK(hb2.find("\xE9") == std::string::npos);
    CHECK(hb2.find("\"sta\":{\"ssid\":\"Caf\xEF\xBF\xBD\",") != std::string::npos);
    CHECK(hb2.find("\"wifi\":{\"ssid\":\"Caf\xEF\xBF\xBD\",") != std::string::npos);
    CHECK(hb2.find("\"ap\":{\"ssid\":\"AP\xEF\xBF\xBD\",") != std::string::npos);
    CHECK(wifi_config_json("A", "Caf\xC3\xA9").find("\"sta\":{\"ssid\":\"Caf\xC3\xA9\",") != std::string::npos);
  }

  if (g_fail == 0)
    std::printf("ALL TESTS PASSED\n");
  return g_fail == 0 ? 0 : 1;
}
