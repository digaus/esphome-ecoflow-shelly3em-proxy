// Host-side tests for em_cadence.h (PLAN_B5 Task 1). Build + run: see PLAN_B5 Task 1 Step 2.
#include "em_cadence.h"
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
  const uint32_t A = 0x1111u, B = 0x2222u;
  CHECK(EmCadence::MIN_GAP_MS == 1000);
  // --- nothing sent yet: due at once, whatever the values ---
  {
    EmCadence c;
    CHECK(c.due(0, A, 0));
    CHECK(c.due(123456, B, 5000));
  }
  // --- change: due only once the 1 s gap has passed ---
  {
    EmCadence c;
    c.mark_sent(1000, A);
    CHECK(!c.due(1500, B, 0));
    CHECK(!c.due(1999, B, 0));
    CHECK(c.due(2000, B, 0));
    CHECK(!c.due(2000, A, 0));  // same values as sent: not due
  }
  // --- no change, min cadence off: never due ---
  {
    EmCadence c;
    c.mark_sent(0, A);
    CHECK(!c.due(1000, A, 0));
    CHECK(!c.due(3600000, A, 0));
  }
  // --- min cadence: due without a change once it elapsed; 1 s = the old fixed 1 Hz ---
  {
    EmCadence c;
    c.mark_sent(0, A);
    CHECK(!c.due(4999, A, 5000));
    CHECK(c.due(5000, A, 5000));
    EmCadence d;
    d.mark_sent(0, A);
    CHECK(!d.due(999, A, 1000));
    CHECK(d.due(1000, A, 1000));
  }
  // --- skipped frame (low heap): forced retry after the gap, also without a change ---
  {
    EmCadence c;
    c.mark_sent(0, A);
    c.mark_skipped(5000);
    CHECK(!c.due(5999, A, 0));
    CHECK(c.due(6000, A, 0));
  }
  // --- invalidate (new WS client): due once the gap allows, also without a change ---
  {
    EmCadence c;
    c.mark_sent(0, A);
    c.invalidate();
    CHECK(!c.due(500, A, 0));
    CHECK(c.due(1000, A, 0));
  }
  // --- millis() wrap between two sends: unsigned differences stay correct ---
  {
    EmCadence c;
    c.mark_sent(0xFFFFFE00u, A);
    CHECK(!c.due(0x00000100u, B, 0));  // 768 ms later
    CHECK(c.due(0x000001F0u, B, 0));   // 1008 ms later
    EmCadence d;
    d.mark_sent(0xFFFFF000u, A);       // 4096 ms before the wrap
    CHECK(!d.due(0x00000387u, A, 5000));  // 4999 ms later
    CHECK(d.due(0x00000388u, A, 5000));   // 5000 ms later
  }
  // --- long silence (> 49.7 days, millis() wrapped past the last send): the gap stays open ---
  {
    EmCadence c;
    c.mark_sent(0, A);
    CHECK(!c.due(1000, A, 0));  // gap elapsed and latched, nothing changed
    CHECK(c.due(100, B, 0));    // 2^32 + 100 ms later: a change is due at once
  }
  // --- gap_open (review cycle 1 NB2): true exactly when due() is false for any fp ---
  {
    EmCadence c;
    CHECK(!c.gap_open(0));  // nothing sent yet
    c.mark_sent(1000, A);
    CHECK(c.gap_open(1999));
    CHECK(!c.due(1999, B, 1));
    CHECK(!c.gap_open(2000));
    CHECK(!c.gap_open(1500));  // latched like due(): a wrapped millis() cannot re-open it
    CHECK(c.due(1500, B, 0));
    c.mark_skipped(3000);
    CHECK(c.gap_open(3999));
    CHECK(!c.gap_open(4000));
    CHECK(c.due(4000, A, 0));  // skipped: due without a change
  }

  if (g_fail == 0)
    std::printf("ALL TESTS PASSED\n");
  return g_fail == 0 ? 0 : 1;
}
