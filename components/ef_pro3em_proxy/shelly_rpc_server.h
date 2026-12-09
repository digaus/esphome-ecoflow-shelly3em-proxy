#pragma once

// Shelly Gen2 RPC over HTTP and WebSocket on the ESP's own LAN IP.
//
// A dedicated ESP-IDF esp_http_server instance: ESPHome's web_server_idf claims
// every URI on its own httpd (catch-all uri_match_fn), so a WebSocket handler
// cannot be added there. The handlers run in the httpd task; they never touch
// proxy state but post InboundMsg items to the proxy's inbound queue and wait
// for the answer, which the main loop produces (dispatch_ / route_response_).
//
// Only compiled for `lan_mode: proxy` (USE_EF_LAN_RPC), so `direct` builds stay
// identical to the pre-LAN firmware.

#include "esphome/core/defines.h"

#ifdef USE_EF_LAN_RPC

#include <atomic>
#include <cstdint>
#include <map>
#include <optional>
#include <string>

#include <esp_http_server.h>

#include "rpc_types.h"

namespace esphome::ef_pro3em_proxy {

class ShellyRpcServer {
 public:
  static constexpr size_t MAX_BODY = 4096;
  // Pragmatic bound, not a guarantee: the forward worker may take longer under load;
  // late answers are discarded safely through the shared HttpReply.
  static constexpr uint32_t REPLY_TIMEOUT_MS = 6000;
  static constexpr uint16_t MAX_CLIENTS = 4;
  static constexpr uint16_t CTRL_PORT = 32769;  // ESPHome's web_server httpd owns the default 32768
  // Per-recv / per-send socket timeouts (SO_RCVTIMEO / SO_SNDTIMEO).
  static constexpr uint16_t RECV_WAIT_TIMEOUT_S = 2;
  static constexpr uint16_t SEND_WAIT_TIMEOUT_S = 2;
  // POST body: the deadline is checked before each recv, so a stalled client gets
  // 408 after BODY_DEADLINE_MS plus at most one RECV_WAIT_TIMEOUT_S (~3-5 s).
  static constexpr uint32_t BODY_DEADLINE_MS = 3000;
  // WS data frame: header rest + payload must arrive within this time, otherwise
  // the session is closed (enforced in ws_recv_).
  static constexpr uint32_t WS_FRAME_DEADLINE_MS = 3000;
  // WS send: one send_fn call (frame header or payload) must complete within this
  // time (+ at most one SEND_WAIT_TIMEOUT_S), otherwise the session is closed.
  static constexpr uint32_t WS_SEND_DEADLINE_MS = 3000;
  // Shelly docs (RPCProtocol / RPCChannels / CommonErrors) do not state the HTTP
  // status for a failed GET /rpc/<Method>; 500 is the plan's assumption.
  static constexpr int HTTP_GET_ERROR_STATUS = 500;

  // inbound: the proxy's queue. Returns false if httpd_start failed.
  bool start(uint16_t port, uint16_t web_port, QueueHandle_t inbound);
  // Main-loop side: send a text frame to a WS client (via httpd_queue_work).
  void ws_send(int fd, std::string text);

 protected:
  static esp_err_t post_rpc_(httpd_req_t *req);        // POST /rpc
  static esp_err_t get_rpc_method_(httpd_req_t *req);  // GET  /rpc/*
  static esp_err_t get_shelly_(httpd_req_t *req);      // GET  /shelly
  static esp_err_t ws_rpc_(httpd_req_t *req);          // GET  /rpc (WebSocket frames; plain GET -> 400)
  static esp_err_t ws_post_handshake_(httpd_req_t *req);  // WebSocket handshake done
  static esp_err_t redirect_(httpd_req_t *req);        // GET  /*
  static void close_fn_(httpd_handle_t hd, int fd);
  static void ws_send_work_(void *arg);
  // Socket overrides installed on WebSocket sessions only (after the handshake).
  static int ws_recv_(httpd_handle_t hd, int fd, char *buf, size_t len, int flags);
  static int ws_send_raw_(httpd_handle_t hd, int fd, const char *buf, size_t len, int flags);
  // Answer a GET /rpc/<Method>-style request (shared by /rpc/* and /shelly).
  esp_err_t answer_get_(httpd_req_t *req, const std::string &frame);
  // xQueueSend(..., 0) + App.wake_loop_threadsafe(); deletes msg on failure.
  bool post_(InboundMsg *msg);
  // Posts an RPC frame with an HttpReply and waits up to REPLY_TIMEOUT_MS.
  // Success: returns the envelope, *http_status = 200.
  // Reply slot alloc failed / inbound queue full: nullopt, *http_status = 503.
  // Timeout: nullopt, *http_status = 504.
  std::optional<std::string> call_(std::string frame, RpcTransport t, int *http_status);

  httpd_handle_t hd_{nullptr};
  QueueHandle_t inbound_{nullptr};
  uint16_t web_port_{0};
  std::atomic<uint32_t> next_id_{1};
  // httpd task only (handlers, close_fn_, queued work): open WebSocket sessions,
  // fd -> close already requested after a failed send. Decides whether close_fn_
  // reports WS_CLOSE; httpd_ws_get_fd_info cannot, because it already returns
  // HTTP once a CLOSE frame / FIN has set ws_close.
  std::map<int, bool> ws_fds_;
  // httpd task only: deadline (esp_timer us) for the WS frame being read, 0 = none.
  int64_t ws_deadline_us_{0};
};

}  // namespace esphome::ef_pro3em_proxy

#endif  // USE_EF_LAN_RPC
