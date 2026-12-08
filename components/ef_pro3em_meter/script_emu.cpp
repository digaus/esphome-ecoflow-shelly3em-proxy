#include "script_emu.h"
#include "meter_rpc_util.h"
#include "../ef_pro3em_proxy/rpc_util.h"

#include <cstring>
#include <optional>

namespace esphome::ef_pro3em_meter {

using ef_pro3em_proxy::extract_raw_value;
using ef_pro3em_proxy::json_escape;

// FNV-1a 32 of the captured script (both versions) with the Timer.set period
// digits and the MQTT.publish topic content each replaced by '#'.
static constexpr uint32_t KNOWN_SCRIPT_HASH = 0x9dcb2100u;

static uint32_t fnv1a(const std::string &s) {
  uint32_t h = 0x811c9dc5u;
  for (unsigned char ch : s) {
    h ^= ch;
    h *= 0x01000193u;
  }
  return h;
}
static size_t skip_ws(const std::string &s, size_t i) {
  while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n'))
    i++;
  return i;
}

HeartbeatScript parse_heartbeat_script(const std::string &code) {
  HeartbeatScript hb;
  size_t p = code.find("Timer.set(");
  if (p == std::string::npos)
    return hb;
  const size_t num_start = skip_ws(code, p + 10);
  size_t i = num_start;
  uint64_t v = 0;
  while (i < code.size() && code[i] >= '0' && code[i] <= '9' && i - num_start < 10)
    v = v * 10 + static_cast<uint64_t>(code[i++] - '0');
  const size_t num_end = i;
  if (num_end == num_start)
    return hb;
  i = skip_ws(code, i);
  if (i >= code.size() || code[i] != ',')
    return hb;
  i = skip_ws(code, i + 1);
  const bool repeat = code.compare(i, 4, "true") == 0;
  size_t q = code.find("MQTT.publish(", i);
  if (q == std::string::npos)
    return hb;
  q = skip_ws(code, q + 13);
  if (q >= code.size() || (code[q] != '"' && code[q] != '\''))
    return hb;
  const char quote = code[q];
  const size_t topic_start = q + 1;
  std::string topic;
  size_t k = topic_start;
  for (; k < code.size() && code[k] != quote; k++) {
    if (code[k] == '\\') {
      if (++k >= code.size())
        return hb;
    }
    topic += code[k];
  }
  if (k >= code.size())
    return hb;
  const size_t topic_end = k;
  hb.interval_ms = v > 0xFFFFFFFFull ? 0 : static_cast<uint32_t>(v);
  hb.topic = topic;
  hb.ok = repeat && hb.interval_ms >= 1000 && hb.interval_ms <= 86400000 && !topic.empty() && topic.size() <= 127 &&
          topic.find_first_of("+#") == std::string::npos;
  const std::string norm =
      code.substr(0, num_start) + "#" + code.substr(num_end, topic_start - num_end) + "#" + code.substr(topic_end);
  hb.known_shape = fnv1a(norm) == KNOWN_SCRIPT_HASH;
  return hb;
}

static ScriptResult err(int code, const std::string &msg) { return ScriptResult{code, "", msg}; }
static ScriptResult ok(const std::string &json) { return ScriptResult{0, json, ""}; }
static ScriptResult not_found(int id) {
  return err(-105, "Argument 'id', value " + std::to_string(id) + " not found!");
}
// params.id must address the existing slot 1.
static bool slot_ok(const ScriptSlot &s, const std::string &frame, int *id) {
  *id = em_id_param(frame);
  return s.exists && *id == 1;
}
// Like slot_ok, but creates slot 1 (name null) if it does not exist yet (Start;
// conjecture, PLAN_B4 D7/U8). *created tells the caller to persist the slot.
static bool slot_ok_or_create(ScriptSlot *s, const std::string &frame, int *id, bool *created) {
  *id = em_id_param(frame);
  *created = false;
  if (*id != 1)
    return false;
  if (!s->exists) {
    *s = ScriptSlot{};
    s->exists = true;
    *created = true;
  }
  return true;
}

ScriptResult script_list(const ScriptSlot &s) {
  if (!s.exists)
    return ok("{\"scripts\":[]}");
  const std::string name = s.name.empty() ? "null" : "\"" + json_escape(s.name) + "\"";
  return ok(std::string("{\"scripts\":[{\"id\":1,\"name\":") + name + ",\"enable\":" + (s.enable ? "true" : "false") +
            ",\"running\":" + (s.running ? "true" : "false") + "}]}");
}

// Decodes a raw JSON string token in place (quotes stripped without a substr copy).
// false if the token is not a string or has a malformed escape.
static bool decode_string(std::string *raw, std::string *out) {
  if (raw->size() < 2 || raw->front() != '"' || raw->back() != '"')
    return false;
  raw->pop_back();
  raw->erase(0, 1);
  bool okk = false;
  *out = json_unescape(*raw, &okk);
  return okk;
}
static bool param_string(const std::string &frame, const char *key, std::string *out, bool *present) {
  *present = false;
  auto params = extract_raw_value(frame, "params");
  if (!params)
    return true;
  auto v = extract_raw_value(*params, key);
  if (!v)
    return true;
  *present = true;
  return decode_string(&*v, out);
}

ScriptResult script_create(ScriptSlot *s, const std::string &frame) {
  if (s->exists)
    return err(-103, "Only one script is supported");
  std::string name;
  bool present = false;
  if (!param_string(frame, "name", &name, &present) || name.size() > SCRIPT_MAX_NAME)
    return err(-103, "Invalid argument 'name'");
  *s = ScriptSlot{};
  s->exists = true;
  s->name = name;
  return ok("{\"id\":1}");
}

ScriptResult script_put_code(ScriptSlot *s, const std::string &frame) {
  const int id = em_id_param(frame);
  if (id != 1)
    return not_found(id);
  // Heap: params is extracted once and released before the code is decoded, so at
  // most frame + two frame-sized copies are alive at a time (review NB4).
  bool append = false;
  std::optional<std::string> raw;
  {
    auto params = extract_raw_value(frame, "params");
    if (params) {
      auto a = extract_raw_value(*params, "append");
      append = a && *a == "true";
      raw = extract_raw_value(*params, "code");
    }
  }
  if (!raw)
    return err(-103, "Missing required argument 'code'!");
  std::string code;
  if (!decode_string(&*raw, &code))
    return err(-103, "Invalid argument 'code'");
  raw.reset();
  const size_t have = (append && s->exists) ? s->code.size() : 0;
  if (have + code.size() > SCRIPT_MAX_CODE)
    return err(-103, "Script code too long (max " + std::to_string(SCRIPT_MAX_CODE) + ")");
  // Only now, with all arguments valid, may slot 1 be created (review NB1).
  bool created = false;
  if (!s->exists) {
    *s = ScriptSlot{};
    s->exists = true;
    created = true;
  }
  if (append)
    s->code += code;
  else
    s->code = std::move(code);
  s->code.shrink_to_fit();  // json_unescape reserves the escaped size; keep only what is stored
  s->code_set = true;
  ScriptResult r = ok("{\"len\": " + std::to_string(s->code.size()) + "}");
  r.created = created;
  return r;
}

ScriptResult script_start(ScriptSlot *s, const std::string &frame) {
  int id = 0;
  bool created = false;
  if (!slot_ok_or_create(s, frame, &id, &created))
    return not_found(id);
  const bool was = s->running;
  if (s->code_set)  // also an explicit empty PutCode: no heartbeat (review NB2)
    s->hb = parse_heartbeat_script(s->code);
  s->running = true;
  s->starts++;
  if (!was)
    s->transitions++;
  ScriptResult r = ok(std::string("{\"was_running\":") + (was ? "true" : "false") + "}");
  r.created = created;
  return r;
}

ScriptResult script_stop(ScriptSlot *s, const std::string &frame) {
  int id = 0;
  if (!slot_ok(*s, frame, &id))
    return not_found(id);
  const bool was = s->running;
  s->running = false;
  if (was)
    s->transitions++;
  return ok(std::string("{\"was_running\":") + (was ? "true" : "false") + "}");
}

std::string script_status_json(bool running) {
  return std::string("{\"error_msg\":null,\"errors\":[],\"running\":") + (running ? "true" : "false") + "}";
}

static void put(char *dst, size_t cap, const std::string &s) {
  std::memset(dst, 0, cap);
  std::memcpy(dst, s.data(), s.size() < cap ? s.size() : cap - 1);
}

ScriptPref script_to_pref(const ScriptSlot &s) {
  ScriptPref p{};
  p.version = SCRIPT_PREF_VERSION;
  p.flags = (s.exists ? 1 : 0) | (s.hb.ok ? 2 : 0) | (s.hb.known_shape ? 4 : 0);
  put(p.name, sizeof(p.name), s.name);
  p.interval_ms = s.hb.interval_ms;
  put(p.topic, sizeof(p.topic), s.hb.topic);
  return p;
}

bool script_from_pref(const ScriptPref &p, ScriptSlot *out) {
  if (p.version != SCRIPT_PREF_VERSION)
    return false;
  ScriptSlot s;
  s.exists = p.flags & 1;
  s.hb.ok = p.flags & 2;
  s.hb.known_shape = p.flags & 4;
  s.name.assign(p.name, strnlen(p.name, sizeof(p.name)));
  s.hb.interval_ms = p.interval_ms;
  s.hb.topic.assign(p.topic, strnlen(p.topic, sizeof(p.topic)));
  *out = std::move(s);
  return true;
}

static std::string sta_json(const std::string &sta_ssid) {
  // SSIDs are arbitrary bytes: sanitise like wifi_status_json() (review NB3).
  const std::string ssid = sta_ssid.empty() ? "null" : "\"" + json_escape(sanitize_utf8(sta_ssid)) + "\"";
  return "{\"ssid\":" + ssid +
         ",\"is_open\":false,\"enable\":true,\"ipv4mode\":\"dhcp\",\"ip\":null,\"netmask\":null,\"gw\":null,"
         "\"nameserver\":null}";
}

std::string wifi_config_json(const std::string &ap_ssid, const std::string &sta_ssid) {
  return "{\"ap\":{\"ssid\":\"" + json_escape(sanitize_utf8(ap_ssid)) +
         "\",\"is_open\":true,\"enable\":false,\"range_extender\":{\"enable\":false}},\"sta\":" + sta_json(sta_ssid) +
         ",\"sta1\":{\"ssid\":null,\"is_open\":true,\"enable\":false,\"ipv4mode\":\"dhcp\",\"ip\":null,"
         "\"netmask\":null,\"gw\":null,\"nameserver\":null},\"roam\":{\"rssi_thr\":-80,\"interval\":60}}";
}

std::string heartbeat_payload_json(const std::string &device_id, const std::string &device_info_json,
                                   const std::string &ap_ssid, const std::string &sta_ssid) {
  const std::string id = json_escape(device_id);
  return "{\"src\":\"" + id + "\",\"dst\":\"" + id +
         "/events\",\"method\":\"NotifyStatus\",\"params\":{\"switch:0\":null,\"deviceInfo\":" + device_info_json +
         ",\"wifiConfig\":" + wifi_config_json(ap_ssid, sta_ssid) + ",\"wifi\":" + sta_json(sta_ssid) + "}}";
}

}  // namespace esphome::ef_pro3em_meter
