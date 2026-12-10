#pragma once

// Ef Pro3EM Proxy -- ESPHome external component (ESP-IDF, Bluedroid).
//
// Impersonates an EcoFlowPro3EM toward the EcoFlow app over BLE and forwards
// Shelly mOS RPC to a REAL standard Shelly 3-phase energy meter (Pro3EM or
// 3EM Gen3) over HTTP on the LAN. Ported 1:1 from the proven NimBLE-Arduino
// sketch ef_pro3em_proxy.ino v2.1.
//
// Design (same as the sketch):
//   - The impersonated EcoFlow identity is DERIVED from the chosen meter's own
//     MAC: it appears as EcoFlowPro3EM-<MAC>, id ecoflowpro3em-<maclower>.
//   - Shelly.GetDeviceInfo is answered locally with a spoofed EFPEM identity.
//   - WiFi.SetConfig / WiFi.GetStatus are stubbed LOCALLY so the real meter's
//     network config is never touched (it stays on LAN). Shelly.CheckForUpdate
//     is answered locally with "no update" and Shelly.Update is rejected, so the
//     real meter's firmware is never touched either. Everything else (incl.
//     MQTT.SetConfig) is forwarded to the real meter and the response is
//     rewritten real-id -> ef-id, with "available_updates" blanked to {}.
//
// New vs. the sketch:
//   - The target meter is discovered via mDNS (_shelly._tcp, filtered to the
//     3-phase EM family) and chosen through a Home Assistant `select`.
//   - On selection the EF identity is re-derived and advertising restarts.

#include "esphome/core/component.h"
#include "esphome/core/helpers.h"
#include "esphome/core/preferences.h"

#ifdef USE_ESP32

#include "esphome/components/esp32_ble/ble.h"
#include "esphome/components/esp32_ble_server/ble_server.h"
#include "esphome/components/esp32_ble_server/ble_characteristic.h"

#ifdef USE_SELECT
#include "esphome/components/select/select.h"
#endif
#ifdef USE_SWITCH
#include "esphome/components/switch/switch.h"
#endif

#include <string>
#include <vector>
#include <map>
#include <span>
#include <cstdint>

// FreeRTOS: the HTTP forward to the real meter is blocking (connect + recv, up
// to ~4 s). Running it inline on the main loop stalls BLE (watchdog warnings and
// potential app-side RPC timeouts), so it runs in a dedicated worker task and
// the result is handed back to loop() through queues.
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>

// ESP-IDF mdns (async PTR query types; the component depends on `mdns`).
#include <mdns.h>

#include "rpc_types.h"
#include "ble_demand.h"
#include "heap_guard.h"
#include "em_cadence.h"
#ifndef USE_EF_RPC_BACKEND
#include "fast_discovery.h"  // PLAN_C1 (forward mode only)
#endif
#include "shelly_rpc_server.h"  // empty unless USE_EF_LAN_RPC (lan_mode: proxy)
#ifdef USE_EF_RPC_BACKEND
#include "rpc_backend.h"
#endif

namespace esphome::ef_pro3em_proxy {

// Shelly mOS BLE-RPC GATT UUIDs (same as the sketch / real Shelly firmware).
static constexpr const char *SVC_RPC = "5f6d4f53-5f52-5043-5f53-56435f49445f";
static constexpr const char *CH_DATA = "5f6d4f53-5f52-5043-5f64-6174615f5f5f";
static constexpr const char *CH_RXC = "5f6d4f53-5f52-5043-5f72-785f63746c5f";
static constexpr const char *CH_TXC = "5f6d4f53-5f52-5043-5f74-785f63746c5f";

struct DiscoveredMeter {
  std::string instance;  // mDNS instance label, e.g. "shellypro3em-a1b2c3d4e5f6"
  std::string ip;        // dotted IPv4
  std::string mac;       // 12 hex upper, derived from instance if TXT absent
  std::string app;       // GetDeviceInfo "app" if known (TXT), else ""
};

class EfPro3emProxy : public Component {
 public:
  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override;

  void set_rescan_interval(uint32_t ms) { this->rescan_interval_ = ms; }

  // LAN Shelly-RPC options (wired from Python in the LAN server task).
  void set_lan_mode(LanMode m) { this->lan_mode_ = m; }
  void set_notify_interval(uint32_t ms) { this->notify_interval_ = ms; }
  void set_rpc_port(uint16_t p) { this->rpc_port_ = p; }
  void set_web_port(uint16_t p) { this->web_port_ = p; }  // 0 = no web_server

