#pragma once
// PLAN_C3: pure helpers that install the EcoFlow identity-patch watcher script on
// the real meter over Shelly RPC. No ESPHome / ESP-IDF includes -- this unit is
// compiled on the host by tests/host/test_identity_patch.cpp. All JSON handling
// reuses the string-based helpers in rpc_util.h (NOT top-level aware: result-then-key
// reads where an envelope key would otherwise shadow a payload key, see NB3).
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

#include "rpc_util.h"

namespace esphome::ef_pro3em_proxy {

inline constexpr const char *IDENTITY_PATCH_NAME = "ef-identity-patch";

// D5: method MQTT.SetConfig (case-insensitive), first "config" object has a "server" string whose
// host part (before the last ':', or the whole string) equals "ecoflow.com" or ends with
// ".ecoflow.com" (case-insensitive), and "enable" is not the literal false. Anything else -> false.
bool mqtt_setconfig_to_ecoflow(const std::string &frame);

struct ScriptEntry {
  int id;
  bool enable;
  bool running;
};
// Entry with "name":"<name>" from a Script.List response envelope (result.scripts[]), nullopt if
// absent / error envelope / malformed. Field order inside an entry must not matter.
std::optional<ScriptEntry> find_script(const std::string &list_resp, const std::string &name);

// {"id":<id>,"src":"ef_proxy","method":"<method>","params":<params_json>}
std::string build_script_rpc(uint32_t id, const char *method, const std::string &params_json);

enum class PatchOutcome : uint8_t { CURRENT, INSTALLED, FAILED };
struct PatchResult {
  PatchOutcome outcome;
  int script_id;
  const char *failed_step;  // "" unless FAILED
};

// D4/D6. `code` starts with the header line (up to the first '\n'). `send`: request frame -> response
// body ("" on transport failure). Steps:
//  1 Script.List -> find_script(IDENTITY_PATCH_NAME). Error / "" -> FAILED "list".
//  2 found: Script.GetCode {id, offset:0, len:<header length>}; result.data == header ->
//      if !enable: Script.SetConfig {id, config:{enable:true}} (FAILED "enable" on error);
//      if !running: Script.Start {id} (FAILED "start" on error); -> CURRENT.
//    GetCode transport failure ("") -> FAILED "get" (NB6). GetCode error envelope or other data
//    -> continue at 4 with that id (rewriting our own idempotent watcher is safe).
//  3 not found: Script.Create {name} -> result.id (FAILED "create" if missing).
//  4 Script.Stop {id} (result ignored, F5), then Script.PutCode in `chunk`-byte pieces of `code`
//    (json_escape per piece, first append:false, then append:true); each answer must be a success
//    envelope whose cumulative result.len equals bytes sent so far (F2) -> else FAILED "put".
//  5 Script.SetConfig {id, config:{enable:true}} -> FAILED "enable" on error.
//  6 Script.Start {id} -> FAILED "start" on error. -> INSTALLED.
// RPC ids count up from 1 per call of this function.
PatchResult install_identity_patch(const std::string &code, size_t chunk,
                                   const std::function<std::string(const std::string &)> &send);

}  // namespace esphome::ef_pro3em_proxy
