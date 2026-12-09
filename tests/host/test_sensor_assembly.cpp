// Host-side tests for ef_pro3em_meter/sensor_assembly. Build + run: see the plan's V1.
#include "sensor_assembly.h"
#include <cmath>
#include <cstdio>
#include <string>

using namespace esphome::ef_pro3em_meter;

static int g_fail = 0;
#define CHECK(cond)                                                                             \
  do {                                                                                          \
    if (!(cond)) {                                                                              \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                               \
      g_fail++;                                                                                 \
    }                                                                                           \
  } while (0)
#define CHECK_NEAR(actual, expected)                                                            \
  do {                                                                                          \
    double _a = (actual), _e = (expected);                                                      \
    if (!(std::fabs(_a - _e) <= 1e-6 * (1.0 + std::fabs(_e)))) {                                \
      std::printf("FAIL %s:%d  %s\n  expected: %.6f\n  actual:   %.6f\n", __FILE__, __LINE__,   \
                  #actual, _e, _a);                                                             \
      g_fail++;                                                                                 \
    }                                                                                           \
  } while (0)

// Configures slot (p, f) with value v and unit factor s.
static void set(SensorReadings &r, int p, int f, float v, float s = 1.0f) {
  r.has[p][f] = true;
  r.raw[p][f] = v;
  r.scale[p][f] = s;
}

// Three phases, power only.
static SensorReadings three_power(float a, float b, float c) {
  SensorReadings r;
  set(r, 0, FIELD_POWER, a);
  set(r, 1, FIELD_POWER, b);
  set(r, 2, FIELD_POWER, c);
  return r;
}

static void test_defaults() {
  SensorReadings r;
  CHECK(!r.total_mode);
  for (int p = 0; p < 3; p++)
    for (int f = 0; f < NUM_FIELDS; f++)
      CHECK(!r.has[p][f] && std::isnan(r.raw[p][f]) && r.scale[p][f] == 1.0f);
  for (int p = 0; p < 3; p++)
    CHECK(!r.fresh[p].is_ha && !r.fresh[p].seen && r.fresh[p].last_ms == 0);
}

static void test_power_only_per_phase() {
  SensorReadings r = three_power(500.0f, -200.0f, 0.0f);
  SampleIn s;
  int bad = 7;
  CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::OK);
  CHECK(bad == -1);
  CHECK_NEAR(s.ph[0].power, 500.0);
  CHECK_NEAR(s.ph[1].power, -200.0);
  CHECK_NEAR(s.ph[2].power, 0.0);
  for (int p = 0; p < 3; p++) {
    CHECK(std::isnan(s.ph[p].voltage) && std::isnan(s.ph[p].current));
    CHECK(std::isnan(s.ph[p].pf) && std::isnan(s.ph[p].freq));
    CHECK(std::isnan(s.en[p].act) && std::isnan(s.en[p].act_ret));
  }
}

static void test_power_nan_is_power_missing() {
  SensorReadings r = three_power(500.0f, NAN, 0.0f);  // HA 'unavailable' -> NAN
  SampleIn s;
  int bad = -1;
  CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::POWER_MISSING);
  CHECK(bad == 1);
  CHECK(std::isnan(s.ph[0].power));  // no partial sample left behind
  r.raw[1][FIELD_POWER] = INFINITY;
  CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::POWER_MISSING);
  SensorReadings none;  // nothing configured
  CHECK(assemble_sample(none, true, &s, &bad) == AssembleResult::POWER_MISSING);
  CHECK(bad == 0);
}

static void test_link_down_wins() {
  SensorReadings r = three_power(1.0f, 2.0f, 3.0f);
  SampleIn s;
  int bad = 5;
  CHECK(assemble_sample(r, false, &s, &bad) == AssembleResult::LINK_DOWN);
  CHECK(bad == -1);
}