  // Inbound queue (item type: InboundMsg *) for transports that run outside the
  // main loop (e.g. an httpd task). Consumed by drain_inbound_() on the loop.
  QueueHandle_t inbound_queue() const { return this->inbound_q_; }

  // EFPEM identity fields reported in GetDeviceInfo (captured from a real EFPEM).
  void set_ef_model(const std::string &v) { this->ef_model_ = v; }
  void set_ef_fw(const std::string &v) { this->ef_fw_ = v; }
  void set_ef_ver(const std::string &v) { this->ef_ver_ = v; }
  void set_ef_app(const std::string &v) { this->ef_app_ = v; }

#ifdef USE_EF_IDENTITY_PATCH
  // PLAN_C3: forward mode only. The rendered ef-identity-patch watcher script
  // (header line + JS), embedded by codegen; installed on the real meter after
  // an accepted EcoFlow MQTT.SetConfig over BLE.
  void set_identity_patch_script(const char *code) { this->identity_patch_code_ = code; }
#endif

#ifdef USE_SELECT
  void set_target_select(select::Select *sel) { this->target_select_ = sel; }
#endif

  // ---- BLE on demand (PLAN_B1b) ----
  void set_ble_mode(BleMode m) { this->ble_mode_ = m; }
  void set_ble_timeout(uint32_t ms) { this->ble_timeout_ = ms; }  // 0 = never
  // PLAN_B4 Task 10: on_demand + virtual meter with mqtt_client:. Delay after the onboarding trigger, or
  // disabled. Stored only in ble_demand_ (no proxy member: RAM); configure() leaves it alone.
  void set_ble_onboarding_timeout(uint32_t ms) { this->ble_demand_.onboarding_timeout(ms); }
  void disable_ble_onboarding_auto_off() { this->ble_demand_.onboarding_timeout(BleDemand::ONBOARDING_OFF); }
#ifdef USE_SWITCH
  void set_ble_switch(switch_::Switch *sw) { this->ble_switch_ = sw; }
#endif
  // Request the BLE stack on or off (switch, lambdas). Applied on the next loop().
  void request_ble(bool on);
  bool ble_wanted() const { return this->ble_demand_.wanted(); }
  // "off" / "starting" / "on" / "stopping"
  const char *ble_state() const { return BleDemand::state_str(this->ble_demand_.state()); }
  // Seconds until the next on_demand auto-off (ble_timeout or, Task 10, the onboarding off), 0 if none is pending.
  uint32_t ble_off_in_s() const;
  // True while a BLE switch-on stays refused (low heap at a boot enable, or no restart allowed in
  // this boot; PLAN_B4 Task 5a/5d).
  bool ble_refused() const { return this->ble_demand_.refused(); }
  // PLAN_B4 Task 5b: true while the virtual meter sends no periodic em data (BLE stack
  // in use in ble_mode on_demand, ble_quiets_em()). Main loop only. Non-const:
  // esp32_ble's is_active() is not const (esp32_ble/ble.h:107).
  bool em_quiet() {
    const bool active = esp32_ble::global_ble != nullptr && esp32_ble::global_ble->is_active();
    return ble_quiets_em(this->ble_mode_ == BleMode::ON_DEMAND, this->ble_demand_.state(), active,
                         this->ble_demand_.wanted());
  }
  // PLAN_B4 Task 5b: why this boot happened and what its BLE start did, readable once
  // WiFi / the API are up (boot-time log lines are not in the API log stream). Starts
  // with "reset <reason>; " (esp_reset_reason(): sw, panic, int_wdt, task_wdt, wdt,
  // brownout, poweron, ...), then "normal boot", or for a boot after a restart for memory
  // "restart boot: BLE on at T ms (free F B, block B B), up at U ms" / "restart boot:
  // refused at T ms (block B B), no further restart" / "restart boot: BLE adopted, up at
  // U ms" (no enable decision, e.g. ble_mode: always) / "restart boot: enable pending".
  // The gate YAML shows it as a 5 s template text sensor.
  std::string boot_ble_report() const;
  // heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL); also used by test lambdas.
  static uint32_t largest_internal_block();
  // esp32_ble GATTS events (dispatched on the main loop by esp32_ble): logs the
  // address of each central that connects / disconnects (PLAN_B4 Task 5a).
  void gatts_event_handler(esp_gatts_cb_event_t event, esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param);

