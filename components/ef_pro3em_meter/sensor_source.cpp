#include "sensor_source.h"

#ifdef USE_EF_METER_SENSORS

#include "ef_pro3em_meter.h"

#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#ifdef USE_API
#include "esphome/components/api/api_server.h"
#endif

#include <cmath>

namespace esphome::ef_pro3em_meter {

ESPHOME_LOG_TAG(TAG, "ef_pro3em_meter.sensors");

static const char *const PHASE_NAMES[3] = {"a", "b", "c"};
static const char *const FIELD_NAMES[NUM_FIELDS] = {"power",     "voltage", "current",        "power_factor",
                                                    "frequency", "energy",  "energy_returned"};

void SensorSource::set_sensor(uint8_t phase, uint8_t field, sensor::Sensor *s, float scale, bool is_ha) {
  if (phase >= 3 || field >= NUM_FIELDS || s == nullptr)
    return;
  this->sensors_[phase][field] = s;
  this->readings_.has[phase][field] = true;
  this->readings_.scale[phase][field] = scale;
  if (field == FIELD_POWER)
    this->readings_.fresh[phase].is_ha = is_ha;
}

void SensorSource::setup(EfPro3emMeter *meter) {
  // No network / socket work here (EmSource rule). Registering a state
  // callback is plain memory; the sensors' own setup() may run later.
  this->meter_ = meter;
  for (int p = 0; p < 3; p++) {
    sensor::Sensor *s = this->sensors_[p][FIELD_POWER];
    if (s != nullptr)
      s->add_on_state_callback([this, p](float) { this->on_power_update_(p); });
  }
  this->last_publish_ = millis() - this->update_interval_;  // first due loop publishes at once
}

void SensorSource::on_power_update_(int phase) {
  // Fires on every published state, also an unchanged or NAN one (sensor.cpp).
  const uint32_t now = millis();
  note_power_update(&this->readings_, phase, now);
  if (!this->pending_) {
    this->pending_ = true;
    this->pending_since_ = now;  // settle from the first change of a burst
  }
}

void SensorSource::loop() {
  if (!App.is_setup_complete())
    return;
  const uint32_t now = millis();

  // Link state on every loop, not only when a publish is due.
  const bool link = this->link_ok_();
  if (link != this->link_was_ok_) {
    this->link_was_ok_ = link;
    if (!link) {
      // Human decision: an HA API disconnect counts as stale at once.
      on_ha_link_lost(&this->readings_);  // reconnect hold-off: each HA power slot must fire again
      this->meter_->publish_failure();
      this->meter_->mark_stale();
      this->log_result_(AssembleResult::LINK_DOWN, -1);
    } else if (this->require_api_) {
      ESP_LOGI(TAG, "Home Assistant API connected: waiting for the first state of every HA power sensor");
    }
  }

  if (!publish_due(now, this->last_publish_, this->pending_, this->pending_since_, this->update_interval_, SETTLE_MS))
    return;
  this->last_publish_ = now;
  this->pending_ = false;

  SampleIn sample;
  int bad_phase = -1;
  AssembleResult r;
  if (!link) {
    r = AssembleResult::LINK_DOWN;
  } else if ((bad_phase = check_power_freshness(&this->readings_, link, now, this->max_age_)) >= 0) {
    r = AssembleResult::NOT_FRESH;
  } else {
    for (int p = 0; p < 3; p++) {
      for (int f = 0; f < NUM_FIELDS; f++) {
        const sensor::Sensor *s = this->sensors_[p][f];
        this->readings_.raw[p][f] = s != nullptr ? s->state : NAN;
      }
    }
    r = assemble_sample(this->readings_, link, &sample, &bad_phase);
  }
  switch (r) {
    case AssembleResult::OK:
      this->meter_->publish_sample(sample);
      break;
    case AssembleResult::POWER_MISSING:
    case AssembleResult::NOT_FRESH:
      // No mark_stale(): the meter keeps serving the last sample and turns
      // stale stale_timeout after it (decision 7: no mark_stale for age).
      this->meter_->publish_failure();
      break;
    case AssembleResult::LINK_DOWN:
      // Repeated while the link is down; mark_stale() is idempotent (PLAN_B1).
      this->meter_->publish_failure();
      this->meter_->mark_stale();
      break;
  }
  this->log_result_(r, bad_phase);
}

bool SensorSource::link_ok_() const {
#ifdef USE_API
  // Only a client with a state subscription (Home Assistant) counts; a
  // log-only client such as `esphome logs` does not.
  if (this->require_api_)
    return api::global_api_server != nullptr && api::global_api_server->is_connected(true);
#endif
  return true;
}

void SensorSource::log_result_(AssembleResult r, int bad_phase) {
  if (this->logged_any_ && r == this->logged_result_ && bad_phase == this->logged_bad_phase_)
    return;
  this->logged_any_ = true;
  this->logged_result_ = r;
  this->logged_bad_phase_ = bad_phase;
  const int ph = bad_phase >= 0 && bad_phase < 3 ? bad_phase : 0;
  const char *name = this->readings_.total_mode ? "Total" : PHASE_NAMES[ph];
  switch (r) {
    case AssembleResult::OK:
      ESP_LOGI(TAG, "Sensor values valid, publishing");
      break;
    case AssembleResult::POWER_MISSING:
      ESP_LOGW(TAG, "%s power has no valid value (no state yet, or HA unavailable/unknown)", name);
      break;
    case AssembleResult::NOT_FRESH:
      if (this->readings_.fresh[ph].is_ha) {
        ESP_LOGW(TAG, "%s power: waiting for a Home Assistant state since the API (re)connected; not publishing", name);
      } else {
        ESP_LOGW(TAG, "%s power: no update for %u ms (stale_timeout); not publishing", name,
                 (unsigned) this->max_age_);
      }
      break;
    case AssembleResult::LINK_DOWN:
      ESP_LOGW(TAG, "Home Assistant API not connected: source marked stale");
      break;
  }
}

void SensorSource::dump_config() {
  const char *mode = !this->readings_.total_mode ? "per phase"
                     : this->readings_.total_split == TotalSplit::EQUAL ? "total_power (split equally onto a/b/c)"
                                                                         : "total_power (all on phase a)";
  ESP_LOGCONFIG(TAG, "  sensors: %s, update interval %u ms, local max age %u ms, requires HA API: %s", mode,
                (unsigned) this->update_interval_, (unsigned) this->max_age_, YESNO(this->require_api_));
  if (this->readings_.energy_total)
    ESP_LOGCONFIG(TAG, "    energy: installation totals, split equally onto a/b/c");
  for (int p = 0; p < 3; p++) {
    for (int f = 0; f < NUM_FIELDS; f++) {
      if (this->sensors_[p][f] == nullptr)
        continue;
      const bool total_slot = this->readings_.total_mode ||
                              (this->readings_.energy_total && (f == FIELD_ENERGY || f == FIELD_ENERGY_RETURNED));
      ESP_LOGCONFIG(TAG, "    %s %s: x%g%s", total_slot ? "total" : PHASE_NAMES[p], FIELD_NAMES[f],
                    (double) this->readings_.scale[p][f],
                    (f == FIELD_POWER && this->readings_.fresh[p].is_ha) ? " (HA)" : "");
    }
  }
}

}  // namespace esphome::ef_pro3em_meter

#endif  // USE_EF_METER_SENSORS
