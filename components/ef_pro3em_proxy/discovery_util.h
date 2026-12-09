#pragma once
// Forward-mode discovery helpers (PLAN_C1). Framework-free: no ESPHome / ESP-IDF
// includes, host-tested by tests/host/test_discovery_util.cpp.
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace esphome::ef_pro3em_proxy {

// MAC (12 upper-case characters) = the token after the last '-' of a Shelly mDNS
// instance label / device id, e.g. "shellypro3em-a1b2c3d4e5f6" -> "A1B2C3D4E5F6".
// "" if there is no '-' or the token is not exactly 12 characters. Same rule as the
// inline code in process_mdns_results_() before PLAN_C1 (no hex check).
std::string mac_from_instance(const std::string &instance);

// Strict dotted-quad IPv4: four decimal fields 0-255, 1-3 digits each, no leading zero
// (inet_aton() would read it as octal), nothing else.
// Returns the address as a.b.c.d -> (a << 24) | (b << 16) | (c << 8) | d.
std::optional<uint32_t> parse_ipv4(const std::string &s);

// Last known IP of the saved target from the persisted pair (pref_instance, pref_ip):
// pref_ip if pref_instance equals saved_target (case-insensitive, both non-empty) and
// pref_ip is a valid IPv4 other than 0.0.0.0 and 255.255.255.255; "" otherwise.
std::string saved_ip_for(const std::string &pref_instance, const std::string &pref_ip,
                         const std::string &saved_target);

// Identity probe of the saved target at its last known IP (Shelly.GetDeviceInfo).
enum class ProbeVerdict : uint8_t {
  MATCH,      // result.id == instance and result.mac == mac_from_instance(instance)
  MISMATCH,   // an answer, but not from the saved meter (or not a device-info result)
  NO_ANSWER,  // transport failure (empty body)
};
struct ProbeResult {
  ProbeVerdict verdict{ProbeVerdict::NO_ANSWER};
  std::string app;  // result.app on MATCH, else ""
};
// resp: raw HTTP body ("" = no answer). Both comparisons are case-insensitive. An
// instance without a usable MAC (mac_from_instance() == "") never matches.
ProbeResult check_device_info(const std::string &resp, const std::string &instance);

// Foreign-answer check of a forwarded response (PLAN_C1, forward to the selected
// target): true if the frame names a sender device ("src", the first such key, i.e. the
// top-level one in Shelly frames) that is not expected_id (case-insensitive), or carries
// no "src" at all (unverified: not JSON, a non-Shelly host). False only if "src" equals
// expected_id, or expected_id is empty (no target identity to compare against).
bool answer_from_other_device(const std::string &resp, const std::string &expected_id);

// IPv4 the selected target should use, from all IPv4s the meter announced in one mDNS
// result (list order, browse or SRV/A query): current if it is among them (a meter with
// two addresses, e.g. Ethernet + WiFi, keeps its target IP: no move, no NVS write), else
// the first announced one; "" if none. Pass current = "" for a meter that is not the
// selected target.
std::string pick_target_ip(const std::vector<std::string> &announced, const std::string &current);

// sta_ip of the forward proxy's locally answered WiFi.GetStatus (PLAN_C2).
// direct (lan_mode: direct): target_ip (the selected Shelly's IP), so the client talks to
// the real meter itself, also while the target is lost; own_ip while target_suspect (another
// device answers at target_ip) or if target_ip is empty (defensive).
// proxy (direct = false): own_ip, the client talks to the ESP's RPC server.
// "0.0.0.0" if the chosen value is empty (unchanged fallback).
std::string wifi_status_ip(bool direct, const std::string &own_ip, const std::string &target_ip,
                           bool target_suspect);

// max_results for the full _shelly._tcp browse, from the free internal heap in bytes:
// (free - BROWSE_HEAP_RESERVE) / BROWSE_RESULT_BYTES, clamped to
// [BROWSE_MIN_RESULTS, BROWSE_MAX_RESULTS]. BROWSE_MIN_RESULTS = the cap before PLAN_C1.
static constexpr uint32_t BROWSE_MIN_RESULTS = 20;
static constexpr uint32_t BROWSE_MAX_RESULTS = 100;
static constexpr uint32_t BROWSE_RESULT_BYTES = 512;   // estimate per result incl. heap overhead (PLAN_C1 A3)
static constexpr uint32_t BROWSE_HEAP_RESERVE = 40960;  // left free for everything else during the 2 s browse
uint32_t browse_max_results(uint32_t free_internal);

}  // namespace esphome::ef_pro3em_proxy
