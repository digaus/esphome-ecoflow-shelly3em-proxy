#include "discovery_util.h"
#include "rpc_util.h"

namespace esphome::ef_pro3em_proxy {

std::string mac_from_instance(const std::string &instance) {
  const auto dash = instance.find_last_of('-');
  if (dash == std::string::npos || instance.size() - dash - 1 != 12)
    return "";
  return to_upper(instance.substr(dash + 1));
}

std::optional<uint32_t> parse_ipv4(const std::string &s) {
  uint32_t out = 0;
  size_t i = 0;
  for (int field = 0; field < 4; field++) {
    if (field > 0) {
      if (i >= s.size() || s[i] != '.')
        return std::nullopt;
      i++;
    }
    // No leading zero in a multi-digit field: lwIP's inet_aton() reads it as octal.
    if (i + 1 < s.size() && s[i] == '0' && s[i + 1] >= '0' && s[i + 1] <= '9')
      return std::nullopt;
    uint32_t v = 0;
    size_t digits = 0;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9' && digits < 4) {
      v = v * 10 + static_cast<uint32_t>(s[i] - '0');
      i++;
      digits++;
    }
    if (digits == 0 || digits > 3 || v > 255)
      return std::nullopt;
    out = (out << 8) | v;
  }
  if (i != s.size())
    return std::nullopt;
  return out;
}

std::string saved_ip_for(const std::string &pref_instance, const std::string &pref_ip,
                         const std::string &saved_target) {
  if (pref_instance.empty() || saved_target.empty() || to_lower(pref_instance) != to_lower(saved_target))
    return "";
  const auto ip = parse_ipv4(pref_ip);
  if (!ip.has_value() || *ip == 0 || *ip == 0xFFFFFFFFu)
    return "";
  return pref_ip;
}

ProbeResult check_device_info(const std::string &resp, const std::string &instance) {
  ProbeResult out;
  if (resp.empty())
    return out;  // NO_ANSWER
  out.verdict = ProbeVerdict::MISMATCH;
  const std::string mac = mac_from_instance(instance);
  const auto result = extract_raw_value(resp, "result");
  if (mac.empty() || !result.has_value() || result->empty() || result->front() != '{')
    return out;
  const std::string id = extract_str_raw(*result, "id");
  const std::string got_mac = extract_str_raw(*result, "mac");
  if (id.empty() || to_lower(id) != to_lower(instance) || to_upper(got_mac) != mac)
    return out;
  out.verdict = ProbeVerdict::MATCH;
  out.app = extract_str_raw(*result, "app");
  return out;
}

bool answer_from_other_device(const std::string &resp, const std::string &expected_id) {
  if (expected_id.empty())
    return false;
  // No "src" = unverified: a real Shelly Gen2+ names itself in every HTTP RPC answer,
  // result and error alike (build/c1/real_meter_rpc_src.txt, Pro 3EM fw 2.2.1).
  const std::string src = extract_str_raw(resp, "src");
  return src.empty() || to_lower(src) != to_lower(expected_id);
}

std::string pick_target_ip(const std::vector<std::string> &announced, const std::string &current) {
  if (announced.empty())
    return "";
  if (!current.empty()) {
    for (const std::string &ip : announced) {
      if (ip == current)
        return current;
    }
  }
  return announced.front();
}

std::string wifi_status_ip(bool direct, const std::string &own_ip, const std::string &target_ip,
                           bool target_suspect) {
  if (direct && !target_ip.empty() && !target_suspect)
    return target_ip;
  return own_ip.empty() ? std::string("0.0.0.0") : own_ip;
}

uint32_t browse_max_results(uint32_t free_internal) {
  if (free_internal <= BROWSE_HEAP_RESERVE)
    return BROWSE_MIN_RESULTS;
  const uint32_t n = (free_internal - BROWSE_HEAP_RESERVE) / BROWSE_RESULT_BYTES;
  if (n < BROWSE_MIN_RESULTS)
    return BROWSE_MIN_RESULTS;
  return n > BROWSE_MAX_RESULTS ? BROWSE_MAX_RESULTS : n;
}

}  // namespace esphome::ef_pro3em_proxy
