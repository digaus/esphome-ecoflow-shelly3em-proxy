#pragma once

// BLE on-demand state machine (PLAN_B1b). Pure logic, no ESPHome / ESP-IDF
// includes, so it is host-tested (tests/host/test_ble_demand.cpp). The proxy
// feeds it the observed stack state and the client count once per loop() and
// executes the returned command. All time compares are wrap-safe (uint32_t).

#include <cstdint>

namespace esphome::ef_pro3em_proxy {

// YAML `ble_mode` (codegen enum, see __init__.py).
enum class BleMode : uint8_t { ALWAYS, ON_DEMAND };

enum class BleCmd : uint8_t {
  NONE,
  ENABLE,      // call esp32_ble::global_ble->enable()
  BEGIN_STOP,  // release our advertising reference + close all BLE clients
  DISABLE,     // call esp32_ble::global_ble->disable()
  // PLAN_B4 Task 5a/5c/5d: ENABLE refused (stack already used, boot_only, or largest free heap
  // block < ENABLE_MIN_BLOCK); wanted -> false, no retry
  REFUSE,
  // PLAN_B4 Task 5b/5c/5d: ENABLE refused (stack already used, boot_only, or largest free heap
  // block < ENABLE_MIN_BLOCK), restart allowed: set the boot flag and restart; wanted stays true
  RESTART,
  // PLAN_B4 Task 5e: switch-off with a connected client: restart instead of disabling (Bluedroid hangs, task WDT);
  // BLE off after the restart
  RESTART_OFF,
};

enum class BleState : uint8_t { OFF, STARTING, ON, STOPPING, DISABLING };

// PLAN_B4 Task 10: why the onboarding auto-off fired (take_onboarding_off()).
enum class OnboardOff : uint8_t { NONE, SCRIPT, FALLBACK };

class BleDemand {
 public:
  // After BEGIN_STOP, wait at most this long for the clients to disconnect.
  // Also: an active stack seen this long after our DISABLE was re-enabled by
  // someone else (external ble.enable cancelled our disable) -> adopt ON.
  static constexpr uint32_t STOP_GRACE_MS = 1000;
  // After our ENABLE, a stack still inactive this long means the queued enable
  // was cancelled (external ble.disable) -> adopt OFF. esp32_ble brings the
  // stack up synchronously in its next loop(), so 2 s is far above normal.
  static constexpr uint32_t START_GRACE_MS = 2000;
  // PLAN_B4 Task 5a/5b/5c (Human decisions 2026-12-08): the first BLE enable of a boot
  // needs at least this largest free internal heap block (Bluedroid crashes in its own
  // failure path when its host init runs out of heap: BTU_StartUp -> BTU_ShutDown).
  // Fresh boot: 98-106 KB largest block. A re-enable in the same boot never uses this
  // value: it always restarts (Task 5c), because after one BLE on/off cycle neither the
  // block nor the free heap predicts a safe re-init (device runs: block 34816 B ok,
  // 32768 B esp_bluedroid_init -1, 43008 B with 73 KB free: panic in BTU_ShutDown).
  // 40 KB: raised from 32 KB after the -1 run; the guard now covers only a first enable
  // under load (MQTT TLS session, WebSocket clients). Checked by Task 5c Step 7 R7 (failed -> Task 5d).
  static constexpr uint32_t ENABLE_MIN_BLOCK = 40 * 1024;
  // PLAN_B4 Task 5e (with restart_off): after the last seen client, wait this long before
  // DISABLE. The local GATTS disconnect callback comes before the controller removed the
  // ACL; esp_bluedroid_disable() with an ACL still present waits for Bluedroid's 5000 ms
  // ACL timer on the loop task (task WDT 5 s). Covers that timer case and a slow phone ack;
  // not measured (Task 5e Step 7 R10b checks it).
  static constexpr uint32_t DISCONNECT_SETTLE_MS = 5000;
  // PLAN_B4 Task 10 (Human decision 2026-12-09): no Script.Start via MQTT this long after the
  // cloud link came up following the BLE MQTT.SetConfig -> onboarding counts as done.
  static constexpr uint32_t ONBOARDING_FALLBACK_MS = 30000;
  // PLAN_B4 Task 10: onboarding_timeout() value that disables the onboarding auto-off (default).
  static constexpr uint32_t ONBOARDING_OFF = UINT32_MAX;

