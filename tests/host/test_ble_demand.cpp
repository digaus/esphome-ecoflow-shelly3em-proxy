// Host-side tests for ble_demand.h (PLAN_B1b). Build + run: see Verification V1.
#include "ble_demand.h"
#include <cstdio>
#include <string>

using namespace esphome::ef_pro3em_proxy;

static int g_fail = 0;
#define CHECK(cond)                                                                             \
  do {                                                                                          \
    if (!(cond)) {                                                                              \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                               \
      g_fail++;                                                                                 \
    }                                                                                           \
  } while (0)

static const uint32_t MIN10 = 600000;

int main() {
  // --- on_demand: off after boot, no command while nobody asks ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    CHECK(!d.wanted());
    CHECK(d.tick(0, false, 0) == BleCmd::NONE);
    CHECK(d.state() == BleState::OFF);
    CHECK(std::string(BleDemand::state_str(d.state())) == "off");
  }
  // --- on_demand: switch on -> ENABLE once, ON when the stack is active ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    d.request(true);
    CHECK(d.tick(100, false, 0) == BleCmd::ENABLE);
    CHECK(d.state() == BleState::STARTING);
    CHECK(d.tick(150, false, 0) == BleCmd::NONE);  // no second ENABLE while starting
    CHECK(d.tick(700, true, 0) == BleCmd::NONE);
    CHECK(d.state() == BleState::ON);
    CHECK(d.remaining_ms(700) == MIN10);
    CHECK(d.remaining_ms(700 + 1000) == MIN10 - 1000);
  }
  // --- auto-off: fires exactly at timeout without clients ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    d.request(true);
    d.tick(0, false, 0);
    d.tick(10, true, 0);  // ON, idle_since = 10
    CHECK(d.tick(10 + MIN10 - 1, true, 0) == BleCmd::NONE);
    CHECK(d.tick(10 + MIN10, true, 0) == BleCmd::BEGIN_STOP);
    CHECK(!d.wanted());
    CHECK(d.take_auto_off());
    CHECK(!d.take_auto_off());  // cleared by reading
    CHECK(d.state() == BleState::STOPPING);
    CHECK(d.tick(10 + MIN10 + 1, true, 0) == BleCmd::DISABLE);  // no clients -> disable at once
    CHECK(d.state() == BleState::DISABLING);
    CHECK(d.tick(10 + MIN10 + 2, false, 0) == BleCmd::NONE);
    CHECK(d.state() == BleState::OFF);
  }
  // --- a connected client holds the timer; it restarts at the last disconnect ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    d.request(true);
    d.tick(0, false, 0);
    d.tick(0, true, 0);                                  // ON, idle_since = 0
    CHECK(d.tick(MIN10 - 5, true, 1) == BleCmd::NONE);   // client connects shortly before the deadline
    CHECK(d.tick(3 * MIN10, true, 1) == BleCmd::NONE);   // still connected long after: no auto-off
    CHECK(d.remaining_ms(3 * MIN10) == MIN10);
    CHECK(d.tick(3 * MIN10 + 1, true, 0) == BleCmd::NONE);  // disconnected: timer counts from the last connected tick
    CHECK(d.tick(4 * MIN10 - 1, true, 0) == BleCmd::NONE);
    CHECK(d.tick(4 * MIN10, true, 0) == BleCmd::BEGIN_STOP);
  }
  // --- timeout 0 = never ---
  {
    BleDemand d;
    d.configure(true, 0);
    d.request(true);
    d.tick(0, false, 0);
    d.tick(0, true, 0);
    CHECK(d.tick(0xF0000000u, true, 0) == BleCmd::NONE);
    CHECK(d.remaining_ms(0xF0000000u) == 0);
  }
  // --- always: wanted after boot, ENABLE is requested, never auto-off ---
  {
    BleDemand d;
    d.configure(false, MIN10);
    CHECK(d.wanted());
    CHECK(d.tick(0, false, 0) == BleCmd::ENABLE);
    d.tick(500, true, 0);
    CHECK(d.state() == BleState::ON);
    CHECK(d.tick(500 + 10 * MIN10, true, 0) == BleCmd::NONE);
    CHECK(d.remaining_ms(500) == 0);
    // manual off still works in always mode
    d.request(false);
    CHECK(d.tick(600 + 10 * MIN10, true, 0) == BleCmd::BEGIN_STOP);
  }
  // --- always: stack already active at the first tick -> adopted, no command ---
  {
    BleDemand d;
    d.configure(false, MIN10);
    CHECK(d.tick(0, true, 0) == BleCmd::NONE);
    CHECK(d.state() == BleState::ON);
  }
  // --- manual off with a client: BEGIN_STOP, DISABLE after the client left ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    d.request(true);
    d.tick(0, false, 0);
    d.tick(0, true, 1);
    d.request(false);
    CHECK(d.tick(100, true, 1) == BleCmd::BEGIN_STOP);
    CHECK(!d.take_auto_off());  // manual, not auto
    CHECK(d.tick(200, true, 1) == BleCmd::NONE);
    CHECK(d.tick(300, true, 0) == BleCmd::DISABLE);
  }
  // --- external ble.disable during the stop grace: STOPPING + inactive -> OFF,
  //     no DISABLE; remaining_ms is 0 in STARTING and STOPPING (review NB4) ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    d.request(true);
    CHECK(d.tick(0, false, 0) == BleCmd::ENABLE);
    CHECK(d.state() == BleState::STARTING);
    CHECK(d.remaining_ms(0) == 0);
    CHECK(d.tick(10, true, 1) == BleCmd::NONE);
    CHECK(d.state() == BleState::ON);
    d.request(false);
    CHECK(d.tick(100, true, 1) == BleCmd::BEGIN_STOP);
    CHECK(d.state() == BleState::STOPPING);
    CHECK(d.remaining_ms(100) == 0);
    CHECK(d.tick(200, false, 0) == BleCmd::NONE);  // stack already down: no DISABLE
    CHECK(d.state() == BleState::OFF);
    CHECK(!d.wanted());
  }
  // --- manual off: a client that never leaves is cut after STOP_GRACE_MS ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    d.request(true);
    d.tick(0, false, 0);
    d.tick(0, true, 1);
    d.request(false);
    CHECK(d.tick(100, true, 1) == BleCmd::BEGIN_STOP);
    CHECK(d.tick(100 + BleDemand::STOP_GRACE_MS - 1, true, 1) == BleCmd::NONE);
    CHECK(d.tick(100 + BleDemand::STOP_GRACE_MS, true, 1) == BleCmd::DISABLE);
  }
  // --- switch on again while stopping: full off/on cycle, no lost request ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    d.request(true);
    d.tick(0, false, 0);
    d.tick(0, true, 0);
    d.request(false);
    CHECK(d.tick(10, true, 0) == BleCmd::BEGIN_STOP);
    d.request(true);
    CHECK(d.tick(20, true, 0) == BleCmd::DISABLE);
    CHECK(d.tick(30, false, 0) == BleCmd::NONE);  // OFF
    CHECK(d.tick(40, false, 0) == BleCmd::ENABLE);
  }
  // --- switch off while STARTING (stack not up yet): DISABLE cancels the
  //     queued start, OFF next, and switching on again issues a fresh ENABLE ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    d.request(true);
    CHECK(d.tick(0, false, 0) == BleCmd::ENABLE);
    CHECK(d.tick(500, false, 0) == BleCmd::NONE);  // still STARTING (within START_GRACE_MS)
    CHECK(d.state() == BleState::STARTING);
    d.request(false);
    CHECK(d.tick(510, false, 0) == BleCmd::DISABLE);
    CHECK(d.state() == BleState::DISABLING);
    CHECK(d.tick(520, false, 0) == BleCmd::NONE);
    CHECK(d.state() == BleState::OFF);
    CHECK(!d.wanted());
    d.request(true);
    CHECK(d.tick(530, false, 0) == BleCmd::ENABLE);
    CHECK(d.state() == BleState::STARTING);
  }
  // --- our enable cancelled by an external ble.disable (stack never comes
  //     up): adopt OFF after START_GRACE_MS, no command, no retry ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    d.request(true);
    CHECK(d.tick(100, false, 0) == BleCmd::ENABLE);
    CHECK(d.tick(100 + BleDemand::START_GRACE_MS - 1, false, 0) == BleCmd::NONE);
    CHECK(d.state() == BleState::STARTING);
    CHECK(d.wanted());
    CHECK(d.tick(100 + BleDemand::START_GRACE_MS, false, 0) == BleCmd::NONE);  // adopted, no DISABLE
    CHECK(d.state() == BleState::OFF);
    CHECK(!d.wanted());  // the switch follows (publish_ble_state_)
    CHECK(d.tick(100 + 2 * BleDemand::START_GRACE_MS, false, 0) == BleCmd::NONE);  // not re-enabled
    CHECK(d.state() == BleState::OFF);
    d.request(true);
    CHECK(d.tick(100 + 3 * BleDemand::START_GRACE_MS, false, 0) == BleCmd::ENABLE);  // a new switch-on works
  }
  // --- our disable cancelled by an external ble.enable (stack stays up):
  //     adopt ON after STOP_GRACE_MS, auto-off timer starts over ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    d.request(true);
    d.tick(0, false, 0);
    d.tick(0, true, 0);  // ON
    d.request(false);
    CHECK(d.tick(10, true, 0) == BleCmd::BEGIN_STOP);
    CHECK(d.tick(20, true, 0) == BleCmd::DISABLE);
    CHECK(d.state() == BleState::DISABLING);
    CHECK(d.tick(20 + BleDemand::STOP_GRACE_MS - 1, true, 0) == BleCmd::NONE);
    CHECK(d.state() == BleState::DISABLING);
    CHECK(!d.wanted());
    CHECK(d.tick(20 + BleDemand::STOP_GRACE_MS, true, 0) == BleCmd::NONE);  // adopted, no command
    CHECK(d.state() == BleState::ON);
    CHECK(d.wanted());  // the switch follows (publish_ble_state_)
    CHECK(d.remaining_ms(20 + BleDemand::STOP_GRACE_MS) == MIN10);
    d.request(false);  // switching off works again
    CHECK(d.tick(30 + BleDemand::STOP_GRACE_MS, true, 0) == BleCmd::BEGIN_STOP);
  }
  // --- external ble.disable while ON is adopted (switch follows) ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    d.request(true);
    d.tick(0, false, 0);
    d.tick(0, true, 0);
    CHECK(d.tick(10, false, 0) == BleCmd::NONE);
    CHECK(d.state() == BleState::OFF);
    CHECK(!d.wanted());
    CHECK(d.tick(20, false, 0) == BleCmd::NONE);  // and is not re-enabled
  }
  // --- external ble.enable while OFF is adopted, auto-off timer starts ---
  {
    BleDemand d;
    d.configure(true, 1000);
    CHECK(d.tick(5, true, 0) == BleCmd::NONE);
    CHECK(d.wanted());
    CHECK(d.state() == BleState::ON);
    CHECK(d.tick(1005, true, 0) == BleCmd::BEGIN_STOP);
  }
  // --- uint32 wrap of millis() ---
  {
    BleDemand d;
    d.configure(true, 1000);
    d.request(true);
    d.tick(0xFFFFFF00u, false, 0);
    d.tick(0xFFFFFF00u, true, 0);
    CHECK(d.tick(0xFFFFFF00u + 999u, true, 0) == BleCmd::NONE);   // wraps past 0
    CHECK(d.tick(0xFFFFFF00u + 1000u, true, 0) == BleCmd::BEGIN_STOP);
  }

  if (g_fail == 0)
    std::printf("ALL TESTS PASSED\n");
  return g_fail == 0 ? 0 : 1;
}
