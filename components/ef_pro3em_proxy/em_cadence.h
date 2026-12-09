#pragma once

// Change-driven em:0 notification cadence (PLAN_B5, Human decisions 2026-12-09). Pure
// logic, no ESPHome / ESP-IDF includes (host-tested, tests/host/test_em_cadence.cpp).
// Used by the virtual meter's MQTT link (NotifyStatus em:0) and by the proxy's
// virtual-meter WebSocket NotifyStatus. A frame is due when the em:0 values differ from
// the last sent ones (fingerprint: ef_pro3em_meter::em_fingerprint()), when nothing was
// sent yet, or when the optional minimum cadence elapsed; never sooner than MIN_GAP_MS
// after the last send or skip. Times are millis() values, differences unsigned (wrap-safe).
// Header-only and unused by forward builds (no code is emitted there).

#include <cstdint>

namespace esphome::ef_pro3em_proxy {

class EmCadence {
 public:
  // Fixed lower bound between two frames (Human decision 2026-12-09; not a YAML option).
  static constexpr uint32_t MIN_GAP_MS = 1000;

  // fp: fingerprint of the values that would be sent now. min_cadence_ms: send at least
  // this often without a change; 0 = off (only on change).
  bool due(uint32_t now, uint32_t fp, uint32_t min_cadence_ms) {
    if (this->gap_open(now))
      return false;
    if (!this->has_ref_ || fp != this->last_fp_)
      return true;
    return min_cadence_ms != 0 && now - this->last_ms_ >= min_cadence_ms;
  }
  // True while MIN_GAP_MS since the last send/skip has not passed: due() is false for any
  // fp, so callers may skip computing the fingerprint (code review cycle 1 NB2).
  bool gap_open(uint32_t now) {
    if (this->attempted_ && !this->gap_done_) {
      if (now - this->last_ms_ < MIN_GAP_MS)
        return true;
      this->gap_done_ = true;  // latched: a millis() wrap after a long silence cannot re-close it
    }
    return false;
  }
  // A frame carrying values with fingerprint fp was handed to the transport.
  void mark_sent(uint32_t now, uint32_t fp) {
    this->start_gap_(now);
    this->has_ref_ = true;
    this->last_fp_ = fp;
  }
  // A due frame was skipped (low heap): retried MIN_GAP_MS later, also without a change.
  void mark_skipped(uint32_t now) {
    this->start_gap_(now);
    this->has_ref_ = false;
  }
  // The receivers changed (a WS client identified itself): the next frame is due as soon
  // as the gap allows, also without a change.
  void invalidate() { this->has_ref_ = false; }

 protected:
  void start_gap_(uint32_t now) {
    this->attempted_ = true;
    this->gap_done_ = false;
    this->last_ms_ = now;
  }
  bool attempted_{false};  // a frame was sent or skipped at last_ms_
  bool gap_done_{false};   // MIN_GAP_MS since last_ms_ has passed (latched)
  bool has_ref_{false};    // last_fp_ holds the values the receivers have
  uint32_t last_ms_{0};
  uint32_t last_fp_{0};
};

}  // namespace esphome::ef_pro3em_proxy