  // on_demand: BLE is off after boot and turns itself off after timeout_ms
  // without a connected client (0 = never). always: BLE is wanted after boot,
  // no auto-off.
  void configure(bool on_demand, uint32_t timeout_ms) {
    this->on_demand_ = on_demand;
    this->timeout_ms_ = timeout_ms;
    this->wanted_ = !on_demand;
  }

  // Switch / API request. Latched; evaluated by tick().
  // Clears a refusal (the next tick decides again).
  void request(bool on) {
    if (this->restart_pending_)
      return;  // PLAN_B4 Task 5b: the restart is committed (BLE comes up after it)
    this->wanted_ = on;
    this->refused_ = false;
    this->requested_ = on;
    if (!on)
      this->boot_try_ = false;  // PLAN_B4 Task 5b: a flagged-boot want switched off is no boot try any more
  }

  // PLAN_B4 Task 5b/5c/5d (Human decisions 2026-12-08): a switch-on that cannot start BLE
  // in place (stack already used, boot_only, or low heap) returns RESTART instead of
  // REFUSE; the proxy then restarts the device, which comes up with BLE on (boot_with_ble()).
  // Off by default (Task 5a behaviour); the proxy turns it on in setup(). Only for
  // request(true): the always-mode boot want and the flagged boot never restart.
  void allow_restart(bool on) { this->restart_ok_ = on; }

  // PLAN_B4 Task 5d (Human decision 2026-12-08): BLE starts only at boot. A runtime switch-on
  // (request(true)) always takes the refusal branch: RESTART (or REFUSE when no restart is
  // allowed). The flagged boot's enable and the always-mode boot want stay block-guarded.
  // Bluedroid crashes in several init paths when its init runs short of heap (Task 5c R7:
  // btc_config_lock assert at 65-69 KB free, 40 KB block, first enable); only boot-time
  // enables (~136 KB free) are proven safe.
  void boot_only(bool on) { this->boot_only_ = on; }
  bool boot_only() const { return this->boot_only_; }

  // PLAN_B4 Task 5e (Human decision 2026-12-08): a switch-off while a client is connected
  // returns RESTART_OFF instead of BEGIN_STOP / DISABLE (esp32_ble disable() with a
  // connection open blocks the loop task -> task watchdog); the proxy restarts the device,
  // which comes up with BLE off. A switch-off within DISCONNECT_SETTLE_MS of the last seen
  // client waits in STOPPING, then disables. Off by default; the proxy turns it on in setup().
  void restart_off(bool on) { this->restart_off_ = on; }
  bool restart_off() const { return this->restart_off_; }

  // PLAN_B4 Task 5b: the previous boot restarted for memory. BLE is wanted as if the
  // switch had been turned on (same heap guard on the next tick, same on_demand
  // timeout once ON). Loop protection: if this enable is refused, the result is
  // REFUSE, and no RESTART is returned for the rest of this boot.
  void boot_with_ble() {
    this->wanted_ = true;
    this->refused_ = false;
    this->requested_ = false;
    this->boot_try_ = true;
  }

  // PLAN_B4 Task 5e: the previous boot restarted to switch BLE off (client connected): BLE not wanted after boot,
  // also in always mode.
  void boot_without_ble() {
    this->wanted_ = false;
    this->requested_ = false;
    this->boot_try_ = false;
  }

