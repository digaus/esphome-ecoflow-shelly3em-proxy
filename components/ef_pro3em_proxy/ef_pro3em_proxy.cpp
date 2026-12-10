#include "ef_pro3em_proxy.h"
#include "rpc_util.h"
#include "log_redact.h"
#include "ecoflow_ca.h"
#include "discovery_util.h"
#ifdef USE_EF_IDENTITY_PATCH
#include "identity_patch.h"
#endif

#ifdef USE_ESP32

#include "esphome/core/log.h"
#include "esphome/core/application.h"
#include "esphome/core/preferences_rtc.h"
#include "esphome/components/network/util.h"
#ifdef USE_WIFI
#include "esphome/components/wifi/wifi_component.h"
#endif
// Client Characteristic Configuration Descriptor (0x2902) for the notify
// characteristic. ESPHome's create_characteristic() does NOT auto-add a CCCD
// (unlike NimBLE), so without this a central cannot subscribe to notifications.
#include "esphome/components/esp32_ble_server/ble_2902.h"

#include <cstring>
#include <cstdio>
#include <algorithm>
#include <esp_heap_caps.h>
#include <esp_attr.h>
#include <esp_system.h>

// ESP-IDF mdns (linked because the node has `mdns:` enabled)
#include <mdns.h>

// lwIP BSD sockets for the minimal HTTP/1.1 forward
#include <lwip/sockets.h>
#include <lwip/netdb.h>
#include <lwip/inet.h>
#ifndef USE_EF_RPC_BACKEND
// PLAN_C1: bounded connect of the identity probe (same POSIX calls as gen1_http.cpp)
#include <cerrno>
#include <fcntl.h>
#include <sys/select.h>
#endif