static void test_optional_fields_and_scaling() {
  SensorReadings r = three_power(1.5f, 0.0f, 0.0f);
  r.scale[0][FIELD_POWER] = 1000.0f;            // kW
  set(r, 0, FIELD_VOLTAGE, 231.0f);
  set(r, 0, FIELD_CURRENT, 6500.0f, 0.001f);    // mA
  set(r, 0, FIELD_POWER_FACTOR, 95.0f, 0.01f);  // %
  set(r, 0, FIELD_FREQUENCY, 49.98f);
  SampleIn s;
  int bad;
  CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::OK);
  CHECK_NEAR(s.ph[0].power, 1500.0);
  CHECK_NEAR(s.ph[0].voltage, 231.0);
  CHECK_NEAR(s.ph[0].current, 6.5);
  CHECK_NEAR(s.ph[0].pf, 0.95);
  CHECK_NEAR(s.ph[0].freq, 49.98);
  CHECK(std::isnan(s.ph[1].voltage));  // phase b has no voltage sensor
}

static void test_optional_nan_or_out_of_range_is_absent() {
  SensorReadings r = three_power(100.0f, 100.0f, 100.0f);
  set(r, 0, FIELD_VOLTAGE, NAN);
  set(r, 1, FIELD_VOLTAGE, 0.0f);
  set(r, 2, FIELD_VOLTAGE, -5.0f);
  set(r, 0, FIELD_FREQUENCY, 0.0f);
  set(r, 1, FIELD_CURRENT, NAN);
  set(r, 2, FIELD_POWER_FACTOR, NAN);
  SampleIn s;
  int bad;
  CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::OK);
  for (int p = 0; p < 3; p++)
    CHECK(std::isnan(s.ph[p].voltage));
  CHECK(std::isnan(s.ph[0].freq));
  CHECK(std::isnan(s.ph[1].current));
  CHECK(std::isnan(s.ph[2].pf));
  // derive_phase then falls back to nominal voltage / frequency:
  EmOut e = derive_em(s, DeriveOpts{});
  CHECK_NEAR(e.ph[1].voltage, 230.0);
  CHECK_NEAR(e.ph[0].freq, 50.0);
}

static void test_energy_kwh_to_wh_in_double() {
  SensorReadings r = three_power(0.0f, 0.0f, 0.0f);
  for (int p = 0; p < 3; p++) {
    set(r, p, FIELD_ENERGY, 12345.678f, 1000.0f);  // kWh
    set(r, p, FIELD_ENERGY_RETURNED, 2.5f, 1000.0f);
  }
  SampleIn s;
  int bad;
  CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::OK);
  CHECK_NEAR(s.en[0].act, static_cast<double>(12345.678f) * 1000.0);
  CHECK_NEAR(s.en[2].act_ret, 2500.0);
  EmDataOut d = derive_emdata(s);
  CHECK(d.valid);
  CHECK_NEAR(d.total_act_ret, 7500.0);
}

static void test_energy_without_returned_counts_zero() {
  SensorReadings r = three_power(0.0f, 0.0f, 0.0f);
  for (int p = 0; p < 3; p++)
    set(r, p, FIELD_ENERGY, 1000.0f);  // Wh, no energy_returned configured
  SampleIn s;
  int bad;
  CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::OK);
  CHECK(std::isnan(s.en[0].act_ret));
  EmDataOut d = derive_emdata(s);
  CHECK(d.valid);
  CHECK_NEAR(d.total_act, 3000.0);
  CHECK_NEAR(d.total_act_ret, 0.0);
}

static void test_unusable_energy_drops_all_energy() {
  SensorReadings r = three_power(10.0f, 20.0f, 30.0f);
  for (int p = 0; p < 3; p++) {
    set(r, p, FIELD_ENERGY, 1000.0f);
    set(r, p, FIELD_ENERGY_RETURNED, 10.0f);
  }
  r.raw[1][FIELD_ENERGY_RETURNED] = NAN;  // configured but unavailable
  SampleIn s;
  int bad;
  CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::OK);  // power still published
  CHECK_NEAR(s.ph[2].power, 30.0);
  for (int p = 0; p < 3; p++)
    CHECK(std::isnan(s.en[p].act) && std::isnan(s.en[p].act_ret));
  CHECK(!derive_emdata(s).valid);  // meter keeps its last counters
  r.raw[1][FIELD_ENERGY_RETURNED] = 10.0f;
  r.raw[0][FIELD_ENERGY] = -1.0f;  // negative counter
  CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::OK);
  CHECK(!derive_emdata(s).valid);
}