  // PLAN_B4 Task 10 (Human decisions 2026-12-08 BREAK B, 2026-12-09 after V7b): on_demand only.
  // In a BLE session (stack ON): an accepted MQTT.SetConfig over BLE stored a broker
  // (note_onboarding_config), then the cloud link went down and up (cloud_connected; the
  // SetConfig re-applies it asynchronously, an old session may still be up). Trigger: an
  // accepted Script.Start via MQTT (note_script_start) or ONBOARDING_FALLBACK_MS after that
  // edge. BLE off ms after the trigger; a connected client makes it RESTART_OFF (no
  // "no client" condition). Nothing cancels a fired trigger but the end of the session or a
  // further accepted BLE SetConfig (start over; one that leaves no broker: cancel_onboarding).
  // ONBOARDING_OFF (default) disables it.
  // ble_timeout is checked first.
  void onboarding_timeout(uint32_t ms) { this->onboard_ms_ = ms; }
  uint32_t onboarding_timeout() const { return this->onboard_ms_; }
  // (1): only while ON (BLE writes need a running stack); a further one starts over.
  void note_onboarding_config() {
    if (this->state_ == BleState::ON)
      this->onboard_phase_ = 1;
  }
  bool onboarding_config() const { return this->onboard_phase_ != 0; }
  // An accepted MQTT.SetConfig over BLE that leaves no broker stored: the onboarding is over
  // without a cloud, a pending fallback or a fired trigger is dropped (Task 10 review NB1).
  void cancel_onboarding() { this->end_onboarding_(); }
  // (2): fed by the proxy before every tick(). Down after (1), then up -> phase 3 (stamped by tick()).
  void cloud_connected(bool c) {
    if (this->onboard_phase_ == 1 && !c)
      this->onboard_phase_ = 2;
    else if (this->onboard_phase_ == 2 && c)
      this->onboard_phase_ = 3;
  }
  bool onboarding_cloud() const { return this->onboard_phase_ >= 3; }
  // T1: accepted Script.Start via MQTT; counts once the old session was seen down after (1)
  // (phase 2-4: it can only come from the new session). Returns true if this call took the
  // trigger and the auto-off can act (on_demand, not ONBOARDING_OFF): the proxy's log label.
  bool note_script_start() {
    if (this->onboard_phase_ < 2 || this->onboard_phase_ > 4)
      return false;
    this->onboard_phase_ = 5;
    return this->on_demand_ && this->onboard_ms_ != ONBOARDING_OFF;
  }

