// Host-side tests for fast_discovery.h (PLAN_C1). Build + run: PLAN_C1 Task 2 Step 4 / V1.
#include "fast_discovery.h"
#include <cstdio>

using namespace esphome::ef_pro3em_proxy;

static int g_fail = 0;
#define CHECK(cond)                                                                             \
  do {                                                                                          \
    if (!(cond)) {                                                                              \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                               \
      g_fail++;                                                                                 \
    }                                                                                           \
  } while (0)

int main() {
  // --- (a) saved IP valid: probe matches, attempt over ---
  {
    FastDiscovery f;
    CHECK(!f.busy() && f.step() == FastStep::IDLE);
    CHECK(f.start(1000, true));
    CHECK(f.busy() && f.step() == FastStep::PROBE);
    CHECK(f.attempts() == 1);
    CHECK(f.probe_done(true) == FastStep::IDLE);
    CHECK(!f.busy());
  }
  // --- (b) IP changed: probe fails -> SRV with IPv4 -> done ---
  {
    FastDiscovery f;
    CHECK(f.start(0, true));
    CHECK(f.probe_done(false) == FastStep::SRV);
    CHECK(f.srv_done(true, true) == FastStep::IDLE);
  }
  // --- SRV without an address record but with a host -> A query -> done ---
  {
    FastDiscovery f;
    CHECK(f.start(0, false));
    CHECK(f.step() == FastStep::SRV);  // no saved IP: straight to SRV
    CHECK(f.srv_done(false, true) == FastStep::A);
    CHECK(f.a_done() == FastStep::IDLE);
  }
  // --- (c) meter offline: SRV finds nothing -> done (not found), no A query ---
  {
    FastDiscovery f;
    CHECK(f.start(0, true));
    CHECK(f.probe_done(false) == FastStep::SRV);
    CHECK(f.srv_done(false, false) == FastStep::IDLE);
  }
  // --- pacing: no second start while busy, then only after RETRY_MS ---
  {
    FastDiscovery f;
    CHECK(f.start(5000, false));
    CHECK(!f.start(5001, false));  // busy
    f.srv_done(false, false);
    CHECK(!f.start(5000 + FastDiscovery::RETRY_MS - 1, true));
    CHECK(f.start(5000 + FastDiscovery::RETRY_MS, true));
    CHECK(f.step() == FastStep::PROBE);  // first attempt that asks for the probe gets it
    CHECK(f.attempts() == 2);
  }
  // --- probe at most once per boot: later attempts go straight to SRV ---
  {
    FastDiscovery f;
    CHECK(f.start(0, true));
    CHECK(f.step() == FastStep::PROBE);
    CHECK(f.probe_done(false) == FastStep::SRV);
    CHECK(f.srv_done(false, false) == FastStep::IDLE);  // saved meter offline
    for (uint32_t i = 1; i <= 3; i++) {
      CHECK(f.start(i * FastDiscovery::RETRY_MS, true));
      CHECK(f.step() == FastStep::SRV);
      f.srv_done(false, false);
    }
    CHECK(f.attempts() == 4);
  }
  // --- first start is immediate even at now = 0; wrap-safe pacing ---
  {
    FastDiscovery f;
    CHECK(f.start(0xFFFFF000u, false));
    f.abort();
    CHECK(!f.busy());
    CHECK(!f.start(0xFFFFF000u + FastDiscovery::RETRY_MS - 1, false));  // wraps past 0
    CHECK(f.start(0xFFFFF000u + FastDiscovery::RETRY_MS, false));
  }
  // --- outcomes for another step are ignored (late / stale results) ---
  {
    FastDiscovery f;
    CHECK(f.probe_done(true) == FastStep::IDLE);  // idle: nothing happens
    CHECK(f.start(0, false));
    CHECK(f.probe_done(true) == FastStep::SRV);   // probe result while in SRV: ignored
    CHECK(f.a_done() == FastStep::SRV);           // A result while in SRV: ignored
    CHECK(f.srv_done(false, true) == FastStep::A);
    CHECK(f.srv_done(true, true) == FastStep::A);  // SRV result while in A: ignored
    CHECK(f.a_done() == FastStep::IDLE);
  }
  // --- abort ends any step ---
  {
    FastDiscovery f;
    CHECK(f.start(0, true));
    f.abort();
    CHECK(f.step() == FastStep::IDLE);
  }

  if (g_fail == 0)
    std::printf("ALL TESTS PASSED\n");
  return g_fail == 0 ? 0 : 1;
}
