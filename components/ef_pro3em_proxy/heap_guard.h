#pragma once

// Heap guard for periodic notifications (PLAN_B4 Task 5b). Pure logic, no ESPHome /
// ESP-IDF includes (host-tested, tests/host/test_heap_guard.cpp). Exceptions are
// disabled in the ESP-IDF build, so a failed std::string allocation aborts (gate run
// 2026-12-08 11:13: virtual_notify_tick_ -> rpc_shelly_status_ -> result_envelope ->
// operator new -> abort). The caller reads the largest free internal heap block right
// before it builds a periodic frame and skips the frame when the block is too small.
// A snapshot, not a reservation: allocations in other tasks can still race it.

#include <cstdint>

namespace esphome::ef_pro3em_proxy {

class HeapGuard {
 public:
  // Sizing: the largest periodic frame is the Shelly.GetStatus based NotifyStatus /
  // NotifyFullStatus (captured 1693-1719 B, docs/research/ecoflow_mqtt_protocol.md:81).
  // Building it by appends holds the old and the grown buffer at once (up to ~2x),
  // plus one copy per WS client / TxItem: well below 8 KB. The other 8 KB are left
  // for concurrent allocators (mbedTLS records, esp-mqtt, httpd, Bluedroid); that
  // headroom is a conjecture, not a measurement (Task 5b Step 10 P2b reports the skips).
  static constexpr uint32_t NOTIFY_MIN_BLOCK = 16 * 1024;
  static constexpr uint32_t WARN_INTERVAL_MS = 60000;

  // largest_block: heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL).
  // false: skip this frame (counted).
  bool allow(uint32_t largest_block) {
    if (largest_block >= NOTIFY_MIN_BLOCK)
      return true;
    this->pending_++;
    this->total_++;
    this->last_block_ = largest_block;
    return false;
  }

  // Rate-limited WARN: true at most once per WARN_INTERVAL_MS (the first skip warns at
  // once). *n = skips since the last WARN, *block = largest block at the last skip.
  bool take_warn(uint32_t now, uint32_t *n, uint32_t *block) {
    if (this->pending_ == 0)
      return false;
    if (this->warned_ && now - this->last_warn_ < WARN_INTERVAL_MS)
      return false;
    this->warned_ = true;
    this->last_warn_ = now;
    *n = this->pending_;
    *block = this->last_block_;
    this->pending_ = 0;
    return true;
  }

  // Skips since boot (for the device report).
  uint32_t total() const { return this->total_; }

 protected:
  uint32_t pending_{0};
  uint32_t total_{0};
  uint32_t last_block_{0};
  uint32_t last_warn_{0};
  bool warned_{false};
};

}  // namespace esphome::ef_pro3em_proxy
