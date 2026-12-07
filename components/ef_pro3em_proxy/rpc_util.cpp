#include "rpc_util.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <string_view>

namespace esphome::ef_pro3em_proxy {

static constexpr size_t NPOS = std::string::npos;

std::string to_lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
  return s;
}
std::string to_upper(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::toupper(c); });
  return s;
}

void replace_all(std::string &s, const std::string &from, const std::string &to) {
  if (from.empty())
    return;
  size_t pos = 0;
  while ((pos = s.find(from, pos)) != NPOS) {
    s.replace(pos, from.size(), to);
    pos += to.size();
  }
}

// --- moved 1:1 from ef_pro3em_proxy.cpp (behaviour unchanged) ---
std::string extract_str(const std::string &json, const char *key) {
  std::string k = std::string("\"") + key + "\"";
  auto p = json.find(k);
  if (p == NPOS)
    return "";
  auto c = json.find(':', p);
  if (c == NPOS)
    return "";
  auto q1 = json.find('"', c + 1);
  if (q1 == NPOS)
    return "";
  auto q2 = json.find('"', q1 + 1);
  if (q2 == NPOS)
    return "";
  return json.substr(q1 + 1, q2 - q1 - 1);
}

std::string extract_method(const std::string &json) { return extract_str(json, "method"); }

std::string extract_id_token(const std::string &json) {
  auto k = json.find("\"id\"");
  if (k == NPOS)
    return "0";
  auto c = json.find(':', k);
  if (c == NPOS)
    return "0";
  size_t i = c + 1;
  while (i < json.size() && json[i] == ' ')
    i++;
  size_t j = i;
  while (j < json.size() && json[j] != ',' && json[j] != '}')
    j++;
  std::string t = json.substr(i, j - i);
  while (!t.empty() && (t.back() == ' ' || t.back() == '\t'))
    t.pop_back();
  return t.empty() ? "0" : t;
}

// --- new helpers ---
static size_t skip_ws(const std::string &s, size_t i) {
  while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n'))
    i++;
  return i;
}

// One past the end of the JSON value starting at i, or NPOS.
static size_t value_end(const std::string &s, size_t i) {
  if (i >= s.size())
    return NPOS;
  char c = s[i];
  if (c == '"') {
    for (size_t j = i + 1; j < s.size(); j++) {
      if (s[j] == '\\') {
        j++;
        continue;
      }
      if (s[j] == '"')
        return j + 1;
    }
    return NPOS;
  }
  if (c == '{' || c == '[') {
    std::string closers;  // stack of expected closing brackets -> rejects {"a":1]
    bool in_str = false;
    for (size_t j = i; j < s.size(); j++) {
      char d = s[j];
      if (in_str) {
        if (d == '\\') {
          j++;
          continue;
        }
        if (d == '"')
          in_str = false;
        continue;
      }
      if (d == '"') {
        in_str = true;
      } else if (d == '{') {
        closers.push_back('}');
      } else if (d == '[') {
        closers.push_back(']');
      } else if (d == '}' || d == ']') {
        if (closers.empty() || closers.back() != d)
          return NPOS;
        closers.pop_back();
        if (closers.empty())
          return j + 1;
      }
    }
    return NPOS;
  }
  size_t j = i;
  while (j < s.size() && s[j] != ',' && s[j] != '}' && s[j] != ']' && s[j] != ' ' && s[j] != '\t' &&
         s[j] != '\r' && s[j] != '\n')
    j++;
  return j == i ? NPOS : j;
}

std::optional<std::string> extract_raw_value(const std::string &json, const std::string &key) {
  const std::string k = "\"" + key + "\"";
  size_t p = 0;
  while ((p = json.find(k, p)) != NPOS) {
    size_t c = skip_ws(json, p + k.size());
    if (c < json.size() && json[c] == ':') {
      size_t v = skip_ws(json, c + 1);
      size_t e = value_end(json, v);
      if (e == NPOS)
        return std::nullopt;
      return json.substr(v, e - v);
    }
    p += k.size();  // was a string value, not a key -> keep searching
  }
  return std::nullopt;
}