namespace esphome::ef_pro3em_proxy {

using esp32_ble_server::BLECharacteristic;
using esp32_ble::ESPBTUUID;

ESPHOME_LOG_TAG(TAG, "ef_pro3em_proxy");

// Poll this fast after boot until the first meter is discovered, then back off
// to rescan_interval_. The first post-boot scan usually comes back empty.
static constexpr uint32_t STARTUP_SCAN_INTERVAL_MS = 4000;
#ifndef USE_EF_RPC_BACKEND
// PLAN_C1: fast reconnect. The probe's connect is bounded (a blocking lwIP connect to an
// address without a host waits for the SYN retries, CONFIG_LWIP_TCP_SYNMAXRTX=12); the
// SRV / A queries are answered by one device, so a short listen window is enough.
static constexpr uint32_t PROBE_CONNECT_TIMEOUT_MS = 2000;
static constexpr uint32_t FAST_QUERY_MS = 1500;
#endif
// Observation-only poll of the real meter's MQTT.GetStatus.
static constexpr uint32_t MQTT_STATUS_INTERVAL_MS = 60000;
static constexpr uint32_t MQTT_REBOOT_HOLD_MS = 10000;  // no MQTT poll this long after a forwarded Shelly.Reboot
// Pause BLE (advertising + clients) once WiFi has been down this long.
static constexpr uint32_t WIFI_DOWN_BLE_PAUSE_MS = 2000;
// While BLE is paused, re-close any (late or not yet closed) client this often.
static constexpr uint32_t BLE_PAUSED_CLOSE_RETRY_MS = 1000;
// PLAN_B4 Task 5b: delay between a RESTART decision and App.safe_reboot(), so the
// web_server / API answer to the switch-on and the WARN line still go out.
static constexpr uint32_t BLE_RESTART_DELAY_MS = 1000;

#ifdef USE_EF_RPC_BACKEND
// PLAN_B4 Task 10 review NB5: the onboarding delay as "5 s", or "1500 ms" when not whole seconds
// (the validator accepts ms values).
static void fmt_onboarding_delay(char *buf, size_t n, uint32_t ms) {
  if (ms % 1000 == 0)
    std::snprintf(buf, n, "%u s", (unsigned) (ms / 1000));
  else
    std::snprintf(buf, n, "%u ms", (unsigned) ms);
}
#endif
// "Switch BLE on after this restart" flag (Task 5b; Task 5e adds "keep BLE off"). RTC_NOINIT memory survives a
// software restart (esp_restart) but not a power loss, and needs no flash write.
// Checksummed like ESPHome's own RTC records (mqtt_client.cpp session fingerprint),
// so power-on garbage reads as "not set".
static RTC_NOINIT_ATTR uint32_t s_ble_restart_flag[2];  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
static constexpr uint32_t BLE_RESTART_FLAG_TYPE = fnv1a_hash("ef_pro3em_ble_restart_v1");
static constexpr uint32_t BLE_RESTART_MAGIC = 0x424C4552;      // "BLER": boot with BLE on (Task 5b)
static constexpr uint32_t BLE_RESTART_OFF_MAGIC = 0x424C454F;  // "BLEO": boot with BLE off (Task 5e)

// v: 0 (none), BLE_RESTART_MAGIC or BLE_RESTART_OFF_MAGIC.
static void set_ble_restart_flag(uint32_t v) {
  rtc_pref_encode(s_ble_restart_flag, BLE_RESTART_FLAG_TYPE, 1, reinterpret_cast<const uint8_t *>(&v), sizeof(v));
}

// Reads and clears the flag: a crash during the flagged boot does not repeat it.
// Returns 0 for no flag, a bad checksum or an unknown value.
static uint32_t take_ble_restart_flag() {
  uint32_t v = 0;
  const bool ok =
      rtc_pref_decode(s_ble_restart_flag, BLE_RESTART_FLAG_TYPE, 1, reinterpret_cast<uint8_t *>(&v), sizeof(v));
  set_ble_restart_flag(0);
  if (!ok || (v != BLE_RESTART_MAGIC && v != BLE_RESTART_OFF_MAGIC))
    return 0;
  return v;
}
#ifdef USE_EF_LAN_RPC
static constexpr uint32_t NOTIFY_BACKOFF_MS = 5000;
#endif

// ---------------------------------------------------------------------------
// small helpers
// ---------------------------------------------------------------------------
static uint32_t be32(const uint8_t *p, size_t n) {
  uint32_t v = 0;
  for (size_t i = 0; i < n; i++)
    v = (v << 8) | p[i];
  return v;
}

// Heap-allocated hand-off payloads passed by pointer through the FreeRTOS queues
// between the main loop (BLE context) and the HTTP-forward worker task.
namespace {
struct ForwardJob {
  std::string req;     // raw RPC request frame to POST to /rpc
  std::string id_tok;  // JSON "id" token, to build an error envelope if needed
  std::string ip;      // snapshot of target_ip_ at enqueue time
  RpcOrigin origin;    // where the answer must go (passed through unchanged)
  bool ecoflow_ca{false};  // MQTT.SetConfig: install EcoFlow CA + rewrite ssl_ca first
#ifndef USE_EF_RPC_BACKEND
  uint32_t connect_timeout_ms{0};  // PLAN_C1: > 0 = bounded connect (identity probe)
#endif
#ifdef USE_EF_IDENTITY_PATCH
  bool idpatch_candidate{false};  // PLAN_C3: an accepted EcoFlow MQTT.SetConfig over BLE arms the install
#endif
};
struct ForwardResult {
  std::string resp;    // raw forwarded response body ("" on failure)
  std::string id_tok;  // echoed back so the main loop can build the error envelope
  std::string ip;      // the job's target IP snapshot (the IP this answer came from)
  RpcOrigin origin;    // copied from the job
#ifdef USE_EF_IDENTITY_PATCH
  bool idpatch_accepted{false};  // PLAN_C3: this forward was an accepted EcoFlow MQTT.SetConfig
#endif
};
// Flash-persisted target selection. Fixed-size POD so it fits ESPHome preferences.
// 64 bytes comfortably holds any Shelly mDNS instance label (~25-40 chars).
struct TargetPref {
  char name[64];
};
#ifndef USE_EF_RPC_BACKEND
// PLAN_C1: last good IPv4 of the saved target, bound to its instance label. Own key, so
// TargetPref keeps its size (a size change would drop the stored selection).
struct TargetAddrPref {
  char instance[64];
  char ip[16];
};
#endif
}  // namespace

// ===========================================================================
// Component lifecycle
// ===========================================================================
float EfPro3emProxy::get_setup_priority() const { return setup_priority::AFTER_BLUETOOTH; }

void EfPro3emProxy::setup() {
  ESP_LOGCONFIG(TAG, "Setting up EcoFlow Pro3EM proxy...");
  this->server_ = esp32_ble_server::global_ble_server;

  // BLE on demand: esp32_ble::setup() (priority BLUETOOTH, before us) only queued
  // the stack start (state ENABLE); disable() cancels it before the stack runs.
  this->ble_demand_.configure(this->ble_mode_ == BleMode::ON_DEMAND, this->ble_timeout_);
  // PLAN_B4 Task 5b/5d: every runtime switch-on restarts the device, which comes up with BLE on (BleCmd::RESTART).
  this->ble_demand_.allow_restart(true);
  this->ble_demand_.boot_only(true);  // PLAN_B4 Task 5d: BLE starts only at boot
  this->ble_demand_.restart_off(true);  // PLAN_B4 Task 5e
  if (this->ble_mode_ == BleMode::ON_DEMAND && esp32_ble::global_ble != nullptr) {
    esp32_ble::global_ble->disable();
    ESP_LOGI(TAG, "BLE on demand: off until switched on (auto-off after %u s without a client, 0 = never)",
             (unsigned) (this->ble_timeout_ / 1000));
#ifdef USE_EF_RPC_BACKEND
    if (this->backend_ != nullptr && this->backend_->cloud_link_built() &&
        this->ble_demand_.onboarding_timeout() != BleDemand::ONBOARDING_OFF) {
      char d[16];
      fmt_onboarding_delay(d, sizeof(d), this->ble_demand_.onboarding_timeout());
      ESP_LOGI(TAG, "BLE on demand: off %s after onboarding (cloud Script.Start via MQTT or 30 s after the cloud connected)",
               d);
    }
#endif
  }
  // PLAN_B4 Task 5b: the previous boot restarted for memory -> BLE on as if switched
  // on. The first loop's heap guard decides; a refusal there is final (loop protection,
  // BleDemand::boot_with_ble). take_ble_restart_flag() always runs first (clears the flag).
  const uint32_t ble_flag = take_ble_restart_flag();
  if (ble_flag == BLE_RESTART_MAGIC && esp32_ble::global_ble != nullptr) {
    this->ble_restart_boot_ = true;
    this->ble_demand_.boot_with_ble();
    ESP_LOGW(TAG, "BLE: restarted for memory, switching BLE on (no further restart if it is refused again)");
  } else if (ble_flag == BLE_RESTART_OFF_MAGIC && esp32_ble::global_ble != nullptr) {
    // PLAN_B4 Task 5e: the previous boot restarted to switch BLE off with a client
    // connected. on_demand: BLE is off after boot anyway. always: not wanted in this
    // boot; disable() cancels the queued boot enable (ble.cpp ENABLE -> DISABLED).
    this->ble_off_boot_ = true;
    if (this->ble_mode_ == BleMode::ALWAYS) {
      this->ble_demand_.boot_without_ble();
      esp32_ble::global_ble->disable();
    }
    ESP_LOGW(TAG, "BLE: restarted to switch BLE off with a client connected; BLE stays off");
  }

#ifdef USE_EF_RPC_BACKEND
  if (this->backend_ != nullptr) {
    // Virtual meter: fixed identity from the backend, no forward worker (saves its 8 KB stack).
    // derive_ef_identity_() needs exactly 12 hex digits; anything else falls back to the ESP MAC.
    std::string mac = normalize_mac12(this->backend_->identity_mac());
    if (mac.empty()) {
      char esp_mac[MAC_ADDRESS_BUFFER_SIZE];
      get_mac_address_into_buffer(esp_mac);
      mac = normalize_mac12(esp_mac);
      ESP_LOGE(TAG, "RPC backend '%s': invalid identity_mac, falling back to the ESP MAC %s",
               this->backend_->backend_name(), mac.c_str());
      if (mac.empty()) {
        this->mark_failed();
        return;
      }
    }
    this->derive_ef_identity_(mac);
    ESP_LOGI(TAG, "RPC backend '%s': identity %s", this->backend_->backend_name(), this->ef_name_.c_str());
  } else {
    this->start_forward_worker_();
  }
#else
  this->start_forward_worker_();
#endif

  // Inbound queue for transports served outside the main loop (httpd task).
  this->inbound_q_ = xQueueCreate(8, sizeof(InboundMsg *));
  if (this->inbound_q_ == nullptr)
    ESP_LOGE(TAG, "inbound RPC queue alloc failed; LAN RPC requests will be rejected");
#ifdef USE_EF_RPC_BACKEND
  if (this->backend_ != nullptr)
    return;  // no target selection in virtual mode
#endif

  // Restore the persisted target selection so a reboot keeps the same meter (and
  // thus the same EcoFlow identity the user onboarded) instead of auto-picking
  // whichever meter mDNS happens to find first.
  this->target_pref_ = global_preferences->make_preference<TargetPref>(fnv1_hash("ef_pro3em_proxy_target"));
  TargetPref tp{};
  if (this->target_pref_.load(&tp)) {
    tp.name[sizeof(tp.name) - 1] = '\0';
    this->saved_target_ = tp.name;
    if (!this->saved_target_.empty())
      ESP_LOGI(TAG, "Restored saved target: %s (waiting for it to be rediscovered)", this->saved_target_.c_str());
  }
#ifndef USE_EF_RPC_BACKEND
  // PLAN_C1: last good IP of the saved target (probed first after boot).
  this->target_addr_pref_ =
      global_preferences->make_preference<TargetAddrPref>(fnv1_hash("ef_pro3em_proxy_target_addr"));
  TargetAddrPref ap{};
  if (!this->saved_target_.empty() && this->target_addr_pref_.load(&ap)) {
    ap.instance[sizeof(ap.instance) - 1] = '\0';
    ap.ip[sizeof(ap.ip) - 1] = '\0';
    this->saved_ip_ = saved_ip_for(ap.instance, ap.ip, this->saved_target_);
    if (!this->saved_ip_.empty())
      ESP_LOGI(TAG, "Saved target's last IP: %s (probing it first)", this->saved_ip_.c_str());
  }
#endif
}

void EfPro3emProxy::save_target_pref_(const std::string &instance) {
  if (instance == this->saved_target_)
    return;  // already persisted
  this->saved_target_ = instance;
  TargetPref tp{};
  strncpy(tp.name, instance.c_str(), sizeof(tp.name) - 1);
  tp.name[sizeof(tp.name) - 1] = '\0';
  if (this->target_pref_.save(&tp))
    ESP_LOGD(TAG, "Saved target preference: %s", instance.c_str());
  else
    ESP_LOGW(TAG, "Failed to persist target preference");
}

#ifndef USE_EF_RPC_BACKEND
void EfPro3emProxy::save_target_ip_pref_(const std::string &instance, const std::string &ip) {
  if (instance != this->saved_target_ || ip == this->saved_ip_ || !parse_ipv4(ip).has_value())
    return;  // not the persisted target, unchanged, or not an IPv4
  TargetAddrPref ap{};
  strncpy(ap.instance, instance.c_str(), sizeof(ap.instance) - 1);
  strncpy(ap.ip, ip.c_str(), sizeof(ap.ip) - 1);
  if (this->target_addr_pref_.save(&ap)) {
    this->saved_ip_ = ip;
    ESP_LOGD(TAG, "Saved target IP preference: %s", ip.c_str());
  } else {
    ESP_LOGW(TAG, "Failed to persist target IP preference");
  }
}
#endif

// Spin up the HTTP-forward worker task and its queues. The forward to the real
// meter blocks for seconds; keeping it off the main loop stops it from stalling
// BLE. Results are polled back on the loop in poll_forward_results_().
void EfPro3emProxy::start_forward_worker_() {
  this->fwd_req_q_ = xQueueCreate(4, sizeof(ForwardJob *));
  this->fwd_resp_q_ = xQueueCreate(4, sizeof(ForwardResult *));
  if (this->fwd_req_q_ == nullptr || this->fwd_resp_q_ == nullptr) {
    ESP_LOGE(TAG, "forward worker queue alloc failed; forwarding will fall back to inline");
    return;
  }
  BaseType_t ok = xTaskCreate(&EfPro3emProxy::forward_task_, "ef_fwd", 8192, this, 5, &this->fwd_task_);
  if (ok != pdPASS) {
    ESP_LOGE(TAG, "forward worker task create failed; forwarding will fall back to inline");
    this->fwd_task_ = nullptr;
  }
}

// Worker task: block on the request queue, run the (blocking) HTTP forward, push
// the result back. Runs off the main loop, so blocking here is fine.
void EfPro3emProxy::forward_task_(void *arg) {
  auto *self = static_cast<EfPro3emProxy *>(arg);
  for (;;) {
    ForwardJob *job = nullptr;
    if (xQueueReceive(self->fwd_req_q_, &job, portMAX_DELAY) != pdTRUE || job == nullptr)
      continue;
    auto *res = new ForwardResult();
    res->id_tok = job->id_tok;
    res->ip = job->ip;
    res->origin = std::move(job->origin);
#ifdef USE_EF_IDENTITY_PATCH
    // PLAN_C3: an IDENTITY_PATCH internal job installs the watcher over Shelly RPC
    // instead of forwarding; the result carries a short "<outcome> <id|step>" summary.
    if (res->origin.transport == RpcTransport::INTERNAL &&
        res->origin.internal == InternalKind::IDENTITY_PATCH) {
      PatchResult pr = install_identity_patch(self->identity_patch_code_, 1024,
                                              [self, &ip = job->ip](const std::string &f) {
                                                return self->forward_http_(f, ip);
                                              });
      if (pr.outcome == PatchOutcome::CURRENT)
        res->resp = "CURRENT " + std::to_string(pr.script_id);
      else if (pr.outcome == PatchOutcome::INSTALLED)
        res->resp = "INSTALLED " + std::to_string(pr.script_id);
      else
        res->resp = std::string("FAILED ") + pr.failed_step;
      delete job;
      if (xQueueSend(self->fwd_resp_q_, &res, portMAX_DELAY) != pdTRUE)
        delete res;
      continue;
    }
#endif
    const std::string req = job->ecoflow_ca ? self->install_ecoflow_ca_(job->req, job->ip) : job->req;
#ifdef USE_EF_RPC_BACKEND
    res->resp = self->forward_http_(req, job->ip);
#else
    res->resp = self->forward_http_(req, job->ip, job->connect_timeout_ms);  // PLAN_C1
#endif
#ifdef USE_EF_IDENTITY_PATCH
    // PLAN_C3: schedule the install only when the real meter accepted the SetConfig.
    // Check the original request (the CA rewrite only touches ssl_ca, not the method/id).
    res->idpatch_accepted = job->idpatch_candidate && rpc_accepted(job->req, res->resp, "mqtt.setconfig");
#endif
    delete job;
    if (xQueueSend(self->fwd_resp_q_, &res, portMAX_DELAY) != pdTRUE)
      delete res;
  }
}

// Main-loop side: drain finished forwards, rewrite real->ef identity, and route
// each answer back to its origin. All BLE operations thus stay on the main loop.
void EfPro3emProxy::poll_forward_results_() {
  if (this->fwd_resp_q_ == nullptr)
    return;
  ForwardResult *res = nullptr;
  while (xQueueReceive(this->fwd_resp_q_, &res, 0) == pdTRUE && res != nullptr) {
    std::string resp = std::move(res->resp);
    std::string id_tok = std::move(res->id_tok);
    std::string ip = std::move(res->ip);
    RpcOrigin origin = std::move(res->origin);
#ifdef USE_EF_IDENTITY_PATCH
    // PLAN_C3 (NB1): read the flag before the res object is freed below; res dangles after.
    const bool idp_accepted = res->idpatch_accepted;
#endif
    delete res;
#ifndef USE_EF_RPC_BACKEND
#ifdef USE_EF_IDENTITY_PATCH
    if (origin.transport == RpcTransport::INTERNAL && origin.internal == InternalKind::IDENTITY_PATCH) {
      this->on_identity_patch_result_(resp, ip);  // PLAN_C3: summary line, never rewritten or routed
      continue;
    }
#endif
    if (origin.transport == RpcTransport::INTERNAL && origin.internal == InternalKind::PROBE) {
      this->on_probe_result_(resp, ip);  // PLAN_C1: raw body, never rewritten or routed
      continue;
    }
    // PLAN_C1 (D8): an answer that names another device than the selected target, or
    // no device at all (no "src", code review cycle 1 Task 4 NB3), is never routed, whether it comes from target_ip_ (DHCP gave the address away) or is
    // still in flight from a previous address. Only one from target_ip_ makes the
    // target suspect: forward nothing more until the meter is confirmed again.
    const bool at_target = !ip.empty() && ip == this->target_ip_;
    if (!resp.empty() && answer_from_other_device(resp, this->real_id_)) {
      const std::string src = extract_str_raw(resp, "src");
      ESP_LOGW(TAG, "%s answered as %s, not as %s; answer dropped%s", ip.c_str(),
               src.empty() ? "(no src)" : src.c_str(), this->real_id_.c_str(),
               at_target ? ", forwarding paused, looking the meter up" : "");
      resp.clear();
      if (at_target)
        this->target_suspect_ = true;
    }
    if (at_target) {
      // PLAN_C1: lost until the target answers again (or mDNS confirms / moves it);
      // fast_tick_() retries every FastDiscovery::RETRY_MS meanwhile.
      if (resp.empty())
        this->target_lost_ = true;
      else if (!this->target_suspect_)
        this->target_lost_ = false;
    }
#endif
    if (resp.empty()) {
      resp = std::string("{\"id\":") + id_tok + ",\"error\":{\"code\":-114,\"message\":\"proxy backend unreachable\"}}";
    } else {
      // Rewrite the IP the request actually went to, not the current target_ip_:
      // the target may have switched while the forward was in flight.
      this->rewrite_real_to_ef_(resp, ip);
    }
    ESP_LOGD(TAG, "  <- forwarded response ready (%u bytes)", (unsigned) resp.size());
    this->route_response_(origin, std::move(resp));
#ifdef USE_EF_IDENTITY_PATCH
    if (idp_accepted)
      this->schedule_identity_patch_();  // PLAN_C3 (D5): arm the 10 s install after a clean onboarding
#endif
  }
}

// Main-loop side of the inbound queue: messages from transports that run in other
// tasks (httpd). Bounded per loop() call so a flood cannot starve BLE.
void EfPro3emProxy::drain_inbound_() {
  if (this->inbound_q_ == nullptr)
    return;
  InboundMsg *msg = nullptr;
  for (int n = 0; n < 8 && xQueueReceive(this->inbound_q_, &msg, 0) == pdTRUE; n++) {
    if (msg == nullptr)
      continue;
    const int fd = msg->origin.ws_fd;
    switch (msg->kind) {
      case InboundKind::WS_OPEN:
        this->ws_clients_[fd] = "";
        ESP_LOGD(TAG, "WS client fd=%d added (%u active)", fd, (unsigned) this->ws_clients_.size());
        break;
      case InboundKind::WS_CLOSE:
        if (this->ws_clients_.erase(fd) > 0)
          ESP_LOGD(TAG, "WS client fd=%d removed (%u active)", fd, (unsigned) this->ws_clients_.size());
        break;
      case InboundKind::RPC:
        if (msg->origin.transport == RpcTransport::WS) {
          // Escape-aware: content stays JSON-escaped and is re-embedded verbatim
          // as "dst" (inject_dst / NotifyStatus), so no double escaping.
          std::string src = extract_str_raw(msg->frame, "src");
          if (!src.empty()) {
#if defined(USE_EF_LAN_RPC) && defined(USE_EF_RPC_BACKEND)
            // PLAN_B5: a client that identifies itself gets a NotifyStatus without waiting
            // for a value change (sent once the 1 s gap allows; all identified clients get it).
            auto known = this->ws_clients_.find(fd);
            if (known == this->ws_clients_.end() || known->second.empty())
              this->ws_em_cadence_.invalidate();
#endif
            this->ws_clients_[fd] = std::move(src);
          }
          auto it = this->ws_clients_.find(fd);
          msg->origin.ws_src = (it != this->ws_clients_.end()) ? it->second : std::string();
        }
        this->dispatch_(msg->frame, std::move(msg->origin));
        break;
    }
    delete msg;
  }
}

// Send a finished response back over the transport the request came in on.
void EfPro3emProxy::route_response_(const RpcOrigin &origin, std::string resp) {
  switch (origin.transport) {
    case RpcTransport::BLE:
      if (this->ch_rxc_ != nullptr) {
        this->deliver_response_(resp);
      } else {
        ESP_LOGW(TAG, "BLE response dropped: RPC service not created yet");
      }
      break;
    case RpcTransport::HTTP_POST:
    case RpcTransport::HTTP_GET: {
      // The waiting httpd handler owns the other end; if it already timed out the
      // shared_ptr keeps the slot alive and ~HttpReply frees the string.
      auto *p = new std::string(std::move(resp));
      // q is null if the reply slot's xQueueCreate failed (low heap); xQueueSend
      // on a null handle would trip configASSERT.
      if (!origin.http || origin.http->q == nullptr || xQueueSend(origin.http->q, &p, 0) != pdTRUE)
        delete p;
      break;
    }
    case RpcTransport::WS:
#ifdef USE_EF_LAN_RPC
      this->rpc_server_.ws_send(origin.ws_fd, inject_dst(resp, origin.ws_src));
#else
      // Unreachable: WS origins only exist with the LAN server (lan_mode: proxy).
      ESP_LOGW(TAG, "WS response for fd=%d dropped: LAN RPC not compiled in", origin.ws_fd);
#endif
      break;
    case RpcTransport::INTERNAL:
      if (origin.internal == InternalKind::MQTT_STATUS) {
        this->on_mqtt_status_result_(resp);
        break;
      }
#ifdef USE_EF_LAN_RPC
      this->on_internal_result_(resp);
#else
      // Unreachable: NotifyStatus polls only exist with the LAN server (MQTT status polls are handled above).
      ESP_LOGD(TAG, "internal RPC result dropped (%u bytes): no consumer", (unsigned) resp.size());
#endif
      break;
  }
}

#ifdef USE_EF_LAN_RPC
// Poll the real meter's Shelly.GetStatus for NotifyStatus, only while a WS client
// that has identified itself (sent a "src") is connected. Uses the shared forward
// worker, so at most one poll is in flight and failures back off for 5 s.
void EfPro3emProxy::notify_tick_() {
#ifdef USE_EF_RPC_BACKEND
  if (this->backend_ != nullptr) {
    this->virtual_notify_tick_();
    return;
  }
#endif
  if (this->lan_mode_ != LanMode::PROXY || !this->rpc_server_started_ || this->ef_id_.empty() ||
      this->notify_pending_ || this->fwd_task_ == nullptr)
    return;
#ifndef USE_EF_RPC_BACKEND
  if (this->target_suspect_)
    return;  // PLAN_C1 (D8): no NotifyStatus poll to a host that answers as another device
#endif
  const uint32_t now = App.get_loop_component_start_time();
  if (this->notify_backoff_) {
    if (now - this->notify_backoff_start_ < NOTIFY_BACKOFF_MS)
      return;
    this->notify_backoff_ = false;
  }
  if (now - this->last_notify_ < this->notify_interval_)
    return;
  bool subscribed = false;
  for (const auto &c : this->ws_clients_) {
    if (!c.second.empty()) {
      subscribed = true;
      break;
    }
  }
  if (!subscribed)
    return;
  RpcOrigin origin;
  origin.transport = RpcTransport::INTERNAL;
  origin.internal = InternalKind::NOTIFY_STATUS;
  auto *job = new ForwardJob{"{\"id\":0,\"src\":\"ef_proxy\",\"method\":\"Shelly.GetStatus\"}", "0", this->target_ip_,
                             std::move(origin)};
  if (xQueueSend(this->fwd_req_q_, &job, 0) != pdTRUE) {
    delete job;  // worker busy: state unchanged, retry next tick
    return;
  }
  this->notify_pending_ = true;
  this->last_notify_ = now;
}

// Result of the internal Shelly.GetStatus poll (already rewritten real -> EF incl.
// IP): fan out a NotifyStatus frame to every identified WS client.
void EfPro3emProxy::on_internal_result_(const std::string &resp) {
  this->notify_pending_ = false;
  const uint32_t now = App.get_loop_component_start_time();
  auto result = extract_raw_value(resp, "result");
  if (!result.has_value()) {  // error envelope / meter unreachable
    ESP_LOGD(TAG, "NotifyStatus poll failed; backing off 5 s");
    this->notify_backoff_ = true;
    this->notify_backoff_start_ = now;
    return;
  }
  for (const auto &c : this->ws_clients_) {
    if (c.second.empty())
      continue;
    auto frame = build_notify_status(*result, this->ef_id_, c.second);
    if (!frame.has_value()) {  // no "em:0" in the status
      ESP_LOGD(TAG, "NotifyStatus: no em:0 in Shelly.GetStatus; backing off 5 s");
      this->notify_backoff_ = true;
      this->notify_backoff_start_ = now;
      return;
    }
    this->rpc_server_.ws_send(c.first, std::move(*frame));
  }
}

#ifdef USE_EF_RPC_BACKEND
// Virtual meter: NotifyStatus from the backend's own Shelly.GetStatus, on change (PLAN_B5), built
// synchronously on the main loop (no forward worker). Same gates as notify_tick_().
void EfPro3emProxy::virtual_notify_tick_() {
  if (this->lan_mode_ != LanMode::PROXY || !this->rpc_server_started_ || this->ef_id_.empty())
    return;
  const uint32_t now = App.get_loop_component_start_time();
  if (this->notify_backoff_) {
    if (now - this->notify_backoff_start_ < NOTIFY_BACKOFF_MS)
      return;
    this->notify_backoff_ = false;
  }
  bool subscribed = false;
  for (const auto &c : this->ws_clients_) {
    if (!c.second.empty()) {
      subscribed = true;
      break;
    }
  }
  if (!subscribed)
    return;
  // PLAN_B4 Task 5b: no periodic em data while BLE is in use (onboarding needs only
  // BLE + MQTT, Human decision 2026-12-08); resumes when BLE is off.
  const bool quiet = this->em_quiet();
  // PLAN_B5 (Human decisions 2026-12-09): a frame when the em:0 values changed since the
  // last frame, when a client identified itself (drain_inbound_), or at least every
  // notify_interval_ if set (0 = off); never sooner than EmCadence::MIN_GAP_MS.
  // No fingerprint inside the min gap: nothing is due there (B5 code review cycle 1 NB2).
  const bool idle = quiet || this->ws_em_cadence_.gap_open(now);
  const uint32_t fp = idle ? 0 : this->backend_->em_change_token();
  const bool due = !idle && this->ws_em_cadence_.due(now, fp, this->notify_interval_);
  // PLAN_B4 Task 5b: the ~2 KB Shelly.GetStatus frame aborted the device on a full heap
  // (gate run 2026-12-08 11:13: rpc_shelly_status_ -> result_envelope -> operator new).
  const bool skip = due && !this->notify_heap_guard_.allow(largest_internal_block());
  // On every pass (code review cycle 1 NB1); take_warn() itself limits the WARN to 1/min.
  uint32_t n = 0, block = 0;
  if (this->notify_heap_guard_.take_warn(now, &n, &block))
    ESP_LOGW(TAG, "Virtual NotifyStatus: %u skipped for low memory (largest free block %u B < %u B; %u since boot)",
             (unsigned) n, (unsigned) block, (unsigned) HeapGuard::NOTIFY_MIN_BLOCK,
             (unsigned) this->notify_heap_guard_.total());
  if (!due)
    return;
  if (skip) {
    this->ws_em_cadence_.mark_skipped(now);  // retried after the min gap
    return;
  }
  const std::string req = "{\"id\":0,\"src\":\"ef_proxy\",\"method\":\"Shelly.GetStatus\"}";
  const std::string method = "Shelly.GetStatus";
  const std::string method_lc = "shelly.getstatus";
  const std::string id_tok = "0";
  std::string resp;
  if (!this->backend_->handle_rpc(RpcCall{req, method, method_lc, id_tok}, &resp))
    resp.clear();  // no Shelly.GetStatus in the backend -> treated as a failed poll (back-off)
  // Review NB2: on_internal_result_() sends nothing for an error envelope / a status without
  // em:0 (5 s back-off); then nothing reached the clients, so force a resend after the gap.
  if (resp.find("\"em:0\"") == std::string::npos)
    this->ws_em_cadence_.mark_skipped(now);
  else
    this->ws_em_cadence_.mark_sent(now, fp);
  this->on_internal_result_(resp);
}
#endif
#endif

// Observation only (both lan_modes): poll the real meter's MQTT.GetStatus through
// the shared forward worker every MQTT_STATUS_INTERVAL_MS, at most one in flight.
void EfPro3emProxy::mqtt_status_tick_() {
  if (this->fwd_task_ == nullptr || this->target_ip_.empty() || this->mqtt_poll_pending_)
    return;
  const uint32_t now = App.get_loop_component_start_time();
  // Do not occupy the single worker with a poll against a rebooting meter: the
  // app's post-reboot WiFi.GetStatus / MQTT.GetStatus forwards must not queue behind it.
  if (this->mqtt_poll_hold_) {
    if (now - this->mqtt_poll_hold_start_ < MQTT_REBOOT_HOLD_MS)
      return;
    this->mqtt_poll_hold_ = false;
  }
  if (!this->mqtt_poll_now_ && now - this->last_mqtt_poll_ < MQTT_STATUS_INTERVAL_MS)
    return;
  RpcOrigin origin;
  origin.transport = RpcTransport::INTERNAL;
  origin.internal = InternalKind::MQTT_STATUS;
  auto *job = new ForwardJob{"{\"id\":0,\"src\":\"ef_proxy\",\"method\":\"MQTT.GetStatus\"}", "0", this->target_ip_,
                             std::move(origin)};
  if (xQueueSend(this->fwd_req_q_, &job, 0) != pdTRUE) {
    delete job;  // worker busy: retry next loop
    return;
  }
  this->mqtt_poll_pending_ = true;
  this->mqtt_poll_now_ = false;
  this->last_mqtt_poll_ = now;
}

void EfPro3emProxy::on_mqtt_status_result_(const std::string &resp) {
  this->mqtt_poll_pending_ = false;
  auto c = mqtt_status_connected(resp);
  std::string s = !c.has_value() ? "unknown" : (*c ? "connected" : "disconnected");
  if (s != this->meter_mqtt_)
    ESP_LOGI(TAG, "Meter MQTT: %s", s.c_str());
  this->meter_mqtt_ = std::move(s);
}

// First assigned IP of this node, "" if none. WiFi.GetStatus reports it in proxy mode (and in
// direct mode only while the target is suspect, PLAN_C2); also used for the proxy-mode IP rewrite.
std::string EfPro3emProxy::own_ip_() const {
  for (auto &a : esphome::network::get_ip_addresses()) {
    if (a.is_set()) {
      char ipbuf[esphome::network::IP_ADDRESS_BUFFER_SIZE];
      a.str_to(ipbuf);
      return ipbuf;
    }
  }
  return "";
}

#ifndef USE_EF_RPC_BACKEND
std::string EfPro3emProxy::wifi_status_ip() const {
  return ef_pro3em_proxy::wifi_status_ip(this->lan_mode_ == LanMode::DIRECT, this->own_ip_(), this->target_ip_,
                                         this->target_suspect_);
}
#endif

void EfPro3emProxy::dump_config() {
  ESP_LOGCONFIG(TAG, "EcoFlow Pro3EM proxy:");
  ESP_LOGCONFIG(TAG, "  EF model: %s  app: %s", this->ef_model_.c_str(), this->ef_app_.c_str());
  ESP_LOGCONFIG(TAG, "  rescan interval: %u ms", (unsigned) this->rescan_interval_);
  ESP_LOGCONFIG(TAG, "  current target: %s", this->target_instance_.empty() ? "(none)" : this->target_instance_.c_str());
  ESP_LOGCONFIG(TAG, "  LAN mode: %s", this->lan_mode_ == LanMode::PROXY ? "proxy" : "direct");
  ESP_LOGCONFIG(TAG, "  BLE mode: %s  auto-off: %u s  state: %s",
                this->ble_mode_ == BleMode::ON_DEMAND ? "on_demand" : "always", (unsigned) (this->ble_timeout_ / 1000),
                this->ble_state());
#ifdef USE_EF_RPC_BACKEND
  if (this->backend_ != nullptr) {  // PLAN_B4 Task 10
    if (this->ble_demand_.onboarding_timeout() == BleDemand::ONBOARDING_OFF) {
      ESP_LOGCONFIG(TAG, "  BLE off after onboarding: disabled");
    } else if (!this->backend_->cloud_link_built()) {
      ESP_LOGCONFIG(TAG, "  BLE off after onboarding: no effect (no mqtt_client:)");
    } else {
      char d[16];
      fmt_onboarding_delay(d, sizeof(d), this->ble_demand_.onboarding_timeout());
      ESP_LOGCONFIG(TAG, "  BLE off after onboarding: %s after the trigger%s", d,
                    this->ble_mode_ == BleMode::ON_DEMAND ? "" : " (no effect: ble_mode always)");
    }
  }
  ESP_LOGCONFIG(TAG, "  backend: %s", this->backend_ != nullptr ? this->backend_->backend_name() : "forward");
#endif
#ifdef USE_EF_LAN_RPC
  if (this->lan_mode_ == LanMode::PROXY) {
    ESP_LOGCONFIG(TAG, "  Shelly RPC port: %u  web_server port: %u", this->rpc_port_, this->web_port_);
#ifdef USE_EF_RPC_BACKEND
    if (this->backend_ != nullptr) {  // PLAN_B5 code review cycle 1 Info 4
      if (this->notify_interval_ == 0)
        ESP_LOGCONFIG(TAG, "  WS NotifyStatus: on change (min gap %u ms); notify_interval: off",
                      (unsigned) EmCadence::MIN_GAP_MS);
      else
        ESP_LOGCONFIG(TAG, "  WS NotifyStatus: on change (min gap %u ms), at least every %u ms (notify_interval)",
                      (unsigned) EmCadence::MIN_GAP_MS, (unsigned) this->notify_interval_);
    }
#endif
  }
#endif
}

void EfPro3emProxy::loop() {
#ifdef USE_EF_LAN_RPC
  // Lazy server start: setup() runs AFTER_BLUETOOTH, before WiFi brings up lwIP,
  // and httpd_start() binds sockets synchronously. is_setup_complete() makes this
  // independent of setup priorities (Application::setup() already calls loop() of
  // set-up components while a later one blocks). INADDR_ANY also covers the AP phase.
  if (this->lan_mode_ == LanMode::PROXY && !this->rpc_server_started_ && App.is_setup_complete()) {
    uint32_t t = App.get_loop_component_start_time();
    if (static_cast<int32_t>(t - this->rpc_server_retry_at_) >= 0) {
      if (this->rpc_server_.start(this->rpc_port_, this->web_port_, this->inbound_q_)) {
        this->rpc_server_started_ = true;
        ESP_LOGI(TAG, "Shelly RPC server listening on :%u", this->rpc_port_);
      } else {
        ESP_LOGE(TAG, "Shelly RPC server start failed; retrying in 5 s");
        this->rpc_server_retry_at_ = t + 5000;
      }
    }
  }
#endif
  // Transport-independent work first: LAN RPC must not depend on the BLE gate.
  this->drain_inbound_();
  // Deliver any forwarded responses that the worker task has finished.
  this->poll_forward_results_();
  this->mqtt_status_tick_();
#ifdef USE_EF_LAN_RPC
  this->notify_tick_();
#endif

  // BLE on demand: switch / auto-off -> esp32_ble enable()/disable() (both ble_modes).
  this->ble_demand_tick_();
#ifdef USE_EF_RPC_BACKEND
  // PLAN_B4 Task 5b: one log line per change of the em-data pause (virtual meter only).
  if (this->backend_ != nullptr) {
    const bool q = this->em_quiet();
    if (q != this->em_quiet_logged_) {
      this->em_quiet_logged_ = q;
      ESP_LOGI(TAG, "%s",
               q ? "Virtual meter: em data paused while BLE is in use (onboarding needs only BLE + MQTT)"
                 : "Virtual meter: BLE off, em data resumed");
    }
  }
#endif

  // Forward mode: mDNS discovery and target selection run with BLE on or off, so
  // the LAN RPC proxy has a target and the identity is ready when BLE comes on.
  bool discover = App.is_setup_complete();
#ifdef USE_EF_RPC_BACKEND
  if (this->backend_ != nullptr)
    discover = false;  // virtual meter: fixed identity, no discovery
#endif
  if (discover)
    this->discovery_tick_();

  if (this->server_ == nullptr || !this->server_->is_running()) {
    if (this->ble_up_)
      this->on_ble_down_();
    return;
  }

  // Needs the server for the client list; runs before anything else BLE-related.
  this->wifi_ble_guard_();

  // Create our Shelly-RPC GATT service once the server is up (improv_ble pattern).
  if (!this->service_created_) {
    ESP_LOGD(TAG, "Creating Shelly-RPC BLE service");
    auto *svc = this->server_->create_service(ESPBTUUID::from_raw(SVC_RPC), /*advertise=*/false);
    this->ch_data_ = svc->create_characteristic(
        CH_DATA, BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_WRITE |
                     BLECharacteristic::PROPERTY_WRITE_NR);
    this->ch_rxc_ = svc->create_characteristic(
        CH_RXC, BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
    // A NOTIFY characteristic needs a 0x2902 CCCD so the central can enable
    // notifications. ESPHome does not add it automatically; the EcoFlow app's
    // onboarding subscribes to rx_ctl and bails (disconnect right after GATT
    // discovery, before any RPC) if the subscribe fails. NimBLE added it for us.
    this->ch_rxc_->add_descriptor(new esp32_ble_server::BLE2902());
    this->ch_txc_ = svc->create_characteristic(
        CH_TXC, BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR);

    this->ch_txc_->on_write([this](std::span<const uint8_t> data, uint16_t) { this->on_txc_write_(data); });
    this->ch_data_->on_write([this](std::span<const uint8_t> data, uint16_t) { this->on_data_write_(data); });
    this->ch_data_->on_read([this](uint16_t) { this->on_data_read_(); });

    this->server_->enqueue_start_service(svc);
    this->svc_ = svc;
    this->service_created_ = true;
    return;  // let the stack create the characteristics before anything else
  }

  if (!this->ble_up_)
    this->on_ble_up_();

  // Advertise the identity (virtual: fixed; forward: selected target) once our
  // service runs and BLE is wanted (not while stopping). apply_advertising_()
  // itself respects a BLE pause (WiFi down).
  if (this->adv_pending_ && this->svc_->is_running() && this->ble_demand_.state() == BleState::ON) {
    this->adv_pending_ = false;
    // Once per bring-up: RUNNING (START_EVT) is only reached after every
    // characteristic incl. its descriptors (CCCD) was created.
    const unsigned created = (unsigned) this->ch_data_->is_created() + (unsigned) this->ch_rxc_->is_created() +
                             (unsigned) this->ch_txc_->is_created();
    ESP_LOGI(TAG, "Shelly-RPC service running (bring-up %u, handle 0x%04X, %u/3 characteristics, gatts_if %u)",
             (unsigned) this->ble_up_count_, (unsigned) this->svc_->get_handle(), created,
             (unsigned) this->server_->get_gatts_if());
    if (!this->ef_id_.empty())
      this->apply_advertising_();
  }
}

// Forward mode only (not called for the virtual meter). Unchanged from the former
// tail of loop(); before PLAN_B1b it ran only while the BLE server was running.
void EfPro3emProxy::discovery_tick_() {
  // Periodic mDNS discovery. The first scan right after boot usually returns
  // nothing (network / mDNS responder not ready yet), so poll quickly until the
  // first meter shows up, then settle to the configured rescan interval.
  // The query is asynchronous: start it here, collect the results on a later loop.
#ifndef USE_EF_RPC_BACKEND
  // PLAN_C1: the fast reconnect (last IP probe, SRV / A query for the saved target) runs
  // first. One mDNS search at a time: no new browse starts while an attempt runs, and
  // fast_tick_() starts no attempt while a browse runs.
  this->fast_tick_();
#endif
  this->mdns_poll_scan_();
#ifndef USE_EF_RPC_BACKEND
  if (this->fast_.busy())
    return;
#endif
  uint32_t now = App.get_loop_component_start_time();
  // After a failed mdns_query_async_new, back off STARTUP_SCAN_INTERVAL_MS (also
  // for a pending rescan(), which stays pending) instead of retrying every loop.
  const bool backoff = this->mdns_start_failed_;
  uint32_t interval = (this->meters_.empty() || backoff) ? STARTUP_SCAN_INTERVAL_MS : this->rescan_interval_;
  const bool due = (this->scan_now_ && !backoff) || (now - this->last_scan_) >= interval;
  if (due) {
    if (this->mdns_start_scan_()) {
      this->scan_now_ = false;  // consumed only when a query really started
      this->last_scan_ = now;
      this->mdns_start_failed_ = false;
    } else if (this->mdns_search_ == nullptr) {
      // Start failed (not merely a query still in flight).
      this->mdns_start_failed_ = true;
      this->last_scan_ = now;
    }
  }
}

// ===========================================================================
// BLE GATT framing (central -> us)
// ===========================================================================
void EfPro3emProxy::on_txc_write_(std::span<const uint8_t> data) {
  this->req_expected_ = be32(data.data(), data.size());
  this->req_buf_.clear();
  ESP_LOGD(TAG, "[tx_ctl] request length announced = %u", (unsigned) this->req_expected_);
}

void EfPro3emProxy::on_data_write_(std::span<const uint8_t> data) {
  ESP_LOGD(TAG, "[data] WRITE %u bytes (buffered=%u / expected=%u)", (unsigned) data.size(),
           (unsigned) (this->req_buf_.size() + data.size()), (unsigned) this->req_expected_);
  // Infer the client's chunk size (~ MTU-3) from the largest write we see,
  // and reuse it to size our read chunks. Avoids needing an MTU event.
  if (data.size() > this->read_chunk_)
    this->read_chunk_ = data.size();

  this->req_buf_.append(reinterpret_cast<const char *>(data.data()), data.size());
  if (this->req_expected_ != 0 && this->req_buf_.size() >= this->req_expected_) {
    std::string frame = this->req_buf_.substr(0, this->req_expected_);
    this->req_buf_.erase(0, this->req_expected_);
    this->req_expected_ = 0;
    this->dispatch_(frame, RpcOrigin{});  // default origin = BLE
  }
}

void EfPro3emProxy::on_data_read_() {
  ESP_LOGD(TAG, "[data] READ (tx_off=%u / tx_len=%u / chunk=%u)", (unsigned) this->tx_off_,
           (unsigned) this->tx_buf_.size(), (unsigned) this->read_chunk_);
  size_t remaining = (this->tx_off_ < this->tx_buf_.size()) ? (this->tx_buf_.size() - this->tx_off_) : 0;
  size_t chunk = this->read_chunk_ > 0 ? this->read_chunk_ : 20;
  size_t n = std::min(remaining, chunk);
  if (n == 0) {
    this->ch_data_->set_value((const uint8_t *) "", 0);
    return;
  }
  this->ch_data_->set_value(reinterpret_cast<const uint8_t *>(this->tx_buf_.data() + this->tx_off_), n);
  this->tx_off_ += n;
}

std::string EfPro3emProxy::local_envelope_(const std::string &id_tok, const std::string &result_json) {
  return std::string("{\"id\":") + id_tok + ",\"src\":\"" + this->ef_id_ + "\",\"result\":" + result_json + "}";
}

void EfPro3emProxy::rewrite_real_to_ef_(std::string &s, const std::string &real_ip) {
  // The real meter's own firmware offers must never reach the EcoFlow side.
  neutralize_available_updates(s);
  if (!this->real_id_.empty())
    replace_all(s, this->real_id_, this->ef_id_);
  if (!this->real_mac_upper_.empty())
    replace_all(s, this->real_mac_upper_, this->ef_mac_);
  if (!this->real_mac_lower_.empty())
    replace_all(s, this->real_mac_lower_, to_lower(this->ef_mac_));
  // Proxy mode: LAN clients talk to us, so the real meter's IP must not leak.
  // Quoted match so 192.168.1.5 never hits 192.168.1.50.
  if (this->lan_mode_ == LanMode::PROXY && !real_ip.empty()) {
    std::string own = this->own_ip_();
    if (!own.empty())
      replace_all(s, "\"" + real_ip + "\"", "\"" + own + "\"");
  }
}

void EfPro3emProxy::dispatch_(const std::string &req_json, RpcOrigin origin) {
#ifdef USE_EF_RPC_BACKEND
  if (this->backend_ != nullptr) {
    // Virtual meter: the whole answer is built synchronously, nothing is forwarded.
    std::string resp = this->dispatch_sync(req_json);
    // PLAN_B4 Task 10: (1) of the onboarding auto-off: an accepted MQTT.SetConfig over BLE that leaves a
    // broker stored. The same request over HTTP / WS / MQTT does not count. One that leaves no broker
    // cancels a running onboarding auto-off (review NB1).
    if (origin.transport == RpcTransport::BLE && rpc_accepted(req_json, resp, "mqtt.setconfig")) {
      if (this->backend_->cloud_server_set()) {
        this->ble_demand_.note_onboarding_config();
        const bool acts = this->ble_mode_ == BleMode::ON_DEMAND &&
                          this->ble_demand_.onboarding_timeout() != BleDemand::ONBOARDING_OFF;
        ESP_LOGD(TAG, "  -> cloud broker stored over BLE%s", acts ? " (BLE turns off after the cloud's Script.Start)" : "");
      } else if (this->ble_demand_.onboarding_config()) {
        this->ble_demand_.cancel_onboarding();
        ESP_LOGD(TAG, "  -> cloud broker removed over BLE (onboarding auto-off cancelled)");
      }
    }
    this->route_response_(origin, std::move(resp));
    return;
  }
#endif
  std::string method = extract_method(req_json);
  std::string id_tok = extract_id_token(req_json);
  std::string method_lc = to_lower(method);
  ESP_LOGD(TAG, "RPC request method=%s", method.c_str());
  ESP_LOGV(TAG, "  raw: %s", redact_frame_for_log(req_json, method_lc).c_str());

  std::string resp;

  if (this->ef_id_.empty()) {
    // No target selected yet -> we cannot usefully answer.
    resp = std::string("{\"id\":") + id_tok +
           ",\"error\":{\"code\":-105,\"message\":\"no proxy target selected\"}}";

  } else if (method == "Shelly.GetDeviceInfo") {
    resp = this->local_envelope_(id_tok, this->ef_dev_info_);
    ESP_LOGD(TAG, "  -> answered locally (spoofed EcoFlow identity)");

  } else if (method_lc == "shelly.checkforupdate") {
    resp = this->local_envelope_(id_tok, "{}");
    ESP_LOGD(TAG, "  -> Shelly.CheckForUpdate answered locally (no update)");

  } else if (method_lc == "shelly.update") {
    resp = std::string("{\"id\":") + id_tok + ",\"src\":\"" + this->ef_id_ +
           "\",\"error\":{\"code\":-109,\"message\":\"firmware update not supported via EcoFlow proxy\"}}";
    ESP_LOGW(TAG, "  -> Shelly.Update BLOCKED (real meter untouched)");

  } else if (method == "WiFi.SetConfig") {
    std::string ssid = extract_str(req_json, "ssid");
    if (!ssid.empty())
      this->fake_ssid_ = ssid;
    resp = this->local_envelope_(id_tok, "{\"restart_required\":false}");
    ESP_LOGD(TAG, "  -> WiFi.SetConfig STUBBED (real meter untouched)");

  } else if (method == "WiFi.GetStatus") {
#ifndef USE_EF_RPC_BACKEND
    // PLAN_C2: lan_mode direct reports the real meter's IP, so the client talks to it directly.
    std::string ip = this->wifi_status_ip();
#else
    std::string ip = this->own_ip_();
    if (ip.empty())
      ip = "0.0.0.0";
#endif
    std::string ssid_field = this->fake_ssid_.empty() ? "null" : (std::string("\"") + this->fake_ssid_ + "\"");
    std::string result = std::string("{\"sta_ip\":\"") + ip + "\",\"status\":\"got ip\",\"ssid\":" + ssid_field +
                         ",\"channel\":11,\"rssi\":-50,\"bssid\":\"00:00:00:00:00:00\",\"sta_ip6\":null}";
    resp = this->local_envelope_(id_tok, result);
#ifndef USE_EF_RPC_BACKEND
    ESP_LOGD(TAG, "  -> WiFi.GetStatus answered locally: sta_ip %s (%s)", ip.c_str(),
             this->lan_mode_ == LanMode::PROXY ? "this ESP, proxy mode"
             : ip == this->target_ip_          ? "real meter"
                                               : "this ESP, target IP answers as another device");
#else
    ESP_LOGD(TAG, "  -> WiFi.GetStatus STUBBED (fake 'got ip')");
#endif

#ifndef USE_EF_RPC_BACKEND
  } else if (this->target_suspect_) {
    // PLAN_C1: target_ip_ answered as another device; nothing goes there until the
    // meter is confirmed (fast reconnect / browse -> update_target_ip_()).
    resp = std::string("{\"id\":") + id_tok + ",\"error\":{\"code\":-114,\"message\":\"proxy backend unreachable\"}}";
    ESP_LOGD(TAG, "  -> not forwarded: target IP %s answers as another device", this->target_ip_.c_str());
#endif
  } else {
    // Forward to the real meter OFF the main loop: enqueue a job and return now.
    // poll_forward_results_() rewrites + delivers the response later. This keeps
    // the seconds-long blocking HTTP call out of the BLE/main-loop context.
    // Gate on the task, not just the queue: if xTaskCreate failed the queues
    // exist but nothing would ever consume the job.
    const bool ca = mqtt_setconfig_wants_ecoflow_ca(req_json);
#ifdef USE_EF_IDENTITY_PATCH
    // PLAN_C3 (D5): an EcoFlow MQTT.SetConfig that arrived over BLE arms the identity-patch
    // install once the forwarded answer comes back accepted (checked in forward_task_).
    const bool idp = origin.transport == RpcTransport::BLE && mqtt_setconfig_to_ecoflow(req_json);
#endif
    if (this->fwd_task_ != nullptr) {
      auto *job = new ForwardJob{req_json, id_tok, this->target_ip_, std::move(origin)};
      job->ecoflow_ca = ca;
#ifdef USE_EF_IDENTITY_PATCH
      job->idpatch_candidate = idp;
#endif
      if (xQueueSend(this->fwd_req_q_, &job, 0) == pdTRUE) {
        ESP_LOGD(TAG, "  -> forwarding to %s (async)", this->target_ip_.c_str());
        if (ca)
          ESP_LOGI(TAG, "  -> MQTT.SetConfig: installing EcoFlow CA on the meter first");
        if (method_lc == "shelly.reboot") {
          // Fresh MQTT status right after the hold-off, not during the reboot.
          this->mqtt_poll_hold_ = true;
          this->mqtt_poll_hold_start_ = App.get_loop_component_start_time();
          this->mqtt_poll_now_ = true;
        }
        return;  // response delivered later from poll_forward_results_()
      }
      origin = std::move(job->origin);  // take it back for the error answer
      delete job;
      ESP_LOGW(TAG, "  forward queue full; rejecting request");
      resp = std::string("{\"id\":") + id_tok + ",\"error\":{\"code\":-114,\"message\":\"proxy busy\"}}";
    } else if (origin.transport != RpcTransport::BLE) {
      // Worker never came up. drain_inbound_() handles up to 8 LAN messages per
      // loop(); forwarding them inline could block the main loop for many seconds,
      // so LAN origins are refused and only BLE keeps the inline fallback.
      ESP_LOGW(TAG, "  forward worker unavailable; rejecting LAN request");
      resp = std::string("{\"id\":") + id_tok + ",\"error\":{\"code\":-114,\"message\":\"proxy busy\"}}";
    } else {
      // Worker never came up (queue alloc or task create failed) -> inline fallback.
#ifdef USE_EF_IDENTITY_PATCH
      if (idp)  // PLAN_C3 (D6): the installer runs on the worker; inline path does not install.
        ESP_LOGW(TAG, "  identity patch script not installed (forward worker unavailable)");
#endif
      resp = this->forward_http_(ca ? this->install_ecoflow_ca_(req_json, this->target_ip_) : req_json,
                                 this->target_ip_);
#ifndef USE_EF_RPC_BACKEND
      // PLAN_C1 (D8, code review cycle 1 Task 4 NB1): the same foreign-answer guard as
      // poll_forward_results_(); this answer always comes from target_ip_.
      if (!resp.empty() && answer_from_other_device(resp, this->real_id_)) {
        const std::string src = extract_str_raw(resp, "src");
        ESP_LOGW(TAG, "%s answered as %s, not as %s; answer dropped, forwarding paused, looking the meter up",
                 this->target_ip_.c_str(), src.empty() ? "(no src)" : src.c_str(), this->real_id_.c_str());
        resp.clear();
        this->target_suspect_ = true;
      }
      if (resp.empty())
        this->target_lost_ = true;
      else if (!this->target_suspect_)
        this->target_lost_ = false;
#endif
      if (resp.empty()) {
        resp = std::string("{\"id\":") + id_tok +
               ",\"error\":{\"code\":-114,\"message\":\"proxy backend unreachable\"}}";
      } else {
        this->rewrite_real_to_ef_(resp, this->target_ip_);
      }
      ESP_LOGD(TAG, "  -> forwarded to %s (inline fallback)", this->target_ip_.c_str());
    }
  }

  ESP_LOGV(TAG, "  resp: %s", resp.c_str());
  this->route_response_(origin, std::move(resp));
}

#ifdef USE_EF_RPC_BACKEND
void EfPro3emProxy::note_cloud_script_start() {
  const bool trigger = this->ble_demand_.note_script_start();
  ESP_LOGD(TAG, "Cloud Script.Start via MQTT%s", trigger ? " (onboarding auto-off trigger)" : "");
}

// Virtual meter: complete Shelly response for one request frame. Main loop only,
// synchronous, no BLE / FreeRTOS calls and no forwarding, so it serves BLE, HTTP
// and WS via dispatch_() and RPC received over MQTT (PLAN_B4: dispatch_sync ->
// inject_dst(resp, src) -> publish to <src>/rpc). Base method names are matched
// case-insensitively here; the forward path keeps its existing comparisons.
std::string EfPro3emProxy::dispatch_sync(const std::string &req_json) {
  const std::string method = extract_method(req_json);
  const std::string id_tok = extract_id_token(req_json);
  const std::string method_lc = to_lower(method);
  ESP_LOGD(TAG, "RPC request method=%s", method.c_str());
  ESP_LOGV(TAG, "  raw: %s", redact_frame_for_log(req_json, method_lc).c_str());

  std::string resp;
  if (this->backend_ == nullptr || this->ef_id_.empty()) {
    // No backend (caller broke the contract) or no identity yet (before setup()).
    resp = std::string("{\"id\":") + id_tok +
           ",\"error\":{\"code\":-105,\"message\":\"no proxy target selected\"}}";
  } else if (this->backend_->handle_rpc(RpcCall{req_json, method, method_lc, id_tok}, &resp)) {
    ESP_LOGD(TAG, "  -> answered by the %s backend", this->backend_->backend_name());
  } else if (method_lc == "shelly.getdeviceinfo") {
    resp = this->local_envelope_(id_tok, this->ef_dev_info_);
    ESP_LOGD(TAG, "  -> answered locally (EcoFlow identity)");
  } else if (method_lc == "shelly.checkforupdate") {
    resp = this->local_envelope_(id_tok, "{}");
    ESP_LOGD(TAG, "  -> Shelly.CheckForUpdate answered locally (no update)");
  } else if (method_lc == "shelly.update") {
    resp = std::string("{\"id\":") + id_tok + ",\"src\":\"" + this->ef_id_ +
           "\",\"error\":{\"code\":-109,\"message\":\"firmware update not supported via EcoFlow proxy\"}}";
    ESP_LOGW(TAG, "  -> Shelly.Update BLOCKED (virtual meter)");
  } else if (method_lc == "wifi.setconfig") {
    // Same answer as the base; the ESP's WiFi is not touched (WiFi.GetStatus reports the real STA).
    resp = this->local_envelope_(id_tok, "{\"restart_required\":false}");
    ESP_LOGD(TAG, "  -> WiFi.SetConfig acknowledged (ESP WiFi untouched)");
  } else {
    // Virtual meter: nothing to forward to.
    resp = std::string("{\"id\":") + id_tok + ",\"src\":\"" + this->ef_id_ +
           "\",\"error\":{\"code\":404,\"message\":\"No handler for " + json_escape(method) + "\"}}";
    ESP_LOGD(TAG, "  -> no handler in the %s backend (404)", this->backend_->backend_name());
  }
  ESP_LOGV(TAG, "  resp: %s", resp.c_str());
  return resp;
}
#endif

// Load a response into tx_buf_ and notify rx_ctl with its length. Main loop only.
void EfPro3emProxy::deliver_response_(const std::string &resp) {
  this->tx_buf_ = resp;
  this->tx_off_ = 0;
  uint32_t len = this->tx_buf_.size();
  uint8_t lenbuf[4] = {(uint8_t) (len >> 24), (uint8_t) (len >> 16), (uint8_t) (len >> 8), (uint8_t) (len)};
  this->ch_rxc_->set_value(lenbuf, 4);
  this->ch_rxc_->notify();
}

// ===========================================================================
// identity + advertising
// ===========================================================================
void EfPro3emProxy::derive_ef_identity_(const std::string &mac_upper) {
  this->ef_mac_ = to_upper(mac_upper);
  std::string mac_lower = to_lower(this->ef_mac_);
  this->ef_name_ = std::string("EcoFlowPro3EM-") + this->ef_mac_;
  this->ef_id_ = std::string("ecoflowpro3em-") + mac_lower;
  this->ef_dev_info_ = std::string("{\"name\":null,\"id\":\"") + this->ef_id_ + "\",\"mac\":\"" + this->ef_mac_ +
                       "\",\"slot\":1,\"model\":\"" + this->ef_model_ + "\",\"gen\":2,\"fw_id\":\"" + this->ef_fw_ +
                       "\",\"ver\":\"" + this->ef_ver_ + "\",\"app\":\"" + this->ef_app_ +
                       "\",\"auth_en\":false,\"auth_domain\":null,\"profile\":\"triphase\"}";
  // MAC little-endian for the Shelly manufacturer-data block
  for (int j = 0; j < 6; j++) {
    char buf[3] = {this->ef_mac_[j * 2], this->ef_mac_[j * 2 + 1], 0};
    this->mac_le_[5 - j] = (uint8_t) strtol(buf, nullptr, 16);
  }
}

void EfPro3emProxy::apply_advertising_() {
  // BLE off, starting or stopping, or our service not running yet: keep the
  // identity and advertise it from loop() once the service runs (adv_pending_).
  if (!this->ble_up_ || this->svc_ == nullptr || !this->svc_->is_running() ||
      this->ble_demand_.state() != BleState::ON) {
    this->adv_pending_ = true;
    ESP_LOGI(TAG, "Identity '%s' set, advertising when BLE is on", this->ef_name_.c_str());
    return;
  }
  // Full custom name goes into the scan response (ef_name_ is a stable member,
  // so the const char* handed to set_name stays valid until the next selection).
  esp32_ble::global_ble->set_name(this->ef_name_.c_str());

  // Also set the GAP Device Name characteristic (0x2A00). ESPHome leaves this at
  // the node name ("ecoflow-proxy"); the NimBLE sketch set it to the EcoFlow name
  // via NimBLEDevice::init(). The EcoFlow app reads 0x2A00 after connecting and
  // rejects the device when it does not match the EcoFlow identity.
  esp_err_t name_err = esp_ble_gap_set_device_name(this->ef_name_.c_str());
  if (name_err != ESP_OK)
    ESP_LOGW(TAG, "esp_ble_gap_set_device_name failed: %s", esp_err_to_name(name_err));

  // Shelly Gen2 manufacturer data: company 2985 (A9 0B) + 01 05 00 0B <model=0x3A Pro3EM> 10 0A <MAC LE>.
  std::vector<uint8_t> mfr = {0xA9, 0x0B, 0x01, 0x05, 0x00, 0x0B, 0x3A, 0x10, 0x0A};
  mfr.insert(mfr.end(), this->mac_le_, this->mac_le_ + 6);

  // set_manufacturer_data() restarts advertising, which re-reads device_name()
  // -> both the new name and manufacturer data go on air together.
  // Manufacturer data stays in the PRIMARY advertising packet; the complete name
  // goes into the scan response (same layout a genuine Shelly uses). The EcoFlow
  // app reads the scan-response name during active scanning.
  this->server_->set_manufacturer_data(mfr);

  // Claim one advertising reference the first time we have an identity. Without
  // it the server's advertising_ref_count_ is 0 (our service is runtime-only, so
  // advertising_required_ was compiled to false), and advertising_refresh() stops
  // advertising instead of starting it. With the reference held, every later
  // refresh (name/manufacturer-data change) restarts advertising with our data.
  // While BLE is paused (WiFi down) the identity is still updated, but the
  // reference is only re-claimed by wifi_ble_guard_() once WiFi is back.
  if (!this->advertising_started_ && !this->ble_paused_) {
    esp32_ble::global_ble->advertising_start();
    this->advertising_started_ = true;
  }

  if (this->ble_paused_) {
    ESP_LOGI(TAG, "Identity '%s' set, advertising paused (WiFi down)", this->ef_name_.c_str());
  } else {
#ifdef USE_EF_RPC_BACKEND
    if (this->backend_ != nullptr) {
      ESP_LOGI(TAG, "Advertising as '%s' (virtual meter)", this->ef_name_.c_str());
      return;
    }
#endif
    ESP_LOGI(TAG, "Advertising as '%s' (proxying %s @ %s)", this->ef_name_.c_str(), this->target_instance_.c_str(),
             this->target_ip_.c_str());
  }
}

void EfPro3emProxy::wifi_ble_guard_() {
#ifdef USE_WIFI
  if (wifi::global_wifi_component == nullptr)
    return;
  const uint32_t now = App.get_loop_component_start_time();
  const bool up = wifi::global_wifi_component->is_connected();
  if (up) {
    this->wifi_seen_up_ = true;
    this->wifi_down_ = false;
    if (this->ble_paused_) {
      this->ble_paused_ = false;
      ESP_LOGI(TAG, "WiFi back: resuming BLE advertising");
      if (!this->ef_id_.empty())
        this->apply_advertising_();  // re-claims the advertising reference
    }
    return;
  }
  if (!this->wifi_seen_up_)
    return;
  if (this->ble_paused_) {
    // Catch clients whose CONNECT arrived after the pause and retry failed closes.
    if (now - this->ble_close_last_ >= BLE_PAUSED_CLOSE_RETRY_MS) {
      this->ble_close_last_ = now;
      const uint8_t n = this->close_ble_clients_();
      if (n > 0)
        ESP_LOGW(TAG, "BLE paused: close requested for %u remaining client(s)", (unsigned) n);
    }
    return;
  }
  if (!this->wifi_down_) {
    this->wifi_down_ = true;
    this->wifi_down_start_ = now;
    return;
  }
  if (now - this->wifi_down_start_ < WIFI_DOWN_BLE_PAUSE_MS)
    return;
  this->ble_paused_ = true;
  this->release_advertising_();
  this->ble_close_last_ = now;
  const uint8_t n = this->close_ble_clients_();
  ESP_LOGW(TAG, "WiFi down >%us: BLE paused (advertising stopped, close requested for %u client(s))",
           (unsigned) (WIFI_DOWN_BLE_PAUSE_MS / 1000), (unsigned) n);
#endif
}

uint8_t EfPro3emProxy::close_ble_clients_() {
  // Copy the ids first: closing a connection can update the server's list.
  uint8_t n = this->server_->get_client_count();
  if (n > USE_ESP32_BLE_MAX_CONNECTIONS)
    n = USE_ESP32_BLE_MAX_CONNECTIONS;
  uint16_t ids[USE_ESP32_BLE_MAX_CONNECTIONS];
  for (uint8_t i = 0; i < n; i++)
    ids[i] = this->server_->get_clients()[i];
  for (uint8_t i = 0; i < n; i++) {
    const esp_err_t err = esp_ble_gatts_close(this->server_->get_gatts_if(), ids[i]);
    if (err != ESP_OK)
      ESP_LOGW(TAG, "esp_ble_gatts_close(conn %u) failed: %s", (unsigned) ids[i], esp_err_to_name(err));
  }
  return n;
}

void EfPro3emProxy::release_advertising_() {
  if (!this->advertising_started_)
    return;
  esp32_ble::global_ble->advertising_stop();
  this->advertising_started_ = false;
}

// ===========================================================================
// BLE on demand + stack lifecycle (PLAN_B1b)
// ===========================================================================
uint32_t EfPro3emProxy::largest_internal_block() {
  return static_cast<uint32_t>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
}

void EfPro3emProxy::gatts_event_handler(esp_gatts_cb_event_t event, esp_gatt_if_t gatts_if,
                                        esp_ble_gatts_cb_param_t *param) {
  (void) gatts_if;
  if (event == ESP_GATTS_CONNECT_EVT) {
    const uint8_t *a = param->connect.remote_bda;
    ESP_LOGI(TAG, "BLE central connected: %02X:%02X:%02X:%02X:%02X:%02X (%s address, conn_id %u)", a[0], a[1], a[2],
             a[3], a[4], a[5], param->connect.ble_addr_type == BLE_ADDR_TYPE_PUBLIC ? "public" : "random",
             (unsigned) param->connect.conn_id);
  } else if (event == ESP_GATTS_DISCONNECT_EVT) {
    const uint8_t *a = param->disconnect.remote_bda;
    ESP_LOGI(TAG, "BLE central disconnected: %02X:%02X:%02X:%02X:%02X:%02X (reason 0x%02X)", a[0], a[1], a[2], a[3],
             a[4], a[5], (unsigned) param->disconnect.reason);
  }
}

void EfPro3emProxy::request_ble(bool on) {
  ESP_LOGD(TAG, "BLE %s requested", on ? "on" : "off");
  this->ble_demand_.request(on);
}

// PLAN_B4 Task 10: one INFO line naming the reason, before the stop / restart lines (only virtual-meter builds can get a reason).
void EfPro3emProxy::log_onboarding_off_() {
  const OnboardOff why = this->ble_demand_.take_onboarding_off();
#ifdef USE_EF_RPC_BACKEND
  if (why == OnboardOff::NONE)
    return;
  char d[16];
  fmt_onboarding_delay(d, sizeof(d), this->ble_demand_.onboarding_timeout());
  if (why == OnboardOff::SCRIPT)
    ESP_LOGI(TAG, "BLE auto-off: onboarding done (Script.Start via MQTT after MQTT.SetConfig over BLE, delay %s)", d);
  else if (why == OnboardOff::FALLBACK)
    ESP_LOGI(TAG, "BLE auto-off: onboarding done (no Script.Start within 30 s after the cloud connected; "
                  "MQTT.SetConfig over BLE, delay %s)", d);
#else
  (void) why;
#endif
}

uint32_t EfPro3emProxy::ble_off_in_s() const { return (this->ble_demand_.remaining_ms(millis()) + 999) / 1000; }

void EfPro3emProxy::ble_demand_tick_() {
  auto *ble = esp32_ble::global_ble;
  if (ble == nullptr)
    return;
  if (ble->is_failed()) {
    if (!this->ble_fail_logged_) {
      ESP_LOGE(TAG, "BLE stack failed; the BLE switch has no effect");
      this->ble_fail_logged_ = true;
#ifdef USE_SWITCH
      // Give the switch a defined state (off) instead of leaving it unknown.
      if (this->ble_switch_ != nullptr) {
        this->ble_switch_->publish_state(false);
        this->ble_pub_state_ = false;
        this->ble_pub_valid_ = true;
      }
#endif
    }
    return;
  }
  const uint32_t now = App.get_loop_component_start_time();
  const bool active = ble->is_active();
  const uint8_t clients = (active && this->server_ != nullptr) ? this->server_->get_client_count() : 0;
  const uint32_t block = this->ble_demand_.enable_due(active) ? largest_internal_block() : UINT32_MAX;
#ifdef USE_EF_RPC_BACKEND
  // PLAN_B4 Task 10: (2) of the onboarding auto-off (false without a backend / mqtt_client:).
  this->ble_demand_.cloud_connected(this->backend_ != nullptr && this->backend_->cloud_connected());
#endif
  switch (this->ble_demand_.tick(now, active, clients, block)) {
    case BleCmd::ENABLE:
      ESP_LOGI(TAG, "BLE on (heap: free %u B, max block %u B, min free %u B; enable needs a block >= %u B)",
               (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned) block,
               (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
               (unsigned) BleDemand::ENABLE_MIN_BLOCK);
      if (this->ble_restart_boot_ && this->boot_ble_result_ == 0) {  // PLAN_B4 Task 5b: boot report
        this->boot_ble_result_ = 1;
        this->boot_ble_at_ms_ = now;
        this->boot_ble_free_ = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        this->boot_ble_block_ = block;
      }
      ble->enable();
      break;
    case BleCmd::REFUSE:
      if (this->ble_demand_.stack_used()) {  // PLAN_B4 Task 5c
        ESP_LOGW(TAG,
                 "BLE on refused: the BLE stack already ran in this boot and no restart is allowed now (heap free "
                 "%u B, max block %u B). BLE stays off; restart the ESP, then switch BLE on",
                 (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned) block);
      } else if (block < BleDemand::ENABLE_MIN_BLOCK) {
        // Task 5d: with boot_only, freeing memory does not help in this boot (the next switch-on is
        // refused again); only a restart does.
        ESP_LOGW(TAG,
                 "BLE on refused: largest free heap block %u B < %u B (heap free %u B). BLE stays off; restart the "
                 "ESP, then switch BLE on",
                 (unsigned) block, (unsigned) BleDemand::ENABLE_MIN_BLOCK,
                 (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
      } else {  // PLAN_B4 Task 5d
        ESP_LOGW(TAG,
                 "BLE on refused: BLE starts only at boot and no restart is allowed in this boot (heap free %u B, max "
                 "block %u B). BLE stays off; restart the ESP, then switch BLE on",
                 (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned) block);
      }
      if (this->ble_restart_boot_ && this->boot_ble_result_ == 0) {  // PLAN_B4 Task 5b: boot report
        this->boot_ble_result_ = 2;
        this->boot_ble_at_ms_ = now;
        this->boot_ble_block_ = block;
      }
      if (this->ble_restart_boot_)
        ESP_LOGW(TAG, "BLE: this boot already followed a restart for memory; not restarting again");
      // Cancel only an external ble.enable queued in the same loop pass: ENABLE -> DISABLED;
      // a no-op when DISABLED (ble.cpp request_state_). The always-mode boot enable never gets here.
      ble->disable();
      break;
    case BleCmd::RESTART:
      if (this->ble_demand_.stack_used()) {  // PLAN_B4 Task 5c
        ESP_LOGW(TAG,
                 "BLE on: the BLE stack already ran in this boot (heap free %u B, max block %u B, min free %u B); a "
                 "restart gives it a fresh heap. Restarting in %u ms; BLE comes on after the restart",
                 (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned) block,
                 (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL), (unsigned) BLE_RESTART_DELAY_MS);
      } else if (this->ble_demand_.boot_only()) {  // PLAN_B4 Task 5d
        ESP_LOGW(TAG,
                 "BLE on: BLE starts only at boot (heap free %u B, max block %u B, min free %u B). Restarting in %u "
                 "ms; BLE comes on after the restart",
                 (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned) block,
                 (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL), (unsigned) BLE_RESTART_DELAY_MS);
      } else {
        ESP_LOGW(TAG,
                 "BLE on: largest free heap block %u B < %u B (heap free %u B, min free %u B). Restarting in %u ms; "
                 "BLE comes on after the restart",
                 (unsigned) block, (unsigned) BleDemand::ENABLE_MIN_BLOCK,
                 (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL), (unsigned) BLE_RESTART_DELAY_MS);
      }
      set_ble_restart_flag(BLE_RESTART_MAGIC);
      // As for REFUSE: cancel an external ble.enable queued in the same loop pass.
      ble->disable();
      this->set_timeout("ble_mem_restart", BLE_RESTART_DELAY_MS, []() { App.safe_reboot(); });
      break;
    case BleCmd::RESTART_OFF:
      this->log_onboarding_off_();  // PLAN_B4 Task 10
      // PLAN_B4 Task 5e: no advertising release, no client close, no disable(): the restart does it.
      ESP_LOGW(TAG,
               "BLE off: %u BLE client(s) connected; disabling the BLE stack with a connection open hangs it (task "
               "watchdog). Restarting in %u ms; BLE stays off after the restart",
               (unsigned) clients, (unsigned) BLE_RESTART_DELAY_MS);
      set_ble_restart_flag(BLE_RESTART_OFF_MAGIC);
      this->set_timeout("ble_mem_restart", BLE_RESTART_DELAY_MS, []() { App.safe_reboot(); });
      break;
    case BleCmd::BEGIN_STOP: {
      const bool onboarding = this->ble_demand_.onboarding_off_pending();  // PLAN_B4 Task 10
      this->log_onboarding_off_();
      if (this->ble_demand_.take_auto_off()) {
        ESP_LOGI(TAG, "BLE auto-off: no client for %u s", (unsigned) (this->ble_timeout_ / 1000));
      } else if (!onboarding) {
        ESP_LOGI(TAG, "BLE off requested");
      }
      this->release_advertising_();
      const uint8_t n = this->server_ != nullptr ? this->close_ble_clients_() : 0;
      if (n > 0)
        ESP_LOGI(TAG, "  close requested for %u BLE client(s)", (unsigned) n);
      break;
    }
    case BleCmd::DISABLE:
      ESP_LOGI(TAG, "BLE off");
      ble->disable();
      break;
    case BleCmd::NONE:
      break;
  }
  this->publish_ble_state_();
}

void EfPro3emProxy::publish_ble_state_() {
#ifdef USE_SWITCH
  const bool w = this->ble_demand_.wanted();
  if (this->ble_switch_ != nullptr && (!this->ble_pub_valid_ || w != this->ble_pub_state_)) {
    this->ble_switch_->publish_state(w);
    this->ble_pub_state_ = w;
    this->ble_pub_valid_ = true;
  }
#endif
}

void EfPro3emProxy::on_ble_up_() {
  this->ble_up_ = true;
  if (this->ble_restart_boot_ && this->boot_ble_up_ms_ == 0)
    this->boot_ble_up_ms_ = millis();  // PLAN_B4 Task 5b: boot report
  ESP_LOGI(TAG, "BLE up (heap: free %u B, max block %u B, min free %u B)",
           (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned) largest_internal_block(),
           (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
  // No local-MTU call: Bluedroid's gatt_init() sets GATT_MAX_MTU_SIZE (517) on
  // every stack start, which is what every onboarding so far ran with (the
  // former esp_ble_gatt_set_local_mtu(500) in setup() always failed because the
  // stack was not up yet).
  if (this->ble_up_count_++ > 0) {
    if (this->svc_->is_running()) {
      // The stack never went down (an external ble.enable cancelled our
      // disable in the same loop pass): the service still runs, nothing to start.
      ESP_LOGI(TAG, "BLE back on: Shelly-RPC service still running");
    } else {
      // Re-enable: the server re-created our service (do_create), but starts only
      // its device information service itself; ours must be queued again.
      this->server_->enqueue_start_service(this->svc_);
      ESP_LOGI(TAG, "BLE back on: restarting the Shelly-RPC service");
    }
  }
  this->adv_pending_ = true;
}

void EfPro3emProxy::on_ble_down_() {
  this->ble_up_ = false;
  this->adv_pending_ = false;
  // esp32_ble keeps its advertising reference count across a stack restart:
  // release ours so on_ble_up_() -> apply_advertising_() can claim it again.
  this->release_advertising_();
  // Drop a half-received request / unread response of the closed connection.
  this->req_expected_ = 0;
  this->req_buf_.clear();
  this->tx_buf_.clear();
  this->tx_off_ = 0;
  ESP_LOGI(TAG, "BLE stack stopped");
}

std::string EfPro3emProxy::status_string() const {
  const BleState bs = this->ble_demand_.state();
  const bool ble_off = bs == BleState::OFF || bs == BleState::STOPPING || bs == BleState::DISABLING;
  const char *off_prefix = this->ble_demand_.restart_pending()                         ? "BLE: restarting for memory - "
                           : (bs == BleState::OFF && this->ble_demand_.refused()) ? "BLE refused (low memory) - "
                                                                                  : "BLE off - ";
#ifdef USE_EF_RPC_BACKEND
  if (this->backend_ != nullptr) {
    std::string v = "Virtual " + this->ef_name_ + " (" + this->backend_->status_detail() + ")";
    if (ble_off)
      return off_prefix + v;
    return this->ble_paused_ ? "BLE paused (WiFi down) - " + v : v;
  }
#endif
  std::string s;
  if (this->target_instance_.empty()) {
    if (this->meters_.empty())
      s = "Searching for 3EM meters...";
    else
      s = "Idle - " + std::to_string(this->meters_.size()) + " meter(s) found, none selected";
  } else {
    // e.g. "Advertising EcoFlowPro3EM-AABBCCDDEEFF -> 192.168.1.50 (2 found)"
    s = "Advertising " + this->ef_name_ + " -> " + this->target_ip_ + " (" + std::to_string(this->meters_.size()) +
        " found)";
  }
  if (ble_off)
    return off_prefix + s;
  if (this->ble_paused_)
    return "BLE paused (WiFi down) - " + s;
  return s;
}

std::string EfPro3emProxy::status_short() const {
  if (this->ble_demand_.restart_pending())
    return "BLE: restarting for memory";
  const BleState bs = this->ble_demand_.state();
  if (bs == BleState::OFF && this->ble_demand_.refused())
    return "BLE refused (low memory)";
  if (bs == BleState::OFF || bs == BleState::STOPPING || bs == BleState::DISABLING)
    return "BLE off";
  if (this->ble_paused_)
    return "Paused (WiFi down)";
#ifdef USE_EF_RPC_BACKEND
  if (this->backend_ != nullptr)
    return "Virtual";
#endif
  if (!this->target_instance_.empty())
    return "Advertising";
  return this->meters_.empty() ? "Searching" : "Idle";
}

// PLAN_B4 Task 5b: short names, indexed by esp_reset_reason_t (esp_system.h:24-39, ESP-IDF 5.5.6).
static const char *const RESET_NAMES[] = {"unknown",  "poweron",  "ext",       "sw",         "panic", "int_wdt",
                                          "task_wdt", "wdt",      "deepsleep", "brownout",   "sdio",  "usb",
                                          "jtag",     "efuse",    "pwr_glitch", "cpu_lockup"};

std::string EfPro3emProxy::boot_ble_report() const {
  const unsigned r = (unsigned) esp_reset_reason();
  std::string s = "reset ";
  s += r < sizeof(RESET_NAMES) / sizeof(RESET_NAMES[0]) ? RESET_NAMES[r] : "unknown";
  s += "; ";
  if (this->ble_off_boot_)  // PLAN_B4 Task 5e
    return s + "restart boot: BLE kept off (switch-off with a client connected)";
  if (!this->ble_restart_boot_)
    return s + "normal boot";
  char buf[128];
  if (this->boot_ble_result_ == 1) {
    if (this->boot_ble_up_ms_ != 0) {
      snprintf(buf, sizeof(buf), "restart boot: BLE on at %u ms (free %u B, block %u B), up at %u ms",
               (unsigned) this->boot_ble_at_ms_, (unsigned) this->boot_ble_free_, (unsigned) this->boot_ble_block_,
               (unsigned) this->boot_ble_up_ms_);
    } else {
      snprintf(buf, sizeof(buf), "restart boot: BLE on at %u ms (free %u B, block %u B), not up yet",
               (unsigned) this->boot_ble_at_ms_, (unsigned) this->boot_ble_free_, (unsigned) this->boot_ble_block_);
    }
    return s + buf;
  }
  if (this->boot_ble_result_ == 2) {
    snprintf(buf, sizeof(buf), "restart boot: refused at %u ms (block %u B), no further restart",
             (unsigned) this->boot_ble_at_ms_, (unsigned) this->boot_ble_block_);
    return s + buf;
  }
  if (this->boot_ble_up_ms_ != 0) {  // no enable decision, but BLE came up (ble_mode: always adopts the boot stack)
    snprintf(buf, sizeof(buf), "restart boot: BLE adopted, up at %u ms", (unsigned) this->boot_ble_up_ms_);
    return s + buf;
  }
  return s + "restart boot: enable pending";
}

bool EfPro3emProxy::select_target(const std::string &instance) {
#ifdef USE_EF_RPC_BACKEND
  if (this->backend_ != nullptr) {
    ESP_LOGW(TAG, "select_target ignored: virtual meter backend active");
    return false;
  }
#endif
  auto it = this->meters_.find(instance);
  if (it == this->meters_.end()) {
    ESP_LOGW(TAG, "select_target: '%s' not in discovery list", instance.c_str());
    return false;
  }
  // Idempotent: if this target is already active, do NOT re-derive identity or
  // restart advertising. A needless advertising restart drops any in-progress
  // EcoFlow onboarding, and the web/HA select can re-issue the same value (page
  // load, state restore) several times.
  if (instance == this->target_instance_) {
    return true;
  }
  // New meter: its MQTT state is unknown until the next poll (immediately).
  this->meter_mqtt_ = "unknown";
  this->mqtt_poll_now_ = true;

  const DiscoveredMeter &m = it->second;
  this->target_instance_ = m.instance;
  this->target_ip_ = m.ip;
  this->real_id_ = to_lower(m.instance);
  this->real_mac_upper_ = to_upper(m.mac);
  this->real_mac_lower_ = to_lower(m.mac);

  this->derive_ef_identity_(this->real_mac_upper_);
  this->apply_advertising_();
  this->save_target_pref_(m.instance);
#ifndef USE_EF_RPC_BACKEND
  this->save_target_ip_pref_(m.instance, m.ip);  // PLAN_C1
  this->target_lost_ = false;
  this->target_suspect_ = false;
#endif
  return true;
}

// Upload the EcoFlow CA bundle to the meter and rewrite ssl_ca (see header).
// Runs in the worker task (or the BLE inline fallback), never on the async path's
// main loop.
std::string EfPro3emProxy::install_ecoflow_ca_(const std::string &req, const std::string &ip) {
  static constexpr size_t CHUNK = 1024;
  bool ok = false;
  std::string out = install_ca_and_rewrite(
      req, std::string(ECOFLOW_CA_BUNDLE), CHUNK,
      [this, &ip](const std::string &frame) { return this->forward_http_(frame, ip); }, &ok);
  if (ok)
    ESP_LOGI(TAG, "  EcoFlow CA installed on %s (%u bytes); MQTT ssl_ca -> user_ca.pem", ip.c_str(),
             (unsigned) (sizeof(ECOFLOW_CA_BUNDLE) - 1));
  else
    ESP_LOGW(TAG, "  EcoFlow CA upload to %s failed; MQTT ssl_ca -> \"*\" (TLS without validation)", ip.c_str());
  return out;
}

// ===========================================================================
// minimal HTTP POST /rpc over a raw lwIP socket
// ===========================================================================
#ifndef USE_EF_RPC_BACKEND
// PLAN_C1: connect bounded by timeout_ms (non-blocking connect + select), then back to a
// blocking socket for the unchanged send/recv path. False on refusal, timeout or error.
static bool connect_bounded(int sock, const struct sockaddr_in &dest, uint32_t timeout_ms) {
  const int fl = ::fcntl(sock, F_GETFL, 0);
  if (fl < 0 || ::fcntl(sock, F_SETFL, fl | O_NONBLOCK) < 0)
    return false;
  bool ok = false;
  if (::connect(sock, (const struct sockaddr *) &dest, sizeof(dest)) == 0) {
    ok = true;
  } else if (errno == EINPROGRESS) {
    fd_set wset;
    FD_ZERO(&wset);
    FD_SET(sock, &wset);
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    // ::select -- inside namespace esphome, plain `select` names the ESPHome select component.
    if (::select(sock + 1, nullptr, &wset, nullptr, &tv) > 0) {
      int err = 0;
      socklen_t len = sizeof(err);
      ok = ::getsockopt(sock, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0;
    }
  }
  if (::fcntl(sock, F_SETFL, fl) < 0)
    ok = false;
  return ok;
}

std::string EfPro3emProxy::forward_http_(const std::string &req_json, const std::string &ip,
                                         uint32_t connect_timeout_ms) {
#else
std::string EfPro3emProxy::forward_http_(const std::string &req_json, const std::string &ip) {
#endif
  if (ip.empty())
    return "";

  int sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (sock < 0) {
    ESP_LOGW(TAG, "socket() failed");
    return "";
  }

  struct timeval tv;
  tv.tv_sec = 4;
  tv.tv_usec = 0;
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  struct sockaddr_in dest;
  memset(&dest, 0, sizeof(dest));
  dest.sin_family = AF_INET;
  dest.sin_port = htons(80);
  inet_aton(ip.c_str(), &dest.sin_addr);

#ifndef USE_EF_RPC_BACKEND
  if (connect_timeout_ms > 0) {
    if (!connect_bounded(sock, dest, connect_timeout_ms)) {
      ESP_LOGD(TAG, "connect(%s:80) failed or timed out after %u ms", ip.c_str(), (unsigned) connect_timeout_ms);
      ::close(sock);
      return "";
    }
  } else
#endif
  if (::connect(sock, (struct sockaddr *) &dest, sizeof(dest)) != 0) {
    ESP_LOGW(TAG, "connect(%s:80) failed", ip.c_str());
    ::close(sock);
    return "";
  }

  std::string reqline = std::string("POST /rpc HTTP/1.1\r\n") + "Host: " + ip + "\r\n" +
                        "Content-Type: application/json\r\n" + "Content-Length: " + std::to_string(req_json.size()) +
                        "\r\n" + "Connection: close\r\n\r\n" + req_json;

  if (::send(sock, reqline.data(), reqline.size(), 0) < 0) {
    ESP_LOGW(TAG, "send() failed");
    ::close(sock);
    return "";
  }

  // Read the whole response (Connection: close -> read until EOF).
  std::string raw;
  char buf[512];
  while (true) {
    int r = ::recv(sock, buf, sizeof(buf), 0);
    if (r > 0) {
      raw.append(buf, r);
      if (raw.size() > 64 * 1024)  // safety cap
        break;
    } else {
      break;  // 0 = closed, <0 = timeout/error
    }
  }
  ::close(sock);

  auto hdr_end = raw.find("\r\n\r\n");
  if (hdr_end == std::string::npos)
    return "";
  return raw.substr(hdr_end + 4);
}

// ===========================================================================
// mDNS discovery
// ===========================================================================
// Asynchronous PTR query: the 2 s listen window runs inside the mDNS task, the
// main loop only polls for completion (a blocking mdns_query_ptr stalled BLE).
bool EfPro3emProxy::mdns_start_scan_() {
  if (this->mdns_search_ != nullptr)
    return false;  // previous query still running -> retry next loop
#ifndef USE_EF_RPC_BACKEND
  // PLAN_C1: cap from the free internal 8-bit heap (20..100; the pool mDNS allocates from,
  // without the 32-bit-only IRAM heap); every answer is a heap block chain.
  this->browse_cap_ = browse_max_results(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  this->mdns_search_ =
      mdns_query_async_new(nullptr, "_shelly", "_tcp", MDNS_TYPE_PTR, 2000, this->browse_cap_, nullptr);
#else
  this->mdns_search_ = mdns_query_async_new(nullptr, "_shelly", "_tcp", MDNS_TYPE_PTR, 2000, 20, nullptr);
#endif
  if (this->mdns_search_ == nullptr) {
    ESP_LOGD(TAG, "mdns_query_async_new failed; retrying in %us", (unsigned) (STARTUP_SCAN_INTERVAL_MS / 1000));
    return false;
  }
  return true;
}

void EfPro3emProxy::mdns_poll_scan_() {
  if (this->mdns_search_ == nullptr)
    return;
  mdns_result_t *results = nullptr;
  if (!mdns_query_async_get_results(this->mdns_search_, 0, &results, nullptr))
    return;  // still running
  // Delete the finished search first; the results stay owned by us.
  mdns_query_async_delete(this->mdns_search_);
  this->mdns_search_ = nullptr;
  this->process_mdns_results_(results);
  if (results != nullptr)
    mdns_query_results_free(results);
}

#ifndef USE_EF_RPC_BACKEND
// PLAN_C1: every IPv4 of an mDNS address list as dotted strings, appended in list order
// (IPv4 only, limitations 6). pick_target_ip() chooses among them.
static void append_ipv4s(const mdns_ip_addr_t *a, std::vector<std::string> &out) {
  for (; a != nullptr; a = a->next) {
    if (a->addr.type == ESP_IPADDR_TYPE_V4) {
      char ipbuf[16];
      esp_ip4_addr_t v4 = a->addr.u_addr.ip4;
      snprintf(ipbuf, sizeof(ipbuf), IPSTR, IP2STR(&v4));
      out.emplace_back(ipbuf);
    }
  }
}
#endif

// results may be nullptr (nothing found): then only the select/auto-select part runs.
void EfPro3emProxy::process_mdns_results_(mdns_result_t *results) {
  size_t before = this->meters_.size();
#ifndef USE_EF_RPC_BACKEND
  unsigned answers = 0;  // PLAN_C1: raw answer count for the debug line below
#endif
  for (mdns_result_t *r = results; r != nullptr; r = r->next) {
#ifndef USE_EF_RPC_BACKEND
    answers++;
#endif
    if (r->instance_name == nullptr)
      continue;
    std::string instance = r->instance_name;

    // IPv4 of this result
    std::string ip;
#ifndef USE_EF_RPC_BACKEND
    // PLAN_C1: a meter may announce several IPv4s (Ethernet + WiFi) in varying order;
    // the selected target keeps its IP while it is among them (no flip, no NVS write).
    // Only while the target is healthy: a lost/suspect target may move to the first IPv4.
    {
      std::vector<std::string> ips;
      append_ipv4s(r->addr, ips);
      const bool keep = instance == this->target_instance_ && !this->target_lost_ && !this->target_suspect_;
      ip = pick_target_ip(ips, keep ? this->target_ip_ : std::string());
    }
#else
    for (mdns_ip_addr_t *a = r->addr; a != nullptr; a = a->next) {
      if (a->addr.type == ESP_IPADDR_TYPE_V4) {
        char ipbuf[16];
        esp_ip4_addr_t v4 = a->addr.u_addr.ip4;
        snprintf(ipbuf, sizeof(ipbuf), IPSTR, IP2STR(&v4));
        ip = ipbuf;
        break;
      }
    }
#endif
    if (ip.empty())
      continue;

    // TXT "app" if present
    std::string app;
    for (size_t i = 0; i < r->txt_count; i++) {
      if (r->txt[i].key != nullptr && std::string(r->txt[i].key) == "app" && r->txt[i].value != nullptr) {
        app = r->txt[i].value;
        break;
      }
    }

    // Filter to the 3-phase EM family: app contains "3EM" (Pro3EM, Pro3EMEF,
    // 3EM Gen3 ...). Fall back to the instance label when no app TXT is present.
    std::string hay = to_upper(!app.empty() ? app : instance);
    if (hay.find("3EM") == std::string::npos)
      continue;

    // MAC = token after the last '-' in the instance label.
    std::string mac;
    auto dash = instance.find_last_of('-');
    if (dash != std::string::npos && instance.size() - dash - 1 == 12)
      mac = to_upper(instance.substr(dash + 1));
    if (mac.size() != 12)
      continue;  // cannot derive a usable identity

    DiscoveredMeter m;
    m.instance = instance;
    m.ip = ip;
    m.mac = mac;
    m.app = app;
    bool is_new = this->meters_.find(instance) == this->meters_.end();
    this->meters_[instance] = m;
    if (is_new)
      ESP_LOGI(TAG, "Discovered 3EM meter: %s @ %s (app=%s)", instance.c_str(), ip.c_str(),
               app.empty() ? "?" : app.c_str());
#ifndef USE_EF_RPC_BACKEND
    // PLAN_C1: follow the selected target to a new IP (DHCP); select_target() is
    // idempotent for the same instance and would keep the old one.
    if (instance == this->target_instance_ && (ip != this->target_ip_ || this->target_suspect_))
      this->update_target_ip_(ip);
#endif
  }
#ifndef USE_EF_RPC_BACKEND
  ESP_LOGD(TAG, "mDNS browse: %u _shelly._tcp answer(s) (max %u), %u 3EM meter(s) known", answers,
           (unsigned) this->browse_cap_, (unsigned) this->meters_.size());
#endif

#ifdef USE_SELECT
  // Publish options to the select FIRST, so the following publish_state() uses
  // a valid option (otherwise the select rejects it with "Invalid option").
  if (this->meters_.size() != before)
    this->publish_select_options_();
#endif

  // Auto-select while nothing is chosen yet. Prefer the persisted target (the
  // meter the user onboarded) so a reboot keeps the same EcoFlow identity. If a
  // saved target exists but hasn't been rediscovered yet, WAIT for it rather than
  // grabbing a different meter. With no saved target (first-ever setup), fall back
  // to the first discovered meter. The user can override via the web UI / HA select.
  if (this->target_instance_.empty() && !this->meters_.empty()) {
    std::string pick;
    if (!this->saved_target_.empty()) {
      if (this->meters_.count(this->saved_target_) != 0)
        pick = this->saved_target_;  // saved meter is back -> restore it
      // else: keep waiting for the saved meter to appear
    } else {
      pick = this->meters_.begin()->first;  // no saved choice yet -> first found
    }
    if (!pick.empty()) {
      this->select_target(pick);
#ifdef USE_SELECT
      if (this->target_select_ != nullptr)
        this->target_select_->publish_state(this->target_instance_);
#endif
    }
  }
}

#ifdef USE_SELECT
void EfPro3emProxy::publish_select_options_() {
  if (this->target_select_ == nullptr)
    return;
  // SelectTraits stores const char* that must outlive the select; the meters_
  // map keys are stable storage (we never erase), so point at their c_str().
  FixedVector<const char *> opts;
  opts.init(this->meters_.size());
  for (auto &kv : this->meters_)
    opts.push_back(kv.first.c_str());
  this->target_select_->traits.set_options(opts);
  ESP_LOGD(TAG, "Published %u target option(s) to the select", (unsigned) opts.size());
  if (!this->target_instance_.empty())
    this->target_select_->publish_state(this->target_instance_);
}
#endif

#ifndef USE_EF_RPC_BACKEND
// ===========================================================================
// PLAN_C1: fast reconnect to the saved / selected target (forward mode)
// ===========================================================================
// Runs from discovery_tick_(). Attempts run at boot while the saved target is not
// selected yet, and while the selected target is lost (its last forward got no answer)
// or suspect (another device answers at its IP), one per FastDiscovery::RETRY_MS until
// the flag is cleared (answer from the target, select_target(), update_target_ip_()).
// The last-IP probe runs once per boot (FastDiscovery).
void EfPro3emProxy::fast_tick_() {
  this->poll_fast_query_();
  const bool boot = !this->saved_target_.empty() && this->target_instance_.empty();
  if (!boot && !this->target_lost_ && !this->target_suspect_)
    return;
  // One mDNS search at a time: a running browse (<= 2 s) would compete with the one
  // targeted answer for the 16-slot mDNS rx queue and would take the SRV record (the
  // mDNS parser hands it to the first matching search only). A running search cannot
  // be cancelled (mdns_query_async_delete() refuses until it ended), so wait for it.
  if (this->mdns_search_ != nullptr || !esphome::network::is_connected())
    return;
  const bool with_probe = boot && !this->saved_ip_.empty() && this->fwd_task_ != nullptr;
  if (!this->fast_.start(App.get_loop_component_start_time(), with_probe))
    return;
  this->fast_target_ = boot ? this->saved_target_ : this->target_instance_;
  const bool probe = this->fast_.step() == FastStep::PROBE;
  ESP_LOGD(TAG, "Fast reconnect #%u for %s: %s", (unsigned) this->fast_.attempts(), this->fast_target_.c_str(),
           probe ? "probing the last IP" : "mDNS SRV query");
  if (probe)
    this->start_probe_();
  else
    this->start_fast_query_(FastStep::SRV);
}

void EfPro3emProxy::start_probe_() {
  RpcOrigin origin;
  origin.transport = RpcTransport::INTERNAL;
  origin.internal = InternalKind::PROBE;
  auto *job = new ForwardJob{"{\"id\":0,\"src\":\"ef_proxy\",\"method\":\"Shelly.GetDeviceInfo\"}", "0",
                             this->saved_ip_, std::move(origin)};
  job->connect_timeout_ms = PROBE_CONNECT_TIMEOUT_MS;
  if (xQueueSend(this->fwd_req_q_, &job, 0) != pdTRUE) {
    delete job;  // worker busy: skip the probe, ask mDNS
    this->fast_.probe_done(false);
    this->start_fast_query_(FastStep::SRV);
  }
}

void EfPro3emProxy::on_probe_result_(const std::string &resp, const std::string &ip) {
  if (this->fast_.step() != FastStep::PROBE)
    return;  // stale (attempt already over)
  const std::string &instance = this->fast_target_;
  const ProbeResult pr = check_device_info(resp, instance);
  if (pr.verdict == ProbeVerdict::MATCH) {
    ESP_LOGI(TAG, "Saved target %s answered at its last IP %s", instance.c_str(), ip.c_str());
    this->fast_.probe_done(true);
    this->adopt_found_(instance, ip, pr.app);
    return;
  }
  ESP_LOGI(TAG, "Saved target not at its last IP %s (%s); asking mDNS", ip.c_str(),
           pr.verdict == ProbeVerdict::MISMATCH ? "another device answered" : "no answer");
  this->fast_.probe_done(false);
  this->start_fast_query_(FastStep::SRV);
}

#ifdef USE_EF_IDENTITY_PATCH
// PLAN_C3 (D5): arm the 10 s install timer after an accepted EcoFlow MQTT.SetConfig.
// A fresh onboarding replaces a pending timer (same name) and resets the retry count.
void EfPro3emProxy::schedule_identity_patch_() {
  this->idpatch_ip_ = this->target_ip_;
  this->idpatch_retries_ = 0;
  this->set_timeout("ef_idpatch", 10000, [this] { this->start_identity_patch_(); });
  ESP_LOGD(TAG, "identity patch script: install on %s in 10 s", this->idpatch_ip_.c_str());
}

// PLAN_C3 (D5): at fire time, enqueue the INTERNAL install job unless the target moved,
// turned suspect, there is no worker, or no script is embedded. Queue full -> one retry.
void EfPro3emProxy::start_identity_patch_() {
  if (this->target_ip_ != this->idpatch_ip_) {
    ESP_LOGD(TAG, "identity patch script: target IP changed since scheduling, not installed");
    return;
  }
  if (this->target_suspect_) {
    ESP_LOGD(TAG, "identity patch script: target suspect, not installed");
    return;
  }
  if (this->fwd_task_ == nullptr || this->identity_patch_code_ == nullptr) {
    ESP_LOGD(TAG, "identity patch script: no worker or no script, not installed");
    return;
  }
  RpcOrigin origin;
  origin.transport = RpcTransport::INTERNAL;
  origin.internal = InternalKind::IDENTITY_PATCH;
  auto *job = new ForwardJob{"", "0", this->idpatch_ip_, std::move(origin)};
  if (xQueueSend(this->fwd_req_q_, &job, 0) != pdTRUE) {
    delete job;  // worker busy
    if (this->idpatch_retries_++ == 0) {
      this->set_timeout("ef_idpatch", 10000, [this] { this->start_identity_patch_(); });
      ESP_LOGD(TAG, "identity patch script: worker busy, retry in 10 s");
    } else {
      ESP_LOGW(TAG, "identity patch script: worker busy, not installed");
    }
  }
}

// PLAN_C3 (Step 6, NB1b): log against the IP the install actually ran on (job snapshot),
// not idpatch_ip_, which a second onboarding may have overwritten mid-install.
void EfPro3emProxy::on_identity_patch_result_(const std::string &resp, const std::string &ip) {
  const size_t sp = resp.find(' ');
  const std::string outcome = resp.substr(0, sp);
  const std::string rest = sp == std::string::npos ? std::string() : resp.substr(sp + 1);
  if (outcome == "INSTALLED")
    ESP_LOGI(TAG, "Identity patch script installed on %s (script %s)", ip.c_str(), rest.c_str());
  else if (outcome == "CURRENT")
    ESP_LOGI(TAG, "Identity patch script on %s already current (script %s)", ip.c_str(), rest.c_str());
  else
    ESP_LOGW(TAG, "Identity patch script on %s failed at step '%s'", ip.c_str(), rest.c_str());
}
#endif

void EfPro3emProxy::start_fast_query_(FastStep step) {
  if (step == FastStep::SRV) {
    this->fast_search_ = mdns_query_async_new(this->fast_target_.c_str(), "_shelly", "_tcp", MDNS_TYPE_SRV,
                                              FAST_QUERY_MS, 1, nullptr);
  } else {
    this->fast_search_ =
        mdns_query_async_new(this->fast_host_.c_str(), nullptr, nullptr, MDNS_TYPE_A, FAST_QUERY_MS, 1, nullptr);
  }
  if (this->fast_search_ == nullptr) {
    ESP_LOGD(TAG, "Fast reconnect: mdns_query_async_new failed; next attempt in %u s",
             (unsigned) (FastDiscovery::RETRY_MS / 1000));
    this->fast_.abort();
  }
}

void EfPro3emProxy::poll_fast_query_() {
  if (this->fast_search_ == nullptr)
    return;
  mdns_result_t *results = nullptr;
  if (!mdns_query_async_get_results(this->fast_search_, 0, &results, nullptr))
    return;  // still running
  mdns_query_async_delete(this->fast_search_);
  this->fast_search_ = nullptr;
  std::vector<std::string> ips;
  std::string host;
  for (mdns_result_t *r = results; r != nullptr; r = r->next) {
    if (ips.empty())
      append_ipv4s(r->addr, ips);  // IPv4s of the first result that has any
    if (host.empty() && r->hostname != nullptr)
      host = r->hostname;
  }
  if (results != nullptr)
    mdns_query_results_free(results);
  const std::string &instance = this->fast_target_;
  // Keep the target IP while the meter still announces it and the target is healthy (see browse).
  const bool keep = instance == this->target_instance_ && !this->target_lost_ && !this->target_suspect_;
  const std::string ip = pick_target_ip(ips, keep ? this->target_ip_ : std::string());
  const FastStep step = this->fast_.step();
  if (step == FastStep::SRV) {
    if (this->fast_.srv_done(!ip.empty(), !host.empty()) == FastStep::A) {
      this->fast_host_ = host;
      ESP_LOGD(TAG, "Fast reconnect: SRV for %s -> host %s without address; A query", instance.c_str(), host.c_str());
      this->start_fast_query_(FastStep::A);
      return;
    }
  } else if (step == FastStep::A) {
    this->fast_.a_done();
  } else {
    return;  // stale
  }
  if (ip.empty()) {
    ESP_LOGD(TAG, "Fast reconnect: %s not found via mDNS; next attempt in %u s (browse continues)", instance.c_str(),
             (unsigned) (FastDiscovery::RETRY_MS / 1000));
    return;
  }
  ESP_LOGI(TAG, "Fast reconnect: %s @ %s (mDNS %s query)", instance.c_str(), ip.c_str(),
           step == FastStep::SRV ? "SRV" : "A");
  this->adopt_found_(instance, ip, "");
}

void EfPro3emProxy::adopt_found_(const std::string &instance, const std::string &ip, const std::string &app) {
  const std::string mac = mac_from_instance(instance);
  if (mac.empty() || ip.empty())
    return;
  auto it = this->meters_.find(instance);
  const bool is_new = it == this->meters_.end();
  DiscoveredMeter m;
  m.instance = instance;
  m.ip = ip;
  m.mac = mac;
  m.app = !app.empty() ? app : (is_new ? std::string() : it->second.app);
  this->meters_[instance] = m;
#ifdef USE_SELECT
  if (is_new)
    this->publish_select_options_();
#endif
  if (this->target_instance_.empty()) {
    if (instance != this->saved_target_)
      return;
    this->select_target(instance);
#ifdef USE_SELECT
    if (this->target_select_ != nullptr)
      this->target_select_->publish_state(this->target_instance_);
#endif
  } else if (instance == this->target_instance_ && (ip != this->target_ip_ || this->target_suspect_)) {
    this->update_target_ip_(ip);  // moved, or confirmed again at a suspect IP
  }
}

// ===========================================================================
// PLAN_C1: saved target IP (forward mode)
// ===========================================================================
void EfPro3emProxy::set_saved_target_ip(const std::string &ip) {
  if (this->saved_target_.empty() || !parse_ipv4(ip).has_value()) {
    ESP_LOGW(TAG, "set_saved_target_ip(%s) ignored: no saved target or not an IPv4", ip.c_str());
    return;
  }
  this->saved_ip_.clear();  // force the write
  this->save_target_ip_pref_(this->saved_target_, ip);
  global_preferences->sync();
  ESP_LOGI(TAG, "Saved target IP set to %s (used at the next boot)", ip.c_str());
}

void EfPro3emProxy::update_target_ip_(const std::string &ip) {
  if (ip == this->target_ip_)
    ESP_LOGI(TAG, "Target %s confirmed at %s; forwarding resumed", this->target_instance_.c_str(), ip.c_str());
  else
    ESP_LOGI(TAG, "Target %s moved: %s -> %s", this->target_instance_.c_str(), this->target_ip_.c_str(), ip.c_str());
  this->target_ip_ = ip;
  this->target_lost_ = false;
  this->target_suspect_ = false;
  this->mqtt_poll_now_ = true;  // fresh meter MQTT state from the new address
  this->save_target_ip_pref_(this->target_instance_, ip);
}
#endif

void EfPro3emProxy::rescan() {
  this->scan_now_ = true;  // force a scan on the next loop
}

#ifdef USE_SELECT
void EfTargetSelect::control(const std::string &value) {
  if (this->parent_ != nullptr && this->parent_->select_target(value))
    this->publish_state(value);
}
void EfTargetSelect::dump_config() { LOG_SELECT("", "EcoFlow proxy target", this); }
#endif

#ifdef USE_SWITCH
void EfBleSwitch::dump_config() { LOG_SWITCH("", "EcoFlow proxy BLE", this); }

// The proxy publishes the state (also after auto-off / external ble.disable).
void EfBleSwitch::write_state(bool state) {
  if (this->parent_ != nullptr)
    this->parent_->request_ble(state);
}
#endif

}  // namespace esphome::ef_pro3em_proxy

#endif  // USE_ESP32
