#pragma once
// Blocking one-shot HTTP exchange over a POSIX/lwIP socket for the Shelly Gen1
// source (PLAN_B2). Only POSIX headers plus the pure gen1_util: the same code
// runs on the ESP32 (lwIP via ESP-IDF's VFS) and on the host
// (tests/host/test_gen1_http.cpp against tests/fake_gen1/fake_gen1.py). Call it
// from a worker task, never the main loop.
#include <cstddef>
#include <cstdint>
#include <string>

namespace esphome::ef_pro3em_meter {

enum class FetchStatus : uint8_t {
  OK,              // response complete (Content-Length / last chunk) or peer closed
  BAD_ADDRESS,     // ipv4 is not a dotted-quad IPv4 address
  SOCKET_FAILED,   // socket()/fcntl() failed (e.g. no free lwIP socket)
  CONNECT_FAILED,  // refused / unreachable
  TIMEOUT,         // overall deadline hit (connect, send or receive)
  IO_ERROR,        // send()/recv() error
  TOO_LARGE,       // the response would exceed max_bytes
};
const char *fetch_status_str(FetchStatus s);

// Connects to ipv4:port, sends `request`, reads until the response is complete
// (http_response_complete(): Content-Length / last chunk) or the peer closes.
// The whole exchange (connect + send + receive) is bounded by timeout_ms
// (non-blocking socket + select()). *raw is cleared first and never grows past
// max_bytes.
FetchStatus http_exchange(const char *ipv4, uint16_t port, const std::string &request, uint32_t timeout_ms,
                          size_t max_bytes, std::string *raw);

}  // namespace esphome::ef_pro3em_meter
