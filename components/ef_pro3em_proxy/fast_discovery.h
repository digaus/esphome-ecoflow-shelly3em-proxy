#pragma once
// Fast reconnect to the saved forward target (PLAN_C1). Pure logic, no ESPHome /
// ESP-IDF includes, host-tested by tests/host/test_fast_discovery.cpp.
//
// One attempt = (1) identity probe (Shelly.GetDeviceInfo) at the last known IP, if
// there is one -> (2) mDNS SRV query for the saved instance
// (<instance>._shelly._tcp.local) -> (3) mDNS A query for the SRV target host if the
// SRV answer carried no IPv4. The first success ends the attempt. The proxy does the
// I/O and reports every outcome; this class only sequences the steps and paces the
// attempts (at most one start per RETRY_MS, the first one at once). The probe runs in
// the first attempt that asks for it only (once per boot): a device that took over the
// saved IP gets one probe, not one every RETRY_MS.

#include <cstdint>

namespace esphome::ef_pro3em_proxy {

enum class FastStep : uint8_t { IDLE, PROBE, SRV, A };

class FastDiscovery {
 public:
  static constexpr uint32_t RETRY_MS = 15000;

  // Starts an attempt if none runs and RETRY_MS passed since the previous start
  // (wrap-safe). with_probe: a last known IP exists and is worth probing; honoured
  // once per object lifetime (= boot), later attempts start with the SRV query.
  bool start(uint32_t now, bool with_probe) {
    if (this->step_ != FastStep::IDLE)
      return false;
    if (this->started_ && now - this->last_start_ < RETRY_MS)
      return false;
    this->started_ = true;
    this->last_start_ = now;
    this->attempts_++;
    const bool probe = with_probe && !this->probe_spent_;
    this->probe_spent_ = this->probe_spent_ || probe;
    this->step_ = probe ? FastStep::PROBE : FastStep::SRV;
    return true;
  }

  FastStep step() const { return this->step_; }
  bool busy() const { return this->step_ != FastStep::IDLE; }
  uint32_t attempts() const { return this->attempts_; }

  // Outcome of the probe: matched -> done, else the SRV query. Ignored outside PROBE.
  FastStep probe_done(bool matched) {
    if (this->step_ == FastStep::PROBE)
      this->step_ = matched ? FastStep::IDLE : FastStep::SRV;
    return this->step_;
  }
  // Outcome of the SRV query: an IPv4 -> done; no IPv4 but a host name -> the A query;
  // nothing -> done (not found). Ignored outside SRV.
  FastStep srv_done(bool have_ipv4, bool have_host) {
    if (this->step_ == FastStep::SRV)
      this->step_ = (!have_ipv4 && have_host) ? FastStep::A : FastStep::IDLE;
    return this->step_;
  }
  // Outcome of the A query (found or not): done. Ignored outside A.
  FastStep a_done() {
    if (this->step_ == FastStep::A)
      this->step_ = FastStep::IDLE;
    return this->step_;
  }
  // A step could not be started (queue full, mdns_query_async_new failed): end the
  // attempt; the next one follows after RETRY_MS.
  void abort() { this->step_ = FastStep::IDLE; }

 protected:
  FastStep step_{FastStep::IDLE};
  bool started_{false};
  bool probe_spent_{false};
  uint32_t last_start_{0};
  uint32_t attempts_{0};
};

}  // namespace esphome::ef_pro3em_proxy
