#pragma once
// Framework-free JSON-RPC / URL helpers. No ESPHome / ESP-IDF includes: this unit
// is compiled on the host by tests/host/test_rpc_util.cpp.
// The JSON helpers are deliberately string-based and NOT top-level aware: the
// first occurrence of "key": wins. Shelly envelopes put id/src/dst/result/error
// before any payload keys, which is what makes this safe enough here.
#include <cstdint>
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
// extract_str) and is inserted verbatim -- no second escaping. Returns the frame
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

}  // namespace esphome::ef_pro3em_proxy
