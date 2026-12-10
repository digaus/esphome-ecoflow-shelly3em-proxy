#pragma once
#include <cstdint>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <memory>
#include <string>

namespace esphome::ef_pro3em_proxy {

enum class RpcTransport : uint8_t { BLE, HTTP_POST, HTTP_GET, WS, INTERNAL };
enum class LanMode : uint8_t { PROXY, DIRECT };

// Reply slot shared by an httpd handler (waits) and the main loop (produces).
// shared_ptr keeps it alive if the handler times out before the answer arrives.
struct HttpReply {
  QueueHandle_t q{nullptr};  // length 1, item type: std::string*
  HttpReply() { this->q = xQueueCreate(1, sizeof(std::string *)); }
  ~HttpReply() {
    if (this->q == nullptr) return;
    std::string *s = nullptr;
    while (xQueueReceive(this->q, &s, 0) == pdTRUE) delete s;
    vQueueDelete(this->q);
  }
  HttpReply(const HttpReply &) = delete;
  HttpReply &operator=(const HttpReply &) = delete;
};

// Which internal poll an INTERNAL origin belongs to.
// PROBE (PLAN_C1): identity probe of the saved target at its last known IP.
enum class InternalKind : uint8_t { NOTIFY_STATUS, MQTT_STATUS, PROBE, IDENTITY_PATCH };

struct RpcOrigin {
  RpcTransport transport{RpcTransport::BLE};
  std::shared_ptr<HttpReply> http;  // HTTP_POST / HTTP_GET
  int ws_fd{-1};                    // WS
  std::string ws_src;               // WS: client "src" to echo as "dst"
  // Keep LAST: RpcOrigin{t, reply, -1, ""} is brace-initialised positionally.
  InternalKind internal{InternalKind::NOTIFY_STATUS};  // INTERNAL only
};

enum class InboundKind : uint8_t { RPC, WS_OPEN, WS_CLOSE };
// Posted by the httpd task, consumed on the main loop. Heap-allocated, passed by pointer.
// Producer contract (drain_inbound_ relies on it):
//   WS_OPEN / WS_CLOSE: origin.ws_fd = the socket fd (frame and the rest unused).
//                       WS_OPEN right after the handshake, WS_CLOSE when that
//                       session closes; either can be lost to a full queue
//                       (the main loop registers on the first RPC frame, and a
//                       send to a closed fd reports WS_CLOSE again).
//   RPC over WS:        origin.transport = WS and origin.ws_fd = the socket fd
//                       (ws_src is filled in on the main loop from the frame's "src").
//   RPC over HTTP:      origin.transport = HTTP_POST / HTTP_GET and origin.http = reply slot.
struct InboundMsg {
  InboundKind kind{InboundKind::RPC};
  std::string frame;
  RpcOrigin origin;
};

}  // namespace esphome::ef_pro3em_proxy