static void test_total_mode() {
  SensorReadings r;
  r.total_mode = true;
  r.total_split = TotalSplit::PHASE_A;
  set(r, 0, FIELD_POWER, -0.8f, 1000.0f);  // kW, exporting
  set(r, 0, FIELD_VOLTAGE, 232.0f);
  set(r, 0, FIELD_FREQUENCY, 50.02f);
  set(r, 0, FIELD_ENERGY, 4321.0f, 1000.0f);
  set(r, 0, FIELD_ENERGY_RETURNED, 12.0f, 1000.0f);
  r.raw[1][FIELD_POWER] = 999.0f;  // ignored in total mode
  SampleIn s;
  int bad;
  CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::OK);
  CHECK_NEAR(s.ph[0].power, -800.0);
  CHECK_NEAR(s.ph[1].power, 0.0);
  CHECK_NEAR(s.ph[2].power, 0.0);
  for (int p = 0; p < 3; p++) {
    CHECK_NEAR(s.ph[p].voltage, 232.0);
    CHECK_NEAR(s.ph[p].freq, 50.02);
  }
  CHECK_NEAR(s.en[0].act, 4321000.0);
  CHECK_NEAR(s.en[0].act_ret, 12000.0);
  CHECK_NEAR(s.en[1].act, 0.0);
  CHECK_NEAR(s.en[2].act_ret, 0.0);
  EmOut e = derive_em(s, DeriveOpts{});
  CHECK_NEAR(e.total_act_power, -800.0);
  EmDataOut d = derive_emdata(s);
  CHECK(d.valid);
  CHECK_NEAR(d.total_act, 4321000.0);
}

static void test_total_mode_minimal_and_missing() {
  SensorReadings r;
  r.total_mode = true;
  r.total_split = TotalSplit::PHASE_A;
  set(r, 0, FIELD_POWER, 300.0f);
  SampleIn s;
  int bad;
  CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::OK);
  CHECK(std::isnan(s.ph[1].voltage));  // no voltage sensor -> nominal later
  CHECK(std::isnan(s.en[1].act));      // no energy at all -> EMData error stays
  CHECK(!derive_emdata(s).valid);
  r.raw[0][FIELD_POWER] = NAN;
  CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::POWER_MISSING);
  CHECK(bad == 0);
}

static void test_total_mode_unusable_energy() {
  // Configured but unusable energy in total mode: all six values NAN, never 0 Wh on b/c.
  const float bad_energy[] = {NAN, -1.0f};
  for (float e : bad_energy) {
    SensorReadings r;
    r.total_mode = true;
    r.total_split = TotalSplit::PHASE_A;
    set(r, 0, FIELD_POWER, 300.0f);
    set(r, 0, FIELD_ENERGY, e);
    set(r, 0, FIELD_ENERGY_RETURNED, 10.0f);
    SampleIn s;
    int bad;
    CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::OK);
    for (int p = 0; p < 3; p++)
      CHECK(std::isnan(s.en[p].act) && std::isnan(s.en[p].act_ret));
    CHECK(!derive_emdata(s).valid);
  }
  SensorReadings r;  // valid energy, NAN energy_returned (en[0].act is set before the failure)
  r.total_mode = true;
  r.total_split = TotalSplit::PHASE_A;
  set(r, 0, FIELD_POWER, 300.0f);
  set(r, 0, FIELD_ENERGY, 1000.0f);
  set(r, 0, FIELD_ENERGY_RETURNED, NAN);
  SampleIn s;
  int bad;
  CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::OK);
  CHECK_NEAR(s.ph[0].power, 300.0);
  for (int p = 0; p < 3; p++)
    CHECK(std::isnan(s.en[p].act) && std::isnan(s.en[p].act_ret));
  CHECK(!derive_emdata(s).valid);
}

