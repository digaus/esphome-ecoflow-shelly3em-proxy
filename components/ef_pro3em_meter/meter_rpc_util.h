#pragma once
// Framework-free RPC helpers of the virtual meter (envelopes, MQTT config,
// WiFi / Shelly status JSON, params). No ESPHome / ESP-IDF includes: compiled on
// the host by tests/host/test_meter_rpc_util.cpp.
#include <cstdint>
#include <string>
#include <vector>

namespace esphome::ef_pro3em_meter {

// {"id":<id_tok>,"src":"<src>","result":<result_json>} (id_tok = raw "id" token).
std::string result_envelope(const std::string &id_tok, const std::string &src, const std::string &result_json);
// {"id":<id_tok>,"src":"<src>","error":{"code":<code>,"message":"<escaped message>"}}
std::string error_envelope(const std::string &id_tok, const std::string &src, int code, const std::string &message);

// MQTT config as set by MQTT.SetConfig (Shelly Gen2 key names). Defaults are
// the Shelly defaults (conjecture, see plan).
struct MqttConfig {
  bool enable = false;
  std::string server, client_id, user, pass, topic_prefix, ssl_ca;
  bool rpc_ntf = true, status_ntf = false, use_client_cert = false, enable_rpc = true, enable_control = true;
  // Not a Shelly key (never parsed from MQTT.SetConfig, never in MQTT.GetConfig).
  // true once an MQTT.SetConfig was stored by a build with the MQTT client
  // (`mqtt_client:`, B4 or later); a record written by older firmware or by a build
  // without `mqtt_client:` (flags bit 6 = 0) loads as false and the client does not
  // connect (PLAN_B4 Task 5a, Human decision 2026-12-08). Fail closed by default.
  bool armed = false;
};

// armed flag of a config that MQTT.SetConfig is about to store: armed only by a
// build with the MQTT client (has_client); a build without it keeps prev_armed
// (never arms, never disarms). PLAN_B4 Task 5a, code review cycle 2 NB1 (a).
bool mqtt_next_armed(bool has_client, bool prev_armed);

// Flash (NVS) layout. Bump MQTT_PREF_VERSION when the layout changes (a new flag bit in a
// formerly-zero position is not a layout change).
static constexpr uint8_t MQTT_PREF_VERSION = 1;
struct MqttPref {
  uint8_t version;
  uint8_t flags;  // bit0 enable, 1 rpc_ntf, 2 status_ntf, 3 use_client_cert, 4 enable_rpc, 5 enable_control, 6 armed (B4; pre-B4 firmware wrote 0)
  char server[64];
  char client_id[32];
  char user[64];
  char pass[64];
  char topic_prefix[128];
  char ssl_ca[32];
  char identity_mac[13];  // 12 upper hex the credentials were received for
};

// Decoded content of a JSON string (without the surrounding quotes). Handles
// \" \\ \/ \b \f \n \r \t and \uXXXX (BMP, encoded as UTF-8). *ok = false on
// a malformed escape, a surrogate or \u0000 (a NUL would make the in-RAM value
// differ from the NUL-terminated MqttPref slot).
std::string json_unescape(const std::string &content, bool *ok);

// Merge params.config of an MQTT.SetConfig frame into *inout. Keys absent from
// the request keep their value; a string key set to null becomes "". Returns 0,
// or -103 with *err set (missing/non-object config, wrong type, bad escape, a
// string longer than its MqttPref slot). *inout is untouched on error. *err never
// contains a value from the request.
int parse_mqtt_setconfig(const std::string &frame, MqttConfig *inout, std::string *err);
// MQTT.GetConfig result. NEVER contains "pass"; empty strings are null.
std::string mqtt_config_json(const MqttConfig &c);
// false if a string does not fit its slot (parse_mqtt_setconfig prevents that).
bool mqtt_to_pref(const MqttConfig &c, const std::string &identity_mac, MqttPref *out);
// false if the version does not match (stored data then ignored).
bool mqtt_from_pref(const MqttPref &p, MqttConfig *out, std::string *identity_mac);

// "b4:fb:e4:47:c5:0e" (lower-case, as in the captured WiFi status).
std::string format_bssid(const uint8_t *bssid6);
// Copy of `s` where every byte that is not part of a valid UTF-8 sequence
// (stray continuation, truncated/overlong sequence, surrogate, > U+10FFFF) is
// replaced by U+FFFD. Applied to SSIDs (arbitrary bytes) before JSON escaping.
std::string sanitize_utf8(const std::string &s);
// WiFi.GetStatus / WiFi.Scan: the SSID goes through sanitize_utf8().
// WiFi.GetStatus result. Connected: {"sta_ip":..,"status":"got ip","ssid":..,"channel":..,
// "rssi":..,"bssid":..,"sta_ip6":null}; else {"sta_ip":null,"status":"disconnected",
// "ssid":null,"channel":0,"rssi":0,"bssid":null,"sta_ip6":null}.
std::string wifi_status_json(bool connected, const std::string &ip, const std::string &ssid, int channel, int rssi,
                             const std::string &bssid);
// WiFi.Scan result: only the connected AP, {"results":[]} if not connected.
std::string wifi_scan_json(bool connected, const std::string &ssid, int channel, int rssi, const std::string &bssid);

struct StatusParts {
  std::string mac;             // EF identity MAC, 12 upper hex
  std::string em_json;         // em_status_json(...)
  std::string emdata_json;     // emdata_status_json(...); "" = omit "emdata:0"
  bool mqtt_connected = false;
  int64_t unixtime = -1;       // < 0 -> null (time not synced)
  std::string time_hhmm;       // "" -> null
  uint32_t uptime_s = 0;
  uint32_t ram_size = 0, ram_free = 0;
  std::string wifi_json;       // wifi_status_json(...)
};
// Shelly.GetStatus result: ble, cloud, em:0, [emdata:0,] mqtt, sys, wifi, ws.
std::string shelly_status_json(const StatusParts &p);

// params.id of EM.GetStatus / EMData.GetStatus: 0 if params or id are absent,
// the value for a non-negative integer, -1 if malformed.
int em_id_param(const std::string &frame);
// {"methods":["A","B",...]}
std::string list_methods_json(const std::vector<std::string> &names);

}  // namespace esphome::ef_pro3em_meter
