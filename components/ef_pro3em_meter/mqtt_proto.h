#pragma once
// Framework-free protocol helpers of the ESP MQTT client (PLAN_B4): connection
// plan incl. the TLS security policy, topics, back-off, chunk reassembly,
// NotifyStatus / NotifyFullStatus / NotifyEvent envelopes. No ESPHome / ESP-IDF
// includes: compiled on the host by tests/host/test_mqtt_proto.cpp.
// Wire formats follow docs/research/ecoflow_mqtt_protocol.md (capture A6).
#include "em_model.h"
#include "meter_rpc_util.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace esphome::ef_pro3em_meter {

enum class TlsMode : uint8_t {
  PLAIN,              // mqtt:// (only without a stored pass)
  VERIFY_ECOFLOW_CA,  // TLS, server chain verified against ECOFLOW_CA_BUNDLE + hostname check
  INSECURE,           // TLS without verification (only without a stored pass AND allow_insecure_tls)
};

struct ConnPlan {
  bool ok = false;
  std::string err;  // reason when !ok, never contains a config value
  std::string host;
  uint16_t port = 0;
  TlsMode tls = TlsMode::VERIFY_ECOFLOW_CA;
  std::string client_id;
  std::string prefix;  // topic_prefix (device id if the config has none)
};

// Security contract (PLAN_B4, from the B1 review): MQTT.SetConfig is not
// authenticated on the LAN and merges keys, so a LAN client could change only
// `server` / `ssl_ca` and receive the stored password. Therefore a non-empty
// `pass` ALWAYS forces VERIFY_ECOFLOW_CA, whatever ssl_ca says. Without a pass:
// ssl_ca ""(null) -> PLAIN, "*" -> INSECURE if allow_insecure else
// VERIFY_ECOFLOW_CA, anything else ("ca.pem", "user_ca.pem", ...) -> VERIFY_ECOFLOW_CA.
// server = "host[:port]" (no scheme, no IPv6 literal); default port 1883 (PLAIN)
// or 8883 (TLS) (Shelly defaults, conjecture). Empty client_id / topic_prefix
// fall back to device_id (Shelly behaviour, conjecture).
// A config that is not armed (MqttConfig::armed) never connects: err "not armed".
ConnPlan plan_connection(const MqttConfig &c, bool allow_insecure, const std::string &device_id);
const char *tls_mode_name(TlsMode m);

struct Topics {
  std::string online;      // <prefix>/online   (will "false" QoS0 retain, birth "true" QoS1 retain)
  std::string rpc;         // <prefix>/rpc      (subscribe QoS1)
  std::string events;      // <prefix>/events/rpc (publish target of all notifications)
  std::string events_dst;  // <prefix>/events   ("dst" of all notifications)
};
Topics make_topics(const std::string &prefix);
// Reply topic "<src>/rpc" for the raw (still JSON-escaped) "src" of a request.
// "" (= do not answer) if src is empty, contains a backslash (escape), '+', '#'
// or a control character, or the topic would exceed 256 bytes.
std::string reply_topic(const std::string &src_raw);

// Reconnect delay after `failures` consecutive failed attempts (>= 1):
// 5 s, 10 s, 20 s, 40 s, 80 s, 160 s, then 300 s (conjecture: a real meter's
// policy is unknown; capped so a broker outage does not hammer it).
uint32_t backoff_ms(uint32_t failures);

// A session must stay up this long before its end resets the back-off ladder
// (D5, Human decision 2026-12-08): a broker that accepts and then drops the session
// (throttling, client-id takeover) climbs the ladder instead of a 5 s TLS loop.
static constexpr uint32_t MIN_STABLE_SESSION_MS = 60000;
// Failure count after a disconnect: a failed attempt (session_was_up = false) or
// the end of a session that was up for session_up_ms (millis() difference, computed
// with uint32_t wrap-around by the caller). Saturates at UINT32_MAX.
uint32_t failures_after_disconnect(uint32_t failures, bool session_was_up, uint32_t session_up_ms);

