#pragma once
// Data-source interface of the virtual meter. Implemented by PLAN_B2 (Shelly
// 3EM Gen1 over HTTP) and PLAN_B3 (Home Assistant / ESPHome sensors). B1 has no
// implementation: the example YAML feeds samples from a lambda instead.
#include "em_model.h"

namespace esphome::ef_pro3em_meter {

class EfPro3emMeter;

// Owned by the generated code (cg.new_Pvariable), NOT a registered Component:
// EfPro3emMeter drives it. All calls happen on the ESPHome main loop.
class EmSource {
 public:
  virtual ~EmSource() = default;
  // From EfPro3emMeter::setup(), which runs at setup_priority::DATA, i.e. BEFORE
  // WiFi / lwIP are up. Keep `meter` for publishing. Open NO sockets here.
  virtual void setup(EfPro3emMeter *meter) = 0;
  // From EfPro3emMeter::loop(). Must not block.
  // Network timing: loop() can run before WiFi / lwIP are up, because
  // Application::setup() already loops the components that are set up while a
  // later one is still in setup(). Gate every network action on
  // App.is_setup_complete() AND a connected WiFi STA, like the proxy's lazy
  // server start (ef_pro3em_proxy.cpp:409-425).
  // Reporting:
  //  - meter->publish_sample(sample) for a valid acquisition (all three phase
  //    powers finite). Publish at least once per stale_timeout while the data is
  //    valid, also when the values did not change.
  //  - meter->publish_failure() for a failed acquisition. Informational only: it
  //    is counted (fail_count(), dump_config, DEBUG log) and does not change
  //    staleness; that stays timeout-driven.
  //  - meter->mark_stale() when the data is known to be invalid NOW (e.g. PLAN_B3:
  //    HA API disconnected). The meter then serves the on_stale policy at once,
  //    as if stale_timeout had elapsed, until the next valid publish_sample().
  virtual void loop() = 0;
  // "shelly_gen1" | "sensors" (dump_config / logs).
  virtual const char *source_name() const = 0;
  // From EfPro3emMeter::dump_config(); no secrets.
  virtual void dump_config() {}
};

}  // namespace esphome::ef_pro3em_meter
