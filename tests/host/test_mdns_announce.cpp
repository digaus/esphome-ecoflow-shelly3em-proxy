// Host-side tests for mdns_announce.h (PLAN_C1 Task 6). Build + run: PLAN_C1 Task 6 Step 3 / V1.
#include "mdns_announce.h"
#include <cstdio>
#include <cstring>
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

int main() {
  // --- record set for the default identity ---
  {
    AnnounceSpec s = build_announce("ecoflowpro3em-a1b2c3d4e5f6", "Pro3EMEF", "2.2.1", 80);
    CHECK(s.instance == "ecoflowpro3em-a1b2c3d4e5f6");
    CHECK(s.port == 80);
    CHECK(s.txt.size() == 3);
    CHECK(s.txt[0].first == "gen" && s.txt[0].second == "2");
    CHECK(s.txt[1].first == "app" && s.txt[1].second == "Pro3EMEF");
    CHECK(s.txt[2].first == "ver" && s.txt[2].second == "2.2.1");
    CHECK(announce_valid(s));
  }
  // --- services ---
  CHECK(ANNOUNCE_SERVICE_COUNT == 2);
  CHECK(std::strcmp(ANNOUNCE_SERVICES[0], "_shelly") == 0);
  CHECK(std::strcmp(ANNOUNCE_SERVICES[1], "_http") == 0);
  // --- rpc_port is passed through ---
  CHECK(build_announce("ecoflowpro3em-a1b2c3d4e5f6", "Pro3EMEF", "2.2.1", 8081).port == 8081);
  // --- validity limits ---
  CHECK(!announce_valid(build_announce("", "Pro3EMEF", "2.2.1", 80)));
  CHECK(!announce_valid(build_announce("ecoflowpro3em-a1b2c3d4e5f6", "Pro3EMEF", "2.2.1", 0)));
  CHECK(announce_valid(build_announce(std::string(63, 'a'), "Pro3EMEF", "2.2.1", 80)));
  CHECK(!announce_valid(build_announce(std::string(64, 'a'), "Pro3EMEF", "2.2.1", 80)));
  CHECK(announce_valid(build_announce("x", std::string(251, 'v'), "2.2.1", 80)));   // "app=" + 251 = 255
  CHECK(!announce_valid(build_announce("x", std::string(252, 'v'), "2.2.1", 80)));  // 256
  {
    AnnounceSpec s = build_announce("x", "a", "b", 80);
    s.txt.push_back({"k=v", "1"});
    CHECK(!announce_valid(s));
    s.txt.back() = {"", "1"};
    CHECK(!announce_valid(s));
  }

  if (g_fail == 0)
    std::printf("ALL TESTS PASSED\n");
  return g_fail == 0 ? 0 : 1;
}
