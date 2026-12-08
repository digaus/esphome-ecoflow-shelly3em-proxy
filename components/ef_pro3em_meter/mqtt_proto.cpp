#include "mqtt_proto.h"
#include "../ef_pro3em_proxy/rpc_util.h"

#include <cstdio>
#include <cstring>

namespace esphome::ef_pro3em_meter {

using ef_pro3em_proxy::json_escape;

static bool parse_server(const std::string &server, bool tls, std::string *host, uint16_t *port) {
  if (server.empty() || server.find("://") != std::string::npos)
    return false;
  for (char ch : server) {
    if (ch == ' ' || ch == '/' || static_cast<unsigned char>(ch) < 0x21)
      return false;
  }
  const size_t colon = server.find(':');
  if (colon == std::string::npos) {
    *host = server;
    *port = tls ? 8883 : 1883;
    return true;
  }
  if (colon == 0 || server.find(':', colon + 1) != std::string::npos)
    return false;  // empty host or IPv6 literal
  const std::string p = server.substr(colon + 1);
  if (p.empty() || p.size() > 5)
    return false;
  uint32_t v = 0;
  for (char ch : p) {
    if (ch < '0' || ch > '9')
      return false;
    v = v * 10 + static_cast<uint32_t>(ch - '0');
  }
  if (v == 0 || v > 65535)
    return false;
  *host = server.substr(0, colon);
  *port = static_cast<uint16_t>(v);
  return true;
}

static bool valid_topic_prefix(const std::string &p) {
  if (p.empty() || p.size() > 200)
    return false;
  for (char ch : p) {
    if (ch == '+' || ch == '#' || static_cast<unsigned char>(ch) < 0x20)
      return false;
  }
  return true;
}

ConnPlan plan_connection(const MqttConfig &c, bool allow_insecure, const std::string &device_id) {
  ConnPlan p;
  if (!c.enable) {
    p.err = "disabled";
    return p;
  }
  if (!c.armed) {  // stored before B4 or without a client (PLAN_B4 Task 5a): kept, never used to connect
    p.err = "not armed";
    return p;
  }
  if (!c.pass.empty()) {
    p.tls = TlsMode::VERIFY_ECOFLOW_CA;  // security contract: never PLAIN / INSECURE with a pass
  } else if (c.ssl_ca.empty()) {
    p.tls = TlsMode::PLAIN;
  } else if (c.ssl_ca == "*") {
    p.tls = allow_insecure ? TlsMode::INSECURE : TlsMode::VERIFY_ECOFLOW_CA;
  } else {
    p.tls = TlsMode::VERIFY_ECOFLOW_CA;
  }
  if (!parse_server(c.server, p.tls != TlsMode::PLAIN, &p.host, &p.port)) {
    p.err = "invalid server";
    return p;
  }
  p.client_id = c.client_id.empty() ? device_id : c.client_id;
  p.prefix = c.topic_prefix.empty() ? device_id : c.topic_prefix;
  if (p.client_id.empty()) {
    p.err = "no client_id";
    return p;
  }
  if (!valid_topic_prefix(p.prefix)) {
    p.err = "invalid topic_prefix";
    return p;
  }
  p.ok = true;
  return p;
}

const char *tls_mode_name(TlsMode m) {
  switch (m) {
    case TlsMode::PLAIN: return "plain";
    case TlsMode::INSECURE: return "tls-insecure";
    default: return "tls-ecoflow-ca";
  }
}

Topics make_topics(const std::string &prefix) {
  return Topics{prefix + "/online", prefix + "/rpc", prefix + "/events/rpc", prefix + "/events"};
}

std::string reply_topic(const std::string &src_raw) {
  if (src_raw.empty() || src_raw.size() > 252)
    return "";
  for (char ch : src_raw) {
    if (ch == '\\' || ch == '+' || ch == '#' || static_cast<unsigned char>(ch) < 0x20)
      return "";
  }
  return src_raw + "/rpc";
}

uint32_t backoff_ms(uint32_t failures) {
  if (failures == 0)
    return 0;
  if (failures >= 7)
    return 300000;
  return 5000u << (failures - 1);  // 5, 10, 20, 40, 80, 160 s
}

uint32_t failures_after_disconnect(uint32_t failures, bool session_was_up, uint32_t session_up_ms) {
  if (session_was_up && session_up_ms >= MIN_STABLE_SESSION_MS)
    failures = 0;  // a stable session ended: the ladder starts again
  return failures == UINT32_MAX ? failures : failures + 1;
}

bool ChunkAssembler::feed(const char *topic, size_t topic_len, const char *data, size_t len, size_t offset,
                          size_t total, std::string *topic_out, std::string *payload_out) {
  if (offset == 0) {
    if (this->active_)
      this->dropped_++;  // previous message never completed
    this->active_ = total <= this->max_;
    if (!this->active_) {
      this->dropped_++;
      return false;
    }
    this->topic_.assign(topic != nullptr ? topic : "", topic != nullptr ? topic_len : 0);
    this->buf_.clear();
    this->buf_.reserve(total);  // one allocation instead of realloc copies per chunk
    this->total_ = total;
  } else if (!this->active_) {
    return false;  // tail of a dropped message
  }
  if (offset != this->buf_.size() || this->buf_.size() + len > this->total_) {
    this->active_ = false;
    this->dropped_++;
    return false;
  }
  this->buf_.append(data, len);
  if (this->buf_.size() < this->total_)
    return false;
  this->active_ = false;
  *topic_out = std::move(this->topic_);
  *payload_out = std::move(this->buf_);
  this->topic_.clear();
  this->buf_.clear();
  return true;
}

std::string format_ts(int64_t unix_ms) {
  if (unix_ms < 0)
    return "0";
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%lld.%02d", static_cast<long long>(unix_ms / 1000),
                static_cast<int>((unix_ms % 1000) / 10));
  return buf;
}

