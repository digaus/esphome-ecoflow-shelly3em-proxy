#include "meter_rpc_util.h"
#include "../ef_pro3em_proxy/rpc_util.h"

#include <cstdio>
#include <cstring>

namespace esphome::ef_pro3em_meter {

using ef_pro3em_proxy::extract_raw_value;
using ef_pro3em_proxy::json_escape;

static std::string quoted_or_null(const std::string &s) { return s.empty() ? "null" : "\"" + json_escape(s) + "\""; }

std::string result_envelope(const std::string &id_tok, const std::string &src, const std::string &result_json) {
  return "{\"id\":" + id_tok + ",\"src\":\"" + json_escape(src) + "\",\"result\":" + result_json + "}";
}

std::string error_envelope(const std::string &id_tok, const std::string &src, int code, const std::string &message) {
  return "{\"id\":" + id_tok + ",\"src\":\"" + json_escape(src) + "\",\"error\":{\"code\":" + std::to_string(code) +
         ",\"message\":\"" + json_escape(message) + "\"}}";
}

static void put_utf8(std::string &o, unsigned cp) {
  if (cp < 0x80) {
    o += static_cast<char>(cp);
  } else if (cp < 0x800) {
    o += static_cast<char>(0xC0 | (cp >> 6));
    o += static_cast<char>(0x80 | (cp & 0x3F));
  } else {
    o += static_cast<char>(0xE0 | (cp >> 12));
    o += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    o += static_cast<char>(0x80 | (cp & 0x3F));
  }
}

std::string json_unescape(const std::string &s, bool *ok) {
  std::string o;
  o.reserve(s.size());
  *ok = true;
  for (size_t i = 0; i < s.size(); i++) {
    char c = s[i];
    if (c != '\\') {
      o += c;
      continue;
    }
    if (++i >= s.size()) {
      *ok = false;
      return "";
    }
    switch (s[i]) {
      case '"': o += '"'; break;
      case '\\': o += '\\'; break;
      case '/': o += '/'; break;
      case 'b': o += '\b'; break;
      case 'f': o += '\f'; break;
      case 'n': o += '\n'; break;
      case 'r': o += '\r'; break;
      case 't': o += '\t'; break;
      case 'u': {
        if (i + 4 >= s.size()) {
          *ok = false;
          return "";
        }
        unsigned cp = 0;
        for (int k = 1; k <= 4; k++) {
          char h = s[i + k];
          cp <<= 4;
          if (h >= '0' && h <= '9')
            cp |= h - '0';
          else if (h >= 'a' && h <= 'f')
            cp |= h - 'a' + 10;
          else if (h >= 'A' && h <= 'F')
            cp |= h - 'A' + 10;
          else {
            *ok = false;
            return "";
          }
        }
        if (cp == 0 || (cp >= 0xD800 && cp <= 0xDFFF)) {  // NUL: the stored slot is NUL-terminated
          *ok = false;
          return "";
        }
        put_utf8(o, cp);
        i += 4;
        break;
      }
      default:
        *ok = false;
        return "";
    }
  }
  return o;
}

namespace {
struct StrField {
  const char *key;
  std::string MqttConfig::*member;
  size_t max_len;
};
struct BoolField {
  const char *key;
  bool MqttConfig::*member;
};
const StrField STR_FIELDS[] = {
    {"server", &MqttConfig::server, sizeof(MqttPref::server) - 1},
    {"client_id", &MqttConfig::client_id, sizeof(MqttPref::client_id) - 1},
    {"user", &MqttConfig::user, sizeof(MqttPref::user) - 1},
    {"pass", &MqttConfig::pass, sizeof(MqttPref::pass) - 1},
    {"topic_prefix", &MqttConfig::topic_prefix, sizeof(MqttPref::topic_prefix) - 1},
    {"ssl_ca", &MqttConfig::ssl_ca, sizeof(MqttPref::ssl_ca) - 1},
};
const BoolField BOOL_FIELDS[] = {
    {"enable", &MqttConfig::enable},           {"rpc_ntf", &MqttConfig::rpc_ntf},
    {"status_ntf", &MqttConfig::status_ntf},   {"use_client_cert", &MqttConfig::use_client_cert},
    {"enable_rpc", &MqttConfig::enable_rpc},   {"enable_control", &MqttConfig::enable_control},
};
}  // namespace

int parse_mqtt_setconfig(const std::string &frame, MqttConfig *inout, std::string *err) {
  auto params = extract_raw_value(frame, "params");
  auto cfg = params ? extract_raw_value(*params, "config") : std::nullopt;
  if (!cfg || cfg->empty() || cfg->front() != '{') {
    *err = "Missing required argument 'config'!";
    return -103;
  }
  MqttConfig next = *inout;
  for (const auto &f : STR_FIELDS) {
    auto v = extract_raw_value(*cfg, f.key);
    if (!v)
      continue;
    if (*v == "null") {
      next.*f.member = "";
      continue;
    }
    if (v->size() < 2 || v->front() != '"' || v->back() != '"') {
      *err = std::string("Invalid argument 'config.") + f.key + "'";
      return -103;
    }
    bool ok = false;
    std::string s = json_unescape(v->substr(1, v->size() - 2), &ok);
    if (!ok) {
      *err = std::string("Invalid argument 'config.") + f.key + "'";
      return -103;
    }
    if (s.size() > f.max_len) {
      *err = std::string("Invalid argument 'config.") + f.key + "': too long (max " + std::to_string(f.max_len) + ")";
      return -103;
    }
    next.*f.member = std::move(s);
  }
  for (const auto &f : BOOL_FIELDS) {
    auto v = extract_raw_value(*cfg, f.key);
    if (!v)
      continue;
    if (*v != "true" && *v != "false") {
      *err = std::string("Invalid argument 'config.") + f.key + "'";
      return -103;
    }
    next.*f.member = (*v == "true");
  }
  *inout = std::move(next);
  return 0;
}

std::string mqtt_config_json(const MqttConfig &c) {
  auto b = [](bool v) { return v ? std::string("true") : std::string("false"); };
  return "{\"enable\":" + b(c.enable) + ",\"server\":" + quoted_or_null(c.server) +
         ",\"client_id\":" + quoted_or_null(c.client_id) + ",\"user\":" + quoted_or_null(c.user) +
         ",\"ssl_ca\":" + quoted_or_null(c.ssl_ca) + ",\"topic_prefix\":" + quoted_or_null(c.topic_prefix) +
         ",\"rpc_ntf\":" + b(c.rpc_ntf) + ",\"status_ntf\":" + b(c.status_ntf) +
         ",\"use_client_cert\":" + b(c.use_client_cert) + ",\"enable_rpc\":" + b(c.enable_rpc) +
         ",\"enable_control\":" + b(c.enable_control) + "}";
}

static bool copy_slot(char *dst, size_t cap, const std::string &s) {
  if (s.size() >= cap)
    return false;
  std::memset(dst, 0, cap);
  std::memcpy(dst, s.data(), s.size());
  return true;
}
static std::string read_slot(const char *src, size_t cap) { return std::string(src, strnlen(src, cap)); }

bool mqtt_to_pref(const MqttConfig &c, const std::string &identity_mac, MqttPref *out) {
  MqttPref p{};
  p.version = MQTT_PREF_VERSION;
  p.flags = (c.enable ? 1 : 0) | (c.rpc_ntf ? 2 : 0) | (c.status_ntf ? 4 : 0) | (c.use_client_cert ? 8 : 0) |
            (c.enable_rpc ? 16 : 0) | (c.enable_control ? 32 : 0) | (c.armed ? 64 : 0);
  if (!copy_slot(p.server, sizeof(p.server), c.server) || !copy_slot(p.client_id, sizeof(p.client_id), c.client_id) ||
      !copy_slot(p.user, sizeof(p.user), c.user) || !copy_slot(p.pass, sizeof(p.pass), c.pass) ||
      !copy_slot(p.topic_prefix, sizeof(p.topic_prefix), c.topic_prefix) ||
      !copy_slot(p.ssl_ca, sizeof(p.ssl_ca), c.ssl_ca) ||
      !copy_slot(p.identity_mac, sizeof(p.identity_mac), identity_mac))
    return false;
  *out = p;
  return true;
}

bool mqtt_next_armed(bool has_client, bool prev_armed) { return has_client || prev_armed; }

bool mqtt_from_pref(const MqttPref &p, MqttConfig *out, std::string *identity_mac) {
  if (p.version != MQTT_PREF_VERSION)
    return false;
  MqttConfig c;
  c.enable = p.flags & 1;
  c.rpc_ntf = p.flags & 2;
  c.status_ntf = p.flags & 4;
  c.use_client_cert = p.flags & 8;
  c.enable_rpc = p.flags & 16;
  c.enable_control = p.flags & 32;
  c.armed = p.flags & 64;
  c.server = read_slot(p.server, sizeof(p.server));
  c.client_id = read_slot(p.client_id, sizeof(p.client_id));
  c.user = read_slot(p.user, sizeof(p.user));
  c.pass = read_slot(p.pass, sizeof(p.pass));
  c.topic_prefix = read_slot(p.topic_prefix, sizeof(p.topic_prefix));
  c.ssl_ca = read_slot(p.ssl_ca, sizeof(p.ssl_ca));
  *identity_mac = read_slot(p.identity_mac, sizeof(p.identity_mac));
  *out = std::move(c);
  return true;
}

std::string format_bssid(const uint8_t *b) {
  char buf[18];
  std::snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x", b[0], b[1], b[2], b[3], b[4], b[5]);
  return buf;
}

std::string sanitize_utf8(const std::string &s) {
  static const char REPL[] = "\xEF\xBF\xBD";  // U+FFFD
  std::string o;
  o.reserve(s.size());
  size_t i = 0;
  while (i < s.size()) {
    const unsigned char c = s[i];
    if (c < 0x80) {
      o += static_cast<char>(c);
      i++;
      continue;
    }
    size_t n = 0;                       // continuation bytes
    unsigned char lo = 0x80, hi = 0xBF;  // allowed range of the FIRST continuation byte
    if (c >= 0xC2 && c <= 0xDF) {
      n = 1;
    } else if (c == 0xE0) {
      n = 2, lo = 0xA0;  // no overlong
    } else if ((c >= 0xE1 && c <= 0xEC) || c == 0xEE || c == 0xEF) {
      n = 2;
    } else if (c == 0xED) {
      n = 2, hi = 0x9F;  // no surrogates
    } else if (c == 0xF0) {
      n = 3, lo = 0x90;  // no overlong
    } else if (c >= 0xF1 && c <= 0xF3) {
      n = 3;
    } else if (c == 0xF4) {
      n = 3, hi = 0x8F;  // <= U+10FFFF
    }
    bool good = n > 0 && i + n < s.size();
    for (size_t k = 1; good && k <= n; k++) {
      const unsigned char b = s[i + k];
      good = k == 1 ? (b >= lo && b <= hi) : (b >= 0x80 && b <= 0xBF);
    }
    if (good) {
      o.append(s, i, n + 1);
      i += n + 1;
    } else {
      o += REPL;
      i++;
    }
  }
  return o;
}

std::string wifi_status_json(bool connected, const std::string &ip, const std::string &ssid, int channel, int rssi,
                             const std::string &bssid) {
  if (!connected)
    return "{\"sta_ip\":null,\"status\":\"disconnected\",\"ssid\":null,\"channel\":0,\"rssi\":0,\"bssid\":null,"
           "\"sta_ip6\":null}";
  return "{\"sta_ip\":" + quoted_or_null(ip) + ",\"status\":\"got ip\",\"ssid\":" + quoted_or_null(sanitize_utf8(ssid)) +
         ",\"channel\":" + std::to_string(channel) + ",\"rssi\":" + std::to_string(rssi) +
         ",\"bssid\":" + quoted_or_null(bssid) + ",\"sta_ip6\":null}";
}

std::string wifi_scan_json(bool connected, const std::string &ssid, int channel, int rssi, const std::string &bssid) {
  if (!connected)
    return "{\"results\":[]}";
  return "{\"results\":[{\"ssid\":" + quoted_or_null(sanitize_utf8(ssid)) + ",\"bssid\":" + quoted_or_null(bssid) +
         ",\"auth\":3,\"channel\":" + std::to_string(channel) + ",\"rssi\":" + std::to_string(rssi) + "}]}";
}

std::string shelly_status_json(const StatusParts &p) {
  std::string s = "{\"ble\":{},\"cloud\":{\"connected\":false},\"em:0\":" + p.em_json;
  if (!p.emdata_json.empty())
    s += ",\"emdata:0\":" + p.emdata_json;
  s += std::string(",\"mqtt\":{\"connected\":") + (p.mqtt_connected ? "true" : "false") + "}";
  s += ",\"sys\":{\"mac\":\"" + json_escape(p.mac) + "\",\"restart_required\":false,\"time\":" +
       quoted_or_null(p.time_hhmm) + ",\"unixtime\":" + (p.unixtime < 0 ? std::string("null") : std::to_string(p.unixtime)) +
       ",\"uptime\":" + std::to_string(p.uptime_s) + ",\"ram_size\":" + std::to_string(p.ram_size) +
       ",\"ram_free\":" + std::to_string(p.ram_free) + ",\"available_updates\":{}}";
  s += ",\"wifi\":" + p.wifi_json + ",\"ws\":{\"connected\":false}}";
  return s;
}

int em_id_param(const std::string &frame) {
  auto params = extract_raw_value(frame, "params");
  if (!params)
    return 0;
  if (params->empty() || params->front() != '{')
    return -1;
  auto id = extract_raw_value(*params, "id");
  if (!id)
    return 0;
  if (id->empty() || id->size() > 9)
    return -1;
  int v = 0;
  for (char c : *id) {
    if (c < '0' || c > '9')
      return -1;
    v = v * 10 + (c - '0');
  }
  return v;
}

std::string list_methods_json(const std::vector<std::string> &names) {
  std::string s = "{\"methods\":[";
  for (size_t i = 0; i < names.size(); i++)
    s += (i ? ",\"" : "\"") + json_escape(names[i]) + "\"";
  return s + "]}";
}

}  // namespace esphome::ef_pro3em_meter