  // Trigger an mDNS scan now (also called periodically).
  void rescan();
  // Choose a target by its mDNS instance label; re-derives identity + re-advertises.
  bool select_target(const std::string &instance);
  // Current target instance (empty if none chosen yet).
  const std::string &current_target() const { return this->target_instance_; }
#ifndef USE_EF_RPC_BACKEND
  // PLAN_C1 (test / maintenance, forward mode): overwrite the persisted last IP of the
  // saved target (must be a dotted IPv4) and write it to flash now; probed at the next boot.
  void set_saved_target_ip(const std::string &ip);
  // PLAN_C2: sta_ip reported by WiFi.GetStatus (lan_mode direct: the real meter's IP).
  std::string wifi_status_ip() const;
#endif

  // Separate fields for the web UI (one combined line gets too wide).
  std::string status_string() const;                           // one-liner (kept for convenience)
  std::string status_short() const;                            // "Advertising" / "Searching" / "Idle"
  const std::string &advertised_name() const { return this->ef_name_; }   // EcoFlowPro3EM-<MAC> or ""
  const std::string &backend_ip() const { return this->target_ip_; }      // real meter IP or ""
  // Number of discovered 3EM meters.
  size_t meter_count() const { return this->meters_.size(); }
  // Real meter's MQTT state from the periodic MQTT.GetStatus poll (observation only):
  // "connected" / "disconnected" / "unknown".
  const std::string &meter_mqtt_status() const { return this->meter_mqtt_; }
#ifdef USE_EF_RPC_BACKEND
  // Virtual-meter backend, set by the ef_pro3em_meter codegen before setup().
  void set_backend(RpcBackend *b) { this->backend_ = b; }
  const std::string &ef_id() const { return this->ef_id_; }    // "ecoflowpro3em-<maclower>"
  const std::string &ef_mac() const { return this->ef_mac_; }  // 12 upper hex
  std::string own_ip() const { return this->own_ip_(); }
  // Complete Shelly response envelope for one request frame, built synchronously
  // (no BLE / FreeRTOS calls, no forwarding). Valid only while a backend is set;
  // covers the backend methods, the four base methods (case-insensitive) and 404.
  // Used by dispatch_() in virtual mode and by PLAN_B4's MQTT RPC path (then
  // inject_dst() + publish).
  // PRECONDITION: MUST be called from the main loop task only (not thread-safe:
  // reads ef_id_ / ef_dev_info_ and backend state without locking). Callers in
  // other tasks (e.g. an esp-mqtt event handler) must hand the frame to loop()
  // first (queue) and call this there.
  std::string dispatch_sync(const std::string &req_json);
  // PLAN_B4 Task 10: an accepted Script.Start arrived via MQTT (MqttClientLink::on_message_, main loop).
  void note_cloud_script_start();
#endif

 protected:
  // ---- BLE GATT framing (central -> us) ----
  void on_txc_write_(std::span<const uint8_t> data);
  void on_data_write_(std::span<const uint8_t> data);
  void on_data_read_();
  // Transport-agnostic RPC dispatcher (main loop only). Answers locally or
  // forwards; every response goes back to `origin` via route_response_().
  void dispatch_(const std::string &req_json, RpcOrigin origin);
  // Send a finished response frame back over the transport it came from.
  void route_response_(const RpcOrigin &origin, std::string resp);
  // Drain InboundMsg items posted by non-main-loop transports.
  void drain_inbound_();
  // First assigned IP of this node, "" if none.
  std::string own_ip_() const;
  // Load a finished RPC response into tx_buf_ and notify rx_ctl with its length
  // (the central then reads ch_data_ in chunks). Called on the main loop for both
  // the synchronous local answers and the async forwarded ones.
  void deliver_response_(const std::string &resp);
  // Worker-task plumbing for the non-blocking HTTP forward.
  void start_forward_worker_();
  static void forward_task_(void *arg);
  void poll_forward_results_();

  // ---- identity ----
  void derive_ef_identity_(const std::string &mac_upper);
  void apply_advertising_();  // set_name + manufacturer_data + refresh (deferred while BLE is not ready)
  void release_advertising_();  // drop our advertising reference if we hold one

