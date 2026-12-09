#include "mqtt_client_link.h"

#ifdef USE_EF_METER_MQTT

#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#ifdef USE_WIFI
#include "esphome/components/wifi/wifi_component.h"
#endif
#include "../ef_pro3em_proxy/ecoflow_ca.h"
#include "../ef_pro3em_proxy/rpc_util.h"

#include <cstring>
#include <sys/time.h>

namespace esphome::ef_pro3em_meter {

ESPHOME_LOG_TAG(TAG, "ef_pro3em_meter.mqtt");

static constexpr UBaseType_t TX_QUEUE_LEN = 8;
static constexpr UBaseType_t RX_QUEUE_LEN = 8;
static constexpr UBaseType_t RX_RESERVED = 2;     // rx_q_ slots kept free for error events (messages dropped first)
static constexpr uint32_t TX_TASK_STACK = 4096;
static constexpr int MQTT_BUFFER_SIZE = 2048;     // in + out buffer each; larger messages arrive in chunks
static constexpr int MQTT_TASK_STACK = 6144;      // esp-mqtt default (mqtt_config.h MQTT_TASK_STACK)
static constexpr uint64_t MQTT_OUTBOX_LIMIT = 4096;
// QoS 1 re-send of an un-acked publish inside a session: well above the em:0 minimum
// gap (1 s, PLAN_B5), so a slow PUBACK (> 1 s, esp-mqtt default) does not double em:0 frames.
static constexpr int MQTT_RETRANSMIT_TIMEOUT_MS = 10000;
// With auto-reconnect off this only sets how long esp-mqtt's task sleeps per turn in
// WAIT_RECONNECT (half of it, mqtt_client.c:1829-1831). esp_mqtt_client_destroy waits
// for that sleep to end, so it bounds how long a re-APPLY after a drop blocks the tx
// task (default 10 s -> up to 5 s; here up to 0.5 s).
static constexpr int MQTT_RECONNECT_POLL_MS = 1000;
// Inbound messages queued in rx_q_ (topic + payload bytes), on top of the one the
// assembler is building: messages over the budget are dropped (counted in dropped_).
// >= one maximal message, so a single message always fits an empty queue.
static constexpr uint32_t RX_BYTE_BUDGET = 12 * 1024;
static_assert(RX_BYTE_BUDGET >= MQTT_RX_MAX + 1024, "one maximal message + topic must fit the rx budget");
static constexpr uint32_t DROP_LOG_INTERVAL_MS = 60000;
static constexpr time_t MIN_VALID_UNIXTIME = 1704067200;  // same rule as the meter (2024-01-01)

// ===========================================================================
// lifecycle (main loop)
// ===========================================================================
void MqttClientLink::setup() {
  this->tx_q_ = xQueueCreate(TX_QUEUE_LEN, sizeof(TxItem *));
  this->rx_q_ = xQueueCreate(RX_QUEUE_LEN, sizeof(RxItem *));
  if (this->tx_q_ == nullptr || this->rx_q_ == nullptr ||
      xTaskCreate(&MqttClientLink::tx_task_, "ef_mqtt_tx", TX_TASK_STACK, this, 5, &this->tx_task_handle_) != pdPASS) {
    ESP_LOGE(TAG, "MQTT link: queue/task allocation failed; MQTT disabled");
    this->mark_failed();
    return;
  }
  this->meter_->add_on_sample_callback([this]() { this->on_sample_(); });
}

void MqttClientLink::dump_config() {
  ESP_LOGCONFIG(TAG, "EcoFlow virtual meter MQTT client:");
  ESP_LOGCONFIG(TAG, "  allow_insecure_tls: %s (a stored password always uses the EcoFlow CA)",
                YESNO(this->allow_insecure_));
  if (this->em_min_cadence_ms_ == 0)
    ESP_LOGCONFIG(TAG, "  em:0: on change (min gap %u ms); em_notify_interval: off",
                  (unsigned) ef_pro3em_proxy::EmCadence::MIN_GAP_MS);
  else
    ESP_LOGCONFIG(TAG, "  em:0: on change (min gap %u ms), at least every %u ms (em_notify_interval)",
                  (unsigned) ef_pro3em_proxy::EmCadence::MIN_GAP_MS, (unsigned) this->em_min_cadence_ms_);
  ESP_LOGCONFIG(TAG, "  state: %s", this->state_text().c_str());
}

void MqttClientLink::on_config_changed(const MqttConfig &cfg) {
  // May run before setup(): only store and flag (B1 MqttLink contract).
  this->cfg_ = cfg;
  this->apply_pending_ = true;
}

bool MqttClientLink::wifi_up_() const {
#ifdef USE_WIFI
  return wifi::global_wifi_component != nullptr && wifi::global_wifi_component->is_connected();
#else
  return false;
#endif
}

std::string MqttClientLink::sta_ssid_() const {
#ifdef USE_WIFI
  if (!this->wifi_up_())
    return "";
  char buf[wifi::SSID_BUFFER_SIZE];
  return wifi::global_wifi_component->wifi_ssid_to(buf);
#else
  return "";
#endif
}

int64_t MqttClientLink::unix_ms_() const {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  if (tv.tv_sec < MIN_VALID_UNIXTIME)
    return -1;
  return static_cast<int64_t>(tv.tv_sec) * 1000 + tv.tv_usec / 1000;
}

std::string MqttClientLink::state_text() const {
  if (!this->plan_.ok) {
    if (this->plan_.err.empty() || this->plan_.err == "disabled")
      return "disabled";
    if (this->plan_.err == "not armed")
      return "not armed";
    return "invalid config (" + this->plan_.err + ")";
  }
  if (!this->wifi_up_())  // before up_: a session cannot be up without WiFi
    return "waiting for WiFi";
  if (this->up_)
    return "connected";
  if (!this->retry_armed_)
    return "connecting";
  const int32_t left = static_cast<int32_t>(this->retry_at_ - millis());
  return "retry in " + std::to_string(left > 0 ? left / 1000 : 0) + " s (" +
         (this->last_error_.empty() ? std::string("disconnected") : this->last_error_) + ")";
}

void MqttClientLink::loop() {
  if (this->tx_q_ == nullptr)
    return;
  const uint32_t now = App.get_loop_component_start_time();

  // 1) Connection state from the per-generation atomics (never lost, see header).
  this->reconcile_(now);

  // 2) Messages and error details from rx_q_.
  RxItem *rx = nullptr;
  for (int n = 0; n < 8 && xQueueReceive(this->rx_q_, &rx, 0) == pdTRUE; n++) {
    if (rx == nullptr)
      continue;
    if (rx->bytes > 0)
      this->rx_bytes_.fetch_sub(rx->bytes);  // consumed (or stale): frees the rx byte budget
    if (rx->gen == this->gen_) {  // events of a replaced client are ignored
      switch (rx->kind) {
        case RxKind::REFUSED:
          this->last_error_ = "refused, rc " + std::to_string(rx->code);
          ESP_LOGW(TAG, "MQTT: broker refused the connection (CONNACK rc %d)", rx->code);
          break;
        case RxKind::TRANSPORT_ERROR: {
          // tls stack = mbedTLS error, captured by esp-tls on every handshake / read failure
          // (e.g. -0x2700 cert verify failed: untrusted chain OR hostname mismatch; -0x7f00 alloc
          // failed; -0x50 connection reset after the handshake). It is the attribution key.
          // cert verify flags = mbedTLS X.509 flags: always 0 in this build (esp-tls reads them only
          // with a kept peer certificate, CONFIG_MBEDTLS_SSL_KEEP_PEER_CERTIFICATE=n); logged, not used.
          // esp-tls stores the mbedTLS error as a positive number (-ret); printed as -0x....
          const unsigned stack = static_cast<unsigned>(rx->code3 < 0 ? -rx->code3 : rx->code3);
          char buf[96];
          snprintf(buf, sizeof(buf), "transport/TLS error 0x%x, tls stack -0x%x, cert flags 0x%x", (unsigned) rx->code,
                   stack, (unsigned) rx->code4);
          this->last_error_ = buf;
          ESP_LOGW(TAG, "MQTT: transport error: esp-tls 0x%x, tls stack -0x%x, cert verify flags 0x%x, errno %d",
                   (unsigned) rx->code, stack, (unsigned) rx->code4, rx->code2);
          break;
        }
        case RxKind::MESSAGE:
          this->on_message_(rx->topic, rx->payload);
          break;
      }
    }
    delete rx;
  }

  // 3) WiFi gating (network timing rule, B1 contract: no client before setup is complete and WiFi is up).
  const bool wifi = this->wifi_up_();
  if (!wifi && this->wifi_was_up_ && this->plan_.ok) {
    // WiFi lost: esp-mqtt would notice the dead TCP session only after the keepalive
    // (60 s). Mark the session down now and re-create the client when WiFi returns.
    if (this->up_)
      ESP_LOGW(TAG, "MQTT: WiFi lost, session considered down");
    this->up_ = false;
    this->retry_armed_ = false;
    this->reapply_on_wifi_ = true;
  }
  if (this->apply_pending_ && App.is_setup_complete() && !this->is_failed()) {
    // A disabled / invalid config only destroys the client (no network): applied
    // without the WiFi gate. A connectable config waits for WiFi.
    if (wifi || !plan_connection(this->cfg_, this->allow_insecure_, this->meter_->device_id()).ok)
      this->apply_now_(false);
  } else if (wifi && !this->wifi_was_up_ && this->reapply_on_wifi_) {
    this->apply_now_(false);  // WiFi is back: fresh client, connects at once
  }
  this->wifi_was_up_ = wifi;

  // 4) Retry after the back-off.
  if (this->plan_.ok && !this->up_ && this->retry_armed_ && wifi &&
      static_cast<int32_t>(now - this->retry_at_) >= 0) {
    if (this->reapply_on_retry_) {
      // A session drop or a failed init: fresh client (drops esp-mqtt's outbox, D4).
      // apply_now_ clears retry_armed_ / reapply_on_retry_ once the APPLY is queued.
      this->apply_now_(/*keep_failures=*/true);
    } else {
      auto *it = new TxItem();
      it->kind = TxKind::RECONNECT;
      it->gen = this->gen_;
      if (this->post_tx_(it))
        this->retry_armed_ = false;  // re-armed by the next disconnect event (reconcile_)
    }
  }
  if (this->up_ && this->sub_pending_)
    this->post_subscribe_();

  this->notify_tick_(now);
  this->heartbeat_tick_(now);

  if (now - this->drop_log_at_ >= DROP_LOG_INTERVAL_MS) {
    this->drop_log_at_ = now;
    const uint32_t d = this->dropped_.exchange(0);
    if (d > 0)
      ESP_LOGW(TAG, "MQTT: %u messages/events dropped in the last %u s", (unsigned) d,
               (unsigned) (DROP_LOG_INTERVAL_MS / 1000));
    // Feasibility gate (PLAN_B4 Task 5): stack high-water marks in bytes (ESP-IDF counts stacks in bytes).
    ESP_LOGD(TAG, "MQTT: stack high water: ef_mqtt_tx %u B, mqtt_task %u B",
             (unsigned) uxTaskGetStackHighWaterMark(this->tx_task_handle_), (unsigned) this->mqtt_stack_hwm_.load());
  }
}

void MqttClientLink::reconcile_(uint32_t now) {
  // Only once the tx task has applied our latest APPLY: the counters then belong to
  // generation gen_ (tx_apply_ resets them before it stores client_gen_, and no newer
  // APPLY can exist because only this loop posts them).
  if (this->client_gen_.load() != this->gen_)
    return;
  if (this->init_failed_.exchange(false)) {
    // Client init/start failed in the tx task (low memory): re-create the client after the back-off.
    this->last_error_ = "client init failed";
    this->reapply_on_retry_ = true;
    this->on_disconnected_(now);
    return;
  }
  const uint32_t c = this->conn_events_.load();
  const uint32_t d = this->disc_events_.load();
  const bool new_conn = c != this->seen_conn_;
  const bool new_disc = d != this->seen_disc_;
  this->seen_conn_ = c;
  this->seen_disc_ = d;
  // A session ended or an attempt failed (several since the last loop count as one).
  if (new_disc)
    this->on_disconnected_(now);
  // A session came up and is still up. If it already went down again, its
  // disconnect is (or will be) counted in disc_events_ and handled above / next loop.
  if (new_conn && this->connected_.load())
    this->on_connected_(now);
}

void MqttClientLink::apply_now_(bool keep_failures) {
  const ConnPlan p = plan_connection(this->cfg_, this->allow_insecure_, this->meter_->device_id());
  if (this->up_) {
    // A clean DISCONNECT (client destroy in the tx task) suppresses the will, so clear our
    // retained birth first; FIFO order puts it before the APPLY in the tx task.
    // Whether a real Shelly does this is not known (conjecture, PLAN_B4 D6/U9).
    this->publish_(this->topics_.online, "false", 1, true);
  }
  auto *it = new TxItem();
  it->kind = TxKind::APPLY;
  it->gen = this->gen_ + 1;
  it->plan = p;
  if (p.ok) {
    it->topic = make_topics(p.prefix).online;
    it->user = this->cfg_.user;
    it->pass = this->cfg_.pass;
  }
  if (!this->post_tx_(it)) {
    // Queue full: retried on the next loop (a back-off re-APPLY stays armed and keeps
    // its failure count; anything else re-runs as a pending config apply).
    if (!keep_failures)
      this->apply_pending_ = true;
    return;
  }
  this->apply_pending_ = false;
  this->reapply_on_wifi_ = false;
  this->gen_++;
  this->plan_ = p;
  this->topics_ = p.ok ? make_topics(p.prefix) : Topics{};
  this->up_ = false;
  this->sub_pending_ = false;
  this->seen_conn_ = 0;
  this->seen_disc_ = 0;
  if (!keep_failures) {
    this->failures_ = 0;
    this->last_error_.clear();
  }
  this->retry_armed_ = false;
  this->reapply_on_retry_ = false;
  this->device_info_cache_.clear();
  if (!p.ok) {
    ESP_LOGI(TAG, "MQTT: client stopped (%s)", p.err.c_str());
    return;
  }
  // Once per config (not on every back-off re-APPLY after a drop): a config hint, not a per-connection event.
  if (!keep_failures && !this->cfg_.pass.empty() && (this->cfg_.ssl_ca.empty() || this->cfg_.ssl_ca == "*"))
    ESP_LOGW(TAG, "MQTT: ssl_ca '%s' ignored: with a stored password the broker must present a certificate "
                  "of the EcoFlow CA",
             this->cfg_.ssl_ca.c_str());
  // Never log the password, only whether one is set.
  ESP_LOGI(TAG, "MQTT: connecting to %s:%u (%s) client_id=%s prefix=%s pass_set=%s", p.host.c_str(),
           (unsigned) p.port, tls_mode_name(p.tls), p.client_id.c_str(), p.prefix.c_str(),
           YESNO(!this->cfg_.pass.empty()));
}

void MqttClientLink::on_connected_(uint32_t now) {
  this->up_ = true;
  this->connected_at_ = now;  // failures_ is reset only if this session stays up (D5, on_disconnected_)
  this->retry_armed_ = false;
  this->last_error_.clear();
  ESP_LOGI(TAG, "MQTT: connected to %s:%u", this->plan_.host.c_str(), (unsigned) this->plan_.port);
  // Order as captured: SUBSCRIBE <prefix>/rpc, birth, NotifyFullStatus, NotifyStatus mqtt.
  this->sub_pending_ = this->cfg_.enable_rpc;
  if (this->sub_pending_)
    this->post_subscribe_();  // retried from loop() while the tx queue is full
  this->publish_(this->topics_.online, "true", 1, true);
  // NotifyFullStatus (the full Shelly.GetStatus, ~1.7 KB) goes through em_tick_(): sent
  // now (capture order: before NotifyStatus mqtt), or held back while BLE is in use and
  // sent once BLE is off (PLAN_B4 Task 5b); skipped on a low heap. NotifyStatus mqtt is
  // small and not em data: always sent (conjecture: onboarding may wait for it).
  this->full_status_pending_ = true;
  this->em_tick_(now);
  if (this->notify_enabled_())
    this->publish_(this->topics_.events,
                   notify_status_frame(this->meter_->device_id(), this->topics_.events_dst,
                                       format_ts(this->unix_ms_()), "mqtt", "{\"connected\":true}"),
                   1, false);
}

void MqttClientLink::on_disconnected_(uint32_t now) {
  const bool was_up = this->up_;
  if (was_up) {
    ESP_LOGW(TAG, "MQTT: disconnected");
    // The session's un-acked QoS 1 publishes stay in esp-mqtt's outbox across a
    // RECONNECT (abort_connection keeps it) and would be re-sent with their old ts:
    // the retry re-creates the client instead (destroy frees the outbox, D4). A failed
    // attempt keeps RECONNECT: nothing was published since the last fresh client.
    this->reapply_on_retry_ = true;
  }
  this->up_ = false;
  this->sub_pending_ = false;
  this->full_status_pending_ = false;
  // D5 (Human decision 2026-12-08): only a session that stayed up >= MIN_STABLE_SESSION_MS
  // resets the ladder; a shorter one (throttling, takeover) keeps climbing it.
  this->failures_ = failures_after_disconnect(this->failures_, was_up, now - this->connected_at_);
  this->retry_at_ = now + backoff_ms(this->failures_);
  this->retry_armed_ = true;
}

bool MqttClientLink::post_tx_(TxItem *it) {
  if (xQueueSend(this->tx_q_, &it, 0) == pdTRUE)
    return true;
  delete it;
  this->dropped_++;
  return false;
}

void MqttClientLink::post_subscribe_() {
  auto *it = new TxItem();
  it->kind = TxKind::SUBSCRIBE;
  it->gen = this->gen_;
  it->topic = this->topics_.rpc;
  it->qos = 1;
  if (this->post_tx_(it))
    this->sub_pending_ = false;
}

bool MqttClientLink::publish_(const std::string &topic, std::string payload, uint8_t qos, bool retain) {
  if (!this->up_)
    return false;  // a real meter drops notifications while MQTT is down (capture)
  auto *it = new TxItem();
  it->kind = TxKind::PUBLISH;
  it->gen = this->gen_;
  it->topic = topic;
  it->payload = std::move(payload);
  it->qos = qos;
  it->retain = retain;
  return this->post_tx_(it);  // false: tx queue full, item dropped (counted in dropped_)
}

// ===========================================================================
// em:0 NotifyStatus on change (PLAN_B5, Human decisions 2026-12-09; replaced the PLAN_B4 D1 fixed period).
// ===========================================================================
bool MqttClientLink::em_valid_() const {
  // B1: "no data" until the first accepted sample (current_em() serves placeholder
  // zeros then). Stale values after that (on_stale zero: 0 W, hold: last values) are sent.
  return std::strcmp(this->meter_->source_state(), "no data") != 0;
}

void MqttClientLink::em_tick_(uint32_t now) {
  // PLAN_B5: em:0 when its values (as printed, em_fingerprint) differ from the last sent
  // ones, never sooner than EmCadence::MIN_GAP_MS after the last frame, and at least every
  // em_notify_interval if set. current_em() applies the stale policy, so a stale timeout or
  // mark_stale() with on_stale zero is a change (with on_stale hold it is not). PLAN_B4
  // Task 5b: nothing while BLE is in use (em_action), no frame on a heap that cannot hold
  // it (retried after the min gap, also without a change).
  const bool notify = this->notify_enabled_();
  const bool quiet = this->em_quiet_();
  EmOut e{};
  uint32_t fp = 0;
  bool due = false;
  // No fingerprint work without a session, while BLE quiets em (review NB5) or inside the
  // min gap, where nothing is due for any values (B5 code review cycle 1 NB2); a pending
  // NotifyFullStatus needs fp (it marks the cadence).
  if (notify && !quiet && (this->full_status_pending_ || !this->em_cadence_.gap_open(now))) {
    e = this->meter_->current_em();
    fp = em_fingerprint(e);
    due = this->em_cadence_.due(now, fp, this->em_min_cadence_ms_);
  }
  const EmAction a = em_action(notify, this->em_valid_(), quiet, this->full_status_pending_, due);
  if (a == EmAction::FULL_STATUS) {
    // Pre-existing (PLAN_B4 Task 5b, unchanged by decision 5): a heap-skipped
    // NotifyFullStatus is not retried; mark_skipped() below forces an em:0 after the gap.
    this->full_status_pending_ = false;  // once per session
    // B5 code review cycle 1 NB1: a frame dropped on a full tx queue counts as skipped.
    if (this->heap_guard_.allow(ef_pro3em_proxy::EfPro3emProxy::largest_internal_block()) &&
        this->publish_(this->topics_.events,
                       notify_full_status_frame(this->meter_->device_id(), this->topics_.events_dst,
                                                format_ts(this->unix_ms_()), this->meter_->shelly_status_result()),
                       1, false)) {
      this->em_cadence_.mark_sent(now, fp);  // NotifyFullStatus carries em:0 (same loop, same values)
      this->note_em_frame_(now);
    } else {
      this->em_cadence_.mark_skipped(now);  // an em:0 follows after the min gap
    }
  } else if (a == EmAction::EM) {
    if (this->heap_guard_.allow(ef_pro3em_proxy::EfPro3emProxy::largest_internal_block()))
      this->publish_em_(now, e, fp);
    else
      this->em_cadence_.mark_skipped(now);
  }
  if (now - this->em_stat_start_ >= 60000) {
    if (notify) {
      if (this->em_stat_n_ >= 2)
        ESP_LOGD(TAG, "MQTT: em:0 frames in the last 60 s: %u (gap min %u ms, max %u ms)",
                 (unsigned) this->em_stat_n_, (unsigned) this->em_stat_min_gap_, (unsigned) this->em_stat_max_gap_);
      else
        ESP_LOGD(TAG, "MQTT: em:0 frames in the last 60 s: %u", (unsigned) this->em_stat_n_);
    }
    this->em_stat_start_ = now;
    this->em_stat_n_ = 0;
    this->em_stat_min_gap_ = UINT32_MAX;
    this->em_stat_max_gap_ = 0;
  }
  uint32_t n = 0, block = 0;
  if (this->heap_guard_.take_warn(now, &n, &block))
    ESP_LOGW(TAG, "MQTT: %u notification(s) skipped for low memory (largest free block %u B < %u B; %u since boot)",
             (unsigned) n, (unsigned) block, (unsigned) ef_pro3em_proxy::HeapGuard::NOTIFY_MIN_BLOCK,
             (unsigned) this->heap_guard_.total());
}

bool MqttClientLink::em_quiet_() { return this->proxy_ != nullptr && this->proxy_->em_quiet(); }

void MqttClientLink::publish_em_(uint32_t now, const EmOut &e, uint32_t fp) {
  if (!this->publish_(this->topics_.events,
                      notify_status_frame(this->meter_->device_id(), this->topics_.events_dst,
                                          format_ts(this->unix_ms_()), "em:0", em_notify_json(e)),
                      1, false)) {
    // B5 code review cycle 1 NB1: not queued (tx queue full) -> retried after the min gap,
    // also without a change (a drop after hand-over stays R3).
    this->em_cadence_.mark_skipped(now);
    return;
  }
  this->em_cadence_.mark_sent(now, fp);
  this->note_em_frame_(now);
}

void MqttClientLink::note_em_frame_(uint32_t now) {
  if (this->em_stat_has_last_) {
    const uint32_t g = now - this->em_stat_last_;
    if (g < this->em_stat_min_gap_)
      this->em_stat_min_gap_ = g;
    if (g > this->em_stat_max_gap_)
      this->em_stat_max_gap_ = g;
  }
  this->em_stat_has_last_ = true;
  this->em_stat_last_ = now;
  this->em_stat_n_++;
}

// ===========================================================================
// RPC over MQTT + notifications + script heartbeat (main loop)
// ===========================================================================
// The ChunkAssembler limit (mqtt_proto.h) must hold a PutCode frame with the
// largest script the slot accepts, or such a PutCode would get no reply at all.
static_assert(MQTT_RX_MAX >= 2 * SCRIPT_MAX_CODE + 1024, "MQTT_RX_MAX too small for Script.PutCode");

void MqttClientLink::on_message_(const std::string &topic, const std::string &payload) {
  if (topic != this->topics_.rpc || !this->cfg_.enable_rpc) {
    ESP_LOGD(TAG, "MQTT: message on %s ignored", topic.c_str());
    return;
  }
  // Raw (still escaped) src; reply_topic() rejects escapes, wildcards and empty src.
  const std::string src = ef_pro3em_proxy::extract_str_raw(payload, "src");
  const std::string reply = reply_topic(src);
  if (reply.empty()) {
    ESP_LOGW(TAG, "MQTT: RPC without a usable \"src\" dropped (%u bytes)", (unsigned) payload.size());
    return;
  }
  // The method name is logged (V7b records the cloud's Script.* sequence); never params.
  const std::string method = ef_pro3em_proxy::extract_str_raw(payload, "method");
  ESP_LOGD(TAG, "MQTT: RPC %s via MQTT, reply to %s", method.c_str(), reply.c_str());
  // Same dispatcher as BLE / HTTP / WS: backend methods (incl. Script.*), the base
  // methods, 404. Its own DEBUG/VERBOSE logs redact "pass".
  std::string resp = this->proxy_->dispatch_sync(payload);
  if (resp.empty())
    return;
  // PLAN_B4 Task 10: the cloud's accepted Script.Start ends onboarding (BLE auto-off trigger T1).
  if (ef_pro3em_proxy::rpc_accepted(payload, resp, "script.start"))
    this->proxy_->note_cloud_script_start();
  this->publish_(reply, ef_pro3em_proxy::inject_dst(resp, src), 1, false);
}

void MqttClientLink::on_sample_() {
  // Every accepted sample, also unchanged re-publishes (B2 polls, B3 1 s heartbeat):
  // the aggregate needs all of them. em:0 is decided in em_tick_() on every loop
  // (PLAN_B5: on change), not per sample.
  // Rotate the minute window first, so a sample that arrives after :00 but before the
  // next loop() goes into the new minute, not the closing one.
  const uint32_t now = millis();
  this->minute_tick_(now);
  this->agg_.add(this->meter_->current_em(), now);
}

void MqttClientLink::notify_tick_(uint32_t now) {
  // 1) em:0 on change, min gap 1 s, optional min cadence (PLAN_B5).
  this->em_tick_(now);
  // 2) emdata:0 + NotifyEvent data record once per minute (real meter: at :00, capture).
  this->minute_tick_(now);
  // 3) script:1 running changes (capture 15:23:37.071 / packet_id 122, 125): one
  //    NotifyStatus per change, also when a Stop and a Start were handled in the same
  //    loop. The states alternate and end at s.running, so they can be replayed.
  const ScriptSlot &s = this->meter_->script();
  const uint32_t pending = s.transitions - this->script_transitions_seen_;
  this->script_transitions_seen_ = s.transitions;
  if (pending > 0 && this->notify_enabled_()) {
    const uint32_t n = pending > 2 ? 2 : pending;  // older changes carry no extra information
    for (uint32_t k = n; k-- > 0;) {
      const bool running = (k % 2 == 0) ? s.running : !s.running;
      this->publish_(this->topics_.events,
                     notify_status_frame(this->meter_->device_id(), this->topics_.events_dst,
                                         format_ts(this->unix_ms_()), "script:1", script_status_json(running)),
                     1, false);
    }
  }
}

// Minute window rotation; called every loop (notify_tick_) and before each sample is
// added (on_sample_), so the boundary is applied before the first sample of a new minute.
void MqttClientLink::minute_tick_(uint32_t now) {
  const int64_t ms = this->unix_ms_();
  if (ms >= 0) {
    const int64_t minute = (ms / 1000) / 60 * 60;
    if (this->minute_ < 0) {
      this->minute_ = minute;  // first synced (partial) minute
      this->agg_.reset(this->meter_->current_emdata());
    } else if (minute != this->minute_) {
      this->close_minute_(this->minute_, ms);
      this->minute_ = minute;
      this->agg_.reset(this->meter_->current_emdata());
    }
  } else if (now - this->window_t0_ms_ >= 60000) {
    this->close_minute_(-1, -1);  // clock not synced: emdata status only, no data record
    this->window_t0_ms_ = now;
    this->agg_.reset(this->meter_->current_emdata());
  }
}

void MqttClientLink::close_minute_(int64_t minute_start, int64_t unix_ms) {
  if (!this->notify_enabled_())
    return;
  if (this->em_quiet_())
    return;  // Task 5b: no em data while BLE is in use (the window still rotates)
  if (!this->heap_guard_.allow(ef_pro3em_proxy::EfPro3emProxy::largest_internal_block()))
    return;  // Task 5b: one check for both frames
  const std::string &src = this->meter_->device_id();
  const std::string ts = format_ts(unix_ms);
  const EmDataOut &d = this->meter_->current_emdata();
  if (d.valid)
    this->publish_(this->topics_.events,
                   notify_status_frame(src, this->topics_.events_dst, ts, "emdata:0", emdata_notify_json(d)), 1, false);
  std::string values;
  // No record for a minute without samples (PLAN_B4 limitation L1).
  if (minute_start >= 0 && this->agg_.values_json(d, &values))
    this->publish_(this->topics_.events,
                   notify_event_frame(src, this->topics_.events_dst, ts,
                                      "[" + emdata_data_event_json(minute_start, values) + "]"),
                   1, false);
}

const std::string &MqttClientLink::device_info_() {
  if (this->device_info_cache_.empty()) {
    // The base's Shelly.GetDeviceInfo answer (what BLE/LAN clients see); fixed identity.
    const std::string resp =
        this->proxy_->dispatch_sync("{\"id\":0,\"src\":\"ef_mqtt\",\"method\":\"Shelly.GetDeviceInfo\"}");
    auto r = ef_pro3em_proxy::extract_raw_value(resp, "result");
    this->device_info_cache_ = r ? *r : std::string("null");
  }
  return this->device_info_cache_;
}

void MqttClientLink::heartbeat_tick_(uint32_t now) {
  // Emulates the cloud-installed script: Timer.set(<interval>, true, ...) publishing
  // the deviceInfo/wifiConfig heartbeat with QoS 0 to the topic in its code.
  const ScriptSlot &s = this->meter_->script();
  const bool active = s.running && s.hb.ok;
  if (!active) {
    if (this->hb_active_)
      ESP_LOGI(TAG, "MQTT: script heartbeat stopped");
    this->hb_active_ = false;
    if (s.running && s.starts != this->hb_starts_seen_) {
      this->hb_starts_seen_ = s.starts;
      ESP_LOGW(TAG, "MQTT: Script.Start: code not understood (no Timer.set/MQTT.publish found), no heartbeat");
    }
    return;
  }
  if (!this->hb_active_ || s.starts != this->hb_starts_seen_) {
    // (Re)started: first publish one interval after Script.Start (capture: 2.03 s / 180.04 s).
    this->hb_active_ = true;
    this->hb_starts_seen_ = s.starts;
    this->hb_last_ms_ = now;
    ESP_LOGI(TAG, "MQTT: script heartbeat every %u ms to %s", (unsigned) s.hb.interval_ms, s.hb.topic.c_str());
    if (!s.hb.known_shape)
      ESP_LOGW(TAG, "MQTT: the script differs from the captured EcoFlow heartbeat script; emulating the captured "
                    "payload anyway");
    return;
  }
  if (now - this->hb_last_ms_ < s.hb.interval_ms)
    return;
  this->hb_last_ms_ = now;
  if (!this->heap_guard_.allow(ef_pro3em_proxy::EfPro3emProxy::largest_internal_block()))
    return;  // Task 5b (hb_last_ms_ already advanced: next try one interval later)
  // The real script publishes into a disconnected client too; that message is lost (publish_ drops it).
  this->publish_(s.hb.topic,
                 heartbeat_payload_json(this->meter_->device_id(), this->device_info_(), this->proxy_->advertised_name(),
                                        this->sta_ssid_()),
                 0, false);
}

// ===========================================================================
// tx task: the only caller of esp-mqtt APIs
// ===========================================================================
void MqttClientLink::tx_task_(void *arg) {
  auto *self = static_cast<MqttClientLink *>(arg);
  for (;;) {
    TxItem *it = nullptr;
    if (xQueueReceive(self->tx_q_, &it, portMAX_DELAY) != pdTRUE || it == nullptr)
      continue;
    switch (it->kind) {
      case TxKind::APPLY:
        self->tx_apply_(it);
        break;
      case TxKind::RECONNECT:
        if (self->client_ != nullptr && it->gen == self->client_gen_.load())
          esp_mqtt_client_reconnect(self->client_);  // ESP_FAIL if not waiting to reconnect: ignored
        break;
      case TxKind::SUBSCRIBE:
        if (self->client_ != nullptr && it->gen == self->client_gen_.load() && self->connected_.load() &&
            esp_mqtt_client_subscribe(self->client_, it->topic.c_str(), it->qos) < 0)
          self->dropped_++;
        break;
      case TxKind::PUBLISH:
        // CONFIG_MQTT_SKIP_PUBLISH_IF_DISCONNECTED (codegen) makes a publish during a
        // disconnect fail fast instead of queueing QoS 1 in the outbox.
        if (self->client_ == nullptr || it->gen != self->client_gen_.load() || !self->connected_.load() ||
            esp_mqtt_client_publish(self->client_, it->topic.c_str(), it->payload.data(),
                                    static_cast<int>(it->payload.size()), it->qos, it->retain ? 1 : 0) < 0)
          self->dropped_++;
        break;
    }
    delete it;
  }
}

void MqttClientLink::tx_apply_(TxItem *it) {
  if (this->client_ != nullptr) {
    esp_mqtt_client_destroy(this->client_);  // stops the mqtt task (DISCONNECT if connected); blocks this task only
    this->client_ = nullptr;
  }
  // Per-generation state, reset BEFORE client_gen_ is published (loop() reads the
  // counters only while client_gen_ == its gen_). The old client's task is gone.
  this->connected_.store(false);
  this->conn_events_.store(0);
  this->disc_events_.store(0);
  this->init_failed_.store(false);
  this->active_ = it->plan;
  this->active_user_ = std::move(it->user);
  this->active_pass_ = std::move(it->pass);
  this->active_will_ = std::move(it->topic);
  this->client_gen_.store(it->gen);
  if (!this->active_.ok) {
    this->active_pass_.clear();
    return;
  }
  esp_mqtt_client_config_t c{};
  c.broker.address.hostname = this->active_.host.c_str();
  c.broker.address.port = this->active_.port;
  c.broker.address.transport =
      this->active_.tls == TlsMode::PLAIN ? MQTT_TRANSPORT_OVER_TCP : MQTT_TRANSPORT_OVER_SSL;
  if (this->active_.tls == TlsMode::VERIFY_ECOFLOW_CA) {
    // PEM, NUL-terminated -> certificate_len stays 0 (mqtt_client.h). Hostname
    // verification stays on: skip_cert_common_name_check=false, common_name=NULL
    // -> esp-tls calls mbedtls_ssl_set_hostname(host) (esp_tls_mbedtls.c:920-933),
    // so the server certificate must match `host`. A set certificate takes
    // precedence over CONFIG_ESP_TLS_SKIP_SERVER_CERT_VERIFY (esp_tls_mbedtls.c:989-1033).
    c.broker.verification.certificate = ef_pro3em_proxy::ECOFLOW_CA_BUNDLE;
    c.broker.verification.skip_cert_common_name_check = false;
  }
  // TlsMode::INSECURE: no certificate; only reachable with allow_insecure_tls (codegen
  // then sets CONFIG_ESP_TLS_INSECURE / SKIP_SERVER_CERT_VERIFY) and without a pass.
  c.credentials.client_id = this->active_.client_id.c_str();
  if (!this->active_user_.empty())
    c.credentials.username = this->active_user_.c_str();
  if (!this->active_pass_.empty())
    c.credentials.authentication.password = this->active_pass_.c_str();
  c.session.keepalive = 60;
  c.session.disable_clean_session = false;
  c.session.protocol_ver = MQTT_PROTOCOL_V_3_1_1;
  c.session.message_retransmit_timeout = MQTT_RETRANSMIT_TIMEOUT_MS;
  c.session.last_will.topic = this->active_will_.c_str();
  c.session.last_will.msg = "false";
  c.session.last_will.msg_len = 5;
  c.session.last_will.qos = 0;
  c.session.last_will.retain = 1;
  c.network.disable_auto_reconnect = true;  // the main loop drives reconnects (back-off, WiFi gating)
  c.network.reconnect_timeout_ms = MQTT_RECONNECT_POLL_MS;
  c.buffer.size = MQTT_BUFFER_SIZE;
  c.task.stack_size = MQTT_TASK_STACK;
  c.outbox.limit = MQTT_OUTBOX_LIMIT;
  this->client_ = esp_mqtt_client_init(&c);
  if (this->client_ == nullptr ||
      esp_mqtt_client_register_event(this->client_, MQTT_EVENT_ANY, &MqttClientLink::mqtt_event_, this) != ESP_OK ||
      esp_mqtt_client_start(this->client_) != ESP_OK) {
    ESP_LOGE(TAG, "MQTT: esp_mqtt_client init/start failed (low memory?)");
    if (this->client_ != nullptr) {
      esp_mqtt_client_destroy(this->client_);
      this->client_ = nullptr;
    }
    this->init_failed_.store(true);  // reconciled by loop(), not queued (cannot be lost)
    App.wake_loop_threadsafe();
  }
}

// ===========================================================================
// mqtt task (or tx task): update atomics / copy to the main loop, nothing else
// ===========================================================================
void MqttClientLink::mqtt_event_(void *arg, esp_event_base_t /*base*/, int32_t event_id, void *event_data) {
  auto *self = static_cast<MqttClientLink *>(arg);
  auto *ev = static_cast<esp_mqtt_event_handle_t>(event_data);
  if (xTaskGetCurrentTaskHandle() != self->tx_task_handle_) {  // esp-mqtt's own task
    const uint32_t hwm = uxTaskGetStackHighWaterMark(nullptr);
    const uint32_t old = self->mqtt_stack_hwm_.load();
    if (old == 0 || hwm < old)
      self->mqtt_stack_hwm_.store(hwm);
  }
  RxItem *rx = nullptr;
  switch (static_cast<esp_mqtt_event_id_t>(event_id)) {
    case MQTT_EVENT_CONNECTED:
      self->connected_.store(true);
      self->conn_events_.fetch_add(1);  // after connected_ (reconcile_ reads the counter first)
      App.wake_loop_threadsafe();
      return;
    case MQTT_EVENT_DISCONNECTED:
      self->connected_.store(false);
      self->disc_events_.fetch_add(1);
      App.wake_loop_threadsafe();
      return;
    case MQTT_EVENT_ERROR:
      if (ev->error_handle == nullptr)
        break;
      rx = new RxItem();
      if (ev->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
        rx->kind = RxKind::REFUSED;
        rx->code = static_cast<int>(ev->error_handle->connect_return_code);
      } else {
        rx->kind = RxKind::TRANSPORT_ERROR;
        rx->code = static_cast<int>(ev->error_handle->esp_tls_last_esp_err);
        rx->code2 = ev->error_handle->esp_transport_sock_errno;
        rx->code3 = ev->error_handle->esp_tls_stack_err;
        rx->code4 = ev->error_handle->esp_tls_cert_verify_flags;
      }
      break;
    case MQTT_EVENT_DATA: {
      std::string topic, payload;
      if (self->assembler_.feed(ev->topic, ev->topic_len > 0 ? static_cast<size_t>(ev->topic_len) : 0, ev->data,
                                static_cast<size_t>(ev->data_len), static_cast<size_t>(ev->current_data_offset),
                                static_cast<size_t>(ev->total_data_len), &topic, &payload)) {
        // Byte budget before the RxItem: bounds the queued inbound heap. Dispatches never
        // overlap (MQTT_API_LOCK) and loop() only subtracts, so load-then-add is safe.
        const size_t bytes = topic.size() + payload.size();
        if (self->rx_bytes_.load() + bytes > RX_BYTE_BUDGET) {
          self->dropped_++;
          return;
        }
        rx = new RxItem();
        rx->kind = RxKind::MESSAGE;
        rx->bytes = static_cast<uint32_t>(bytes);
        rx->topic = std::move(topic);
        rx->payload = std::move(payload);
        self->rx_bytes_.fetch_add(rx->bytes);
      }
      break;
    }
    default:
      break;
  }
  if (rx == nullptr)
    return;
  rx->gen = self->client_gen_.load();
  // Messages are dropped first (RPC bursts); RX_RESERVED slots stay free for error details.
  if ((rx->kind == RxKind::MESSAGE && uxQueueSpacesAvailable(self->rx_q_) <= RX_RESERVED) ||
      xQueueSend(self->rx_q_, &rx, 0) != pdTRUE) {
    if (rx->bytes > 0)
      self->rx_bytes_.fetch_sub(rx->bytes);
    delete rx;
    self->dropped_++;
    return;
  }
  App.wake_loop_threadsafe();
}

}  // namespace esphome::ef_pro3em_meter

#endif  // USE_EF_METER_MQTT
