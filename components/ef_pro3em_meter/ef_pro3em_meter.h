#pragma once
// Virtual meter backend for ef_pro3em_proxy (see __init__.py).
#include "esphome/core/component.h"
#include "esphome/core/helpers.h"
#include "esphome/core/preferences.h"

#ifdef USE_ESP32

#include "esphome/components/ef_pro3em_proxy/ef_pro3em_proxy.h"
#include "esphome/components/ef_pro3em_proxy/log_redact.h"

#include "em_model.h"
#include "em_source.h"
#include "meter_rpc_util.h"
#include "mqtt_link.h"
#include "script_emu.h"
#ifdef USE_EF_METER_MDNS
#include "mdns_announce.h"  // PLAN_C1 Task 6
#endif

#include <functional>
#include <string>

namespace esphome::ef_pro3em_meter {

enum class StalePolicy : uint8_t { ZERO, HOLD };

class EfPro3emMeter : public Component, public ef_pro3em_proxy::RpcBackend {
 public:
  void setup() override;
  void loop() override;
  void dump_config() override;
  // Before EfPro3emProxy (AFTER_BLUETOOTH): the MQTT config is loaded before the
  // proxy can dispatch any RPC.
  float get_setup_priority() const override { return setup_priority::DATA; }

  // ---- codegen ----
  void set_proxy(ef_pro3em_proxy::EfPro3emProxy *p) { this->proxy_ = p; }
  // Normalised here (same rule as the proxy): 12 upper hex digits; anything else
  // is logged once in setup() and falls back to the ESP WiFi MAC.
  void set_identity_mac(const std::string &mac) {
    this->identity_mac_ = ef_pro3em_proxy::normalize_mac12(mac);
    this->identity_mac_invalid_ = !mac.empty() && this->identity_mac_.empty();
  }
  void set_nominal_voltage(float v) { this->opts_.nominal_voltage = v; }
  void set_frequency(float f) { this->opts_.frequency = f; }
  void set_stale_timeout(uint32_t ms) { this->stale_timeout_ = ms; }
  void set_on_stale(StalePolicy p) { this->on_stale_ = p; }
  void set_source(EmSource *s) { this->source_ = s; }        // PLAN_B2 / PLAN_B3
  void set_mqtt_link(MqttLink *l) { this->mqtt_link_ = l; }  // PLAN_B4
#ifdef USE_EF_METER_MDNS
  // PLAN_C1 Task 6 (mdns_announce: true): TXT app / ver and the Shelly RPC port.
  void set_mdns_announce(const std::string &app, const std::string &ver, uint16_t port) {
    this->announce_app_ = app;
    this->announce_ver_ = ver;
    this->announce_port_ = port;
  }
#endif

  // ---- ef_pro3em_proxy::RpcBackend ----
  bool handle_rpc(const ef_pro3em_proxy::RpcCall &call, std::string *resp) override;
  std::string identity_mac() override;
  const char *backend_name() const override { return "virtual"; }
  std::string status_detail() const override { return this->source_state(); }
  // PLAN_B4 Task 10: BLE onboarding auto-off inputs (false without mqtt_client:).
  bool cloud_server_set() const override { return this->mqtt_link_ != nullptr && this->mqtt_configured(); }
  bool cloud_connected() const override { return this->mqtt_link_ != nullptr && this->mqtt_link_->connected(); }
  bool cloud_link_built() const override { return this->mqtt_link_ != nullptr; }
  uint32_t em_change_token() override { return em_fingerprint(this->current_em()); }  // PLAN_B5

  // ---- data sink (sources, YAML lambdas). Main loop only. ----
  // A sample with a non-finite phase power counts as publish_failure().
  // Accepted samples clear mark_stale(), increment sample_seq() and fire the
  // on-sample callbacks.
  void publish_sample(const SampleIn &s);
  // Informational: counted (fail_count()), logged at DEBUG, shown in dump_config.
  // Does not change staleness (timeout-driven).
  void publish_failure();
  // Immediate stale (e.g. PLAN_B3 on HA API disconnect): source_state() "stale" and
  // current_em() under the on_stale policy, as if stale_timeout had elapsed, until
  // the next accepted publish_sample(). No effect before the first sample.
  void mark_stale();
  // "no data" (nothing valid yet) | "ok" | "stale" (no valid sample for
  // stale_timeout, or mark_stale()).
  const char *source_state() const;