  // ---- BLE on demand / stack lifecycle (PLAN_B1b) ----
  void ble_demand_tick_();      // switch + auto-off -> esp32_ble enable()/disable()
  void log_onboarding_off_();   // PLAN_B4 Task 10
  void publish_ble_state_();    // switch state <- ble_demand_.wanted()
  void on_ble_up_();            // stack (re)started and server running
  void on_ble_down_();          // stack stopped (by us or by anyone else)
  void discovery_tick_();       // forward mode: mDNS discovery, runs with BLE on or off
  BleDemand ble_demand_;
  BleMode ble_mode_{BleMode::ALWAYS};
  uint32_t ble_timeout_{600000};
  bool ble_up_{false};          // server running and on_ble_up_() done for this bring-up
  uint32_t ble_up_count_{0};    // bring-ups so far (0 = first one at boot)
  bool adv_pending_{false};     // apply_advertising_() once our service runs
  bool ble_fail_logged_{false};
  bool ble_pub_valid_{false};
  bool ble_pub_state_{false};
  bool ble_restart_boot_{false};  // PLAN_B4 Task 5b: this boot followed a restart for memory
  bool ble_off_boot_{false};      // PLAN_B4 Task 5e: this boot followed a restart to switch BLE off
  uint8_t boot_ble_result_{0};    // PLAN_B4 Task 5b: flagged boot: 0 = no decision yet, 1 = ENABLE, 2 = REFUSE
  uint32_t boot_ble_at_ms_{0};    // millis() of that decision
  uint32_t boot_ble_free_{0};     // heap free at that decision
  uint32_t boot_ble_block_{0};    // largest free block at that decision
  uint32_t boot_ble_up_ms_{0};    // millis() of the first BLE up in a flagged boot (0 = not yet)
#ifdef USE_SWITCH
  switch_::Switch *ble_switch_{nullptr};
#endif

  // ---- WiFi/BLE coexistence guard ----
  // WiFi and BLE share the ESP32 radio; an active BLE connection can keep WiFi
  // from reconnecting. Once WiFi has been down >= WIFI_DOWN_BLE_PAUSE_MS (after a
  // first connection), release our advertising reference and close all BLE
  // clients; re-claim advertising when WiFi is back.
  void wifi_ble_guard_();
  bool wifi_seen_up_{false};       // guard arms after the first WiFi connection
  bool wifi_down_{false};          // WiFi currently observed down
  uint32_t wifi_down_start_{0};    // when it went down (wrap-safe elapsed compare)
  bool ble_paused_{false};         // advertising released + clients closed
  uint32_t ble_close_last_{0};     // last client-close pass while paused (wrap-safe elapsed compare)
  uint8_t close_ble_clients_();    // request close of all current clients; returns how many

  // ---- forwarding / stubs ----
#ifdef USE_EF_RPC_BACKEND
  std::string forward_http_(const std::string &req_json, const std::string &ip);
#else
  // connect_timeout_ms > 0 (PLAN_C1 identity probe): non-blocking connect bounded by it;
  // 0 = the blocking connect every other forward uses (unchanged).
  std::string forward_http_(const std::string &req_json, const std::string &ip, uint32_t connect_timeout_ms = 0);
#endif
  // Worker/inline context (never the main loop's BLE path directly): upload the
  // EcoFlow CA bundle to the meter at `ip` and return `req` with ssl_ca rewritten
  // to "user_ca.pem", or to "*" if the upload failed. Returns `req` unchanged if
  // the rewrite is impossible (should not happen for frames that matched).
  std::string install_ecoflow_ca_(const std::string &req, const std::string &ip);
  std::string local_envelope_(const std::string &id_tok, const std::string &result_json);
  // real_ip: the meter IP the response came from (quoted occurrences are replaced
  // by our own IP in proxy mode).
  void rewrite_real_to_ef_(std::string &s, const std::string &real_ip);

