#pragma once
// Log-redaction and MAC helpers (Plan B1). No ESPHome / ESP-IDF includes: this
// unit is compiled on the host by tests/host/test_rpc_util.cpp.
#include <string>

namespace esphome::ef_pro3em_proxy {

// Copy of `json` with every scalar value of `key` replaced by "***": quoted strings
// (escape-aware) and numbers. null / true / false, objects and arrays are left
// alone (so "pass":null stays diagnosable). For log output only.
std::string redact_string_values(const std::string &json, const std::string &key);
// Request frame for the VERBOSE raw log: "pass" and "ha1" values redacted, and
// for key uploads (method_lc contains "tls" and "key", e.g. shelly.puttlsclientkey,
// or contains "putuserca") also "data". method_lc = lower-case method name.
std::string redact_frame_for_log(const std::string &frame, const std::string &method_lc);
// 12 upper-hex digits from a MAC written with or without ':' / '-' separators,
// any case; "" if the result is not exactly 12 hex digits.
std::string normalize_mac12(const std::string &mac);

}  // namespace esphome::ef_pro3em_proxy
