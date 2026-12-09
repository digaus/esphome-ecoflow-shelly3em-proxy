// Host-side tests for heap_guard.h (PLAN_B4 Task 5b). Build + run: see Task 5b Step 3.
#include "heap_guard.h"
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
  // --- threshold: exactly NOTIFY_MIN_BLOCK is enough; one byte less is a skip ---
  {
    HeapGuard g;
    CHECK(g.allow(HeapGuard::NOTIFY_MIN_BLOCK));
    CHECK(g.allow(100000));
    CHECK(!g.allow(HeapGuard::NOTIFY_MIN_BLOCK - 1));
    CHECK(g.total() == 1);
  }
  // --- no skip, no WARN ---
  {
    HeapGuard g;
    uint32_t n = 99, b = 99;
    CHECK(g.allow(HeapGuard::NOTIFY_MIN_BLOCK));
    CHECK(!g.take_warn(0, &n, &b));
    CHECK(n == 99 && b == 99);  // outputs untouched
  }
  // --- first skip warns at once; then at most once per WARN_INTERVAL_MS, with the count ---
  {
    HeapGuard g;
    uint32_t n = 0, b = 0;
    CHECK(!g.allow(9000));
    CHECK(g.take_warn(1000, &n, &b));
    CHECK(n == 1 && b == 9000);
    CHECK(!g.take_warn(1001, &n, &b));  // nothing pending
    CHECK(!g.allow(8000));
    CHECK(!g.allow(7000));
    CHECK(!g.take_warn(1000 + HeapGuard::WARN_INTERVAL_MS - 1, &n, &b));  // rate limit
    CHECK(g.take_warn(1000 + HeapGuard::WARN_INTERVAL_MS, &n, &b));
    CHECK(n == 2 && b == 7000);
    CHECK(g.total() == 3);
    CHECK(!g.take_warn(1000 + 3 * HeapGuard::WARN_INTERVAL_MS, &n, &b));  // all reported
  }
  // --- millis() wrap ---
  {
    HeapGuard g;
    uint32_t n = 0, b = 0;
    CHECK(!g.allow(0));
    CHECK(g.take_warn(0xFFFFFF00u, &n, &b));
    CHECK(!g.allow(0));
    CHECK(!g.take_warn(0xFFFFFF00u + HeapGuard::WARN_INTERVAL_MS - 1, &n, &b));
    CHECK(g.take_warn(0xFFFFFF00u + HeapGuard::WARN_INTERVAL_MS, &n, &b));
    CHECK(n == 1);
  }

  if (g_fail == 0)
    std::printf("ALL TESTS PASSED\n");
  return g_fail == 0 ? 0 : 1;
}