std::string redact_string_values(const std::string &json, const std::string &key) {
  const std::string k = "\"" + key + "\"";
  std::string out = json;
  size_t p = 0;
  while ((p = out.find(k, p)) != NPOS) {
    size_t c = skip_ws(out, p + k.size());
    p += k.size();
    if (c >= out.size() || out[c] != ':')
      continue;  // a string value equal to the key, not a key
    size_t v = skip_ws(out, c + 1);
    if (v >= out.size() || out[v] != '"')
      continue;  // not a string value
    size_t e = value_end(out, v);
    if (e == NPOS)
      return out.substr(0, v) + "\"***\"";  // unterminated: cut the rest
    out.replace(v, e - v, "\"***\"");
    p = v + 5;
  }
  return out;
}

std::string extract_str_raw(const std::string &json, const std::string &key) {
  auto v = extract_raw_value(json, key);
  if (!v || v->size() < 2 || v->front() != '"' || v->back() != '"')
    return "";
  return v->substr(1, v->size() - 2);
}

std::string json_escape(const std::string &s) {
  std::string o;
  o.reserve(s.size() + 8);
  for (unsigned char c : s) {
    switch (c) {
      case '"': o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      case '\t': o += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[7];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          o += buf;
        } else {
          o += static_cast<char>(c);
        }
    }
  }
  return o;
}

std::string inject_dst(const std::string &frame, const std::string &dst_raw) {
  if (dst_raw.empty() || extract_raw_value(frame, "dst").has_value())
    return frame;
  size_t b = frame.find('{');
  if (b == NPOS)
    return frame;
  size_t n = skip_ws(frame, b + 1);
  bool empty_obj = n < frame.size() && frame[n] == '}';
  return frame.substr(0, b + 1) + "\"dst\":\"" + dst_raw + "\"" + (empty_obj ? "" : ",") +
         frame.substr(b + 1);
}

static int hexval(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

std::string url_decode(const std::string &s) {
  std::string o;
  o.reserve(s.size());
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '+') {
      o += ' ';
    } else if (s[i] == '%' && i + 2 < s.size() && hexval(s[i + 1]) >= 0 && hexval(s[i + 2]) >= 0) {
      o += static_cast<char>(hexval(s[i + 1]) * 16 + hexval(s[i + 2]));
      i += 2;
    } else {
      o += s[i];
    }
  }
  return o;
}

static bool is_json_number(const std::string &v) {
  size_t i = 0, n = v.size();
  if (i < n && v[i] == '-') i++;
  if (i >= n || !std::isdigit(static_cast<unsigned char>(v[i]))) return false;
  if (v[i] == '0') {
    i++;
  } else {
    while (i < n && std::isdigit(static_cast<unsigned char>(v[i]))) i++;
  }
  if (i < n && v[i] == '.') {
    i++;
    if (i >= n || !std::isdigit(static_cast<unsigned char>(v[i]))) return false;
    while (i < n && std::isdigit(static_cast<unsigned char>(v[i]))) i++;
  }
  if (i < n && (v[i] == 'e' || v[i] == 'E')) {
    i++;
    if (i < n && (v[i] == '+' || v[i] == '-')) i++;
    if (i >= n || !std::isdigit(static_cast<unsigned char>(v[i]))) return false;
    while (i < n && std::isdigit(static_cast<unsigned char>(v[i]))) i++;
  }
  return i == n;
}

static bool is_json_literal(const std::string &v) {
  if (v.empty()) return false;
  if (v == "true" || v == "false" || v == "null") return true;
  if (v[0] == '{' || v[0] == '[' || v[0] == '"')
    return value_end(v, 0) == v.size();  // well-formed and nothing trailing
  return is_json_number(v);
}