  // ---- mDNS ----
  bool mdns_start_scan_();                                 // start an async PTR query (non-blocking); false if not started
  void mdns_poll_scan_();                                  // collect results when finished (timeout 0)
  void process_mdns_results_(mdns_result_t *results);      // filter/store meters, publish options, auto-select
  // Persist the chosen target instance to flash so a reboot keeps the same meter
  // (and therefore the same EcoFlow identity the user onboarded).
  void save_target_pref_(const std::string &instance);
#ifdef USE_SELECT
  void publish_select_options_();
#endif
#ifndef USE_EF_RPC_BACKEND
  // ---- PLAN_C1: fast reconnect to the saved / selected target (forward mode) ----
  void fast_tick_();                                                      // start an attempt, poll its mDNS query
  void start_probe_();                                                    // Shelly.GetDeviceInfo at saved_ip_ (worker)
  void on_probe_result_(const std::string &resp, const std::string &ip);  // raw body, not rewritten
  void start_fast_query_(FastStep step);                                  // SRV (fast_target_) or A (fast_host_)
  void poll_fast_query_();
  // A meter was found by the probe or a targeted query: record it; select it if it is
  // the saved target and nothing is selected; confirm / move the selected target.
  void adopt_found_(const std::string &instance, const std::string &ip, const std::string &app);
  // ---- PLAN_C1: target IP persistence (forward mode; not compiled into meter builds) ----
  void update_target_ip_(const std::string &ip);  // the selected target answers at another IP
  // Persist the last good IP of the selected target (separate preference, so the
  // existing target preference keeps its size and survives the update).
  void save_target_ip_pref_(const std::string &instance, const std::string &ip);
#endif

#ifdef USE_EF_IDENTITY_PATCH
  // ---- PLAN_C3: install the EcoFlow identity-patch watcher after onboarding ----
  void schedule_identity_patch_();  // arm the 10 s install timer (D5)
  void start_identity_patch_();     // enqueue the INTERNAL IDENTITY_PATCH job (D5 gates)
  // Result log line; `ip` is the job's immutable target snapshot, not idpatch_ip_ (NB1b).
  void on_identity_patch_result_(const std::string &resp, const std::string &ip);
#endif

  esp32_ble_server::BLEServer *server_{nullptr};
  esp32_ble_server::BLECharacteristic *ch_data_{nullptr};
  esp32_ble_server::BLECharacteristic *ch_rxc_{nullptr};
  esp32_ble_server::BLECharacteristic *ch_txc_{nullptr};
  esp32_ble_server::BLEService *svc_{nullptr};  // our Shelly-RPC service (created once, re-started on re-enable)
  bool service_created_{false};
  // We request advertising ourselves exactly once: the esp32_ble_server only
  // auto-starts advertising when a YAML service (or manufacturer_data) asks for
  // it. Ours is a runtime service, so advertising_ref_count_ stays 0 and every
  // refresh would STOP advertising. advertising_start() bumps the ref count.
  bool advertising_started_{false};

#ifdef USE_SELECT
  select::Select *target_select_{nullptr};
#endif

  // EFPEM identity config
  std::string ef_model_;
  std::string ef_fw_;
  std::string ef_ver_;
  std::string ef_app_;

  // Derived EcoFlow identity (for the currently selected target)
  std::string ef_mac_;       // A1B2C3D4E5F6 (upper)
  std::string ef_name_;      // "EcoFlowPro3EM-<MAC>" -- STATIC storage for set_name()
  std::string ef_id_;        // "ecoflowpro3em-<maclower>"
  std::string ef_dev_info_;  // GetDeviceInfo result JSON
  uint8_t mac_le_[6]{};      // MAC little-endian for manufacturer data

  // Selected real backend
  std::string target_instance_;
  std::string target_ip_;
  std::string real_id_;         // "shelly...-<maclower>" (for rewrite)
  std::string real_mac_upper_;
  std::string real_mac_lower_;

  // RPC framing state
  uint32_t req_expected_{0};
  std::string req_buf_;
  std::string tx_buf_;
  size_t tx_off_{0};
  size_t read_chunk_{20};  // inferred from observed write chunk size (>= 20)

  // Async HTTP-forward worker: req queue (main loop -> worker) + result queue
  // (worker -> main loop). Jobs/results are heap-allocated and passed by pointer.
  QueueHandle_t fwd_req_q_{nullptr};
  QueueHandle_t fwd_resp_q_{nullptr};
  TaskHandle_t fwd_task_{nullptr};

  // Transport routing / LAN RPC config
  LanMode lan_mode_{LanMode::DIRECT};
  uint32_t notify_interval_{1000};  // forward: NotifyStatus poll period; virtual (PLAN_B5): WS NotifyStatus minimum cadence, 0 = off
  uint16_t rpc_port_{80};
  uint16_t web_port_{0};
  QueueHandle_t inbound_q_{nullptr};
  std::map<int, std::string> ws_clients_;  // fd -> client src ("" until known)
#ifdef USE_EF_LAN_RPC
  // LAN Shelly-RPC server (proxy mode). Started lazily from loop(), never in setup().
  ShellyRpcServer rpc_server_;
  bool rpc_server_started_{false};
  uint32_t rpc_server_retry_at_{0};
  // NotifyStatus to subscribed WS clients: one internal Shelly.GetStatus poll in
  // flight at most, every notify_interval_, 5 s back-off after a failed poll.
  void notify_tick_();
  void on_internal_result_(const std::string &resp);
  uint32_t last_notify_{0};
  bool notify_pending_{false};
  bool notify_backoff_{false};         // a failed poll is backing off
  uint32_t notify_backoff_start_{0};   // when it started (wrap-safe elapsed compare)
#ifdef USE_EF_RPC_BACKEND
  void virtual_notify_tick_();  // NotifyStatus from the backend's own Shelly.GetStatus
  HeapGuard notify_heap_guard_;  // PLAN_B4 Task 5b: skips the virtual NotifyStatus on a low heap
  EmCadence ws_em_cadence_;  // PLAN_B5: change-driven virtual WS NotifyStatus
#endif
#endif