  // Once per loop. active: esp32_ble is_active(); clients: connected BLE
  // clients (0 while the stack is off).
  // largest_block: heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), read by the
  // caller only while enable_due() (UINT32_MAX = not read / unguarded).
  BleCmd tick(uint32_t now, bool active, uint8_t clients, uint32_t largest_block = UINT32_MAX) {
    if (this->restart_pending_)
      return BleCmd::NONE;  // PLAN_B4 Task 5b: committed, the device restarts
    switch (this->state_) {
      case BleState::OFF:
        if (active) {  // brought up by someone else (or still up from boot): adopt it
          this->state_ = BleState::ON;
          this->wanted_ = true;
          this->idle_since_ = now;
          this->refused_ = false;
          this->boot_try_ = false;
          this->stack_used_ = true;
          this->note_clients_(now, clients);  // Task 5e
          return BleCmd::NONE;
        }
        if (this->wanted_) {
          if (this->stack_used_ || (this->boot_only_ && this->requested_ && !this->boot_try_) ||
              largest_block < ENABLE_MIN_BLOCK) {
            if (this->restart_ok_ && this->requested_ && !this->boot_try_) {
              // PLAN_B4 Task 5b/5c/5d: a restart gives a fresh heap (~100 KB largest block);
              // the caller sets the boot flag and restarts. wanted stays true. Task 5c: a
              // re-enable after the stack ran in this boot always gets here: a Bluedroid
              // re-init on a used heap can crash in its own failure path
              // (BTU_StartUp -> BTU_ShutDown), whatever the block size. Task 5d: with
              // boot_only every runtime switch-on (request(true) outside a flagged boot)
              // gets here too, whatever the block size.
              this->restart_pending_ = true;
              return BleCmd::RESTART;
            }
            // Loop protection (Task 5b): a boot enable (always mode, or the enable after
            // a restart for memory) refused -> a fresh heap is not enough either, so no
            // RESTART for the rest of this boot.
            if (!this->requested_ || this->boot_try_)
              this->restart_ok_ = false;
            this->boot_try_ = false;
            // Do not start Bluedroid on a used or fragmented heap, or at runtime with
            // boot_only (it asserts when its host init fails). Latched off: no retry loop;
            // the next request() decides again (RESTART if a restart is still allowed).
            this->wanted_ = false;
            this->refused_ = true;
            return BleCmd::REFUSE;
          }
          this->refused_ = false;
          this->boot_try_ = false;
          this->state_ = BleState::STARTING;
          this->start_at_ = now;
          this->stack_used_ = true;
          return BleCmd::ENABLE;
        }
        return BleCmd::NONE;
      case BleState::STARTING:
        if (active) {
          this->state_ = BleState::ON;
          this->idle_since_ = now;
          this->note_clients_(now, clients);  // Task 5e
          return BleCmd::NONE;
        }
        if (!this->wanted_) {
          // Switched off before the stack came up: disable() cancels a still
          // queued enable, so the stack cannot come up later and be adopted.
          this->state_ = BleState::DISABLING;
          this->disable_at_ = now;
          return BleCmd::DISABLE;
        }
        if (now - this->start_at_ >= START_GRACE_MS) {
          // Our queued enable was cancelled (external ble.disable in the same
          // loop pass): adopt OFF, the switch follows. No command, no retry.
          this->state_ = BleState::OFF;
          this->wanted_ = false;
        }
        return BleCmd::NONE;
      case BleState::ON:
        if (!active) {  // disabled by someone else: adopt it
          this->state_ = BleState::OFF;
          this->wanted_ = false;
          this->end_onboarding_();  // Task 10
          return BleCmd::NONE;
        }
        if (clients > 0)
          this->idle_since_ = now;  // timer held while connected, restarts at the last disconnect
        this->note_clients_(now, clients);  // Task 5e
        if (this->wanted_ && this->on_demand_ && this->timeout_ms_ != 0 &&
            now - this->idle_since_ >= this->timeout_ms_) {
          this->wanted_ = false;
          this->auto_off_ = true;
        }
        // PLAN_B4 Task 10: onboarding auto-off (after the ble_timeout check: its reason wins a tie).
        if (this->wanted_ && this->on_demand_ && this->onboard_ms_ != ONBOARDING_OFF) {
          if (this->onboard_phase_ == 3) {  // cloud reached: fallback timer starts
            this->onboard_phase_ = 4;
            this->onboard_since_ = now;
          }
          if (this->onboard_phase_ == 4 && now - this->onboard_since_ >= ONBOARDING_FALLBACK_MS) {
            this->onboard_phase_ = 7;  // T2
            this->onboard_since_ = now;
          }
          if (this->onboard_phase_ == 5) {  // T1
            this->onboard_phase_ = 6;
            this->onboard_since_ = now;
          }
          if ((this->onboard_phase_ == 6 || this->onboard_phase_ == 7) && now - this->onboard_since_ >= this->onboard_ms_) {
            this->wanted_ = false;
            this->onboard_off_ = static_cast<uint8_t>(this->onboard_phase_ == 6 ? OnboardOff::SCRIPT : OnboardOff::FALLBACK);
          }
        }
        if (!this->wanted_) {
          if (this->restart_off_ && clients > 0) {
            // PLAN_B4 Task 5e: disabling the stack with a connection open hangs it (task WDT):
            // the caller sets the "BLE off" boot flag and restarts. State stays ON.
            this->restart_pending_ = true;
            return BleCmd::RESTART_OFF;
          }
          this->end_onboarding_();  // Task 10: the BLE session ends
          this->state_ = BleState::STOPPING;
          this->stop_start_ = now;
          return BleCmd::BEGIN_STOP;
        }
        return BleCmd::NONE;
      case BleState::STOPPING:
        if (!active) {
          this->state_ = BleState::OFF;
          return BleCmd::NONE;
        }
        this->note_clients_(now, clients);  // Task 5e
        if (this->restart_off_) {
          // PLAN_B4 Task 5e: never DISABLE with a client (one that connected during the stop
          // grace -> RESTART_OFF after the grace), and never within DISCONNECT_SETTLE_MS of
          // the last seen client (the ACL may still be up: stay STOPPING, advertising is released).
          // This applies to a manual stop and to the ble_timeout auto-off alike: an auto-off
          // restarts only if a connection completes during its stop grace (rare).
          if (clients > 0 && now - this->stop_start_ >= STOP_GRACE_MS) {
            this->restart_pending_ = true;
            return BleCmd::RESTART_OFF;
          }
          if (clients == 0 && (!this->seen_client_ || now - this->last_client_at_ >= DISCONNECT_SETTLE_MS)) {
            this->state_ = BleState::DISABLING;
            this->disable_at_ = now;
            return BleCmd::DISABLE;
          }
          return BleCmd::NONE;
        }
        if (clients == 0 || now - this->stop_start_ >= STOP_GRACE_MS) {
          this->state_ = BleState::DISABLING;
          this->disable_at_ = now;
          return BleCmd::DISABLE;
        }
        return BleCmd::NONE;
      case BleState::DISABLING:
        if (!active) {
          this->state_ = BleState::OFF;
        } else if (now - this->disable_at_ >= STOP_GRACE_MS) {
          // disable() makes is_active() false at once, so a stack still active
          // after the grace was re-enabled by someone else (external ble.enable
          // in the same loop pass cancelled our disable): adopt ON.
          this->state_ = BleState::ON;
          this->wanted_ = true;
          this->idle_since_ = now;
          this->stack_used_ = true;
          this->note_clients_(now, clients);  // Task 5e
        }
        return BleCmd::NONE;
    }
    return BleCmd::NONE;
  }