static void test_publish_due() {
  // heartbeat: args are (now, last_publish, pending, pending_since, interval, settle)
  CHECK(!publish_due(1000, 500, false, 0, 1000, 100));
  CHECK(publish_due(1500, 500, false, 0, 1000, 100));
  // change path settles from the FIRST pending change, not from the last publish
  CHECK(!publish_due(1000, 0, true, 950, 2000, 100));  // last publish 1 s ago, change only 50 ms old
  CHECK(!publish_due(1049, 0, true, 950, 2000, 100));
  CHECK(publish_due(1050, 0, true, 950, 2000, 100));
  CHECK(!publish_due(1050, 0, false, 950, 2000, 100));  // nothing pending -> heartbeat only
  // wrap: last publish / first change just before the uint32 overflow
  CHECK(publish_due(0x00000010u, 0xFFFFF000u, true, 0xFFFFFFA0u, 0x10000u, 100));   // change 112 ms old
  CHECK(!publish_due(0x00000010u, 0xFFFFF000u, true, 0xFFFFFFF0u, 0x10000u, 100));  // change 32 ms old
  CHECK(!publish_due(0x00000100u, 0xFFFFFF00u, false, 0, 1000, 100));               // 512 ms
  CHECK(publish_due(0x00000300u, 0xFFFFFF00u, false, 0, 1000, 100));                // 1024 ms
  // first loop: setup() sets last_publish = now - interval -> due at once
  const uint32_t now = 42;
  CHECK(publish_due(now, now - 1000u, false, 0, 1000, 100));
}

static void test_freshness_local() {
  SensorReadings r = three_power(1.0f, 2.0f, 3.0f);
  CHECK(check_power_freshness(&r, true, 1000, 15000) == 0);  // no callback yet
  for (int p = 0; p < 3; p++)
    note_power_update(&r, p, 1000);
  CHECK(check_power_freshness(&r, true, 1000, 15000) == -1);
  CHECK(check_power_freshness(&r, true, 15999, 15000) == -1);  // 14999 ms old
  note_power_update(&r, 0, 10000);
  note_power_update(&r, 2, 10000);
  CHECK(check_power_freshness(&r, true, 16000, 15000) == 1);   // b frozen since 1000 (exactly 15000 ms)
  CHECK(check_power_freshness(&r, false, 16000, 15000) == 1);  // link state is irrelevant for local slots
  note_power_update(&r, 1, 16500);
  CHECK(check_power_freshness(&r, true, 16600, 15000) == -1);  // b fires again -> fresh
}

static void test_freshness_local_latch_and_wrap() {
  SensorReadings r;
  r.total_mode = true;
  r.total_split = TotalSplit::PHASE_A;
  set(r, 0, FIELD_POWER, 100.0f);
  note_power_update(&r, 0, 0xFFFFF000u);
  CHECK(check_power_freshness(&r, true, 0x00001000u, 15000) == -1);  // 8192 ms across the wrap
  CHECK(check_power_freshness(&r, true, 0x00004000u, 15000) == 0);   // 20480 ms -> unfresh, latched
  CHECK(!r.fresh[0].seen);
  CHECK(check_power_freshness(&r, true, 0xFFFFF001u, 15000) == 0);   // one full wrap later: still latched
  note_power_update(&r, 0, 0xFFFFF002u);
  CHECK(check_power_freshness(&r, true, 0xFFFFF003u, 15000) == -1);
}

static void test_freshness_ha() {
  SensorReadings r = three_power(1.0f, 2.0f, 3.0f);
  for (int p = 0; p < 3; p++)
    r.fresh[p].is_ha = true;
  CHECK(check_power_freshness(&r, true, 100, 15000) == 0);  // connected, no state yet
  for (int p = 0; p < 3; p++)
    note_power_update(&r, p, 100);
  CHECK(check_power_freshness(&r, true, 100, 15000) == -1);
  // constant HA value: no callback for an hour, still fresh while the link is up
  CHECK(check_power_freshness(&r, true, 100u + 3600000u, 15000) == -1);
  CHECK(r.fresh[0].seen);                                     // HA slots are never latched by age
  CHECK(check_power_freshness(&r, false, 200, 15000) == 0);   // link down
  // reconnect hold-off: after a link loss each HA slot must fire again
  on_ha_link_lost(&r);
  CHECK(check_power_freshness(&r, true, 300, 15000) == 0);
  note_power_update(&r, 0, 310);
  note_power_update(&r, 2, 320);
  CHECK(check_power_freshness(&r, true, 330, 15000) == 1);
  note_power_update(&r, 1, 340);
  CHECK(check_power_freshness(&r, true, 350, 15000) == -1);
}