  // Real meter's MQTT state (both lan_modes): one internal MQTT.GetStatus poll in
  // flight at most, every 60 s, held off for 10 s after a forwarded Shelly.Reboot.
  void mqtt_status_tick_();
  void on_mqtt_status_result_(const std::string &resp);
  std::string meter_mqtt_{"unknown"};
  uint32_t last_mqtt_poll_{0};
  bool mqtt_poll_pending_{false};
  bool mqtt_poll_now_{true};
  bool mqtt_poll_hold_{false};         // no poll right after a forwarded Shelly.Reboot
  uint32_t mqtt_poll_hold_start_{0};  // start of that hold-off (elapsed-time compare, wrap-safe)

  // WiFi stub state
  std::string fake_ssid_;

  // Discovery
  std::map<std::string, DiscoveredMeter> meters_;  // keyed by instance label
  uint32_t rescan_interval_{30000};
  uint32_t last_scan_{0};
  mdns_search_once_t *mdns_search_{nullptr};  // in-flight async query, nullptr if none
  bool scan_now_{true};                       // start a scan on the next loop (boot / rescan())
  bool mdns_start_failed_{false};             // last mdns_query_async_new failed -> back off

  // Persisted target selection (survives reboot). saved_target_ is the instance
  // label last chosen; on boot we wait for it to be rediscovered and reselect it
  // instead of grabbing whichever meter happens to be found first.
  ESPPreferenceObject target_pref_;
  std::string saved_target_;
#ifndef USE_EF_RPC_BACKEND
  // PLAN_C1: last good IPv4 of saved_target_ ("" = unknown) and the browse cap.
  ESPPreferenceObject target_addr_pref_;
  std::string saved_ip_;
  uint32_t browse_cap_{0};  // max_results of the running / last browse
  FastDiscovery fast_;
  mdns_search_once_t *fast_search_{nullptr};  // in-flight SRV / A query, nullptr if none
  std::string fast_host_;                     // SRV target host for the A query
  std::string fast_target_;                   // instance the running attempt looks for
  bool target_lost_{false};     // a forward to target_ip_ got no (or a foreign) answer
  bool target_suspect_{false};  // target_ip_ answered as another device: forward nothing
#endif
#ifdef USE_EF_IDENTITY_PATCH
  // PLAN_C3: identity-patch watcher install state (forward builds, option on).
  const char *identity_patch_code_{nullptr};  // embedded rendered script, or nullptr
  std::string idpatch_ip_;                     // target_ip_ snapshot at schedule time
  uint8_t idpatch_retries_{0};                 // one re-arm when the worker queue is full (D5)
#endif
#ifdef USE_EF_RPC_BACKEND
  RpcBackend *backend_{nullptr};
  bool em_quiet_logged_{false};  // PLAN_B4 Task 5b: last logged em_quiet() state
#endif
};

#ifdef USE_SELECT
// Select that lets the user pick which discovered meter to proxy.
class EfTargetSelect : public select::Select, public Component {
 public:
  void set_parent(EfPro3emProxy *parent) { this->parent_ = parent; }
  void dump_config() override;

 protected:
  void control(const std::string &value) override;
  EfPro3emProxy *parent_{nullptr};
};
#endif

#ifdef USE_SWITCH
// Switch that turns the BLE stack on/off through the proxy (see request_ble()).
class EfBleSwitch : public switch_::Switch, public Component {
 public:
  void set_parent(EfPro3emProxy *parent) { this->parent_ = parent; }
  void dump_config() override;

 protected:
  void write_state(bool state) override;
  EfPro3emProxy *parent_{nullptr};
};
#endif

}  // namespace esphome::ef_pro3em_proxy

#endif  // USE_ESP32