  // ---- read API (YAML lambdas, PLAN_B4) ----
  bool mqtt_configured() const { return this->mqtt_.enable && !this->mqtt_.server.empty(); }
  const MqttConfig &mqtt_config() const { return this->mqtt_; }
  // "ecoflowpro3em-<mac lower>"; valid once EfPro3emProxy::setup() has run.
  const std::string &device_id() const { return this->proxy_->ef_id(); }
  EmOut current_em() const;                   // em:0 values after the stale policy
  const EmDataOut &current_emdata() const { return this->last_energy_; }  // valid=false: no energy data
  std::string shelly_status_result();         // Shelly.GetStatus result object
  uint32_t fail_count() const { return this->fail_count_; }  // publish_failure() calls since boot
  // Incremented by every accepted publish_sample() (wraps; 0 = none yet). Lets a
  // poller (PLAN_B4) tell a new sample from the same one.
  uint32_t sample_seq() const { return this->sample_seq_; }
  // Called on the main loop at the end of every accepted publish_sample(), after
  // current_em() / current_emdata() / sample_seq() are updated (PLAN_B4: on-change
  // NotifyStatus, per-minute emdata aggregates). Register during setup(); there is
  // no removal.
  void add_on_sample_callback(std::function<void()> &&cb) { this->sample_callback_.add(std::move(cb)); }
  // PLAN_B4: the single emulated script slot (main loop only). The MQTT link
  // reads it to publish the heartbeat and script:1 NotifyStatus.
  const ScriptSlot &script() const { return this->script_; }

 protected:
  using Call = ef_pro3em_proxy::RpcCall;
  struct Handler {
    const char *method;  // compared case-insensitively
    std::string (EfPro3emMeter::*fn)(const Call &);
  };
  static constexpr size_t NUM_HANDLERS = 17;
  static const Handler HANDLERS[NUM_HANDLERS];

  std::string src_() const { return this->proxy_->ef_id(); }
  bool is_stale_(uint32_t now) const;
  // WiFi STA state; false (and outputs untouched) if not connected.
  bool wifi_now_(std::string *ssid, int *channel, int *rssi, std::string *bssid);
  std::string wifi_status_();

  std::string rpc_em_status_(const Call &c);
  std::string rpc_emdata_status_(const Call &c);
  std::string rpc_shelly_status_(const Call &c);
  std::string rpc_list_methods_(const Call &c);
  std::string rpc_reboot_(const Call &c);
  std::string rpc_wifi_status_(const Call &c);
  std::string rpc_wifi_scan_(const Call &c);
  std::string rpc_mqtt_set_config_(const Call &c);
  std::string rpc_mqtt_get_config_(const Call &c);
  std::string rpc_mqtt_status_(const Call &c);
  std::string rpc_ack_set_config_(const Call &c);
  std::string rpc_script_list_(const Call &c);
  std::string rpc_script_create_(const Call &c);
  std::string rpc_script_put_code_(const Call &c);
  std::string rpc_script_start_(const Call &c);
  std::string rpc_script_stop_(const Call &c);
  // Envelope for a ScriptResult; persist=true saves the slot metadata first.
  std::string script_reply_(const Call &c, const ScriptResult &r, bool persist);

  ef_pro3em_proxy::EfPro3emProxy *proxy_{nullptr};
  EmSource *source_{nullptr};
  MqttLink *mqtt_link_{nullptr};
  std::string identity_mac_;  // normalised 12 upper hex; "" = ESP WiFi MAC
  bool identity_mac_invalid_{false};
  DeriveOpts opts_;
  uint32_t stale_timeout_{15000};
  StalePolicy on_stale_{StalePolicy::ZERO};

  EmOut last_em_{};
  EmDataOut last_energy_{};  // energy is held, never zeroed
  uint32_t last_ok_ms_{0};
  bool ever_ok_{false};
  bool forced_stale_{false};  // mark_stale() until the next accepted sample
  bool timed_out_{false};     // stale_timeout latched in loop() (survives millis() wrap)
  bool fail_logged_{false};   // first failure after a valid sample already logged
  uint32_t fail_count_{0};
  uint32_t sample_seq_{0};
  CallbackManager<void()> sample_callback_;
  const char *logged_state_{nullptr};

  ESPPreferenceObject mqtt_pref_;
  MqttConfig mqtt_{};
  ScriptSlot script_{};
  ESPPreferenceObject script_pref_;

#ifdef USE_EF_METER_MDNS
  // PLAN_C1 Task 6: announce _shelly._tcp / _http._tcp once setup is complete (mDNS runs).
  void announce_tick_();
  std::string announce_app_;
  std::string announce_ver_;
  uint16_t announce_port_{80};
  bool announce_svc_done_[ANNOUNCE_SERVICE_COUNT]{};  // per service in ANNOUNCE_SERVICES
  bool announce_finished_{false};  // all registered, or given up
  uint8_t announce_failures_{0};   // errors other than ESP_ERR_INVALID_STATE
  uint32_t announce_last_try_{0};
  bool announce_tried_{false};
  bool announce_mdns_down_{false};  // last try got ESP_ERR_INVALID_STATE (mDNS not running)
#endif
};

}  // namespace esphome::ef_pro3em_meter

#endif  // USE_ESP32
