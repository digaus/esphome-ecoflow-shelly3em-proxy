#pragma once
// ESP MQTT client of the virtual meter (PLAN_B4): connects to the broker from
// the persisted MQTT.SetConfig config (EcoFlow cloud, mqtt-e.ecoflow.com:8893),
// answers RPC received on <prefix>/rpc through EfPro3emProxy::dispatch_sync(),
// and publishes the notifications a real meter sends.
//
// Threads:
//   main loop  : all state, payload building, RPC dispatch (owns everything below
//                except the "tx task" / "mqtt task" members).
//   tx task    : the ONLY caller of esp-mqtt APIs (init/start/destroy/reconnect/
//                subscribe/publish). esp-mqtt holds its API lock during the whole
//                TCP+TLS connect (mqtt_client.c esp_mqtt_task, MQTT_STATE_INIT), so
//                an esp-mqtt call from the main loop could stall BLE/LAN for seconds.
//   mqtt task or tx task : mqtt_event_() runs in esp-mqtt's own task, or in the tx
//                task when an esp-mqtt call there dispatches synchronously
//                (esp_mqtt_client_publish -> esp_mqtt_abort_connection ->
//                MQTT_EVENT_DISCONNECTED, mqtt_client.c:2236-2240, :850-862). It only
//                updates the cross-task atomics and copies messages / error details
//                into rx_q_.
// Connection state never depends on rx_q_ delivery: CONNECTED / DISCONNECTED and a
// failed client init are counted in atomics per client generation and reconciled
// by loop() (reconcile_()). A full rx_q_ can only lose inbound messages or the text
// of an error, never a state change.
#include "esphome/core/defines.h"

#ifdef USE_EF_METER_MQTT

#include "esphome/core/component.h"
#include "esphome/components/ef_pro3em_proxy/ef_pro3em_proxy.h"
#include "esphome/components/ef_pro3em_proxy/em_cadence.h"

#include "ef_pro3em_meter.h"
#include "minute_agg.h"
#include "mqtt_link.h"
#include "mqtt_proto.h"

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <mqtt_client.h>

#include <atomic>
#include <cstdint>
#include <string>

namespace esphome::ef_pro3em_meter {

class MqttClientLink : public Component, public MqttLink {
 public:
  void setup() override;
  void loop() override;
  void dump_config() override;
  // After the meter (DATA) and the proxy (AFTER_BLUETOOTH); no sockets in setup().
  float get_setup_priority() const override { return setup_priority::AFTER_WIFI; }

  // ---- codegen ----
  void set_meter(EfPro3emMeter *m) { this->meter_ = m; }
  void set_proxy(ef_pro3em_proxy::EfPro3emProxy *p) { this->proxy_ = p; }
  void set_allow_insecure_tls(bool v) { this->allow_insecure_ = v; }
  // em:0 minimum cadence (PLAN_B5; codegen: em_notify_interval 1-300 s, absent = 0 = off).
  void set_em_notify_interval(uint32_t ms) { this->em_min_cadence_ms_ = ms; }

  // ---- MqttLink ----
  // esp-mqtt's view, but false while WiFi is down (the TCP session is dead then even
  // if esp-mqtt has not noticed it yet).
  bool connected() const override { return this->connected_.load() && this->wifi_up_(); }
  void on_config_changed(const MqttConfig &cfg) override;

  // For a template text sensor: "disabled", "not armed", "invalid config (<reason>)",
  // "waiting for WiFi", "connecting", "connected", "retry in N s (<last error>)".
  std::string state_text() const;

 protected:
  enum class TxKind : uint8_t { APPLY, RECONNECT, SUBSCRIBE, PUBLISH };
  struct TxItem {
    TxKind kind{TxKind::PUBLISH};
    uint32_t gen{0};
    std::string topic, payload;  // APPLY: topic = will topic
    uint8_t qos{0};
    bool retain{false};
    ConnPlan plan;               // APPLY only
    std::string user, pass;      // APPLY only; pass is never logged
  };
  // Only messages and error details travel on rx_q_; state changes use the atomics below.
  enum class RxKind : uint8_t { REFUSED, TRANSPORT_ERROR, MESSAGE };
  struct RxItem {
    RxKind kind{RxKind::MESSAGE};
    uint32_t gen{0};
    // REFUSED: code = CONNACK rc. TRANSPORT_ERROR: code = esp_tls_last_esp_err,
    // code2 = socket errno, code3 = esp_tls_stack_err (mbedTLS), code4 = esp_tls_cert_verify_flags
    // (always 0 in this build: KEEP_PEER_CERTIFICATE is off; logged only, never relied on).
    int code{0}, code2{0}, code3{0}, code4{0};
    uint32_t bytes{0};  // MESSAGE: topic + payload bytes counted in rx_bytes_ (0 otherwise)
    std::string topic, payload;
  };

