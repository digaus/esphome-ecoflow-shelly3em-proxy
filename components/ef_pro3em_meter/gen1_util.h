#pragma once
// Framework-free helpers of the Shelly 3EM Gen1 data source (PLAN_B2): HTTP
// request building, HTTP response parsing and the GET /status parser. No
// ESPHome / ESP-IDF includes: compiled on the host by tests/host/test_gen1_util.cpp.
// Gen1 field names and units: official Gen1 API docs, "Shelly 3EM: /status" and
// "Shelly 3EM: /emeter/{index}" (https://shelly-api-docs.shelly.cloud/gen1/).
#include "em_model.h"

#include <cstdint>
#include <string>

namespace esphome::ef_pro3em_meter {

// RFC 4648 base64 with '=' padding (for HTTP Basic auth).
std::string base64_encode(const std::string &in);

// "GET /status HTTP/1.0" request. HTTP/1.0 so the device answers without
// chunked encoding; "Connection: close" so the body ends at EOF. The Host header
// carries ":<port>" only for a non-80 port. auth_b64 = base64("user:pass"), or ""
// for no Authorization header.
std::string gen1_status_request(const std::string &host, uint16_t port, const std::string &auth_b64);

// True once `raw` holds a response that is complete without waiting for EOF:
// the header terminator plus Content-Length body bytes, or a chunked body up to
// its last (size 0) chunk. False while more data is needed, and for responses
// without Content-Length / chunked encoding (their body ends at EOF) or with a
// malformed Content-Length. Lets http_exchange() stop even if the peer ignores
// "Connection: close" and keeps the socket open.
bool http_response_complete(const std::string &raw);

// Splits a complete raw HTTP/1.x response. Returns false if the status line or
// the header terminator is missing, a chunked body is malformed, or the body is
// shorter than Content-Length. On true, *status is the 3-digit status code and
// *body the de-chunked body (Content-Length bytes if given, else everything up
// to EOF).
bool parse_http_response(const std::string &raw, int *status, std::string *body);

// Gen1 3EM GET /status body -> sample. Mapping per emeters[i] (i = 0, 1, 2 ->
// phases a, b, c): power (W) -> ph[i].power, voltage (V), current (A),
// pf (raw sign; the meter takes |pf|) -> ph[i].pf, total (Wh) -> en[i].act,
// total_returned (Wh) -> en[i].act_ret. Gen1 reports no frequency: ph[i].freq
// stays NAN. Absent or non-numeric optional fields stay NAN.
// Returns false and sets *why (static string, never null on false) when:
// "emeters" is missing or not an array, it does not hold exactly 3 objects, an
// element has "is_valid":false, or an element has no numeric "power".
bool parse_gen1_status(const std::string &body, SampleIn *out, const char **why);

}  // namespace esphome::ef_pro3em_meter