static void test_freshness_mixed_total_and_unconfigured() {
  SensorReadings r = three_power(1.0f, 2.0f, 3.0f);
  r.fresh[0].is_ha = true;  // phase a from HA, b/c local
  for (int p = 0; p < 3; p++)
    note_power_update(&r, p, 0);
  on_ha_link_lost(&r);  // clears only the HA slot
  CHECK(!r.fresh[0].seen && r.fresh[1].seen && r.fresh[2].seen);
  CHECK(check_power_freshness(&r, true, 10, 15000) == 0);
  note_power_update(&r, 0, 20);
  CHECK(check_power_freshness(&r, true, 30, 15000) == -1);
  CHECK(check_power_freshness(&r, true, 15000, 15000) == 1);  // local b/c too old, HA a still fresh
  SensorReadings none;  // nothing configured: nothing to check (assemble_sample reports POWER_MISSING)
  CHECK(check_power_freshness(&none, true, 0, 15000) == -1);
  SensorReadings t;  // total mode checks slot 0 only
  t.total_mode = true;
  t.total_split = TotalSplit::PHASE_A;
  set(t, 0, FIELD_POWER, 1.0f);
  note_power_update(&t, 0, 0);
  note_power_update(&t, 5, 0);  // out of range: ignored
  CHECK(check_power_freshness(&t, true, 10, 15000) == -1);
  t.fresh[0].is_ha = true;  // HA slot in total mode: link down -> slot 0 not fresh
  CHECK(check_power_freshness(&t, true, 20, 15000) == -1);
  CHECK(check_power_freshness(&t, false, 20, 15000) == 0);
  CHECK(t.fresh[0].seen);  // link state alone does not clear seen (only on_ha_link_lost does)
}

// Review NB2: local power, optional slots from HA (require_api false, so the
// source passes link_ok = true and never calls on_ha_link_lost()). HA
// 'unavailable' on an optional slot is NaN -> absent, never LINK_DOWN or a
// frozen value; the local power keeps publishing.
static void test_optional_ha_slots_with_local_power() {
  SensorReadings r = three_power(100.0f, 200.0f, 300.0f);  // local power: is_ha false
  for (int p = 0; p < 3; p++) {
    set(r, p, FIELD_VOLTAGE, NAN);     // HA voltage unavailable
    set(r, p, FIELD_ENERGY, NAN);      // HA energy unavailable
    note_power_update(&r, p, 1000);
  }
  set(r, 1, FIELD_FREQUENCY, NAN);
  CHECK(check_power_freshness(&r, true, 2000, 15000) == -1);
  SampleIn s;
  int bad = 7;
  CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::OK);
  CHECK(bad == -1);
  CHECK_NEAR(s.ph[0].power, 100.0);
  CHECK_NEAR(s.ph[2].power, 300.0);
  for (int p = 0; p < 3; p++) {
    CHECK(std::isnan(s.ph[p].voltage));
    CHECK(std::isnan(s.en[p].act) && std::isnan(s.en[p].act_ret));  // meter holds counters
  }
  CHECK(std::isnan(s.ph[1].freq));
  // Even a link-loss call would not touch local power slots.
  on_ha_link_lost(&r);
  for (int p = 0; p < 3; p++)
    CHECK(r.fresh[p].seen);
  CHECK(check_power_freshness(&r, true, 2000, 15000) == -1);
  // The HA values come back: used again with the next read.
  for (int p = 0; p < 3; p++) {
    r.raw[p][FIELD_VOLTAGE] = 231.0f;
    r.raw[p][FIELD_ENERGY] = 5.0f;
  }
  CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::OK);
  CHECK_NEAR(s.ph[2].voltage, 231.0);
  CHECK_NEAR(s.en[0].act, 5.0);
}