  // tx task
  static void tx_task_(void *arg);
  void tx_apply_(TxItem *it);
  // mqtt task (or tx task, see above)
  static void mqtt_event_(void *arg, esp_event_base_t base, int32_t event_id, void *event_data);
  // main loop
  bool post_tx_(TxItem *it);  // false (item deleted) if the queue is full
  // false if not queued (MQTT down, or tx queue full: item dropped); most callers ignore it
  bool publish_(const std::string &topic, std::string payload, uint8_t qos, bool retain);
  void post_subscribe_();
  void apply_now_(bool keep_failures);
  void reconcile_(uint32_t now);
  void on_connected_(uint32_t now);
  void on_disconnected_(uint32_t now);
  void on_message_(const std::string &topic, const std::string &payload);  // Task 8
  void notify_tick_(uint32_t now);                                         // Task 8
  void heartbeat_tick_(uint32_t now);                                      // Task 8
  void on_sample_();                                                       // Task 8
  void minute_tick_(uint32_t now);                                         // Task 8
  void close_minute_(int64_t minute_start, int64_t unix_ms);                // Task 8
  void em_tick_(uint32_t now);                                             // PLAN_B5: em:0 on change
  bool em_valid_() const;                                                  // em:0 sendable (not "no data")
  void publish_em_(uint32_t now, const EmOut &e, uint32_t fp);  // PLAN_B5
  void note_em_frame_(uint32_t now);  // PLAN_B5: per-minute em:0 statistics
  bool em_quiet_();  // Task 5b: proxy_->em_quiet() (false without a proxy)
  const std::string &device_info_();                                       // Task 8
  bool wifi_up_() const;
  std::string sta_ssid_() const;
  int64_t unix_ms_() const;  // -1 while the clock is not synced
  bool notify_enabled_() const { return this->up_ && this->cfg_.rpc_ntf; }

  EfPro3emMeter *meter_{nullptr};
  ef_pro3em_proxy::EfPro3emProxy *proxy_{nullptr};
  bool allow_insecure_{false};

  // ---- main loop state ----
  MqttConfig cfg_{};
  bool apply_pending_{false};
  uint32_t gen_{0};           // generation of the current client (stale rx events are ignored)
  ConnPlan plan_{};           // last applied plan (ok=false: no client)
  Topics topics_{};
  bool up_{false};            // session up as seen by the main loop
  bool wifi_was_up_{false};
  bool reapply_on_wifi_{false};   // WiFi was lost while a client existed: re-create it when WiFi returns
  bool sub_pending_{false};       // SUBSCRIBE <prefix>/rpc not yet queued (tx queue was full)
  uint32_t seen_conn_{0}, seen_disc_{0};  // conn_events_ / disc_events_ already handled (this generation)
  uint32_t failures_{0};
  uint32_t connected_at_{0};      // millis() of the last on_connected_ (D5 stable-session check)
  bool retry_armed_{false};
  bool reapply_on_retry_{false};  // session dropped or client init failed: re-APPLY instead of RECONNECT
  uint32_t retry_at_{0};
  std::string last_error_;
  uint32_t drop_log_at_{0};
  // notifications (em:0: Task 4, the rest: Task 8)
  // PLAN_B5: em:0 on change (EmCadence, also marked by NotifyFullStatus), min cadence 0 = off
  uint32_t em_min_cadence_ms_{0};
  ef_pro3em_proxy::EmCadence em_cadence_;
  // PLAN_B5: frames carrying em:0 (NotifyStatus em:0 + NotifyFullStatus) per 60 s, DEBUG log
  uint32_t em_stat_start_{0}, em_stat_n_{0}, em_stat_last_{0};
  uint32_t em_stat_min_gap_{UINT32_MAX}, em_stat_max_gap_{0};
  bool em_stat_has_last_{false};
  bool full_status_pending_{false};       // Task 5b: this session's NotifyFullStatus not sent yet
  ef_pro3em_proxy::HeapGuard heap_guard_;  // Task 5b: periodic MQTT notifications (em:0, full status, Task 8)
  int64_t minute_{-1};        // start (unix s) of the aggregation minute; -1 = clock not synced yet
  uint32_t window_t0_ms_{0};  // unsynced fallback: 60 s windows by millis()
  MinuteAggregator agg_;
  uint32_t hb_starts_seen_{0};
  bool hb_active_{false};
  uint32_t hb_last_ms_{0};
  uint32_t script_transitions_seen_{0};  // ScriptSlot::transitions already notified (script:1)
  std::string device_info_cache_;

  // ---- cross-task ----
  QueueHandle_t tx_q_{nullptr};  // TxItem *, main loop -> tx task
  QueueHandle_t rx_q_{nullptr};  // RxItem *, mqtt task -> main loop (messages, error details)
  TaskHandle_t tx_task_handle_{nullptr};
  std::atomic<uint32_t> client_gen_{0};  // generation the tx task has applied (store LAST in tx_apply_)
  // Per generation: reset by tx_apply_() before client_gen_ is stored; read by loop()
  // only while client_gen_ == gen_.
  std::atomic<bool> connected_{false};
  std::atomic<uint32_t> conn_events_{0};  // MQTT_EVENT_CONNECTED count
  std::atomic<uint32_t> disc_events_{0};  // MQTT_EVENT_DISCONNECTED count (also failed attempts)
  std::atomic<bool> init_failed_{false};  // client init/start failed (tx task)
  std::atomic<uint32_t> dropped_{0};      // tx queue full, publish failed, rx queue full / byte budget
  std::atomic<uint32_t> rx_bytes_{0};     // bytes of MESSAGE items in rx_q_ (mqtt task adds, loop() subtracts)
  std::atomic<uint32_t> mqtt_stack_hwm_{0};  // lowest stack high-water mark seen in esp-mqtt's task (bytes)

  // ---- tx task only ----
  esp_mqtt_client_handle_t client_{nullptr};
  ConnPlan active_{};
  std::string active_user_, active_pass_, active_will_;
  // ---- mqtt task only ----
  ChunkAssembler assembler_{MQTT_RX_MAX};
};

}  // namespace esphome::ef_pro3em_meter

#endif  // USE_EF_METER_MQTT
