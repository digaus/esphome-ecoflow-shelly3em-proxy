#pragma once
// Framework-free sample assembly of the sensor source (PLAN_B3). No ESPHome /
// ESP-IDF includes: compiled on the host by tests/host/test_sensor_assembly.cpp.
#include "em_model.h"

#include <cstdint>

namespace esphome::ef_pro3em_meter {

// Sensor slots of one phase. Base units after scaling are given per slot.
enum SensorField : uint8_t {
  FIELD_POWER = 0,         // W, signed: import positive (required)
  FIELD_VOLTAGE,           // V
  FIELD_CURRENT,           // A
  FIELD_POWER_FACTOR,      // 0..1 (sign ignored by derive_phase)
  FIELD_FREQUENCY,         // Hz
  FIELD_ENERGY,            // Wh, imported
  FIELD_ENERGY_RETURNED,   // Wh, exported
  NUM_FIELDS,
};

// Liveness of one power slot (freshness gate, PLAN_B3 decision 7). Written by
// the slot's state callback via note_power_update(); is_ha is set by codegen.
struct PowerFreshness {
  bool is_ha = false;    // the referenced sensor is `platform: homeassistant`
  bool seen = false;     // fired since boot / since it was found too old / since the last HA link loss
  uint32_t last_ms = 0;  // millis() of the last state callback
};

// PLAN_B5: distribution of a single total_power (and its energy counters) onto the
// phases. EQUAL: 1/3 each (YAML default). PHASE_A: all on phase a, b/c 0 W / 0 Wh (PLAN_B3).
enum class TotalSplit : uint8_t { EQUAL, PHASE_A };

// One read of all configured sensors.
// - has[p][f]:   a sensor is configured for this slot (set once by codegen).
// - raw[p][f]:   sensor->state (NAN: no state yet or HA unavailable/unknown).
// - scale[p][f]: factor from the sensor's unit to the slot's base unit
//                (kW/kWh 1000, mA 0.001, % 0.01, else 1).
// - fresh[p]:    liveness of the power slot of phase p.
// total_mode: only index 0 is used (total_power, voltage, frequency, energy,
// energy_returned of the whole installation).
// energy_total: index 0 energy slots are installation totals (phase mode).
struct SensorReadings {
  bool total_mode = false;
  TotalSplit total_split = TotalSplit::EQUAL;  // total_mode only (PLAN_B5)
  // PLAN_B5 Task 5: phase mode with sensors-level energy / energy_returned: the energy
  // slots of index 0 hold the installation totals, split equally onto the phases.
  // Mutually exclusive with per-phase energy (config validation).
  bool energy_total = false;
  bool has[3][NUM_FIELDS];
  float raw[3][NUM_FIELDS];
  float scale[3][NUM_FIELDS];
  PowerFreshness fresh[3];
  SensorReadings();
};

// NOT_FRESH is never returned by assemble_sample(); the source uses it when
// check_power_freshness() finds a slot that is not fresh.
enum class AssembleResult : uint8_t { OK, POWER_MISSING, NOT_FRESH, LINK_DOWN };

// Builds the sample for EfPro3emMeter::publish_sample().
// - !link_ok (Home Assistant API not connected) -> LINK_DOWN.
// - A required power that is not finite -> POWER_MISSING, *bad_phase = 0..2.
// - Optional values that are not finite or out of range (voltage <= 0,
//   frequency <= 0) stay NAN, so derive_phase() uses its defaults.
// - Energy: any configured energy / energy_returned value that is not finite
//   or negative -> all energy NAN for this sample (the meter holds its last
//   counters instead of showing a drop). A slot that is not configured
//   (energy_returned) counts as 0 via derive_emdata().
// - total_mode: voltage and frequency apply to all three phases. total_split EQUAL:
//   power P -> a = b = P/3, c = P - 2a (bit-exact sum); energy counters E -> E/3 on each
//   phase (each phase stays monotone; sum equals E to <= 2 ulp). PHASE_A: phase a gets
//   total power and energy, phases b/c 0 W and 0 Wh (if energy is configured).
// - energy_total (phase mode): energy E -> E/3 on each phase, as total_split EQUAL.
AssembleResult assemble_sample(const SensorReadings &r, bool link_ok, SampleIn *out, int *bad_phase);

// Wrap-safe publish scheduling on millis(): due when the last attempt is at
// least interval_ms ago (heartbeat), or when a power sensor changed (pending)
// and the FIRST pending change is at least settle_ms ago (one sample per HA
// per-phase burst; caps change-driven publishes at 1000/settle_ms Hz).
bool publish_due(uint32_t now, uint32_t last_publish, bool pending, uint32_t pending_since, uint32_t interval_ms,
                 uint32_t settle_ms);

// State callback of the power slot of phase p (0..2; other values ignored).
void note_power_update(SensorReadings *r, int p, uint32_t now);

// The HA API link went down (falling edge seen by the source): every HA power
// slot must fire again before it counts as fresh (reconnect hold-off).
void on_ha_link_lost(SensorReadings *r);

// Freshness gate before a publish. Returns the first configured power slot
// (0..2; total mode: only 0) that is not fresh, or -1 if all are fresh.
// - Local slot: fresh if it fired less than max_age_ms (the meter's
//   stale_timeout) ago, wrap-safe. A slot found too old is latched
//   (seen = false) until its next callback, so a millis() wrap cannot revive it.
// - HA slot: fresh if link_ok and it fired since the last on_ha_link_lost().
//   Age is not used: HA pushes only on change, a constant value sends nothing.
int check_power_freshness(SensorReadings *r, bool link_ok, uint32_t now, uint32_t max_age_ms);

}  // namespace esphome::ef_pro3em_meter