// Frame start {"src":"<src>","dst":"<dst>","method":"<method>","params": appended to a
// string reserved for the whole frame (extra = bytes that follow), so the 1 Hz em:0
// path allocates once (append-only, no operator+ temporaries).
static std::string head(const std::string &src, const std::string &dst, const char *method, size_t extra) {
  const std::string s_esc = json_escape(src), d_esc = json_escape(dst);
  std::string s;
  s.reserve(48 + s_esc.size() + d_esc.size() + std::strlen(method) + extra);
  s += "{\"src\":\"";
  s += s_esc;
  s += "\",\"dst\":\"";
  s += d_esc;
  s += "\",\"method\":\"";
  s += method;
  s += "\",\"params\":";
  return s;
}

std::string notify_status_frame(const std::string &src, const std::string &dst, const std::string &ts,
                                const std::string &component, const std::string &json) {
  std::string s = head(src, dst, "NotifyStatus", 16 + ts.size() + component.size() + json.size());
  s += "{\"ts\":";
  s += ts;
  s += ",\"";
  s += component;
  s += "\":";
  s += json;
  s += "}}";
  return s;
}

// Index of the '}' that closes the object starting at s[0] (string- and escape-aware
// bracket matching); npos if s does not start with a balanced object. This checks
// bracket balance only, NOT JSON validity ({x} or {"a":} pass): it guards against a
// truncated or concatenated status, and the input is our own shelly_status_result().
static size_t object_end(const std::string &s) {
  if (s.empty() || s[0] != '{')
    return std::string::npos;
  int depth = 0;
  bool in_str = false;
  for (size_t i = 0; i < s.size(); i++) {
    const char ch = s[i];
    if (in_str) {
      if (ch == '\\')
        i++;  // skip the escaped character
      else if (ch == '"')
        in_str = false;
      continue;
    }
    if (ch == '"') {
      in_str = true;
    } else if (ch == '{' || ch == '[') {
      depth++;
    } else if (ch == '}' || ch == ']') {
      if (--depth == 0)
        return ch == '}' ? i : std::string::npos;
      if (depth < 0)
        return std::string::npos;
    }
  }
  return std::string::npos;
}

std::string notify_full_status_frame(const std::string &src, const std::string &dst, const std::string &ts,
                                     const std::string &status_result) {
  std::string body = status_result;
  const size_t last = body.find_last_not_of(" \t\r\n");
  if (last == std::string::npos || object_end(body) != last)
    body = "{}";  // not exactly one balanced object (truncated, trailing data, garbage)
  else
    body.resize(last + 1);
  const bool empty = body.find_first_not_of(" \t\r\n", 1) == body.size() - 1;
  std::string s = head(src, dst, "NotifyFullStatus", 16 + ts.size() + body.size());
  s += "{\"ts\":";
  s += ts;
  if (!empty)
    s += ',';
  s.append(body, 1, std::string::npos);
  s += '}';
  return s;
}

std::string notify_event_frame(const std::string &src, const std::string &dst, const std::string &ts,
                               const std::string &events_array) {
  std::string s = head(src, dst, "NotifyEvent", 24 + ts.size() + events_array.size());
  s += "{\"ts\":";
  s += ts;
  s += ",\"events\":";
  s += events_array;
  s += "}}";
  return s;
}

bool em_notify_due(uint32_t ms_since_last, uint32_t interval_ms) { return ms_since_last >= interval_ms; }

EmAction em_action(bool notify, bool valid, bool quiet, bool full_pending, uint32_t since_ms, uint32_t interval_ms) {
  if (!notify || quiet)
    return EmAction::NONE;
  if (full_pending)
    return EmAction::FULL_STATUS;
  if (!valid)
    return EmAction::NONE;
  return em_notify_due(since_ms, interval_ms) ? EmAction::EM : EmAction::NONE;
}

}  // namespace esphome::ef_pro3em_meter