std::string frame_from_get(const std::string &method, const std::string &query, uint32_t id) {
  std::string params;
  size_t start = 0;
  while (start <= query.size() && !query.empty()) {
    size_t amp = query.find('&', start);
    std::string pair = query.substr(start, amp == NPOS ? NPOS : amp - start);
    size_t eq = pair.find('=');
    std::string k = url_decode(pair.substr(0, eq));
    std::string v = eq == NPOS ? "" : url_decode(pair.substr(eq + 1));
    if (!k.empty()) {
      if (!params.empty()) params += ",";
      params += "\"" + json_escape(k) + "\":" + (is_json_literal(v) ? v : "\"" + json_escape(v) + "\"");
    }
    if (amp == NPOS) break;
    start = amp + 1;
  }
  std::string f = "{\"id\":" + std::to_string(id) + ",\"method\":\"" + json_escape(method) + "\"";
  if (!params.empty()) f += ",\"params\":{" + params + "}";
  return f + "}";
}

std::string http_get_body(const std::string &envelope, int error_status, int *status) {
  if (auto r = extract_raw_value(envelope, "result")) {
    *status = 200;
    return *r;
  }
  if (auto e = extract_raw_value(envelope, "error")) {
    *status = error_status;
    return *e;
  }
  *status = 502;
  return envelope;
}

std::optional<std::string> build_notify_status(const std::string &getstatus_result, const std::string &src_id,
                                               const std::string &dst_raw) {
  auto em = extract_raw_value(getstatus_result, "em:0");
  if (!em)
    return std::nullopt;
  auto emdata = extract_raw_value(getstatus_result, "emdata:0");
  std::string ts = "0";
  if (auto sys = extract_raw_value(getstatus_result, "sys")) {
    if (auto u = extract_raw_value(*sys, "unixtime"); u && *u != "null")
      ts = *u;
  }
  std::string params = "{\"ts\":" + ts + ",\"em:0\":" + *em;
  if (emdata)
    params += ",\"emdata:0\":" + *emdata;
  params += "}";
  return "{\"src\":\"" + json_escape(src_id) + "\",\"dst\":\"" + dst_raw +
         "\",\"method\":\"NotifyStatus\",\"params\":" + params + "}";
}

// Literal key match (Shelly firmware never emits escaped ASCII keys).
void neutralize_available_updates(std::string &json) {
  const std::string k = "\"available_updates\"";
  size_t p = 0;
  while ((p = json.find(k, p)) != NPOS) {
    size_t c = skip_ws(json, p + k.size());
    if (c < json.size() && json[c] == ':') {
      size_t v = skip_ws(json, c + 1);
      size_t e = value_end(json, v);
      if (e != NPOS && json[v] == '{') {
        json.replace(v, e - v, "{}");
        p = v + 2;
        continue;
      }
    }
    p += k.size();
  }
}

// Span [begin, end) of the value of the first `"key":` at or after `from`, limited to `limit`.
static bool value_span(const std::string &json, const std::string &key, size_t from, size_t limit, size_t *b,
                       size_t *e) {
  const std::string k = "\"" + key + "\"";
  size_t p = from;
  while ((p = json.find(k, p)) != NPOS && p < limit) {
    size_t c = skip_ws(json, p + k.size());
    if (c < limit && json[c] == ':') {
      size_t v = skip_ws(json, c + 1);
      size_t end = value_end(json, v);
      if (end == NPOS || end > limit)
        return false;
      *b = v;
      *e = end;
      return true;
    }
    p += k.size();
  }
  return false;
}

