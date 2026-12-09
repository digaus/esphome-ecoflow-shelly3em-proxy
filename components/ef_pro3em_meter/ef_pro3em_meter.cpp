#include "ef_pro3em_meter.h"

#ifdef USE_ESP32

#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"
#ifdef USE_WIFI
#include "esphome/components/wifi/wifi_component.h"
#endif

#include <esp_heap_caps.h>
#include <esp_timer.h>
#ifdef USE_EF_METER_MDNS
#include <mdns.h>
#include "esphome/core/application.h"
#endif

#include <cmath>
#include <cstdio>
#include <ctime>
#include <strings.h>
#include <vector>

namespace esphome::ef_pro3em_meter {

ESPHOME_LOG_TAG(TAG, "ef_pro3em_meter");

static const char *const STATE_NO_DATA = "no data";
static const char *const STATE_OK = "ok";
static const char *const STATE_STALE = "stale";
// Older clock values mean "not synced yet" (2024-01-01T00:00:00Z).
static constexpr time_t MIN_VALID_UNIXTIME = 1704067200;

const EfPro3emMeter::Handler EfPro3emMeter::HANDLERS[EfPro3emMeter::NUM_HANDLERS] = {
    {"EM.GetStatus", &EfPro3emMeter::rpc_em_status_},
    {"EMData.GetStatus", &EfPro3emMeter::rpc_emdata_status_},
    {"Shelly.GetStatus", &EfPro3emMeter::rpc_shelly_status_},
    {"Shelly.ListMethods", &EfPro3emMeter::rpc_list_methods_},
    {"Shelly.Reboot", &EfPro3emMeter::rpc_reboot_},
    {"WiFi.GetStatus", &EfPro3emMeter::rpc_wifi_status_},
    {"WiFi.Scan", &EfPro3emMeter::rpc_wifi_scan_},
    {"MQTT.SetConfig", &EfPro3emMeter::rpc_mqtt_set_config_},
    {"MQTT.GetConfig", &EfPro3emMeter::rpc_mqtt_get_config_},
    {"MQTT.GetStatus", &EfPro3emMeter::rpc_mqtt_status_},
    {"BLE.SetConfig", &EfPro3emMeter::rpc_ack_set_config_},
    {"Sys.SetConfig", &EfPro3emMeter::rpc_ack_set_config_},
    {"Script.List", &EfPro3emMeter::rpc_script_list_},
    {"Script.Create", &EfPro3emMeter::rpc_script_create_},
    {"Script.PutCode", &EfPro3emMeter::rpc_script_put_code_},
    {"Script.Start", &EfPro3emMeter::rpc_script_start_},
    {"Script.Stop", &EfPro3emMeter::rpc_script_stop_},
};
// Answered by EfPro3emProxy::dispatch_sync() itself (handle_rpc returns false).
static const char *const BASE_METHODS[] = {"Shelly.GetDeviceInfo", "Shelly.CheckForUpdate", "Shelly.Update",
                                           "WiFi.SetConfig"};

// ===========================================================================
// lifecycle
// ===========================================================================
void EfPro3emMeter::setup() {
  if (this->identity_mac_invalid_)
    ESP_LOGE(TAG, "invalid identity_mac (not 12 hex digits), using the ESP WiFi MAC %s", this->identity_mac().c_str());
  this->mqtt_pref_ = global_preferences->make_preference<MqttPref>(fnv1_hash("ef_pro3em_meter_mqtt_v1"));
  MqttPref p{};
  std::string stored_mac;
  if (this->mqtt_pref_.load(&p) && mqtt_from_pref(p, &this->mqtt_, &stored_mac)) {
    // Never log the password, only whether one is set.
    ESP_LOGI(TAG, "MQTT config restored: enable=%s server=%s client_id=%s pass_set=%s", YESNO(this->mqtt_.enable),
             this->mqtt_.server.c_str(), this->mqtt_.client_id.c_str(), YESNO(!this->mqtt_.pass.empty()));
    if (stored_mac != this->identity_mac())
      ESP_LOGW(TAG, "Stored MQTT credentials belong to identity %s, current identity is %s: re-onboard in the app",
               stored_mac.c_str(), this->identity_mac().c_str());
    // Only where MQTT.SetConfig can arm, i.e. in a build with the MQTT client.
    if (this->mqtt_link_ != nullptr && this->mqtt_.enable && !this->mqtt_.armed)
      ESP_LOGW(TAG, "MQTT config not armed (stored by an older firmware or a build without the MQTT client): "
                    "the MQTT client will not connect. Re-arm with MQTT.SetConfig "
                    "(e.g. {\"config\":{\"enable\":true}}) or re-onboard in the app");
  }
  this->script_pref_ = global_preferences->make_preference<ScriptPref>(fnv1_hash("ef_pro3em_meter_script_v1"));
  ScriptPref sp{};
  if (this->script_pref_.load(&sp) && script_from_pref(sp, &this->script_))
    ESP_LOGI(TAG, "Script slot restored: name=%s heartbeat=%s (not running; code is not persisted)",
             this->script_.name.empty() ? "null" : this->script_.name.c_str(), YESNO(this->script_.hb.ok));
  if (this->source_ != nullptr)
    this->source_->setup(this);
  if (this->mqtt_link_ != nullptr)
    this->mqtt_link_->on_config_changed(this->mqtt_);
}

void EfPro3emMeter::loop() {
  if (this->source_ != nullptr)
    this->source_->loop();
  // Latch the timeout long before (now - last_ok_ms_) can wrap (2^32 ms, ~49.7 days),
  // so a source that stays dead that long is not served as live again.
  if (this->ever_ok_ && !this->timed_out_ && (millis() - this->last_ok_ms_) >= this->stale_timeout_)
    this->timed_out_ = true;
  const char *st = this->source_state();
  if (st != this->logged_state_) {
    const char *policy = this->on_stale_ == StalePolicy::ZERO ? "serving 0 W" : "holding last values";
    if (st == STATE_STALE && this->forced_stale_) {
      ESP_LOGW(TAG, "Source stale: marked by the source (%s; %u failed acquisitions so far)", policy,
               (unsigned) this->fail_count_);
    } else if (st == STATE_STALE) {
      ESP_LOGW(TAG, "Source stale: no valid sample for %u ms (%s)", (unsigned) this->stale_timeout_, policy);
    } else {
      ESP_LOGI(TAG, "Source state: %s", st);
    }
    this->logged_state_ = st;
  }
#ifdef USE_EF_METER_MDNS
  this->announce_tick_();
#endif
}

#ifdef USE_EF_METER_MDNS
// PLAN_C1 Task 6: register the EcoFlow identity as _shelly._tcp and _http._tcp next to
// ESPHome's own services (host name and ESPHome services unchanged). Only after
// App.is_setup_complete(): ESPHome's mdns component calls mdns_init() in its setup()
// (AFTER_CONNECTION), and loop() of this component already runs before that. Only
// mdns_service_add() is called: it returns ESP_ERR_INVALID_STATE while mDNS is not
// initialised, whereas other mdns_* calls (e.g. mdns_service_exists_with_instance())
// take the service semaphore unconditionally, which is NULL before mdns_init().
// mdns_service_add() adds the service synchronously under the mDNS service lock (no
// wait on the mDNS task in mDNS 1.15.0, mdns_responder.c:848-882); errors return at once.
void EfPro3emMeter::announce_tick_() {
  if (this->announce_finished_ || !App.is_setup_complete() || this->proxy_ == nullptr ||
      this->proxy_->ef_id().empty())
    return;
  const uint32_t now = millis();
  if (this->announce_tried_ && now - this->announce_last_try_ < ANNOUNCE_RETRY_MS)
    return;
  this->announce_tried_ = true;
  this->announce_last_try_ = now;
  const AnnounceSpec spec =
      build_announce(this->proxy_->ef_id(), this->announce_app_, this->announce_ver_, this->announce_port_);
  if (!announce_valid(spec)) {
    ESP_LOGE(TAG, "mDNS announce: invalid record set for %s; not announced", spec.instance.c_str());
    this->announce_finished_ = true;  // configuration problem: do not retry
    return;
  }
  std::vector<mdns_txt_item_t> txt;
  for (const auto &kv : spec.txt)
    txt.push_back(mdns_txt_item_t{kv.first.c_str(), kv.second.c_str()});
  for (size_t i = 0; i < ANNOUNCE_SERVICE_COUNT; i++) {
    if (this->announce_svc_done_[i])
      continue;  // registered in an earlier try
    const char *svc = ANNOUNCE_SERVICES[i];
    const esp_err_t err = mdns_service_add(spec.instance.c_str(), svc, "_tcp", spec.port, txt.data(), txt.size());
    if (err == ESP_OK) {
      this->announce_svc_done_[i] = true;
      continue;
    }
    if (err == ESP_ERR_INVALID_STATE) {
      // mDNS not running (yet): retry, no limit (returns at once). Logged once, so a
      // dead mDNS (mdns_init() failed) is not silent (code review cycle 1 Tasks 5-6 NB2).
      if (!this->announce_mdns_down_)
        ESP_LOGD(TAG, "mDNS announce: mDNS not running; retrying every %u s", (unsigned) (ANNOUNCE_RETRY_MS / 1000));
      this->announce_mdns_down_ = true;
      return;
    }
    this->announce_mdns_down_ = false;
    this->announce_failures_++;
    if (this->announce_failures_ >= ANNOUNCE_MAX_FAILURES) {
      ESP_LOGE(TAG, "mDNS announce %s.%s._tcp failed: %s; giving up after %u errors", spec.instance.c_str(), svc,
               esp_err_to_name(err), (unsigned) this->announce_failures_);
      this->announce_finished_ = true;
    } else {
      ESP_LOGW(TAG, "mDNS announce %s.%s._tcp failed: %s; retrying in %u s", spec.instance.c_str(), svc,
               esp_err_to_name(err), (unsigned) (ANNOUNCE_RETRY_MS / 1000));
    }
    return;
  }
  this->announce_finished_ = true;
  this->announce_mdns_down_ = false;
  ESP_LOGI(TAG, "mDNS: announcing %s as _shelly._tcp and _http._tcp on port %u (gen=2 app=%s ver=%s)",
           spec.instance.c_str(), (unsigned) spec.port, this->announce_app_.c_str(), this->announce_ver_.c_str());
}
#endif

void EfPro3emMeter::dump_config() {
  ESP_LOGCONFIG(TAG, "EcoFlow virtual meter:");
  ESP_LOGCONFIG(TAG, "  identity MAC: %s%s", this->identity_mac().c_str(),
                this->identity_mac_.empty() ? " (ESP WiFi MAC)" : "");
  ESP_LOGCONFIG(TAG, "  nominal voltage: %.1f V  frequency: %.1f Hz", this->opts_.nominal_voltage,
                this->opts_.frequency);
  ESP_LOGCONFIG(TAG, "  stale timeout: %u ms  on_stale: %s", (unsigned) this->stale_timeout_,
                this->on_stale_ == StalePolicy::ZERO ? "zero" : "hold");
  ESP_LOGCONFIG(TAG, "  source: %s", this->source_ != nullptr ? this->source_->source_name() : "none (lambda feed)");
  if (this->source_ != nullptr)
    this->source_->dump_config();
  ESP_LOGCONFIG(TAG, "  samples: %u  failed acquisitions: %u", (unsigned) this->sample_seq_,
                (unsigned) this->fail_count_);
  ESP_LOGCONFIG(TAG, "  MQTT config stored: %s  MQTT client: %s", YESNO(this->mqtt_configured()),
                this->mqtt_link_ != nullptr ? "yes" : "no (MQTT.GetStatus reports connected:false)");
  ESP_LOGCONFIG(TAG, "  script slot: %s%s", this->script_.exists ? "exists" : "empty",
                this->script_.running ? ", running" : "");
#ifdef USE_EF_METER_MDNS
  // Code review cycle 1 Tasks 5-6 NB2: registered only if every service is; failed after
  // the give-up path (also partial); otherwise pending, with the cause if mDNS is down.
  bool all_done = true;
  for (size_t i = 0; i < ANNOUNCE_SERVICE_COUNT; i++)
    all_done = all_done && this->announce_svc_done_[i];
  const char *status = all_done                    ? "registered"
                       : this->announce_finished_  ? "failed"
                       : this->announce_mdns_down_ ? "pending (mDNS not running)"
                                                   : "pending";
  ESP_LOGCONFIG(TAG, "  mDNS announce: _shelly._tcp + _http._tcp, port %u (%s)", (unsigned) this->announce_port_,
                status);
#endif
}

std::string EfPro3emMeter::identity_mac() {
  if (!this->identity_mac_.empty())
    return this->identity_mac_;
  uint8_t mac[6];
  get_mac_address_raw(mac);
  char buf[13];
  snprintf(buf, sizeof(buf), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  return buf;
}

// ===========================================================================
// data sink + stale policy
// ===========================================================================
void EfPro3emMeter::publish_sample(const SampleIn &s) {
  for (const auto &ph : s.ph) {
    if (!std::isfinite(ph.power)) {
      this->publish_failure();
      return;
    }
  }
  this->last_em_ = derive_em(s, this->opts_);
  EmDataOut d = derive_emdata(s);
  if (d.valid)
    this->last_energy_ = d;
  this->last_ok_ms_ = millis();
  this->ever_ok_ = true;
  this->forced_stale_ = false;
  this->timed_out_ = false;
  this->fail_logged_ = false;
  this->sample_seq_++;
  this->sample_callback_.call();
}

void EfPro3emMeter::publish_failure() {
  this->fail_count_++;
  if (!this->fail_logged_) {  // once per failure streak, not per poll
    ESP_LOGD(TAG, "Source acquisition failed (%u failures since boot)", (unsigned) this->fail_count_);
    this->fail_logged_ = true;
  }
}

void EfPro3emMeter::mark_stale() {
  if (this->ever_ok_)
    this->forced_stale_ = true;
}

bool EfPro3emMeter::is_stale_(uint32_t now) const {
  // The direct comparison covers the time until loop() has latched timed_out_.
  return this->ever_ok_ &&
         (this->forced_stale_ || this->timed_out_ || (now - this->last_ok_ms_) >= this->stale_timeout_);
}

const char *EfPro3emMeter::source_state() const {
  if (!this->ever_ok_)
    return STATE_NO_DATA;
  return this->is_stale_(millis()) ? STATE_STALE : STATE_OK;
}

EmOut EfPro3emMeter::current_em() const {
  if (!this->ever_ok_)
    return stale_zero(EmOut{}, this->opts_);
  if (this->on_stale_ == StalePolicy::ZERO && this->is_stale_(millis()))
    return stale_zero(this->last_em_, this->opts_);
  return this->last_em_;
}

// ===========================================================================
// RPC
// ===========================================================================
bool EfPro3emMeter::handle_rpc(const Call &call, std::string *resp) {
  for (const auto &h : HANDLERS) {
    if (strcasecmp(h.method, call.method.c_str()) == 0) {
      *resp = (this->*h.fn)(call);
      return true;
    }
  }
  return false;  // dispatch_sync() answers the base methods or replies 404
}

std::string EfPro3emMeter::rpc_em_status_(const Call &c) {
  const int id = em_id_param(c.frame);
  if (id < 0)
    return error_envelope(c.id_tok, this->src_(), -103, "Invalid argument 'id'");
  if (id != 0)
    return error_envelope(c.id_tok, this->src_(), -105, "Argument 'id', value " + std::to_string(id) + " not found!");
  return result_envelope(c.id_tok, this->src_(), em_status_json(this->current_em()));
}

std::string EfPro3emMeter::rpc_emdata_status_(const Call &c) {
  const int id = em_id_param(c.frame);
  if (id < 0)
    return error_envelope(c.id_tok, this->src_(), -103, "Invalid argument 'id'");
  if (id != 0 || !this->last_energy_.valid)  // no energy counters from the source (yet)
    return error_envelope(c.id_tok, this->src_(), -105, "Argument 'id', value " + std::to_string(id) + " not found!");
  return result_envelope(c.id_tok, this->src_(), emdata_status_json(this->last_energy_));
}

std::string EfPro3emMeter::shelly_status_result() {
  StatusParts p;
  p.mac = this->proxy_->ef_mac();
  p.em_json = em_status_json(this->current_em());
  if (this->last_energy_.valid)
    p.emdata_json = emdata_status_json(this->last_energy_);
  p.mqtt_connected = this->mqtt_link_ != nullptr && this->mqtt_link_->connected();
  const time_t now = ::time(nullptr);
  if (now >= MIN_VALID_UNIXTIME) {
    p.unixtime = static_cast<int64_t>(now);
    struct tm t;
    localtime_r(&now, &t);
    char hm[8];
    // snprintf instead of strftime: strftime links newlib's tzset/scanf chain (~23 KB Flash).
    snprintf(hm, sizeof(hm), "%02d:%02d", t.tm_hour, t.tm_min);
    p.time_hhmm = hm;
  }
  p.uptime_s = static_cast<uint32_t>(esp_timer_get_time() / 1000000);
  p.ram_size = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
  p.ram_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  p.wifi_json = this->wifi_status_();
  return shelly_status_json(p);
}

std::string EfPro3emMeter::rpc_shelly_status_(const Call &c) {
  return result_envelope(c.id_tok, this->src_(), this->shelly_status_result());
}

std::string EfPro3emMeter::rpc_list_methods_(const Call &c) {
  std::vector<std::string> names;
  for (const char *m : BASE_METHODS)
    names.emplace_back(m);
  for (const auto &h : HANDLERS)
    names.emplace_back(h.method);
  return result_envelope(c.id_tok, this->src_(), list_methods_json(names));
}

std::string EfPro3emMeter::rpc_reboot_(const Call &c) {
  // Human decision (Plan B): never reboot the ESP on request.
  ESP_LOGI(TAG, "Shelly.Reboot ignored (virtual meter; the ESP keeps running)");
  return result_envelope(c.id_tok, this->src_(), "{}");
}

bool EfPro3emMeter::wifi_now_(std::string *ssid, int *channel, int *rssi, std::string *bssid) {
#ifdef USE_WIFI
  auto *w = wifi::global_wifi_component;
  if (w == nullptr || !w->is_connected())
    return false;
  char buf[wifi::SSID_BUFFER_SIZE];
  *ssid = w->wifi_ssid_to(buf);
  *channel = static_cast<int>(w->get_wifi_channel());
  *rssi = w->wifi_rssi();
  const auto b = w->wifi_bssid();
  *bssid = format_bssid(b.data());
  return true;
#else
  return false;
#endif
}

std::string EfPro3emMeter::wifi_status_() {
  std::string ssid, bssid;
  int channel = 0, rssi = 0;
  const bool up = this->wifi_now_(&ssid, &channel, &rssi, &bssid);
  return wifi_status_json(up, up ? this->proxy_->own_ip() : std::string(), ssid, channel, rssi, bssid);
}

std::string EfPro3emMeter::rpc_wifi_status_(const Call &c) {
  return result_envelope(c.id_tok, this->src_(), this->wifi_status_());
}

std::string EfPro3emMeter::rpc_wifi_scan_(const Call &c) {
  // No radio scan (STA + BLE coexistence): report the connected AP only.
  std::string ssid, bssid;
  int channel = 0, rssi = 0;
  const bool up = this->wifi_now_(&ssid, &channel, &rssi, &bssid);
  return result_envelope(c.id_tok, this->src_(), wifi_scan_json(up, ssid, channel, rssi, bssid));
}

std::string EfPro3emMeter::rpc_mqtt_set_config_(const Call &c) {
  MqttConfig next = this->mqtt_;
  std::string err;
  const int rc = parse_mqtt_setconfig(c.frame, &next, &err);
  if (rc != 0) {
    ESP_LOGW(TAG, "MQTT.SetConfig rejected: %s", err.c_str());  // err never contains request values
    return error_envelope(c.id_tok, this->src_(), rc, err);
  }
  // PLAN_B4 Task 5a: armed only by a build with the MQTT client; a build without
  // one stores the config unarmed (also clears an earlier armed flag).
  next.armed = this->mqtt_link_ != nullptr;
  MqttPref p{};
  if (!mqtt_to_pref(next, this->identity_mac(), &p) || !this->mqtt_pref_.save(&p) || !global_preferences->sync()) {
    ESP_LOGE(TAG, "MQTT.SetConfig: storing the config in flash failed");
    return error_envelope(c.id_tok, this->src_(), -114, "Failed to store MQTT config");
  }
  this->mqtt_ = std::move(next);
  // Never log the password, only whether one is set and its length.
  ESP_LOGI(TAG, "MQTT config stored: enable=%s server=%s client_id=%s user=%s topic_prefix=%s pass_set=%s (len %u)",
           YESNO(this->mqtt_.enable), this->mqtt_.server.c_str(), this->mqtt_.client_id.c_str(),
           this->mqtt_.user.c_str(), this->mqtt_.topic_prefix.c_str(), YESNO(!this->mqtt_.pass.empty()),
           (unsigned) this->mqtt_.pass.size());
  if (this->mqtt_link_ != nullptr)
    this->mqtt_link_->on_config_changed(this->mqtt_);
  return result_envelope(c.id_tok, this->src_(), "{\"restart_required\":true}");
}

std::string EfPro3emMeter::rpc_mqtt_get_config_(const Call &c) {
  return result_envelope(c.id_tok, this->src_(), mqtt_config_json(this->mqtt_));  // never contains "pass"
}

std::string EfPro3emMeter::rpc_mqtt_status_(const Call &c) {
  const bool up = this->mqtt_link_ != nullptr && this->mqtt_link_->connected();
  return result_envelope(c.id_tok, this->src_(), up ? "{\"connected\":true}" : "{\"connected\":false}");
}

std::string EfPro3emMeter::rpc_ack_set_config_(const Call &c) {
  ESP_LOGD(TAG, "  %s acknowledged, params ignored (virtual meter)", c.method.c_str());
  return result_envelope(c.id_tok, this->src_(), "{\"restart_required\":false}");
}

// ===========================================================================
// Script.* (PLAN_B4)
// ===========================================================================
std::string EfPro3emMeter::script_reply_(const Call &c, const ScriptResult &r, bool persist) {
  if (r.code != 0)
    return error_envelope(c.id_tok, this->src_(), r.code, r.message);
  if (persist) {
    ScriptPref p = script_to_pref(this->script_);
    if (!this->script_pref_.save(&p) || !global_preferences->sync())
      ESP_LOGW(TAG, "Script slot could not be saved to flash");
  }
  return result_envelope(c.id_tok, this->src_(), r.json);
}

std::string EfPro3emMeter::rpc_script_list_(const Call &c) {
  return script_reply_(c, script_list(this->script_), false);
}

std::string EfPro3emMeter::rpc_script_create_(const Call &c) {
  return script_reply_(c, script_create(&this->script_, c.frame), true);
}

std::string EfPro3emMeter::rpc_script_put_code_(const Call &c) {
  // The code is not logged (it contains the cloud's device id); only its length.
  ScriptResult r = script_put_code(&this->script_, c.frame);
  if (r.created)
    ESP_LOGI(TAG, "Script slot 1 created implicitly by Script.PutCode (no Script.Create seen)");
  ESP_LOGD(TAG, "Script.PutCode: %s, %u chars stored", r.code == 0 ? "ok" : "rejected",
           (unsigned) this->script_.code.size());
  return script_reply_(c, r, r.created);  // persist only a newly created slot
}

std::string EfPro3emMeter::rpc_script_start_(const Call &c) {
  ScriptResult r = script_start(&this->script_, c.frame);
  if (r.created)
    ESP_LOGI(TAG, "Script slot 1 created implicitly by Script.Start (no Script.Create seen)");
  if (r.code == 0)
    ESP_LOGI(TAG, "Script 1 started (heartbeat %s)", this->script_.hb.ok ? "recognised" : "not recognised");
  return script_reply_(c, r, true);  // persists the parsed interval/topic
}

std::string EfPro3emMeter::rpc_script_stop_(const Call &c) {
  ScriptResult r = script_stop(&this->script_, c.frame);
  if (r.code == 0)
    ESP_LOGI(TAG, "Script 1 stopped");
  return script_reply_(c, r, false);
}

}  // namespace esphome::ef_pro3em_meter

#endif  // USE_ESP32
