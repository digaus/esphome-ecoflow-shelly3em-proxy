#pragma once
// Framework-free em:0 / emdata:0 model of the virtual meter. No ESPHome / ESP-IDF
// includes: compiled on the host by tests/host/test_em_model.cpp.
// Key sets, key order and decimals follow a real Shelly 3EM Gen3 capture
// (docs/research/capture/capture.jsonl, NotifyFullStatus 15:10:53).
#include <cmath>
#include <cstdint>
#include <string>

namespace esphome::ef_pro3em_meter {

// One phase as delivered by a source. NAN = not provided by the source.
struct PhaseIn {
  float power = NAN;    // W, signed: import positive, export negative (required)
  float voltage = NAN;  // V
  float current = NAN;  // A
  float pf = NAN;       // power factor (sign ignored)
  float freq = NAN;     // Hz
};
// Energy counters of one phase in Wh. NAN = not provided.
struct EnergyIn {
  double act = NAN;      // imported energy
  double act_ret = NAN;  // returned (exported) energy
};
// One complete sample: phases a, b, c = index 0, 1, 2.
struct SampleIn {
  PhaseIn ph[3];
  EnergyIn en[3];
};
struct DeriveOpts {
  float nominal_voltage = 230.0f;  // used when a phase has no voltage
  float frequency = 50.0f;         // used when a phase has no frequency
};
struct PhaseOut {
  float act_power = 0, aprt_power = 0, current = 0, voltage = 0, pf = 0, freq = 0;
};
struct EmOut {
  PhaseOut ph[3];
  float total_act_power = 0, total_aprt_power = 0, total_current = 0;
};
struct EmDataOut {
  bool valid = false;
  double act[3] = {0, 0, 0}, ret[3] = {0, 0, 0};
  double total_act = 0, total_act_ret = 0;
};

// Rules, in order: voltage = in or nominal; current = |in| or |P|/voltage;
// aprt = voltage*current; pf = min(1,|in|) or (aprt>0 ? min(1,|P|/aprt) : 0);
// freq = in or opts.frequency. A non-finite power counts as 0 W. A non-finite
// or <= 0 voltage / freq counts as missing (nominal), like stale_zero().
PhaseOut derive_phase(const PhaseIn &in, const DeriveOpts &o);
// All three phases plus totals (sums of the unrounded phase values).
EmOut derive_em(const SampleIn &in, const DeriveOpts &o);
// valid iff all three `act` are finite; a non-finite `act_ret` counts as 0.
EmDataOut derive_emdata(const SampleIn &in);
// Stale/no-data view of `last`: power, apparent power, current and pf -> 0;
// voltage and frequency kept when finite and > 0, else nominal/frequency.
EmOut stale_zero(const EmOut &last, const DeriveOpts &o);

// "%.*f"; non-finite or too long for the 48-byte buffer (|v| far beyond the
// float range) -> "null"; a value that rounds to zero never gets a '-'.
std::string fmt_num(double v, int decimals);
// EM.GetStatus result / Shelly.GetStatus "em:0" (24 keys, capture order).
std::string em_status_json(const EmOut &e);
// EMData.GetStatus result / Shelly.GetStatus "emdata:0" (9 keys, capture order).
std::string emdata_status_json(const EmDataOut &d);

// ---- PLAN_B4: MQTT NotifyStatus payloads (keys as a real meter publishes them) ----
// NotifyStatus "em:0": 22 keys in alphabetical order, no "id" / "user_calibrated_phase",
// same decimals as em_status_json (capture 15:11:08.185).
std::string em_notify_json(const EmOut &e);
// NotifyStatus "emdata:0": 8 keys, no "id", 2 decimals (capture 15:11:00.638).
std::string emdata_notify_json(const EmDataOut &d);

// ---- PLAN_B5: em:0 change detection without building the JSON ----
// v rounded to `decimals` (clamped to 0..3) exactly as fmt_num() prints it: round half
// to even on the exact product (a float times 10^d is exact in double). -0 -> 0
// (fmt_num never prints "-0.0"); non-finite -> NAN (fmt_num prints "null").
double em_quantize(double v, int decimals);
// FNV-1a (32 bit) over the 21 numeric em:0 values, quantized with the decimals of
// em_notify_json() / em_status_json() (both use the same decimals). Equal JSON -> equal
// fingerprint; different JSON -> different fingerprint except for a hash collision
// (~2^-32 per change). All non-finite values hash alike (all print "null").
uint32_t em_fingerprint(const EmOut &e);

}  // namespace esphome::ef_pro3em_meter
