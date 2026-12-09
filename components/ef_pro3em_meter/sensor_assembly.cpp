#include "sensor_assembly.h"

#include <cmath>

namespace esphome::ef_pro3em_meter {

SensorReadings::SensorReadings() {
  for (int p = 0; p < 3; p++) {
    for (int f = 0; f < NUM_FIELDS; f++) {
      this->has[p][f] = false;
      this->raw[p][f] = NAN;
      this->scale[p][f] = 1.0f;
    }
  }
}

namespace {

// Scaled value of one slot; NAN if not configured or not finite.
double slot(const SensorReadings &r, int p, int f) {
  if (!r.has[p][f] || !std::isfinite(r.raw[p][f]))
    return NAN;
  return static_cast<double>(r.raw[p][f]) * static_cast<double>(r.scale[p][f]);
}

float positive_or_nan(double v) { return (std::isfinite(v) && v > 0.0) ? static_cast<float>(v) : NAN; }

// Energy of phase p into *en. Returns false if a configured value is unusable.
bool read_energy(const SensorReadings &r, int p, EnergyIn *en) {
  if (r.has[p][FIELD_ENERGY]) {
    const double act = slot(r, p, FIELD_ENERGY);
    if (!std::isfinite(act) || act < 0.0)
      return false;
    en->act = act;
  }
  if (r.has[p][FIELD_ENERGY_RETURNED]) {
    const double ret = slot(r, p, FIELD_ENERGY_RETURNED);
    if (!std::isfinite(ret) || ret < 0.0)
      return false;
    en->act_ret = ret;
  }
  return true;
}

// One set of installation counters onto the three phases (PLAN_B5). equal: E/3 each;
// else all on phase a, b/c 0 Wh. No counters (act not finite): all stay NAN, so
// derive_emdata() reports no energy (EMData error), as before.
void split_energy(const EnergyIn &tot, bool equal, EnergyIn en[3]) {
  if (!std::isfinite(tot.act))
    return;
  for (int p = 0; p < 3; p++) {
    if (equal) {
      en[p].act = tot.act / 3.0;
      en[p].act_ret = std::isfinite(tot.act_ret) ? tot.act_ret / 3.0 : NAN;  // NAN counts as 0
    } else if (p == 0) {
      en[p] = tot;
    } else {
      en[p].act = 0.0;
      en[p].act_ret = 0.0;
    }
  }
}

}  // namespace

AssembleResult assemble_sample(const SensorReadings &r, bool link_ok, SampleIn *out, int *bad_phase) {
  *out = SampleIn{};
  *bad_phase = -1;
  if (!link_ok)
    return AssembleResult::LINK_DOWN;

  const int phases = r.total_mode ? 1 : 3;
  for (int p = 0; p < phases; p++) {
    const double pw = slot(r, p, FIELD_POWER);
    if (!std::isfinite(pw)) {
      *bad_phase = p;
      *out = SampleIn{};
      return AssembleResult::POWER_MISSING;
    }
    out->ph[p].power = static_cast<float>(pw);
    out->ph[p].voltage = positive_or_nan(slot(r, p, FIELD_VOLTAGE));
    out->ph[p].current = static_cast<float>(slot(r, p, FIELD_CURRENT));
    out->ph[p].pf = static_cast<float>(slot(r, p, FIELD_POWER_FACTOR));
    out->ph[p].freq = positive_or_nan(slot(r, p, FIELD_FREQUENCY));
  }

  bool energy_ok = true;
  if (r.total_mode) {
    EnergyIn tot;
    energy_ok = read_energy(r, 0, &tot);
    split_energy(tot, r.total_split == TotalSplit::EQUAL, out->en);
    const float p_total = out->ph[0].power;
    const float share = p_total / 3.0f;
    for (int p = 0; p < 3; p++) {
      if (r.total_split == TotalSplit::EQUAL)
        out->ph[p].power = (p == 2) ? p_total - 2.0f * share : share;  // exact: 2a and P - 2a are exact
      else if (p > 0)
        out->ph[p].power = 0.0f;
      if (p > 0) {
        out->ph[p].voltage = out->ph[0].voltage;
        out->ph[p].freq = out->ph[0].freq;
      }
    }
  } else if (r.energy_total) {
    EnergyIn tot;
    energy_ok = read_energy(r, 0, &tot);
    split_energy(tot, true, out->en);
  } else {
    for (int p = 0; p < 3; p++)
      energy_ok = read_energy(r, p, &out->en[p]) && energy_ok;
  }
  if (!energy_ok) {
    for (auto &e : out->en)
      e = EnergyIn{};
  }
  return AssembleResult::OK;
}

bool publish_due(uint32_t now, uint32_t last_publish, bool pending, uint32_t pending_since, uint32_t interval_ms,
                 uint32_t settle_ms) {
  // Unsigned differences are wrap-safe.
  return (now - last_publish) >= interval_ms || (pending && (now - pending_since) >= settle_ms);
}

void note_power_update(SensorReadings *r, int p, uint32_t now) {
  if (p < 0 || p >= 3)
    return;
  r->fresh[p].seen = true;
  r->fresh[p].last_ms = now;
}

void on_ha_link_lost(SensorReadings *r) {
  for (auto &f : r->fresh) {
    if (f.is_ha)
      f.seen = false;
  }
}

int check_power_freshness(SensorReadings *r, bool link_ok, uint32_t now, uint32_t max_age_ms) {
  const int phases = r->total_mode ? 1 : 3;
  int first = -1;
  for (int p = 0; p < phases; p++) {  // no early exit: every local slot gets its latch update
    if (!r->has[p][FIELD_POWER])
      continue;
    PowerFreshness &f = r->fresh[p];
    bool fresh;
    if (f.is_ha) {
      fresh = link_ok && f.seen;
    } else {
      if (f.seen && (now - f.last_ms) >= max_age_ms)  // wrap-safe
        f.seen = false;
      fresh = f.seen;
    }
    if (!fresh && first < 0)
      first = p;
  }
  return first;
}

}  // namespace esphome::ef_pro3em_meter
