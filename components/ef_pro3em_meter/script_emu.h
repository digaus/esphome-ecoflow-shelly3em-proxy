#pragma once
// Framework-free emulation of the single Shelly script the EcoFlow cloud
// installs over MQTT (PLAN_B4). We cannot run mJS: the script slot keeps the
// Script.* state (exists/name/enable/running/code) and extracts the two things
// the observed script does -- the Timer.set period and the MQTT.publish topic --
// so the link can publish the same heartbeat payload natively.
// No ESPHome / ESP-IDF includes: compiled on the host by tests/host/test_script_emu.cpp.
#include <cstdint>
#include <string>

namespace esphome::ef_pro3em_meter {

struct HeartbeatScript {
  bool ok = false;           // interval + topic found and valid, repeat timer
  bool known_shape = false;  // code equals the captured EcoFlow script modulo period/topic
  uint32_t interval_ms = 0;  // Timer.set period
  std::string topic;         // first MQTT.publish topic literal
};
// Parses `Timer.set(<int>, true, ...)` and the first `MQTT.publish("<topic>"`.
// ok requires 1000 <= interval <= 86400000, repeat == true, a non-empty topic
// <= 127 bytes without '+' / '#'.
HeartbeatScript parse_heartbeat_script(const std::string &code);

// One script slot (id 1). A real meter keeps scripts across reboots but never
// autostarts one with enable:false (capture), so `running` always starts false.
struct ScriptSlot {
  bool exists = false;
  bool enable = false;  // never changed by us (no Script.SetConfig)
  bool running = false;
  uint32_t starts = 0;       // incremented by every Script.Start (restarts the heartbeat timer)
  uint32_t transitions = 0;  // incremented on every `running` change, so the link publishes
                             // each script:1 change even if Stop+Start run in one loop
  std::string name;     // "" -> null in Script.List
  std::string code;     // RAM only (not persisted)
  bool code_set = false;  // a PutCode succeeded since boot/creation (RAM only): Start parses
                          // `code` even when it is empty; false keeps a restored hb
  HeartbeatScript hb;   // persisted
};
static constexpr size_t SCRIPT_MAX_CODE = 4096;
static constexpr size_t SCRIPT_MAX_NAME = 31;

// Result of one Script.* call: code 0 -> `json` is the result object; else an
// RPC error (code, message).
struct ScriptResult {
  int code = 0;
  std::string json;
  std::string message;
  bool created = false;  // the call created slot 1 implicitly (persist the slot metadata)
};
// Script.List: {"scripts":[{"id":1,"name":..,"enable":..,"running":..}]} or {"scripts":[]}. Params ignored.
ScriptResult script_list(const ScriptSlot &s);
// Script.Create {name}: {"id":1}; -103 if the slot is taken (only one slot) or the name is invalid.
ScriptResult script_create(ScriptSlot *s, const std::string &frame);
// Script.PutCode {id, code, append}: {"len": N} (N = total stored characters, with
// the space after ':' exactly as captured). -105 unknown id, -103 bad/missing code or too long.
// With id 1 and no slot yet, the slot is created implicitly (name null, created=true;
// conjecture: the cloud may skip Script.Create when it believes the script exists),
// but only if the call succeeds (a rejected PutCode never creates the slot).
ScriptResult script_put_code(ScriptSlot *s, const std::string &frame);
// Script.Start {id}: {"was_running":X}; parses the stored code into s->hb if a PutCode
// succeeded since boot (code_set; an empty code then clears hb), else keeps the restored hb.
// Creates slot 1 implicitly like PutCode.
ScriptResult script_start(ScriptSlot *s, const std::string &frame);
// Script.Stop {id}: {"was_running":X}; -105 if the slot does not exist (no implicit creation).
ScriptResult script_stop(ScriptSlot *s, const std::string &frame);
// NotifyStatus component JSON for "script:1" on a running change (capture 15:23:37.071).
std::string script_status_json(bool running);

// Flash layout of the slot (no code). Bump SCRIPT_PREF_VERSION when it changes.
static constexpr uint8_t SCRIPT_PREF_VERSION = 1;
struct ScriptPref {
  uint8_t version;
  uint8_t flags;  // bit0 exists, bit1 hb.ok, bit2 hb.known_shape
  char name[SCRIPT_MAX_NAME + 1];
  uint32_t interval_ms;
  char topic[128];
};
ScriptPref script_to_pref(const ScriptSlot &s);
// false on a version mismatch (slot then stays empty).
bool script_from_pref(const ScriptPref &p, ScriptSlot *out);

// WiFi.GetConfig-like object the heartbeat carries (capture 15:23:39.075).
// sta_ssid "" -> null. Both SSIDs go through sanitize_utf8() (arbitrary bytes).
// ipv4mode is always "dhcp" and sta.is_open false (conjecture).
std::string wifi_config_json(const std::string &ap_ssid, const std::string &sta_ssid);
// The heartbeat payload the captured script publishes:
// {"src":<id>,"dst":<id>/events,"method":"NotifyStatus","params":{"switch:0":null,
//  "deviceInfo":<device_info>,"wifiConfig":<wifi_config_json>,"wifi":<its "sta">}}
std::string heartbeat_payload_json(const std::string &device_id, const std::string &device_info_json,
                                   const std::string &ap_ssid, const std::string &sta_ssid);

}  // namespace esphome::ef_pro3em_meter