static void test_total_split_equal() {
  SensorReadings r;
  r.total_mode = true;  // total_split defaults to EQUAL
  CHECK(r.total_split == TotalSplit::EQUAL);
  set(r, 0, FIELD_POWER, -0.8f, 1000.0f);  // kW, exporting
  set(r, 0, FIELD_VOLTAGE, 232.0f);
  set(r, 0, FIELD_FREQUENCY, 50.02f);
  set(r, 0, FIELD_ENERGY, 4321.0f, 1000.0f);
  set(r, 0, FIELD_ENERGY_RETURNED, 12.0f, 1000.0f);
  SampleIn s;
  int bad;
  CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::OK);
  for (int p = 0; p < 3; p++) {
    CHECK_NEAR(s.ph[p].power, -800.0 / 3.0);
    CHECK_NEAR(s.ph[p].voltage, 232.0);
    CHECK_NEAR(s.ph[p].freq, 50.02);
    CHECK_NEAR(s.en[p].act, 4321000.0 / 3.0);
    CHECK_NEAR(s.en[p].act_ret, 12000.0 / 3.0);
    CHECK(std::isnan(s.ph[p].current) && std::isnan(s.ph[p].pf));  // derived later
  }
  EmOut e = derive_em(s, DeriveOpts{});
  CHECK(e.total_act_power == -800.0f);  // bit-exact: a = b = P/3, c = P - 2a
  for (int p = 0; p < 3; p++) {
    CHECK_NEAR(e.ph[p].current, (800.0 / 3.0) / 232.0);  // |P/3| / V (derive_phase rule)
    CHECK_NEAR(e.ph[p].pf, 1.0);
  }
  CHECK_NEAR(e.total_current, 800.0 / 232.0);
  EmDataOut d = derive_emdata(s);
  CHECK(d.valid);
  CHECK(fmt_num(d.total_act, 2) == fmt_num(4321000.0, 2));      // totals as printed
  CHECK(fmt_num(d.total_act_ret, 2) == fmt_num(12000.0, 2));
}

static void test_total_split_equal_exact_totals() {
  static const float P[] = {1000.0f, -800.0f, 0.1f, 12345.678f, -0.3f, 3.0f, 29999.9f};
  for (float pw : P) {
    SensorReadings r;
    r.total_mode = true;
    set(r, 0, FIELD_POWER, pw);
    SampleIn s;
    int bad;
    CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::OK);
    CHECK(derive_em(s, DeriveOpts{}).total_act_power == pw);
    CHECK(s.ph[0].power == s.ph[1].power);
  }
  static const double E[] = {0.0, 1.0, 1234567.89, 4321000.0, 99999999.99};
  for (double en : E) {
    SensorReadings r;
    r.total_mode = true;
    set(r, 0, FIELD_POWER, 0.0f);
    set(r, 0, FIELD_ENERGY, static_cast<float>(en));
    SampleIn s;
    int bad;
    CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::OK);
    CHECK(s.en[0].act == s.en[1].act && s.en[1].act == s.en[2].act);  // equal, monotone per phase
    CHECK(fmt_num(derive_emdata(s).total_act, 2) == fmt_num(static_cast<double>(static_cast<float>(en)), 2));
    CHECK(derive_emdata(s).total_act_ret == 0.0);  // no energy_returned -> 0
  }
}

static void test_total_split_equal_missing_energy() {
  SensorReadings r;
  r.total_mode = true;
  set(r, 0, FIELD_POWER, 300.0f);
  SampleIn s;
  int bad;
  CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::OK);
  for (int p = 0; p < 3; p++)
    CHECK(std::isnan(s.en[p].act));  // no counters: EMData error stays
  set(r, 0, FIELD_ENERGY, -5.0f);    // configured but unusable: all energy NAN (meter holds counters)
  CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::OK);
  for (int p = 0; p < 3; p++)
    CHECK(std::isnan(s.en[p].act) && std::isnan(s.en[p].act_ret));
  CHECK_NEAR(s.ph[2].power, 100.0);  // power is still split
}