  BleState state() const { return this->state_; }
  bool wanted() const { return this->wanted_; }
  // True after a refused ENABLE until the next request() or an adopted stack.
  bool refused() const { return this->refused_; }
  // The next tick() would ENABLE (or REFUSE): only then the caller reads the heap.
  bool enable_due(bool active) const {
    return this->state_ == BleState::OFF && !active && this->wanted_ && !this->restart_pending_;
  }
  // PLAN_B4 Task 5b: RESTART still possible in this boot (allow_restart and no loop protection).
  bool restart_allowed() const { return this->restart_ok_; }
  // PLAN_B4 Task 5b: RESTART was returned; every later tick() is NONE, request() is ignored.
  bool restart_pending() const { return this->restart_pending_; }
  // PLAN_B4 Task 5c: the BLE stack ran (or an ENABLE was issued) in this boot; a later enable restarts.
  bool stack_used() const { return this->stack_used_; }
  // True once after an auto-off was decided (for the log line); reading clears it.
  bool take_auto_off() {
    bool v = this->auto_off_;
    this->auto_off_ = false;
    return v;
  }
  // PLAN_B4 Task 10: reason once after the onboarding auto-off was decided (for the log line); reading clears it.
  OnboardOff take_onboarding_off() {
    const auto v = static_cast<OnboardOff>(this->onboard_off_);
    this->onboard_off_ = 0;
    return v;
  }
  bool onboarding_off_pending() const { return this->onboard_off_ != 0; }  // PLAN_B4 Task 10
  // Milliseconds until auto-off; 0 if none is pending (not ON, always mode,
  // timeout 0). While a client is connected it stays at the full timeout.
  // Task 10: the smaller of the ble_timeout and the onboarding remainder (while waiting for T1/T2: the T2 bound).
  uint32_t remaining_ms(uint32_t now) const {
    if (this->state_ != BleState::ON || !this->on_demand_ || !this->wanted_)
      return 0;
    uint32_t r = 0;
    bool any = false;
    if (this->timeout_ms_ != 0) {
      const uint32_t idle = now - this->idle_since_;
      r = idle >= this->timeout_ms_ ? 0 : this->timeout_ms_ - idle;
      any = true;
    }
    const uint8_t ph = this->onboard_phase_;
    if (this->onboard_ms_ != ONBOARDING_OFF && (ph == 4 || ph == 6 || ph == 7)) {  // PLAN_B4 Task 10
      const uint32_t total = (ph == 4 ? ONBOARDING_FALLBACK_MS : 0) + this->onboard_ms_;
      const uint32_t el = now - this->onboard_since_;
      const uint32_t o = el >= total ? 0 : total - el;
      r = (!any || o < r) ? o : r;
    }
    return r;
  }

