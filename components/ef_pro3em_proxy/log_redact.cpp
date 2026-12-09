// Log-redaction and MAC helpers (Plan B1). Kept out of rpc_util.cpp on purpose:
// adding code to that translation unit changed the forward builds' Flash size
// (GCC per-TU codegen), and forward size identity is a plan requirement.
// Framework-free: compiled on the host by tests/host/test_rpc_util.cpp.
#include "log_redact.h"

#include <cctype>

namespace esphome::ef_pro3em_proxy {

static constexpr size_t NPOS = std::string::npos;

// skip_ws() / value_end(): private copies of the rpc_util.cpp helpers (same rules).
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
    if (v >= out.size())
      continue;
    const char f = out[v];
    if (f == '{' || f == '[' || f == 'n' || f == 't' || f == 'f' || f == '}' || f == ']' || f == ',')
      continue;  // object / array / null / true / false stay visible (malformed: nothing to hide)
    size_t e = value_end(out, v);
    if (e == NPOS)
      return out.substr(0, v) + "\"***\"";  // unterminated: cut the rest
    out.replace(v, e - v, "\"***\"");
    p = v + 5;
  }
  return out;
}

std::string redact_frame_for_log(const std::string &frame, const std::string &method_lc) {
  std::string out = redact_string_values(redact_string_values(frame, "pass"), "ha1");
  const bool key_upload = (method_lc.find("tls") != NPOS && method_lc.find("key") != NPOS) ||
                          method_lc.find("putuserca") != NPOS;
  if (key_upload)
    out = redact_string_values(out, "data");
  return out;
}

std::string normalize_mac12(const std::string &mac) {
  std::string o;
  for (char c : mac) {
    if (c == ':' || c == '-')
      continue;
    if (!std::isxdigit(static_cast<unsigned char>(c)) || o.size() == 12)
      return "";
    o += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  }
  return o.size() == 12 ? o : "";
}

}  // namespace esphome::ef_pro3em_proxy
