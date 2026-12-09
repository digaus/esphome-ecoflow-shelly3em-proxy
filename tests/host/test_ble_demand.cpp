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
  // --- switch on again while stopping: full off/on cycle, no lost request; the
  //     re-enable after the stack ran is refused (Task 5c, no allow_restart) ---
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
    CHECK(d.tick(40, false, 0) == BleCmd::REFUSE);  // Task 5c: re-enable after a stack use -> REFUSE (no allow_restart)
    CHECK(!d.wanted());  // Task 5c: re-enable after a stack use -> REFUSE (no allow_restart)
    CHECK(d.refused());  // Task 5c: re-enable after a stack use -> REFUSE (no allow_restart)
  }
  // --- switch off while STARTING (stack not up yet): DISABLE cancels the
  //     queued start, OFF next, and switching on again is refused (Task 5c: the
  //     ENABLE counts as a stack use; no allow_restart) ---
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
    CHECK(d.tick(530, false, 0) == BleCmd::REFUSE);  // Task 5c: re-enable after a stack use -> REFUSE (no allow_restart)
    CHECK(d.state() == BleState::OFF);  // Task 5c: re-enable after a stack use -> REFUSE (no allow_restart)
  }
  // --- our enable cancelled by an external ble.disable (stack never comes
  //     up): adopt OFF after START_GRACE_MS, no command, no retry; a new
  //     switch-on is refused (Task 5c: the ENABLE counts as a stack use) ---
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
    CHECK(d.tick(100 + 3 * BleDemand::START_GRACE_MS, false, 0) == BleCmd::REFUSE);  // Task 5c: re-enable after a stack use -> REFUSE (no allow_restart)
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
  // --- PLAN_B4 Task 5a: ENABLE refused below ENABLE_MIN_BLOCK; switch follows; no retry ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    CHECK(!d.enable_due(false));  // nobody asked
    d.request(true);
    CHECK(d.enable_due(false));
    CHECK(!d.enable_due(true));  // stack already active: adoption, not an enable
    CHECK(d.tick(100, false, 0, BleDemand::ENABLE_MIN_BLOCK - 1) == BleCmd::REFUSE);
    CHECK(d.state() == BleState::OFF);
    CHECK(!d.wanted());  // the proxy publishes OFF
    CHECK(d.refused());
    CHECK(!d.enable_due(false));
    CHECK(d.tick(200, false, 0, 1000000) == BleCmd::NONE);  // no retry, even with enough heap later
    CHECK(d.tick(5000, false, 0, 1000000) == BleCmd::NONE);
    CHECK(d.state() == BleState::OFF);
    CHECK(d.refused());  // the reason stays visible until the next request
    CHECK(d.remaining_ms(5000) == 0);
  }
  // --- boundary: exactly ENABLE_MIN_BLOCK enables; the 3-argument tick() is unguarded ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    d.request(true);
    CHECK(d.tick(0, false, 0, BleDemand::ENABLE_MIN_BLOCK) == BleCmd::ENABLE);
    CHECK(!d.refused());
    BleDemand e;
    e.configure(true, MIN10);
    e.request(true);
    CHECK(e.tick(0, false, 0) == BleCmd::ENABLE);
  }
  // --- a new switch-on after a refusal tries exactly once more ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    d.request(true);
    CHECK(d.tick(0, false, 0, 0) == BleCmd::REFUSE);
    d.request(true);
    CHECK(!d.refused());  // a new request clears the reason
    CHECK(d.tick(10, false, 0, 0) == BleCmd::REFUSE);  // still too little: refused again
    CHECK(d.tick(20, false, 0, 0) == BleCmd::NONE);
    d.request(true);
    CHECK(d.tick(30, false, 0, BleDemand::ENABLE_MIN_BLOCK) == BleCmd::ENABLE);
    CHECK(d.state() == BleState::STARTING);
    CHECK(d.tick(40, true, 0, 0) == BleCmd::NONE);  // only OFF -> ENABLE is gated
    CHECK(d.state() == BleState::ON);
  }
  // --- switching off after a refusal clears the reason ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    d.request(true);
    CHECK(d.tick(0, false, 0, 0) == BleCmd::REFUSE);
    d.request(false);
    CHECK(!d.refused());
    CHECK(d.tick(10, false, 0, 0) == BleCmd::NONE);
    CHECK(d.state() == BleState::OFF);
  }
  // --- always: state-machine contract (REFUSE when the first tick sees no stack and too little heap;
  //     no retry; later adoption). On the device the boot enable is adopted: esp32_ble brings the
  //     stack up before the proxy's first tick, so this REFUSE does not occur at boot ---
  {
    BleDemand d;
    d.configure(false, MIN10);
    CHECK(d.wanted());
    CHECK(d.enable_due(false));
    CHECK(d.tick(0, false, 0, 0) == BleCmd::REFUSE);
    CHECK(!d.wanted());
    CHECK(d.refused());
    CHECK(!d.enable_due(false));
    CHECK(d.tick(10, false, 0, 1000000) == BleCmd::NONE);  // stack stays off (cancelled), no retry
    CHECK(d.tick(5000, false, 0, 1000000) == BleCmd::NONE);
    CHECK(d.state() == BleState::OFF);
    CHECK(d.refused());
    // A stack brought up later by someone else (an external ble.enable) is still adopted.
    CHECK(d.tick(6000, true, 0, 0) == BleCmd::NONE);
    CHECK(d.state() == BleState::ON);
    CHECK(d.wanted());
    CHECK(!d.refused());
  }
  // --- switch on again while stopping: the re-enable from OFF is gated too ---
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
    CHECK(d.tick(40, false, 0, BleDemand::ENABLE_MIN_BLOCK - 1) == BleCmd::REFUSE);
    CHECK(!d.wanted());
  }

  // --- PLAN_B4 Task 5b: em data quiet while the BLE stack is in use (on_demand only) ---
  {
    CHECK(!ble_quiets_em(true, BleState::OFF, false, false));
    CHECK(ble_quiets_em(true, BleState::OFF, false, true));  // switch-on waiting for its enabling tick
    CHECK(ble_quiets_em(true, BleState::STARTING, false, true));
    CHECK(ble_quiets_em(true, BleState::ON, true, true));
    CHECK(ble_quiets_em(true, BleState::STOPPING, true, false));
    CHECK(ble_quiets_em(true, BleState::DISABLING, false, false));
    CHECK(ble_quiets_em(true, BleState::OFF, true, false));  // external ble.enable, not adopted yet
    CHECK(!ble_quiets_em(false, BleState::ON, true, true));  // always: em data keeps flowing
    CHECK(!ble_quiets_em(false, BleState::OFF, false, true));
    // follows the switch: quiet from the switch request to the end of the stop
    BleDemand d;
    d.configure(true, MIN10);
    CHECK(!ble_quiets_em(true, d.state(), false, d.wanted()));
    d.request(true);
    CHECK(ble_quiets_em(true, d.state(), false, d.wanted()));  // still OFF: the loop pass before the tick
    d.tick(0, false, 0, 100000);
    CHECK(ble_quiets_em(true, d.state(), false, d.wanted()));  // STARTING
    d.tick(10, true, 0);
    CHECK(ble_quiets_em(true, d.state(), true, d.wanted()));  // ON
    d.request(false);
    d.tick(20, true, 0);
    d.tick(30, true, 0);
    CHECK(ble_quiets_em(true, d.state(), false, d.wanted()));  // DISABLING
    d.tick(40, false, 0);
    CHECK(!ble_quiets_em(true, d.state(), false, d.wanted()));  // OFF: em data resumes
    // a refused switch-on (Task 5a REFUSE) ends the quiet at once
    BleDemand r;
    r.configure(true, MIN10);
    r.request(true);
    CHECK(ble_quiets_em(true, r.state(), false, r.wanted()));
    CHECK(r.tick(0, false, 0, BleDemand::ENABLE_MIN_BLOCK - 1) == BleCmd::REFUSE);
    CHECK(!ble_quiets_em(true, r.state(), false, r.wanted()));
  }

  // --- PLAN_B4 Task 5b: default (allow_restart not called) keeps the Task 5a refusal ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    CHECK(!d.restart_allowed());
    d.request(true);
    CHECK(d.tick(0, false, 0, BleDemand::ENABLE_MIN_BLOCK - 1) == BleCmd::REFUSE);
    CHECK(!d.restart_pending());
  }
  // --- runtime switch-on below the threshold -> RESTART once; wanted stays true; committed ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    d.allow_restart(true);
    CHECK(d.restart_allowed());
    d.request(true);
    CHECK(d.enable_due(false));
    CHECK(d.tick(100, false, 0, BleDemand::ENABLE_MIN_BLOCK - 1) == BleCmd::RESTART);
    CHECK(d.restart_pending());
    CHECK(d.wanted());  // the switch shows on: BLE comes up after the restart
    CHECK(!d.refused());
    CHECK(d.state() == BleState::OFF);
    CHECK(!d.enable_due(false));  // no second heap read while the restart is pending
    CHECK(d.tick(200, false, 0, 1000000) == BleCmd::NONE);
    d.request(false);  // ignored: the restart is committed
    CHECK(d.wanted());
    CHECK(d.restart_pending());
    CHECK(d.tick(300, false, 0, 0) == BleCmd::NONE);
    CHECK(d.tick(400, true, 0, 0) == BleCmd::NONE);  // not even an adoption
    CHECK(d.state() == BleState::OFF);
    CHECK(d.remaining_ms(400) == 0);
  }
  // --- enough heap: a runtime switch-on enables as before; exactly ENABLE_MIN_BLOCK is enough ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    d.allow_restart(true);
    d.request(true);
    CHECK(d.tick(0, false, 0, BleDemand::ENABLE_MIN_BLOCK) == BleCmd::ENABLE);
    CHECK(!d.restart_pending());
  }
  // --- flagged boot (on_demand): wanted at once, guarded ENABLE, normal on_demand timeout;
  //     the restart helped, so a later refused switch-on may restart again ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    d.allow_restart(true);
    d.boot_with_ble();
    CHECK(d.wanted());
    CHECK(!d.refused());
    CHECK(d.enable_due(false));
    CHECK(d.tick(50, false, 0, 100000) == BleCmd::ENABLE);
    CHECK(d.tick(500, true, 0) == BleCmd::NONE);
    CHECK(d.state() == BleState::ON);
    CHECK(d.remaining_ms(500) == MIN10);
    CHECK(d.tick(500 + MIN10 - 1, true, 0) == BleCmd::NONE);
    CHECK(d.tick(500 + MIN10, true, 0) == BleCmd::BEGIN_STOP);  // auto-off like after a switch-on
    CHECK(d.take_auto_off());
    CHECK(d.tick(501 + MIN10, true, 0) == BleCmd::DISABLE);
    CHECK(d.tick(502 + MIN10, false, 0) == BleCmd::NONE);
    CHECK(d.state() == BleState::OFF);
    CHECK(d.restart_allowed());
    d.request(true);
    CHECK(d.tick(503 + MIN10, false, 0, BleDemand::ENABLE_MIN_BLOCK - 1) == BleCmd::RESTART);
  }
  // --- flagged boot: a client holds the timer as usual ---
  {
    BleDemand d;
    d.configure(true, 1000);
    d.allow_restart(true);
    d.boot_with_ble();
    CHECK(d.tick(0, false, 0, 100000) == BleCmd::ENABLE);
    CHECK(d.tick(10, true, 0) == BleCmd::NONE);
    CHECK(d.tick(900, true, 1) == BleCmd::NONE);   // client connected: idle_since = 900
    CHECK(d.tick(1500, true, 1) == BleCmd::NONE);  // still connected
    CHECK(d.tick(1600, true, 0) == BleCmd::NONE);  // disconnected: idle since 1500
    CHECK(d.tick(2500, true, 0) == BleCmd::BEGIN_STOP);
  }
  // --- loop protection: the enable after a restart for memory is refused -> REFUSE,
  //     no further RESTART in this boot (also not for a later switch-on) ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    d.allow_restart(true);
    d.boot_with_ble();
    CHECK(d.tick(50, false, 0, BleDemand::ENABLE_MIN_BLOCK - 1) == BleCmd::REFUSE);
    CHECK(!d.restart_pending());
    CHECK(d.refused());
    CHECK(!d.wanted());
    CHECK(!d.restart_allowed());  // latched for this boot
    CHECK(d.tick(60, false, 0, 1000000) == BleCmd::NONE);  // no retry
    d.request(true);
    CHECK(d.tick(70, false, 0, BleDemand::ENABLE_MIN_BLOCK - 1) == BleCmd::REFUSE);  // plain refusal
    CHECK(!d.restart_pending());
    CHECK(d.refused());
    d.request(true);
    CHECK(d.tick(80, false, 0, BleDemand::ENABLE_MIN_BLOCK) == BleCmd::ENABLE);  // enough heap: works
  }
  // --- loop protection holds even if a switch-on arrives before the first tick of a flagged boot ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    d.allow_restart(true);
    d.boot_with_ble();
    d.request(true);
    CHECK(d.tick(10, false, 0, 0) == BleCmd::REFUSE);
    CHECK(!d.restart_allowed());
  }
  // --- flagged boot switched off before its first tick: no boot try any more, so a later
  //     switch-on is a runtime request and may restart (plan review cycle 9 NB 7) ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    d.allow_restart(true);
    d.boot_with_ble();
    d.request(false);
    CHECK(d.tick(0, false, 0) == BleCmd::NONE);
    CHECK(d.state() == BleState::OFF);
    CHECK(d.restart_allowed());
    d.request(true);
    CHECK(d.tick(10, false, 0, BleDemand::ENABLE_MIN_BLOCK - 1) == BleCmd::RESTART);
    CHECK(ble_quiets_em(true, d.state(), false, d.wanted()));  // em data stays paused until the restart
  }
  // --- always: the boot want is not a switch request -> REFUSE (never RESTART) + loop protection ---
  {
    BleDemand d;
    d.configure(false, MIN10);
    d.allow_restart(true);
    CHECK(d.tick(0, false, 0, 0) == BleCmd::REFUSE);
    CHECK(!d.restart_allowed());
    CHECK(!d.restart_pending());
  }
  // --- always: boot stack adopted; a runtime switch-on after a switch-off restarts ---
  {
    BleDemand d;
    d.configure(false, MIN10);
    d.allow_restart(true);
    CHECK(d.tick(0, true, 0) == BleCmd::NONE);  // esp32_ble brought the stack up first: adopted
    CHECK(d.state() == BleState::ON);
    CHECK(d.restart_allowed());
    d.request(false);
    CHECK(d.tick(10, true, 0) == BleCmd::BEGIN_STOP);
    CHECK(d.tick(20, true, 0) == BleCmd::DISABLE);
    CHECK(d.tick(30, false, 0) == BleCmd::NONE);
    d.request(true);
    CHECK(d.tick(40, false, 0, BleDemand::ENABLE_MIN_BLOCK - 1) == BleCmd::RESTART);
    CHECK(d.wanted());
  }
  // --- always + flagged boot: the boot stack is adopted; no auto-off; restart stays allowed ---
  {
    BleDemand d;
    d.configure(false, MIN10);
    d.allow_restart(true);
    d.boot_with_ble();
    CHECK(d.tick(0, true, 0) == BleCmd::NONE);
    CHECK(d.state() == BleState::ON);
    CHECK(d.remaining_ms(0) == 0);
    CHECK(d.restart_allowed());
  }
  // --- switch on again while stopping: the re-enable from OFF restarts on a fragmented heap ---
  {
    BleDemand d;
    d.configure(true, MIN10);
    d.allow_restart(true);
    d.request(true);
    d.tick(0, false, 0);
    d.tick(0, true, 0);
    d.request(false);
    CHECK(d.tick(10, true, 0) == BleCmd::BEGIN_STOP);
    d.request(true);
    CHECK(d.tick(20, true, 0) == BleCmd::DISABLE);
    CHECK(d.tick(30, false, 0) == BleCmd::NONE);  // OFF
    CHECK(d.tick(40, false, 0, BleDemand::ENABLE_MIN_BLOCK - 1) == BleCmd::RESTART);
    CHECK(d.wanted());
  }

  // --- PLAN_B4 Task 5c: the stack runs at most once per boot; a re-enable restarts ---
  {  // on_demand: on -> off -> on: the second switch-on restarts even with a large block
    BleDemand d;
    d.configure(true, MIN10);
    d.allow_restart(true);
    CHECK(!d.stack_used());
    d.request(true);
    CHECK(d.tick(0, false, 0, 100000) == BleCmd::ENABLE);
    CHECK(d.stack_used());
    d.tick(10, true, 0);  // ON
    d.request(false);
    CHECK(d.tick(20, true, 0) == BleCmd::BEGIN_STOP);
    CHECK(d.tick(30, true, 0) == BleCmd::DISABLE);
    d.tick(40, false, 0);  // OFF
    CHECK(d.state() == BleState::OFF);
    d.request(true);
    CHECK(d.tick(50, false, 0, 100000) == BleCmd::RESTART);
    CHECK(d.restart_pending());
    CHECK(d.wanted());
    CHECK(d.tick(60, false, 0, 100000) == BleCmd::NONE);  // committed
  }
  {  // auto-off -> switch-on restarts
    BleDemand d;
    d.configure(true, 1000);
    d.allow_restart(true);
    d.request(true);
    d.tick(0, false, 0, 100000);
    d.tick(10, true, 0);  // ON, idle_since = 10
    CHECK(d.tick(1010, true, 0) == BleCmd::BEGIN_STOP);
    CHECK(d.tick(1011, true, 0) == BleCmd::DISABLE);
    d.tick(1012, false, 0);  // OFF
    d.request(true);
    CHECK(d.tick(1020, false, 0, 100000) == BleCmd::RESTART);
  }
  {  // default (allow_restart not called): a re-enable is refused, the switch follows
    BleDemand d;
    d.configure(true, MIN10);
    d.request(true);
    d.tick(0, false, 0, 100000);
    d.tick(10, true, 0);
    d.request(false);
    d.tick(20, true, 0);
    d.tick(30, true, 0);
    d.tick(40, false, 0);
    d.request(true);
    CHECK(d.tick(50, false, 0, 100000) == BleCmd::REFUSE);
    CHECK(!d.wanted());
    CHECK(d.refused());
  }
  {  // an externally enabled stack (adopted) counts as used; the adoption itself stays unguarded
    BleDemand d;
    d.configure(true, MIN10);
    d.allow_restart(true);
    CHECK(d.tick(0, true, 0) == BleCmd::NONE);  // external ble.enable adopted
    CHECK(d.state() == BleState::ON);
    CHECK(d.stack_used());
    d.request(false);
    d.tick(10, true, 0);
    d.tick(20, true, 0);
    d.tick(30, false, 0);  // OFF
    d.request(true);
    CHECK(d.tick(40, false, 0, 100000) == BleCmd::RESTART);
  }
  {  // flagged boot: its first enable is a fresh-heap enable (block guard only); a later re-enable restarts again
    BleDemand d;
    d.configure(true, MIN10);
    d.allow_restart(true);
    d.boot_with_ble();
    CHECK(!d.stack_used());
    CHECK(d.tick(0, false, 0, 100000) == BleCmd::ENABLE);
    d.tick(10, true, 0);
    d.request(false);
    d.tick(20, true, 0);
    d.tick(30, true, 0);
    d.tick(40, false, 0);
    d.request(true);
    CHECK(d.tick(50, false, 0, 100000) == BleCmd::RESTART);  // Task 5b answer (6): restarts allowed again after a good boot
  }
  {  // always: boot stack adopted -> used; switched off and on again -> RESTART
    BleDemand d;
    d.configure(false, 0);
    d.allow_restart(true);
    CHECK(d.tick(0, true, 0) == BleCmd::NONE);
    CHECK(d.stack_used());
    d.request(false);
    d.tick(10, true, 0);
    d.tick(20, true, 0);
    d.tick(30, false, 0);
    d.request(true);
    CHECK(d.tick(40, false, 0, 100000) == BleCmd::RESTART);
  }
  {  // our enable cancelled by an external ble.disable (stack never came up): the attempt counts as used
    BleDemand d;
    d.configure(true, MIN10);
    d.allow_restart(true);
    d.request(true);
    CHECK(d.tick(0, false, 0, 100000) == BleCmd::ENABLE);
    d.tick(BleDemand::START_GRACE_MS, false, 0);  // adopt OFF
    CHECK(d.state() == BleState::OFF);
    d.request(true);
    CHECK(d.tick(BleDemand::START_GRACE_MS + 10, false, 0, 100000) == BleCmd::RESTART);
  }
  {  // flagged boot refused (loop protection) -> later first enable works -> re-enable is REFUSE, not RESTART
    BleDemand d;
    d.configure(true, MIN10);
    d.allow_restart(true);
    d.boot_with_ble();
    CHECK(d.tick(0, false, 0, 1000) == BleCmd::REFUSE);  // loop protection: restart_ok_ cleared
    CHECK(!d.restart_allowed());
    CHECK(!d.stack_used());
    d.request(true);
    CHECK(d.tick(10, false, 0, 100000) == BleCmd::ENABLE);  // first enable of this boot, enough block
    d.tick(20, true, 0);
    d.request(false);
    d.tick(30, true, 0);
    d.tick(40, true, 0);
    d.tick(50, false, 0);  // OFF
    d.request(true);
    CHECK(d.tick(60, false, 0, 100000) == BleCmd::REFUSE);
    CHECK(!d.restart_pending());
    CHECK(d.stack_used());
    CHECK(d.refused());
  }
  // --- PLAN_B4 Task 5d: boot_only -- every runtime switch-on restarts; BLE starts only at boot ---
  {  // fresh boot, plenty of heap: a switch-on restarts anyway
    BleDemand d;
    d.configure(true, MIN10);
    d.allow_restart(true);
    d.boot_only(true);
    CHECK(d.boot_only());
    d.request(true);
    CHECK(d.tick(0, false, 0, 100000) == BleCmd::RESTART);
    CHECK(d.restart_pending());
    CHECK(d.wanted());
    CHECK(!d.stack_used());
    CHECK(d.tick(10, false, 0, 100000) == BleCmd::NONE);
  }
  {  // small block: RESTART as well
    BleDemand d;
    d.configure(true, MIN10);
    d.allow_restart(true);
    d.boot_only(true);
    d.request(true);
    CHECK(d.tick(0, false, 0, 1000) == BleCmd::RESTART);
  }
  {  // flagged boot: block-guarded ENABLE; a later switch-on restarts again
    BleDemand d;
    d.configure(true, MIN10);
    d.allow_restart(true);
    d.boot_only(true);
    d.boot_with_ble();
    CHECK(d.tick(0, false, 0, 100000) == BleCmd::ENABLE);
    d.tick(10, true, 0);
    CHECK(d.state() == BleState::ON);
    d.request(false);
    d.tick(20, true, 0);
    d.tick(30, true, 0);
    d.tick(40, false, 0);
    d.request(true);
    CHECK(d.tick(50, false, 0, 100000) == BleCmd::RESTART);
  }
  {  // flagged boot + a switch-on before its first tick: still the boot enable
    BleDemand d;
    d.configure(true, MIN10);
    d.allow_restart(true);
    d.boot_only(true);
    d.boot_with_ble();
    d.request(true);
    CHECK(d.tick(0, false, 0, 100000) == BleCmd::ENABLE);
  }
  {  // flagged boot refused (loop protection): a later switch-on is REFUSE, not RESTART, not ENABLE
    BleDemand d;
    d.configure(true, MIN10);
    d.allow_restart(true);
    d.boot_only(true);
    d.boot_with_ble();
    CHECK(d.tick(0, false, 0, 1000) == BleCmd::REFUSE);
    CHECK(!d.restart_allowed());
    d.request(true);
    CHECK(d.tick(10, false, 0, 100000) == BleCmd::REFUSE);
    CHECK(d.refused());
    CHECK(!d.restart_pending());
    CHECK(!d.stack_used());
  }
  {  // always: the boot want enables (block-guarded); switched off and on -> RESTART
    BleDemand d;
    d.configure(false, 0);
    d.allow_restart(true);
    d.boot_only(true);
    CHECK(d.tick(0, false, 0, 100000) == BleCmd::ENABLE);
    d.tick(10, true, 0);
    d.request(false);
    d.tick(20, true, 0);
    d.tick(30, true, 0);
    d.tick(40, false, 0);
    d.request(true);
    CHECK(d.tick(50, false, 0, 100000) == BleCmd::RESTART);
  }
  {  // boot_only without allow_restart: a switch-on is refused (the proxy always allows restarts)
    BleDemand d;
    d.configure(true, MIN10);
    d.boot_only(true);
    d.request(true);
    CHECK(d.tick(0, false, 0, 100000) == BleCmd::REFUSE);
    CHECK(!d.wanted());
  }
  {  // default (boot_only not called): Task 5c behaviour, first switch-on enables
    BleDemand d;
    d.configure(true, MIN10);
    d.allow_restart(true);
    CHECK(!d.boot_only());
    d.request(true);
    CHECK(d.tick(0, false, 0, 100000) == BleCmd::ENABLE);
  }
  // --- PLAN_B4 Task 5e: switch-off with a connected client restarts (RESTART_OFF) ---
  {  // client connected at the switch-off -> RESTART_OFF, committed
    BleDemand d;
    d.configure(true, MIN10);
    d.allow_restart(true);
    d.restart_off(true);
    CHECK(d.restart_off());
    d.request(true);
    d.tick(0, false, 0, 100000);  // ENABLE (boot_only not set here)
    d.tick(10, true, 1);          // ON with a client
    d.request(false);
    CHECK(d.tick(20, true, 1) == BleCmd::RESTART_OFF);
    CHECK(d.restart_pending());
    CHECK(d.state() == BleState::ON);
    CHECK(d.tick(30, true, 1) == BleCmd::NONE);
    d.request(true);  // ignored while committed
    CHECK(d.tick(40, true, 1) == BleCmd::NONE);
  }
  {  // no client at the switch-off -> BEGIN_STOP / DISABLE as before
    BleDemand d;
    d.configure(true, MIN10);
    d.restart_off(true);
    d.request(true);
    d.tick(0, false, 0, 100000);
    d.tick(10, true, 0);
    d.request(false);
    CHECK(d.tick(20, true, 0) == BleCmd::BEGIN_STOP);
    CHECK(d.tick(30, true, 0) == BleCmd::DISABLE);
    CHECK(!d.restart_pending());
  }
  {  // a client connects during the stop grace -> RESTART_OFF after the grace, never DISABLE with a client
    BleDemand d;
    d.configure(true, MIN10);
    d.restart_off(true);
    d.request(true);
    d.tick(0, false, 0, 100000);
    d.tick(10, true, 0);
    d.request(false);
    CHECK(d.tick(20, true, 0) == BleCmd::BEGIN_STOP);
    CHECK(d.tick(25, true, 1) == BleCmd::NONE);  // client appeared, grace running
    CHECK(d.tick(20 + BleDemand::STOP_GRACE_MS, true, 1) == BleCmd::RESTART_OFF);
    CHECK(d.restart_pending());
  }
  {  // auto-off never sees a client (timer held while connected) -> BEGIN_STOP
    BleDemand d;
    d.configure(true, 1000);
    d.restart_off(true);
    d.request(true);
    d.tick(0, false, 0, 100000);
    d.tick(10, true, 1);    // client
    d.tick(500, true, 0);   // last client left (idle_since stays 10: the ON transition tick does not look at clients)
    CHECK(d.tick(1500, true, 0) == BleCmd::BEGIN_STOP);
  }
  {  // always: switch-off with a client -> RESTART_OFF
    BleDemand d;
    d.configure(false, 0);
    d.restart_off(true);
    d.tick(0, true, 1);  // boot stack adopted, client connected
    d.request(false);
    CHECK(d.tick(10, true, 1) == BleCmd::RESTART_OFF);
  }
  {  // default (restart_off not called): old behaviour with a client
    BleDemand d;
    d.configure(true, MIN10);
    d.request(true);
    d.tick(0, false, 0, 100000);
    d.tick(10, true, 1);
    d.request(false);
    CHECK(d.tick(20, true, 1) == BleCmd::BEGIN_STOP);
    CHECK(d.tick(20 + BleDemand::STOP_GRACE_MS, true, 1) == BleCmd::DISABLE);
  }
  {  // boot_without_ble (always mode after a RESTART_OFF): not wanted, no ENABLE, a later adopted stack is still adopted
    BleDemand d;
    d.configure(false, 0);
    d.boot_without_ble();
    CHECK(!d.wanted());
    CHECK(d.tick(0, false, 0, 100000) == BleCmd::NONE);
    CHECK(d.state() == BleState::OFF);
    CHECK(d.tick(10, true, 0) == BleCmd::NONE);  // external ble.enable: still adopted
    CHECK(d.state() == BleState::ON);
    CHECK(d.wanted());
  }
  {  // settle window: switch-off shortly after the last client left waits DISCONNECT_SETTLE_MS, then DISABLE (no restart)
    BleDemand d;
    d.configure(true, MIN10);
    d.restart_off(true);
    d.request(true);
    d.tick(0, false, 0, 100000);
    d.tick(10, true, 0);   // ON
    d.tick(50, true, 1);   // client seen at 50
    d.tick(100, true, 0);  // client left
    d.request(false);
    CHECK(d.tick(200, true, 0) == BleCmd::BEGIN_STOP);
    CHECK(d.tick(300, true, 0) == BleCmd::NONE);
    CHECK(d.tick(50 + BleDemand::DISCONNECT_SETTLE_MS - 1, true, 0) == BleCmd::NONE);
    CHECK(d.tick(50 + BleDemand::DISCONNECT_SETTLE_MS, true, 0) == BleCmd::DISABLE);
    CHECK(!d.restart_pending());
  }
  {  // a client reconnecting inside the settle window -> RESTART_OFF after the stop grace
    BleDemand d;
    d.configure(true, MIN10);
    d.restart_off(true);
    d.request(true);
    d.tick(0, false, 0, 100000);
    d.tick(10, true, 0);
    d.tick(50, true, 1);
    d.tick(100, true, 0);
    d.request(false);
    CHECK(d.tick(200, true, 0) == BleCmd::BEGIN_STOP);
    CHECK(d.tick(300, true, 1) == BleCmd::NONE);
    CHECK(d.tick(200 + BleDemand::STOP_GRACE_MS, true, 1) == BleCmd::RESTART_OFF);
  }
  // --- PLAN_B4 Task 10: BLE off right after onboarding (Script.Start via MQTT, 30 s fallback) ---
  const uint32_t FB = BleDemand::ONBOARDING_FALLBACK_MS;
  {  // T1: Script.Start via MQTT after the BLE SetConfig and the link edge -> off at once (delay 0), normal stop
    BleDemand d;
    d.configure(true, MIN10);
    d.onboarding_timeout(0);
    CHECK(d.onboarding_timeout() == 0);
    d.restart_off(true);
    d.request(true);
    CHECK(d.tick(0, false, 0, 100000) == BleCmd::ENABLE);
    d.tick(10, true, 0);  // ON
    d.note_onboarding_config();  // MQTT.SetConfig over BLE accepted, broker stored
    CHECK(d.onboarding_config());
    d.cloud_connected(false);  // link re-applies
    CHECK(d.tick(50, true, 0) == BleCmd::NONE);
    d.cloud_connected(true);   // new session up: fallback timer starts at the next tick
    CHECK(d.onboarding_cloud());
    CHECK(d.tick(100, true, 0) == BleCmd::NONE);
    CHECK(d.remaining_ms(100) == FB);  // T2 bound (+ delay 0), smaller than ble_timeout
    CHECK(d.note_script_start());      // cloud Script.Start via MQTT: takes the trigger
    CHECK(!d.note_script_start());     // a second one: no new trigger
    CHECK(d.tick(200, true, 0) == BleCmd::BEGIN_STOP);
    CHECK(!d.wanted());
    CHECK(d.take_onboarding_off() == OnboardOff::SCRIPT);
    CHECK(d.take_onboarding_off() == OnboardOff::NONE);  // cleared by reading
    CHECK(!d.take_auto_off());
    CHECK(!d.onboarding_config());  // session ended
    CHECK(d.tick(201, true, 0) == BleCmd::DISABLE);  // no client was ever seen
    CHECK(!d.restart_pending());
  }
  {  // T1 with the app still connected -> RESTART_OFF (decision 2)
    BleDemand d;
    d.configure(true, MIN10);
    d.onboarding_timeout(0);
    d.restart_off(true);
    d.request(true);
    d.tick(0, false, 0, 100000);
    d.tick(10, true, 1);  // ON, app connected
    d.note_onboarding_config();
    d.cloud_connected(false);
    d.cloud_connected(true);
    CHECK(d.tick(100, true, 1) == BleCmd::NONE);
    d.note_script_start();
    CHECK(d.tick(200, true, 1) == BleCmd::RESTART_OFF);
    CHECK(d.take_onboarding_off() == OnboardOff::SCRIPT);
    CHECK(d.restart_pending());
  }
  {  // T1 in the app's reconnect gap: inside the settle window, the app reconnects in the stop grace -> RESTART_OFF
    BleDemand d;
    d.configure(true, MIN10);
    d.onboarding_timeout(0);
    d.restart_off(true);
    d.request(true);
    d.tick(0, false, 0, 100000);
    d.tick(10, true, 1);
    d.note_onboarding_config();
    d.cloud_connected(false);
    d.cloud_connected(true);
    d.tick(100, true, 1);
    CHECK(d.tick(1000, true, 0) == BleCmd::NONE);  // app disconnected at 1000 (last client seen at 100)
    d.note_script_start();
    CHECK(d.tick(2000, true, 0) == BleCmd::BEGIN_STOP);  // within DISCONNECT_SETTLE_MS: waits in STOPPING
    CHECK(d.take_onboarding_off() == OnboardOff::SCRIPT);
    CHECK(d.tick(2400, true, 1) == BleCmd::NONE);  // app reconnects
    CHECK(d.tick(2000 + BleDemand::STOP_GRACE_MS, true, 1) == BleCmd::RESTART_OFF);
  }
  {  // NB1: Script.Start via MQTT while the new session is not yet fed as up (phase 2) -> T1 (old session was seen down)
    BleDemand d;
    d.configure(true, MIN10);
    d.onboarding_timeout(0);
    d.request(true);
    d.tick(0, false, 0, 100000);
    d.tick(10, true, 0);
    d.note_onboarding_config();
    d.cloud_connected(false);  // phase 2
    CHECK(d.tick(50, true, 0) == BleCmd::NONE);
    CHECK(d.note_script_start());  // link loop handled it before the proxy saw connected
    CHECK(d.tick(60, true, 0) == BleCmd::BEGIN_STOP);
    CHECK(d.take_onboarding_off() == OnboardOff::SCRIPT);
  }
  {  // T2 fallback: no Script.Start within 30 s after the edge; a link drop does not stop the timer
    BleDemand d;
    d.configure(true, MIN10);
    d.onboarding_timeout(0);
    d.request(true);
    d.tick(0, false, 0, 100000);
    d.tick(10, true, 0);
    d.note_onboarding_config();
    d.cloud_connected(false);
    d.cloud_connected(true);
    d.tick(1000, true, 0);      // fallback from 1000
    d.cloud_connected(false);   // link drops (starvation)
    CHECK(d.tick(1000 + FB - 1, true, 0) == BleCmd::NONE);
    CHECK(d.tick(1000 + FB, true, 0) == BleCmd::BEGIN_STOP);
    CHECK(d.take_onboarding_off() == OnboardOff::FALLBACK);
  }
  {  // delay after the trigger (ble_onboarding_timeout 5 s = YAML default)
    BleDemand d;
    d.configure(true, MIN10);
    d.onboarding_timeout(5000);
    d.request(true);
    d.tick(0, false, 0, 100000);
    d.tick(10, true, 0);
    d.note_onboarding_config();
    d.cloud_connected(false);
    d.cloud_connected(true);
    d.tick(100, true, 0);
    CHECK(d.remaining_ms(100) == FB + 5000);
    CHECK(d.note_script_start());
    CHECK(d.tick(200, true, 0) == BleCmd::NONE);  // triggered at 200
    CHECK(d.remaining_ms(200) == 5000);
    CHECK(d.tick(200 + 5000 - 1, true, 1) == BleCmd::NONE);  // a client does not cancel
    CHECK(d.tick(200 + 5000, true, 0) == BleCmd::BEGIN_STOP);
    CHECK(d.take_onboarding_off() == OnboardOff::SCRIPT);
  }
  {  // no edge (old session still up) -> no fallback start, a Script.Start is ignored; then only ble_timeout
    BleDemand d;
    d.configure(true, MIN10);
    d.onboarding_timeout(0);
    d.request(true);
    d.tick(0, false, 0, 100000);
    d.tick(10, true, 0);
    CHECK(!d.note_script_start());  // before any BLE SetConfig: ignored
    d.cloud_connected(true);        // old session (ignored: no SetConfig yet)
    d.note_onboarding_config();
    d.cloud_connected(true);        // re-apply not processed yet
    CHECK(!d.onboarding_cloud());
    CHECK(!d.note_script_start());  // over the old session (phase 1): ignored
    CHECK(d.tick(100, true, 0) == BleCmd::NONE);
    CHECK(d.tick(100 + 2 * FB, true, 0) == BleCmd::NONE);
    d.cloud_connected(false);   // new config never connects
    CHECK(d.tick(10 + MIN10, true, 0) == BleCmd::BEGIN_STOP);
    CHECK(d.take_auto_off());
    CHECK(d.take_onboarding_off() == OnboardOff::NONE);
  }
  {  // a second SetConfig over BLE starts over (fallback restarts after the new edge)
    BleDemand d;
    d.configure(true, MIN10);
    d.onboarding_timeout(0);
    d.request(true);
    d.tick(0, false, 0, 100000);
    d.tick(10, true, 0);
    d.note_onboarding_config();
    d.cloud_connected(false);
    d.cloud_connected(true);
    d.tick(100, true, 0);  // fallback from 100
    d.note_onboarding_config();
    CHECK(!d.onboarding_cloud());
    CHECK(d.tick(100 + FB, true, 0) == BleCmd::NONE);  // old fallback gone
    d.cloud_connected(false);
    d.cloud_connected(true);
    d.tick(40000, true, 0);  // fallback from 40000
    CHECK(d.tick(40000 + FB - 1, true, 0) == BleCmd::NONE);
    CHECK(d.tick(40000 + FB, true, 0) == BleCmd::BEGIN_STOP);
  }
  {  // disabled (default ONBOARDING_OFF, and set explicitly): no effect
    BleDemand d;
    d.configure(true, MIN10);
    CHECK(d.onboarding_timeout() == BleDemand::ONBOARDING_OFF);
    d.request(true);
    d.tick(0, false, 0, 100000);
    d.tick(10, true, 0);
    d.note_onboarding_config();
    d.cloud_connected(false);
    d.cloud_connected(true);
    d.tick(100, true, 0);
    CHECK(!d.note_script_start());  // disabled: no trigger (phase still moves, no effect)
    CHECK(d.tick(200, true, 0) == BleCmd::NONE);
    CHECK(d.tick(200 + 2 * FB, true, 0) == BleCmd::NONE);
    CHECK(d.remaining_ms(200 + 2 * FB) == MIN10 - (200 + 2 * FB - 10));
    d.onboarding_timeout(BleDemand::ONBOARDING_OFF);
    CHECK(d.tick(300 + 2 * FB, true, 0) == BleCmd::NONE);
  }
  {  // always mode: no effect
    BleDemand d;
    d.configure(false, 0);
    d.onboarding_timeout(0);
    d.tick(0, true, 0);  // boot stack adopted
    d.note_onboarding_config();
    d.cloud_connected(false);
    d.cloud_connected(true);
    d.tick(10, true, 0);
    CHECK(!d.note_script_start());  // always mode: no trigger
    CHECK(d.tick(20, true, 0) == BleCmd::NONE);
    CHECK(d.tick(20 + 2 * FB, true, 0) == BleCmd::NONE);
    CHECK(d.wanted());
    CHECK(d.remaining_ms(20) == 0);
  }
  {  // ble_timeout due in the same tick -> its reason
    BleDemand d;
    d.configure(true, 1000);  // due at 1010
    d.onboarding_timeout(0);
    d.request(true);
    d.tick(0, false, 0, 100000);
    d.tick(10, true, 0);
    d.note_onboarding_config();
    d.cloud_connected(false);
    d.cloud_connected(true);
    d.tick(500, true, 0);
    d.note_script_start();
    CHECK(d.tick(1010, true, 0) == BleCmd::BEGIN_STOP);
    CHECK(d.take_auto_off());
    CHECK(d.take_onboarding_off() == OnboardOff::NONE);
  }
  {  // note_onboarding_config counts only while ON (ignored in STARTING and STOPPING)
    BleDemand d;
    d.configure(true, MIN10);
    d.onboarding_timeout(0);
    d.request(true);
    CHECK(d.tick(0, false, 0, 100000) == BleCmd::ENABLE);  // STARTING
    d.note_onboarding_config();
    CHECK(!d.onboarding_config());
    d.tick(10, true, 1);  // ON with a client
    d.request(false);
    CHECK(d.tick(20, true, 1) == BleCmd::BEGIN_STOP);  // STOPPING (restart_off not set)
    d.note_onboarding_config();
    CHECK(!d.onboarding_config());
  }
  {  // the session ends with the stack: a manual stop clears it, an adopted stack starts without it
    BleDemand d;
    d.configure(true, MIN10);
    d.onboarding_timeout(0);
    d.request(true);
    d.tick(0, false, 0, 100000);
    d.tick(10, true, 0);
    d.note_onboarding_config();
    d.cloud_connected(false);
    d.cloud_connected(true);
    d.tick(20, true, 0);  // fallback running
    d.request(false);
    CHECK(d.tick(30, true, 0) == BleCmd::BEGIN_STOP);
    CHECK(d.take_onboarding_off() == OnboardOff::NONE);  // manual stop
    CHECK(!d.onboarding_config());
    CHECK(d.tick(40, true, 0) == BleCmd::DISABLE);
    d.tick(50, false, 0);  // OFF
    d.note_onboarding_config();  // ignored while not ON
    CHECK(!d.onboarding_config());
    d.tick(60, true, 0);  // external ble.enable: adopted ON
    CHECK(d.state() == BleState::ON);
    CHECK(!d.note_script_start());  // no session config: ignored
    CHECK(d.tick(70 + 2 * FB, true, 0) == BleCmd::NONE);
  }
  {  // cycle 23 NB1: a further BLE SetConfig after a fired trigger (inside the delay) starts over
    BleDemand d;
    d.configure(true, MIN10);
    d.onboarding_timeout(5000);
    d.request(true);
    d.tick(0, false, 0, 100000);
    d.tick(10, true, 0);
    d.note_onboarding_config();
    d.cloud_connected(false);
    d.cloud_connected(true);
    d.tick(100, true, 0);
    CHECK(d.note_script_start());
    CHECK(d.tick(200, true, 0) == BleCmd::NONE);  // triggered at 200, off due at 5200
    d.note_onboarding_config();                   // phase 6 -> 1: the fired trigger is discarded
    CHECK(d.onboarding_config());
    CHECK(!d.onboarding_cloud());
    CHECK(d.tick(200 + 5000, true, 0) == BleCmd::NONE);
    CHECK(d.take_onboarding_off() == OnboardOff::NONE);
    d.cloud_connected(false);
    d.cloud_connected(true);
    d.tick(6000, true, 0);
    CHECK(d.note_script_start());
    CHECK(d.tick(6100, true, 0) == BleCmd::NONE);
    CHECK(d.tick(6100 + 5000, true, 0) == BleCmd::BEGIN_STOP);
    CHECK(d.take_onboarding_off() == OnboardOff::SCRIPT);
  }
  {  // Task 10 review NB1: an accepted BLE SetConfig that leaves no broker cancels a running auto-off
    BleDemand d;
    d.configure(true, MIN10);
    d.onboarding_timeout(5000);
    d.request(true);
    d.tick(0, false, 0, 100000);
    d.tick(10, true, 0);
    d.note_onboarding_config();
    d.cloud_connected(false);
    d.cloud_connected(true);
    d.tick(100, true, 0);  // phase 4: fallback from 100
    CHECK(d.remaining_ms(100) == FB + 5000);
    d.cancel_onboarding();  // broker removed over BLE
    CHECK(!d.onboarding_config());
    CHECK(!d.onboarding_cloud());
    CHECK(d.remaining_ms(100) == MIN10 - 90);  // only the ble_timeout remainder
    CHECK(!d.note_script_start());             // T1 no longer counts
    d.cloud_connected(false);
    d.cloud_connected(true);                   // no edge without (1)
    CHECK(d.tick(100 + FB + 5000, true, 0) == BleCmd::NONE);
    CHECK(d.take_onboarding_off() == OnboardOff::NONE);
    // also after a fired trigger (inside the delay)
    d.note_onboarding_config();
    d.cloud_connected(false);
    d.cloud_connected(true);
    d.tick(40000, true, 0);
    CHECK(d.note_script_start());
    CHECK(d.tick(40100, true, 0) == BleCmd::NONE);  // triggered, off due at 45100
    d.cancel_onboarding();
    CHECK(d.tick(40100 + 5000, true, 0) == BleCmd::NONE);
    CHECK(d.take_onboarding_off() == OnboardOff::NONE);
    CHECK(d.state() == BleState::ON);
  }
  {  // Task 10 review NB4a: millis() wrap across the fallback and the delay
    const uint32_t B = 0xFFFF0000u;
    BleDemand d;
    d.configure(true, MIN10);
    d.onboarding_timeout(5000);
    d.request(true);
    CHECK(d.tick(B, false, 0, 100000) == BleCmd::ENABLE);
    d.tick(B + 10, true, 0);
    d.note_onboarding_config();
    d.cloud_connected(false);
    d.cloud_connected(true);
    d.tick(B + 0xF000u, true, 0);  // edge 0x1000 ms before the wrap
    const uint32_t E = B + 0xF000u;
    CHECK(d.remaining_ms(E) == FB + 5000);
    CHECK(d.tick(E + FB - 1, true, 0) == BleCmd::NONE);  // across the wrap
    CHECK(d.tick(E + FB, true, 0) == BleCmd::NONE);      // T2 at E + FB, delay 5 s
    CHECK(d.remaining_ms(E + FB) == 5000);
    CHECK(d.tick(E + FB + 5000 - 1, true, 0) == BleCmd::NONE);
    CHECK(d.tick(E + FB + 5000, true, 0) == BleCmd::BEGIN_STOP);
    CHECK(d.take_onboarding_off() == OnboardOff::FALLBACK);
  }
  {  // Task 10 review NB4b: ble_timeout 0s -> remaining_ms() is the onboarding remainder alone
    BleDemand d;
    d.configure(true, 0);
    d.onboarding_timeout(5000);
    d.request(true);
    CHECK(d.tick(0, false, 0, 100000) == BleCmd::ENABLE);
    d.tick(10, true, 0);
    CHECK(d.remaining_ms(10) == 0);  // nothing pending yet
    d.note_onboarding_config();
    d.cloud_connected(false);
    d.cloud_connected(true);
    d.tick(100, true, 0);
    CHECK(d.remaining_ms(100) == FB + 5000);
    CHECK(d.remaining_ms(100 + 1000) == FB + 4000);
    CHECK(d.tick(100 + FB, true, 0) == BleCmd::NONE);  // T2, delay 5 s from here
    CHECK(d.remaining_ms(100 + FB) == 5000);
    CHECK(d.tick(100 + FB + 5000, true, 0) == BleCmd::BEGIN_STOP);
    CHECK(d.take_onboarding_off() == OnboardOff::FALLBACK);
  }
  if (g_fail == 0)
    std::printf("ALL TESTS PASSED\n");
  return g_fail == 0 ? 0 : 1;
}
