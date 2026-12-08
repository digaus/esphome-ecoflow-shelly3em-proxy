#include "gen1_util.h"
#include "../ef_pro3em_proxy/rpc_util.h"

#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>

namespace esphome::ef_pro3em_meter {

using ef_pro3em_proxy::extract_raw_value;
using ef_pro3em_proxy::to_lower;

static constexpr size_t NPOS = std::string::npos;

std::string base64_encode(const std::string &in) {
  static const char TBL[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((in.size() + 2) / 3 * 4);
  size_t i = 0;
  for (; i + 2 < in.size(); i += 3) {
    const uint32_t n = (uint32_t(uint8_t(in[i])) << 16) | (uint32_t(uint8_t(in[i + 1])) << 8) | uint8_t(in[i + 2]);
    out += TBL[(n >> 18) & 63];
    out += TBL[(n >> 12) & 63];
    out += TBL[(n >> 6) & 63];
    out += TBL[n & 63];
  }
  const size_t rest = in.size() - i;
  if (rest == 1) {
    const uint32_t n = uint32_t(uint8_t(in[i])) << 16;
    out += TBL[(n >> 18) & 63];
    out += TBL[(n >> 12) & 63];
    out += "==";
  } else if (rest == 2) {
    const uint32_t n = (uint32_t(uint8_t(in[i])) << 16) | (uint32_t(uint8_t(in[i + 1])) << 8);
    out += TBL[(n >> 18) & 63];
    out += TBL[(n >> 12) & 63];
    out += TBL[(n >> 6) & 63];
    out += '=';
  }
  return out;
}

std::string gen1_status_request(const std::string &host, uint16_t port, const std::string &auth_b64) {
  std::string r = "GET /status HTTP/1.0\r\nHost: " + host;
  if (port != 80)
    r += ":" + std::to_string(port);
  r += "\r\n";
  if (!auth_b64.empty())
    r += "Authorization: Basic " + auth_b64 + "\r\n";
  r += "Connection: close\r\n\r\n";
  return r;
}

// Value of header `name_lc` (lower-case, without ':') in the lower-cased header
// block `hdr_lc` (starts with the status line, ends with "\r\n"), trimmed; NPOS-safe.
static bool header_value(const std::string &hdr_lc, const char *name_lc, std::string *val) {
  const std::string key = std::string("\r\n") + name_lc + ":";
  const size_t p = hdr_lc.find(key);
  if (p == NPOS)
    return false;
  size_t b = p + key.size();
  const size_t e = hdr_lc.find("\r\n", b);
  if (e == NPOS)
    return false;
  while (b < e && (hdr_lc[b] == ' ' || hdr_lc[b] == '\t'))
    b++;
  size_t t = e;
  while (t > b && (hdr_lc[t - 1] == ' ' || hdr_lc[t - 1] == '\t'))
    t--;
  *val = hdr_lc.substr(b, t - b);
  return true;
}

// De-chunks in[p..] into *out. With out == nullptr it only checks that the last
// (size 0) chunk is present; nothing is copied.
static bool dechunk(const std::string &in, size_t p, std::string *out) {
  if (out != nullptr)
    out->clear();
  for (;;) {
    const size_t eol = in.find("\r\n", p);
    if (eol == NPOS)
      return false;
    char *end = nullptr;
    const std::string size_txt = in.substr(p, eol - p);  // may carry ";ext"
    errno = 0;
    const unsigned long n = std::strtoul(size_txt.c_str(), &end, 16);
    if (end == size_txt.c_str() || errno != 0)
      return false;
    if (n == 0)
      return true;  // last chunk; trailers ignored
    const size_t data = eol + 2;
    if (n > in.size() || data + n + 2 > in.size() || in.compare(data + n, 2, "\r\n") != 0)
      return false;
    if (out != nullptr)
      out->append(in, data, n);
    p = data + n + 2;
  }
}

// Lower-cased header block (status line .. last header line + "\r\n") and the
// offset of the body; false while the header terminator is missing.
static bool split_head(const std::string &raw, std::string *hdr_lc, size_t *body_at) {
  const size_t hdr_end = raw.find("\r\n\r\n");
  if (hdr_end == NPOS)
    return false;
  *hdr_lc = to_lower(raw.substr(0, hdr_end + 2));
  *body_at = hdr_end + 4;
  return true;
}

enum class Framing : uint8_t { TO_EOF, LENGTH, CHUNKED, BAD_LENGTH };

static Framing framing(const std::string &hdr_lc, unsigned long *len) {
  std::string v;
  if (header_value(hdr_lc, "transfer-encoding", &v) && v.find("chunked") != NPOS)
    return Framing::CHUNKED;
  if (!header_value(hdr_lc, "content-length", &v))
    return Framing::TO_EOF;  // HTTP/1.0 style: body ends at EOF
  char *end = nullptr;
  errno = 0;
  *len = std::strtoul(v.c_str(), &end, 10);
  if (v.empty() || *end != '\0' || errno != 0)
    return Framing::BAD_LENGTH;
  return Framing::LENGTH;
}

bool http_response_complete(const std::string &raw) {
  std::string hdr_lc;
  size_t at = 0;
  if (!split_head(raw, &hdr_lc, &at))
    return false;
  unsigned long n = 0;
  switch (framing(hdr_lc, &n)) {
    case Framing::LENGTH:
      return raw.size() - at >= n;
    case Framing::CHUNKED:
      return dechunk(raw, at, nullptr);
    case Framing::TO_EOF:
    case Framing::BAD_LENGTH:
      return false;  // EOF (or the timeout) decides
  }
  return false;
}

bool parse_http_response(const std::string &raw, int *status, std::string *body) {
  if (raw.compare(0, 7, "HTTP/1.") != 0 || raw.size() < 12 || raw[8] != ' ')
    return false;
  for (int k = 9; k < 12; k++) {
    if (!std::isdigit(static_cast<unsigned char>(raw[k])))
      return false;
  }
  std::string hdr_lc;
  size_t at = 0;
  if (!split_head(raw, &hdr_lc, &at))
    return false;
  // The body is copied straight out of `raw` (no intermediate copy: heap peak).
  unsigned long n = 0;
  switch (framing(hdr_lc, &n)) {
    case Framing::CHUNKED:
      if (!dechunk(raw, at, body))
        return false;
      break;
    case Framing::LENGTH:
      if (raw.size() - at < n)
        return false;  // truncated
      body->assign(raw, at, n);
      break;
    case Framing::TO_EOF:
      body->assign(raw, at, NPOS);
      break;
    case Framing::BAD_LENGTH:
      return false;
  }
  *status = (raw[9] - '0') * 100 + (raw[10] - '0') * 10 + (raw[11] - '0');
  return true;
}

// One past the end of the object/array starting at s[i] ('{' or '['), string-aware; NPOS if unbalanced.
static size_t compound_end(const std::string &s, size_t i) {
  int depth = 0;
  bool in_str = false;
  for (size_t j = i; j < s.size(); j++) {
    const char c = s[j];
    if (in_str) {
      if (c == '\\')
        j++;
      else if (c == '"')
        in_str = false;
      continue;
    }
    if (c == '"') {
      in_str = true;
    } else if (c == '{' || c == '[') {
      depth++;
    } else if (c == '}' || c == ']') {
      if (--depth == 0)
        return j + 1;
    }
  }
  return NPOS;
}

static size_t skip_ws(const std::string &s, size_t i) {
  while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n'))
    i++;
  return i;
}

// Numeric value of `key` in the flat object `obj`; NAN if absent or not a finite JSON number.
static double num_field(const std::string &obj, const char *key) {
  const auto raw = extract_raw_value(obj, key);
  if (!raw || raw->empty())
    return NAN;
  const char c = (*raw)[0];
  if (c != '-' && !std::isdigit(static_cast<unsigned char>(c)))
    return NAN;  // null, true/false, quoted string, object
  char *end = nullptr;
  const double v = std::strtod(raw->c_str(), &end);
  if (end != raw->c_str() + raw->size() || !std::isfinite(v))
    return NAN;
  return v;
}

bool parse_gen1_status(const std::string &body, SampleIn *out, const char **why) {
  const auto arr = extract_raw_value(body, "emeters");
  if (!arr || arr->empty() || (*arr)[0] != '[') {
    *why = "no \"emeters\" array";
    return false;
  }
  SampleIn s;
  size_t n = 0;
  size_t p = skip_ws(*arr, 1);
  while (p < arr->size() && (*arr)[p] != ']') {
    if ((*arr)[p] != '{') {
      *why = "\"emeters\" element is not an object";
      return false;
    }
    const size_t e = compound_end(*arr, p);
    if (e == NPOS) {
      *why = "\"emeters\" element is not an object";
      return false;
    }
    if (n >= 3) {
      *why = "expected 3 emeters (Shelly 3EM)";
      return false;
    }
    const std::string obj = arr->substr(p, e - p);
    const auto valid = extract_raw_value(obj, "is_valid");
    if (valid && *valid == "false") {
      *why = "an emeter reports is_valid:false";
      return false;
    }
    const double power = num_field(obj, "power");
    if (std::isnan(power)) {
      *why = "an emeter has no numeric \"power\"";
      return false;
    }
    s.ph[n].power = static_cast<float>(power);
    s.ph[n].voltage = static_cast<float>(num_field(obj, "voltage"));
    s.ph[n].current = static_cast<float>(num_field(obj, "current"));
    s.ph[n].pf = static_cast<float>(num_field(obj, "pf"));
    s.en[n].act = num_field(obj, "total");
    s.en[n].act_ret = num_field(obj, "total_returned");
    n++;
    p = skip_ws(*arr, e);
    if (p < arr->size() && (*arr)[p] == ',')
      p = skip_ws(*arr, p + 1);
  }
  if (n != 3) {
    *why = "expected 3 emeters (Shelly 3EM)";
    return false;
  }
  *out = s;
  return true;
}

}  // namespace esphome::ef_pro3em_meter