static void test_phase_mode_total_energy() {
  SensorReadings r;
  r.energy_total = true;  // sensors-level energy in phase mode (PLAN_B5 Task 5)
  set(r, 0, FIELD_POWER, 2000.0f);
  set(r, 1, FIELD_POWER, 0.0f);
  set(r, 2, FIELD_POWER, -300.0f);
  set(r, 0, FIELD_ENERGY, 1234.567f, 1000.0f);        // kWh, installation import
  set(r, 0, FIELD_ENERGY_RETURNED, 89.5f, 1000.0f);   // kWh, installation export
  SampleIn s;
  int bad;
  CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::OK);
  CHECK_NEAR(s.ph[0].power, 2000.0);  // power stays per phase
  CHECK_NEAR(s.ph[1].power, 0.0);
  CHECK_NEAR(s.ph[2].power, -300.0);
  for (int p = 0; p < 3; p++) {
    CHECK_NEAR(s.en[p].act, 1234.567f * 1000.0 / 3.0);
    CHECK_NEAR(s.en[p].act_ret, 89.5 * 1000.0 / 3.0);
  }
  EmDataOut d = derive_emdata(s);
  CHECK(d.valid);
  CHECK(fmt_num(d.total_act, 2) == fmt_num(static_cast<double>(1234.567f) * 1000.0, 2));
  CHECK(fmt_num(d.total_act_ret, 2) == fmt_num(89500.0, 2));
  // unusable total counter: all energy NAN for this sample (meter holds its counters)
  r.raw[0][FIELD_ENERGY] = NAN;
  CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::OK);
  for (int p = 0; p < 3; p++)
    CHECK(std::isnan(s.en[p].act) && std::isnan(s.en[p].act_ret));
  // only import configured: export counts as 0
  SensorReadings q;
  q.energy_total = true;
  for (int p = 0; p < 3; p++)
    set(q, p, FIELD_POWER, 100.0f);
  set(q, 0, FIELD_ENERGY, 3000.0f);
  CHECK(assemble_sample(q, true, &s, &bad) == AssembleResult::OK);
  CHECK(derive_emdata(s).valid);
  CHECK(derive_emdata(s).total_act_ret == 0.0);
}

// Human requirement 2026-12-09: per-phase energy counters behave exactly as before.
static void test_phase_mode_per_phase_energy_unchanged() {
  SensorReadings r;
  CHECK(!r.energy_total);
  set(r, 0, FIELD_POWER, 100.0f);
  set(r, 1, FIELD_POWER, 200.0f);
  set(r, 2, FIELD_POWER, 300.0f);
  set(r, 0, FIELD_ENERGY, 1.5f, 1000.0f);
  set(r, 1, FIELD_ENERGY, 2000.0f);
  set(r, 2, FIELD_ENERGY, 0.0f);
  set(r, 0, FIELD_ENERGY_RETURNED, 0.25f, 1000.0f);
  SampleIn s;
  int bad;
  CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::OK);
  CHECK_NEAR(s.en[0].act, 1500.0);
  CHECK_NEAR(s.en[1].act, 2000.0);
  CHECK_NEAR(s.en[2].act, 0.0);
  CHECK_NEAR(s.en[0].act_ret, 250.0);
  CHECK(std::isnan(s.en[1].act_ret) && std::isnan(s.en[2].act_ret));  // not configured -> 0 in derive_emdata
  EmDataOut d = derive_emdata(s);
  CHECK(d.valid);
  CHECK_NEAR(d.total_act, 3500.0);
  CHECK_NEAR(d.total_act_ret, 250.0);
  r.raw[1][FIELD_ENERGY] = NAN;  // one unusable phase counter: all energy NAN, as before
  CHECK(assemble_sample(r, true, &s, &bad) == AssembleResult::OK);
  for (int p = 0; p < 3; p++)
    CHECK(std::isnan(s.en[p].act));
}

int main() {
  test_defaults();
  test_power_only_per_phase();
  test_power_nan_is_power_missing();
  test_link_down_wins();
  test_optional_fields_and_scaling();
  test_optional_nan_or_out_of_range_is_absent();
  test_energy_kwh_to_wh_in_double();
  test_energy_without_returned_counts_zero();
  test_unusable_energy_drops_all_energy();
  test_total_mode();
  test_total_mode_minimal_and_missing();
  test_total_mode_unusable_energy();
  test_publish_due();
  test_freshness_local();
  test_freshness_local_latch_and_wrap();
  test_freshness_ha();
  test_freshness_mixed_total_and_unconfigured();
  test_optional_ha_slots_with_local_power();
  test_total_split_equal();
  test_total_split_equal_exact_totals();
  test_total_split_equal_missing_energy();
  test_phase_mode_total_energy();
  test_phase_mode_per_phase_energy_unchanged();
  if (g_fail != 0) {
    std::printf("%d CHECK(S) FAILED\n", g_fail);
    return 1;
  }
  std::printf("ALL TESTS PASSED\n");
  return 0;
}