  static const char *state_str(BleState s) {
    switch (s) {
      case BleState::OFF:
        return "off";
      case BleState::STARTING:
        return "starting";
      case BleState::ON:
        return "on";
      case BleState::STOPPING:
      case BleState::DISABLING:
        return "stopping";
    }
    return "off";
  }

 protected:
  // PLAN_B4 Task 5e: remember when a client was last seen (start of the disconnect settle window).
  void note_clients_(uint32_t now, uint8_t clients) {
    if (clients > 0) {
      this->last_client_at_ = now;
      this->seen_client_ = true;
    }
  }
  // PLAN_B4 Task 10: the BLE session ends (stack leaves ON).
  void end_onboarding_() { this->onboard_phase_ = 0; }

  BleState state_{BleState::OFF};
  bool on_demand_{false};
  bool wanted_{true};
  bool auto_off_{false};
  bool refused_{false};
  bool restart_ok_{false};       // Task 5b: allow_restart(); cleared by the loop protection
  bool requested_{false};        // Task 5b: wanted_ comes from request(true)
  bool boot_try_{false};         // Task 5b: first enable decision after boot_with_ble()
  bool restart_pending_{false};  // Task 5b: RESTART returned
  bool stack_used_{false};       // Task 5c: the BLE stack ran (or was started) in this boot
  bool boot_only_{false};        // Task 5d: every runtime switch-on restarts (BLE starts only at boot)
  bool restart_off_{false};      // Task 5e: a switch-off with a connected client restarts (RESTART_OFF)
  bool seen_client_{false};      // Task 5e: a client was seen in this boot (last_client_at_ valid)
  uint8_t onboard_phase_{0};  // Task 10: 0 none .. 7, see the phase list in the plan / note_script_start()
  uint8_t onboard_off_{0};    // Task 10: OnboardOff of a decided onboarding auto-off (take_onboarding_off)
  uint32_t timeout_ms_{0};
  uint32_t idle_since_{0};
  uint32_t stop_start_{0};
  uint32_t start_at_{0};    // tick of our last ENABLE
  uint32_t disable_at_{0};  // tick of our last DISABLE
  uint32_t onboard_ms_{ONBOARDING_OFF};  // Task 10: delay after the trigger; ONBOARDING_OFF = disabled
  uint32_t onboard_since_{0};            // Task 10: tick of the edge (phase 4) or of the trigger (6/7)
  uint32_t last_client_at_{0};  // Task 5e: tick a client was last seen (ON / STOPPING / transitions to ON)
};

// PLAN_B4 Task 5b (Human decisions 2026-12-08): onboarding needs only BLE + MQTT, so
// the virtual meter sends no periodic em data while the BLE stack is in use. Only in
// ble_mode on_demand: with `always` BLE never goes off and em data would never flow.
// state: BleDemand::state(); active: esp32_ble is_active() (also covers a stack that
// an external ble.enable brought up before the next tick adopts it); wanted:
// BleDemand::wanted() (a switch-on still waiting for its enabling tick, or a pending
// restart for memory, is already quiet; a refused switch-on clears it).
inline bool ble_quiets_em(bool on_demand, BleState state, bool active, bool wanted) {
  return on_demand && (state != BleState::OFF || active || wanted);
}

}  // namespace esphome::ef_pro3em_proxy
