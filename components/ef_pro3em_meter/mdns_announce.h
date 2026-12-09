#pragma once
// mDNS announcement records of the virtual meter (PLAN_C1 Task 6, `mdns_announce: true`).
// Pure, header-only, no ESPHome / ESP-IDF includes: host-tested by
// tests/host/test_mdns_announce.cpp. The registration itself (mdns_service_add) lives
// in ef_pro3em_meter.cpp under USE_EF_METER_MDNS.
//
// Record set (PLAN_C1 A9-A11; only the TXT key "app" is verified on real meters, the
// rest is conjecture): instance = the EcoFlow device id ("ecoflowpro3em-<maclower>",
// the same id Shelly.GetDeviceInfo reports), services _shelly._tcp and _http._tcp,
// port = the Shelly RPC port (ef_pro3em_proxy rpc_port), TXT gen / app / ver on both.
// Host name: the ESPHome node name (unchanged, so ESPHome OTA / API keep working).

// esphome.h includes every header of the component directory; parse the body only in
// announce builds (meter builds always define USE_EF_RPC_BACKEND) and on the host.
#if defined(USE_EF_METER_MDNS) || !defined(USE_EF_RPC_BACKEND)

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace esphome::ef_pro3em_meter {

struct AnnounceSpec {
  std::string instance;  // service instance label
  uint16_t port{80};
  std::vector<std::pair<std::string, std::string>> txt;  // key, value
};

// Service types announced, all with proto "_tcp".
static constexpr const char *const ANNOUNCE_SERVICES[] = {"_shelly", "_http"};
static constexpr size_t ANNOUNCE_SERVICE_COUNT = sizeof(ANNOUNCE_SERVICES) / sizeof(ANNOUNCE_SERVICES[0]);

// Retry policy of the registration (ef_pro3em_meter.cpp): one try per ANNOUNCE_RETRY_MS;
// ESP_ERR_INVALID_STATE (mDNS not running) is retried without limit (it returns at
// once); any other error (ESP_ERR_NO_MEM: no service slot or memory,
// ESP_ERR_INVALID_ARG: service already exists) at most ANNOUNCE_MAX_FAILURES times in total.
static constexpr uint32_t ANNOUNCE_RETRY_MS = 5000;
static constexpr uint8_t ANNOUNCE_MAX_FAILURES = 3;

inline AnnounceSpec build_announce(const std::string &ef_id, const std::string &app, const std::string &ver,
                                   uint16_t port) {
  AnnounceSpec s;
  s.instance = ef_id;
  s.port = port;
  s.txt = {{"gen", "2"}, {"app", app}, {"ver", ver}};
  return s;
}

// One DNS label for the instance (1..63 bytes), a port, and every TXT string
// "key=value" within 255 bytes (RFC 6763 6.1) with a non-empty key without '='.
inline bool announce_valid(const AnnounceSpec &s) {
  if (s.instance.empty() || s.instance.size() > 63 || s.port == 0)
    return false;
  for (const auto &kv : s.txt) {
    if (kv.first.empty() || kv.first.find('=') != std::string::npos || kv.first.size() + 1 + kv.second.size() > 255)
      return false;
  }
  return true;
}

}  // namespace esphome::ef_pro3em_meter

#endif  // USE_EF_METER_MDNS || !USE_EF_RPC_BACKEND