bool mqtt_setconfig_wants_ecoflow_ca(const std::string &frame) {
  if (to_lower(extract_method(frame)) != "mqtt.setconfig")
    return false;
  auto cfg = extract_raw_value(frame, "config");
  if (!cfg || cfg->empty() || cfg->front() != '{')
    return false;
  auto ca = extract_raw_value(*cfg, "ssl_ca");
  if (!ca || *ca != "\"ca.pem\"")
    return false;
  const std::string server = to_lower(extract_str_raw(*cfg, "server"));
  static constexpr std::string_view PORT = ":8893";
  if (server.size() <= PORT.size() || server.compare(server.size() - PORT.size(), PORT.size(), PORT) != 0)
    return false;
  const std::string host = server.substr(0, server.size() - PORT.size());
  static constexpr std::string_view EF_DOMAIN = "ecoflow.com";
  static constexpr std::string_view EF_SUFFIX = ".ecoflow.com";
  if (host == EF_DOMAIN)
    return true;
  return host.size() > EF_SUFFIX.size() &&
         host.compare(host.size() - EF_SUFFIX.size(), EF_SUFFIX.size(), EF_SUFFIX) == 0;
}

std::string install_ca_and_rewrite(const std::string &req, const std::string &bundle, size_t chunk,
                                   const std::function<std::string(const std::string &)> &send, bool *ok) {
  // Rewrite first: if ssl_ca cannot be rewritten, uploading the CA would be useless.
  auto with_user_ca = rewrite_mqtt_ssl_ca(req, "user_ca.pem");
  if (!with_user_ca.has_value()) {
    if (ok != nullptr)
      *ok = false;
    return req;
  }
  bool good = !bundle.empty() && chunk > 0;
  uint32_t id = 1;
  for (size_t off = 0; good && off < bundle.size(); off += chunk, id++) {
    const std::string piece = bundle.substr(off, chunk);
    // Cumulative stored size after this piece (append:false replaces, append:true appends).
    auto len = put_user_ca_len(send(build_put_user_ca(id, piece, off > 0)));
    if (!len.has_value() || *len != off + piece.size())
      good = false;
  }
  if (ok != nullptr)
    *ok = good;
  if (good)
    return *with_user_ca;
  auto out = rewrite_mqtt_ssl_ca(req, "*");
  return out.has_value() ? *out : req;
}

std::optional<std::string> rewrite_mqtt_ssl_ca(const std::string &frame, const std::string &new_ca) {
  size_t cb, ce, sb, se;
  if (!value_span(frame, "config", 0, frame.size(), &cb, &ce) || frame[cb] != '{')
    return std::nullopt;
  if (!value_span(frame, "ssl_ca", cb, ce, &sb, &se) || frame[sb] != '"')
    return std::nullopt;
  std::string out = frame;
  out.replace(sb, se - sb, "\"" + new_ca + "\"");
  return out;
}

std::string build_put_user_ca(uint32_t id, const std::string &chunk, bool append) {
  return std::string("{\"id\":") + std::to_string(id) +
         ",\"src\":\"ef_proxy\",\"method\":\"Shelly.PutUserCA\",\"params\":{\"data\":\"" + json_escape(chunk) +
         "\",\"append\":" + (append ? "true" : "false") + "}}";
}

std::optional<uint32_t> put_user_ca_len(const std::string &resp) {
  auto res = extract_raw_value(resp, "result");
  if (!res || res->empty() || res->front() != '{')
    return std::nullopt;
  auto len = extract_raw_value(*res, "len");
  if (!len || len->empty() || len->size() > 9)
    return std::nullopt;
  uint32_t v = 0;
  for (char c : *len) {
    if (c < '0' || c > '9')
      return std::nullopt;
    v = v * 10 + static_cast<uint32_t>(c - '0');
  }
  return v;
}

std::optional<bool> mqtt_status_connected(const std::string &resp) {
  auto res = extract_raw_value(resp, "result");
  if (!res || res->empty() || res->front() != '{')
    return std::nullopt;
  auto c = extract_raw_value(*res, "connected");
  if (c && *c == "true")
    return true;
  if (c && *c == "false")
    return false;
  return std::nullopt;
}

}  // namespace esphome::ef_pro3em_proxy
