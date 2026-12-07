#pragma once
// Framework-free JSON-RPC / URL helpers. No ESPHome / ESP-IDF includes: this unit
// is compiled on the host by tests/host/test_rpc_util.cpp.
// The JSON helpers are deliberately string-based and NOT top-level aware: the
// first occurrence of "key": wins. Shelly envelopes put id/src/dst/result/error
// before any payload keys, which is what makes this safe enough here.
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace esphome::ef_pro3em_proxy {

std::string to_lower(std::string s);
std::string to_upper(std::string s);
void replace_all(std::string &s, const std::string &from, const std::string &to);

// Quoted string value of `key` (without quotes); "" if absent. Unchanged semantics.
std::string extract_str(const std::string &json, const char *key);
std::string extract_method(const std::string &json);
// Escape-aware: CONTENT of the quoted string value of `key` (still JSON-escaped,
// e.g. a\"b stays a\"b), so it can be re-embedded verbatim between quotes.
// "" if absent or not a string.
std::string extract_str_raw(const std::string &json, const std::string &key);
// Raw "id" token as written (numeric or quoted string); "0" if absent.
std::string extract_id_token(const std::string &json);

// Raw JSON text of the value of the first `"key":` (object, array, quoted string
// incl. quotes, number, true/false/null). nullopt if absent or malformed.
std::optional<std::string> extract_raw_value(const std::string &json, const std::string &key);

// Insert "dst":"<dst_raw>" as first member of the outer object. dst_raw is the
// JSON string CONTENT exactly as received (already escaped, e.g. from
// extract_str_raw) and is inserted verbatim -- no second escaping. Returns the frame
// unchanged if dst_raw is empty or the frame already contains a "dst" key.
std::string inject_dst(const std::string &frame, const std::string &dst_raw);

std::string url_decode(const std::string &s);  // %XX and '+' -> ' '; invalid % kept literally
std::string json_escape(const std::string &s);  // for use inside "..."

// JSON-RPC frame for GET /rpc/<method>?<query>. Values that look like JSON
// literals -- numbers, true/false/null, quoted strings, and bracket-balanced
// {...}/[...] -- are embedded raw (nested content is NOT validated; the real meter
// rejects malformed ones); everything else as JSON string. No "params" key when
// the query is empty.
std::string frame_from_get(const std::string &method, const std::string &query, uint32_t id);

// Body + HTTP status for GET /rpc/<Method> from a JSON-RPC envelope:
// 200 + raw "result" value; error_status + raw "error" object; else 502 + envelope.
std::string http_get_body(const std::string &envelope, int error_status, int *status);

// NotifyStatus frame from a Shelly.GetStatus RESULT object (not the envelope).
// params = {"ts":<sys.unixtime|0>,"em:0":{..}[,"emdata:0":{..}]}. dst_raw as in
// inject_dst. nullopt if "em:0" is missing.
std::optional<std::string> build_notify_status(const std::string &getstatus_result, const std::string &src_id,
                                               const std::string &dst_raw);

// Replace every object value of "available_updates" with {} in place, so the
// real meter's own firmware offers never reach the EcoFlow side.
void neutralize_available_updates(std::string &json);

// --- MQTT / EcoFlow CA (Plan A3) ---
// True iff `frame` is an MQTT.SetConfig (method compared case-insensitively) whose
// first "config" object has "ssl_ca":"ca.pem" AND a "server" string of the form
// "<host>:8893" where <host> (case-insensitive) is "ecoflow.com" or ends with
// ".ecoflow.com" -- 8893 is the only EcoFlow port
// verified to use the private EcoFlow CA (8883 serves a public DigiCert chain that
// the standard ca.pem validates). Anything else (no server, no/other port, other
// ssl_ca, malformed) -> false, i.e. forwarded unchanged.
bool mqtt_setconfig_wants_ecoflow_ca(const std::string &frame);
// Uploads `bundle` in `chunk`-sized pieces via Shelly.PutUserCA using `send`
// (request frame -> response body, "" on transport failure). First piece
// append:false (replaces the stored file), further pieces append:true (observed
// on fw 2.2.1). After every piece the response's result.len (total stored size)
// must equal the bytes sent so far; otherwise it aborts. Returns `req` with ssl_ca
// rewritten to "user_ca.pem" on success, "*" on upload failure (also for an empty
// bundle or chunk == 0, without sending). If ssl_ca in `req` cannot be rewritten,
// nothing is uploaded and `req` is returned unchanged. *ok (if non-null) is true
// iff the CA was uploaded and `req` rewritten to "user_ca.pem".
std::string install_ca_and_rewrite(const std::string &req, const std::string &bundle, size_t chunk,
                                   const std::function<std::string(const std::string &)> &send, bool *ok);
// Copy of `frame` with the string value of "ssl_ca" inside the first "config"
// object replaced by "<new_ca>" (new_ca is a plain literal such as user_ca.pem or *,
// inserted without escaping). nullopt if config/ssl_ca is missing or not a string.
std::optional<std::string> rewrite_mqtt_ssl_ca(const std::string &frame, const std::string &new_ca);
// {"id":<id>,"src":"ef_proxy","method":"Shelly.PutUserCA","params":{"data":"<escaped chunk>","append":<bool>}}
std::string build_put_user_ca(uint32_t id, const std::string &chunk, bool append);
// "len" number from a Shelly.PutUserCA response envelope ({"result":{"len": N}}),
// nullopt on error envelope / missing / non-numeric.
std::optional<uint32_t> put_user_ca_len(const std::string &resp);
// "connected" from an MQTT.GetStatus response envelope; nullopt if not true/false.
std::optional<bool> mqtt_status_connected(const std::string &resp);

// Copy of `json` with the content of every quoted-string value of `key` replaced
// by *** (escape-aware; non-string values are left alone). For log output only,
// e.g. redact_string_values(frame, "pass") before logging an MQTT.SetConfig.
std::string redact_string_values(const std::string &json, const std::string &key);

}  // namespace esphome::ef_pro3em_proxy