// Reassembles esp-mqtt MQTT_EVENT_DATA chunks (one message may arrive as
// several events: offset/total). Messages larger than max_total are dropped.
class ChunkAssembler {
 public:
  explicit ChunkAssembler(size_t max_total) : max_(max_total) {}
  // true: a complete message is in *topic_out / *payload_out.
  bool feed(const char *topic, size_t topic_len, const char *data, size_t len, size_t offset, size_t total,
            std::string *topic_out, std::string *payload_out);
  uint32_t dropped() const { return this->dropped_; }

 protected:
  size_t max_;
  bool active_{false};
  size_t total_{0};
  std::string topic_, buf_;
  uint32_t dropped_{0};
};

// "1796652650.22" from unix milliseconds; "0" when unix_ms < 0 (clock not synced,
// same convention as the B1 WebSocket NotifyStatus).
std::string format_ts(int64_t unix_ms);
// {"src":"<src>","dst":"<dst>","method":"NotifyStatus","params":{"ts":<ts>,"<component>":<json>}}
std::string notify_status_frame(const std::string &src, const std::string &dst, const std::string &ts,
                                const std::string &component, const std::string &json);
// NotifyFullStatus: params = the Shelly.GetStatus result object with "ts" as first key.
// status_result must be one complete JSON object (string-aware bracket matching,
// trailing whitespace allowed); anything else (truncated, trailing data, not an
// object) is replaced by {} so the frame stays valid JSON.
std::string notify_full_status_frame(const std::string &src, const std::string &dst, const std::string &ts,
                                     const std::string &status_result);
// {"src":..,"dst":..,"method":"NotifyEvent","params":{"ts":<ts>,"events":<events_array>}}
std::string notify_event_frame(const std::string &src, const std::string &dst, const std::string &ts,
                               const std::string &events_array);

// em:0 NotifyStatus cadence (PLAN_B5, Human decisions 2026-12-09; replaces the PLAN_B4 D1
// fixed period): em:0 is sent when its values differ from the last sent ones (any of the
// 22 values as printed; a stale transition with on_stale zero is a change), never sooner
// than EmCadence::MIN_GAP_MS (1 s) after the last one, and at least every
// mqtt_client: em_notify_interval if set (minimum cadence, 1-300 s; absent = only on
// change). The decision lives in ef_pro3em_proxy::EmCadence (em_cadence.h); em_due below
// is its result. The capture showed ~15 s plus early sends at 4-16 s; the exact trigger
// of a real meter is unknown (protocol doc).

// PLAN_B4 Task 5b / PLAN_B5: what the periodic em path of the link publishes in this loop.
enum class EmAction : uint8_t { NONE, FULL_STATUS, EM };
// notify: session up with rpc_ntf (notify_enabled_()); valid: the source delivered its
// first sample (em_valid_()); quiet: BLE in use in ble_mode on_demand
// (EfPro3emProxy::em_quiet()); full_pending: this session's NotifyFullStatus was not
// sent yet (held back while quiet); em_due: EmCadence::due() for the current values.
// Quiet or no session -> NONE; else a pending NotifyFullStatus first (also before the
// first sample, as at connect; not gated by the cadence); else em:0 when due and valid.
EmAction em_action(bool notify, bool valid, bool quiet, bool full_pending, bool em_due);

// Largest inbound MQTT message the link reassembles (ChunkAssembler limit; a cap
// only: the buffer grows to the actual message size, so a typical ~1 KB frame costs
// ~1 KB of heap while it is being reassembled). Sized as 2 * SCRIPT_MAX_CODE (4096,
// script_emu.h) + 1024: a Script.PutCode frame whose code characters are ALL escaped
// to 2 bytes (\" \\ \n \t ...) plus the envelope still fits (the captured 806-char
// script is a ~1 KB frame). Not covered: code made mostly of other control
// characters (6-byte \u00XX escapes). Task 8 static_asserts
// MQTT_RX_MAX >= 2 * SCRIPT_MAX_CODE + 1024. Larger messages are dropped without a
// reply (no "src" is available then).
static constexpr size_t MQTT_RX_MAX = 2 * 4096 + 1024;

}  // namespace esphome::ef_pro3em_meter
