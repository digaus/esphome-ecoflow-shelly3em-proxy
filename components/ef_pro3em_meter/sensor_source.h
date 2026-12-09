#pragma once
// Home Assistant / ESPHome sensor source of the virtual meter (PLAN_B3).
// Compiled only when the YAML has `ef_pro3em_meter: sensors:`, which emits
// USE_EF_METER_SENSORS (esphome.h includes every component header, so the
// sensor include below must not be reached in other builds).
#include "esphome/core/defines.h"

#ifdef USE_EF_METER_SENSORS

#include "esphome/components/sensor/sensor.h"

#include "em_source.h"
#include "sensor_assembly.h"

namespace esphome::ef_pro3em_meter {

class SensorSource : public EmSource {
 public:
  // ---- codegen (source_sensors.py) ----
  // phase 0..2, field = SensorField, scale = unit factor to the base unit,
  // is_ha = the sensor is `platform: homeassistant` (freshness rule; only
  // used for the power slot).
  void set_sensor(uint8_t phase, uint8_t field, sensor::Sensor *s, float scale, bool is_ha);
  void set_total_mode(bool total) { this->readings_.total_mode = total; }
  void set_total_split(TotalSplit s) { this->readings_.total_split = s; }  // PLAN_B5
  void set_energy_total(bool t) { this->readings_.energy_total = t; }  // PLAN_B5 Task 5
  void set_update_interval(uint32_t ms) { this->update_interval_ = ms; }
  // The meter's stale_timeout: a local power sensor without a state callback
  // for this long is not fresh, so nothing is published.
  void set_stale_timeout(uint32_t ms) { this->max_age_ = ms; }
  // true when at least one power slot (power / total_power) is `platform:
  // homeassistant`. Optional HA slots do not count: when they go NaN they are
  // absent (review NB2).
  void set_require_api(bool require) { this->require_api_ = require; }

  // ---- EmSource ----
  void setup(EfPro3emMeter *meter) override;
  void loop() override;
  const char *source_name() const override { return "sensors"; }
  void dump_config() override;

 protected:
  // A power change publishes SETTLE_MS after the FIRST pending change, so the
  // three per-phase updates Home Assistant sends one by one land in one sample.
  // This also caps change-driven publishes at about 10 Hz.
  static constexpr uint32_t SETTLE_MS = 100;

  bool link_ok_() const;
  void on_power_update_(int phase);
  void log_result_(AssembleResult r, int bad_phase);

  EfPro3emMeter *meter_{nullptr};
  sensor::Sensor *sensors_[3][NUM_FIELDS]{};
  SensorReadings readings_;
  uint32_t update_interval_{1000};
  uint32_t max_age_{15000};
  uint32_t last_publish_{0};
  uint32_t pending_since_{0};
  bool pending_{false};
  bool require_api_{false};
  bool link_was_ok_{false};
  bool logged_any_{false};
  AssembleResult logged_result_{AssembleResult::OK};
  int logged_bad_phase_{-1};
};

}  // namespace esphome::ef_pro3em_meter

#endif  // USE_EF_METER_SENSORS
