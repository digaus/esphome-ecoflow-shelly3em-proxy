#include "shelly_rpc_server.h"

#ifdef USE_EF_LAN_RPC

#include "rpc_util.h"

#include "esphome/core/application.h"
#include "esphome/core/log.h"

#include <cstring>
#include <memory>

#include <esp_timer.h>
#include <lwip/inet.h>
#include <lwip/sockets.h>

namespace esphome::ef_pro3em_proxy {

ESPHOME_LOG_TAG(TAG, "ef_pro3em_proxy.rpc");

namespace {

// Async WS send job, handed to the httpd task via httpd_queue_work.
struct WsSend {
  httpd_handle_t hd;
  int fd;
  std::string text;
};

// httpd_resp_set_status keeps the pointer until the response is sent -> static strings.
const char *status_line(int status) {
  switch (status) {
    case 200:
      return "200 OK";
    case 400:
      return "400 Bad Request";
    case 404:
      return "404 Not Found";
    case 408:
      return "408 Request Timeout";
    case 413:
      return "413 Content Too Large";
    case 502:
      return "502 Bad Gateway";
    case 503:
      return "503 Service Unavailable";
    case 504:
      return "504 Gateway Timeout";
    default:
      return "500 Internal Server Error";
  }
}

esp_err_t send_json(httpd_req_t *req, int status, const std::string &body) {
  httpd_resp_set_status(req, status_line(status));
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, body.data(), body.size());
}

// Error body for requests that never got an RPC answer (busy / timeout).
esp_err_t send_call_failure(httpd_req_t *req, int status) {
  return send_json(req, status,
                   status == 504 ? "{\"code\":-114,\"message\":\"proxy timeout\"}"
                                 : "{\"code\":-114,\"message\":\"proxy busy\"}");
}

// Local address of the request's socket, for the redirect when there is no Host
// header. httpd listens on an IPv6 socket when lwIP has IPv6, so IPv4 clients
// show up as IPv4-mapped addresses.
std::string local_host(httpd_req_t *req) {
  struct sockaddr_storage ss {};
  socklen_t len = sizeof(ss);
  if (getsockname(httpd_req_to_sockfd(req), reinterpret_cast<struct sockaddr *>(&ss), &len) != 0)
    return "";
  char buf[48] = {0};
  if (ss.ss_family == AF_INET) {
    auto *sin = reinterpret_cast<struct sockaddr_in *>(&ss);
    inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf));
    return buf;
  }
#if LWIP_IPV6
  if (ss.ss_family == AF_INET6) {
    auto *sin6 = reinterpret_cast<struct sockaddr_in6 *>(&ss);
    const uint8_t *b = sin6->sin6_addr.s6_addr;
    static const uint8_t V4_PREFIX[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    if (memcmp(b, V4_PREFIX, sizeof(V4_PREFIX)) == 0) {
      snprintf(buf, sizeof(buf), "%u.%u.%u.%u", b[12], b[13], b[14], b[15]);
      return buf;
    }
    inet_ntop(AF_INET6, &sin6->sin6_addr, buf, sizeof(buf));
    return std::string("[") + buf + "]";
  }
#endif
  return "";
}

}  // namespace

bool ShellyRpcServer::start(uint16_t port, uint16_t web_port, QueueHandle_t inbound) {
  if (this->hd_ != nullptr)
    return true;
  this->inbound_ = inbound;
  this->web_port_ = web_port;

  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.server_port = port;
  cfg.ctrl_port = CTRL_PORT;
  cfg.max_open_sockets = MAX_CLIENTS;
  cfg.max_uri_handlers = 8;
  cfg.lru_purge_enable = true;
  cfg.stack_size = 6144;
  cfg.recv_wait_timeout = RECV_WAIT_TIMEOUT_S;
  cfg.uri_match_fn = httpd_uri_match_wildcard;
  cfg.global_user_ctx = this;
  cfg.global_user_ctx_free_fn = [](void *) {};  // httpd must NOT free() this object on stop
  cfg.close_fn = &ShellyRpcServer::close_fn_;

  esp_err_t err = httpd_start(&this->hd_, &cfg);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "httpd_start on port %u failed: %s", port, esp_err_to_name(err));
    this->hd_ = nullptr;
    return false;
  }

  // First match wins. GET /rpc (WebSocket) goes between POST /rpc and GET /rpc/*.
  // handle_ws_control_frames = false: httpd answers PING and CLOSE itself; the
  // handler only sees data frames.
  const httpd_uri_t handlers[] = {
      {.uri = "/rpc", .method = HTTP_POST, .handler = &ShellyRpcServer::post_rpc_, .user_ctx = this},
      {.uri = "/rpc",
       .method = HTTP_GET,
       .handler = &ShellyRpcServer::ws_rpc_,
       .user_ctx = this,
       .is_websocket = true,
       .handle_ws_control_frames = false,
       .supported_subprotocol = nullptr},
      {.uri = "/rpc/*", .method = HTTP_GET, .handler = &ShellyRpcServer::get_rpc_method_, .user_ctx = this},
      {.uri = "/shelly", .method = HTTP_GET, .handler = &ShellyRpcServer::get_shelly_, .user_ctx = this},
      {.uri = "/*", .method = HTTP_GET, .handler = &ShellyRpcServer::redirect_, .user_ctx = this},
  };
  for (const auto &h : handlers) {
    esp_err_t rerr = httpd_register_uri_handler(this->hd_, &h);
    if (rerr != ESP_OK)
      ESP_LOGW(TAG, "register %s failed: %s", h.uri, esp_err_to_name(rerr));
  }
  return true;
}

bool ShellyRpcServer::post_(InboundMsg *msg) {
  if (this->inbound_ == nullptr || xQueueSend(this->inbound_, &msg, 0) != pdTRUE) {
    delete msg;
    return false;
  }
  App.wake_loop_threadsafe();
  return true;
}

std::optional<std::string> ShellyRpcServer::call_(std::string frame, RpcTransport t, int *http_status) {
  auto reply = std::make_shared<HttpReply>();
  if (reply->q == nullptr) {  // low heap: no reply slot
    *http_status = 503;
    return std::nullopt;
  }
  auto *msg = new InboundMsg{InboundKind::RPC, std::move(frame), RpcOrigin{t, reply, -1, ""}};
  if (!this->post_(msg)) {
    *http_status = 503;
    return std::nullopt;
  }
  std::string *s = nullptr;
  if (xQueueReceive(reply->q, &s, pdMS_TO_TICKS(REPLY_TIMEOUT_MS)) != pdTRUE || s == nullptr) {
    // The main loop may still answer later; the shared_ptr in the origin keeps the
    // slot alive and ~HttpReply frees the string.
    *http_status = 504;
    return std::nullopt;
  }
  std::string out = std::move(*s);
  delete s;
  *http_status = 200;
  return out;
}

esp_err_t ShellyRpcServer::post_rpc_(httpd_req_t *req) {
  auto *self = static_cast<ShellyRpcServer *>(req->user_ctx);
  if (req->content_len == 0)
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
  // 413 / 408 return ESP_FAIL after the error response: httpd then closes the
  // session instead of purging the (possibly huge or trickling) remaining body in
  // the single httpd task.
  if (req->content_len > MAX_BODY) {
    httpd_resp_send_err(req, HTTPD_413_CONTENT_TOO_LARGE, "body too large");
    return ESP_FAIL;
  }

  std::string body(req->content_len, '\0');
  size_t got = 0;
  int timeouts = 0;
  // Overall deadline, not only per-recv timeouts: a client trickling one byte
  // every few seconds would otherwise hold the single httpd task for hours.
  const int64_t deadline_us = esp_timer_get_time() + int64_t(BODY_DEADLINE_MS) * 1000;
  while (got < body.size()) {
    if (esp_timer_get_time() > deadline_us) {
      httpd_resp_send_err(req, HTTPD_408_REQ_TIMEOUT, "body timeout");
      return ESP_FAIL;
    }
    int r = httpd_req_recv(req, body.data() + got, body.size() - got);
    if (r == HTTPD_SOCK_ERR_TIMEOUT) {
      if (++timeouts >= BODY_RECV_RETRIES) {
        httpd_resp_send_err(req, HTTPD_408_REQ_TIMEOUT, "body timeout");
        return ESP_FAIL;
      }
      continue;
    }
    if (r <= 0)
      return ESP_FAIL;  // socket error: httpd closes the session
    got += static_cast<size_t>(r);
  }

  int status = 0;
  auto env = self->call_(std::move(body), RpcTransport::HTTP_POST, &status);
  if (!env.has_value())
    return send_call_failure(req, status);
  return send_json(req, 200, *env);
}

esp_err_t ShellyRpcServer::answer_get_(httpd_req_t *req, const std::string &frame) {
  int status = 0;
  auto env = this->call_(frame, RpcTransport::HTTP_GET, &status);
  if (!env.has_value())
    return send_call_failure(req, status);
  std::string body = http_get_body(*env, HTTP_GET_ERROR_STATUS, &status);
  return send_json(req, status, body);
}

esp_err_t ShellyRpcServer::get_rpc_method_(httpd_req_t *req) {
  auto *self = static_cast<ShellyRpcServer *>(req->user_ctx);
  std::string uri = req->uri;
  std::string method = uri.substr(5);  // after "/rpc/" (guaranteed by the "/rpc/*" template)
  size_t q = method.find('?');
  if (q != std::string::npos)
    method.resize(q);
  method = url_decode(method);  // e.g. /rpc/Shelly%2EGetStatus; json_escape in frame_from_get covers quotes
  if (method.empty())
    return httpd_resp_send_404(req);

  std::string query;
  size_t qlen = httpd_req_get_url_query_len(req);
  if (qlen > 0) {
    query.assign(qlen + 1, '\0');
    if (httpd_req_get_url_query_str(req, query.data(), query.size()) == ESP_OK) {
      query.resize(strlen(query.c_str()));
    } else {
      query.clear();
    }
  }
  return self->answer_get_(req, frame_from_get(method, query, self->next_id_++));
}

esp_err_t ShellyRpcServer::get_shelly_(httpd_req_t *req) {
  auto *self = static_cast<ShellyRpcServer *>(req->user_ctx);
  // Routed through the dispatcher: proxy state is never read from the httpd task.
  return self->answer_get_(req, frame_from_get("Shelly.GetDeviceInfo", "", self->next_id_++));
}

// WebSocket /rpc: one JSON-RPC frame per text message. Plain GET /rpc without
// Upgrade is not supported (same as a real device).
esp_err_t ShellyRpcServer::ws_rpc_(httpd_req_t *req) {
  auto *self = static_cast<ShellyRpcServer *>(req->user_ctx);
  int fd = httpd_req_to_sockfd(req);
  if (req->method == HTTP_GET) {  // handshake just completed
    if (!self->post_(new InboundMsg{InboundKind::WS_OPEN, "", RpcOrigin{RpcTransport::WS, nullptr, fd, ""}}))
      ESP_LOGW(TAG, "inbound queue full, WS open fd=%d not registered", fd);
    return ESP_OK;
  }
  httpd_ws_frame_t f{};
  f.type = HTTPD_WS_TYPE_TEXT;
  esp_err_t err = httpd_ws_recv_frame(req, &f, 0);  // length only
  if (err != ESP_OK)
    return err;
  if (f.len == 0)
    return ESP_OK;
  // Unread binary/continuation payload would desync the stream: close the session.
  if (f.type != HTTPD_WS_TYPE_TEXT)
    return ESP_FAIL;
  if (f.len > MAX_BODY)
    return ESP_FAIL;  // httpd closes the session
  std::string buf(f.len, '\0');
  f.payload = reinterpret_cast<uint8_t *>(buf.data());
  err = httpd_ws_recv_frame(req, &f, f.len);
  if (err != ESP_OK)
    return err;
  if (!self->post_(new InboundMsg{InboundKind::RPC, std::move(buf), RpcOrigin{RpcTransport::WS, nullptr, fd, ""}}))
    ESP_LOGW(TAG, "inbound queue full, WS frame dropped");
  return ESP_OK;
}

esp_err_t ShellyRpcServer::redirect_(httpd_req_t *req) {
  auto *self = static_cast<ShellyRpcServer *>(req->user_ctx);
  if (self->web_port_ == 0)
    return httpd_resp_send_404(req);

  std::string host;
  size_t hlen = httpd_req_get_hdr_value_len(req, "Host");
  if (hlen > 0) {
    host.assign(hlen + 1, '\0');
    if (httpd_req_get_hdr_value_str(req, "Host", host.data(), host.size()) == ESP_OK) {
      host.resize(strlen(host.c_str()));
    } else {
      host.clear();
    }
  }
  // Strip ":port" (keep IPv6 literals in brackets intact).
  if (!host.empty() && host[0] == '[') {
    size_t rb = host.find(']');
    if (rb != std::string::npos)
      host.resize(rb + 1);
  } else {
    size_t colon = host.find(':');
    if (colon != std::string::npos)
      host.resize(colon);
  }
  if (host.empty())
    host = local_host(req);  // HTTP/1.0 / some captive-portal probes send no Host
  if (host.empty())
    return httpd_resp_send_404(req);

  // httpd_resp_set_hdr keeps the pointer until httpd_resp_send -> keep `loc` alive.
  std::string loc = "http://" + host + ":" + std::to_string(self->web_port_) + req->uri;
  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", loc.c_str());
  return httpd_resp_send(req, nullptr, 0);
}

// Runs for every session close. Only WebSocket sessions are reported to the main
// loop, so plain HTTP closes do not occupy the 8-slot inbound queue.
void ShellyRpcServer::close_fn_(httpd_handle_t hd, int fd) {
  auto *self = static_cast<ShellyRpcServer *>(httpd_get_global_user_ctx(hd));
  if (self != nullptr && httpd_ws_get_fd_info(hd, fd) == HTTPD_WS_CLIENT_WEBSOCKET)
    self->post_(new InboundMsg{InboundKind::WS_CLOSE, "", RpcOrigin{RpcTransport::WS, nullptr, fd, ""}});
  shutdown(fd, SHUT_RDWR);
  close(fd);
}

void ShellyRpcServer::ws_send(int fd, std::string text) {
  if (this->hd_ == nullptr)
    return;
  auto *job = new WsSend{this->hd_, fd, std::move(text)};
  if (httpd_queue_work(this->hd_, &ShellyRpcServer::ws_send_work_, job) != ESP_OK) {
    ESP_LOGW(TAG, "WS send to fd=%d dropped: httpd work queue full", fd);
    delete job;
  }
}

// httpd task: send one text frame, or report a stale fd back to the main loop.
void ShellyRpcServer::ws_send_work_(void *arg) {
  auto *job = static_cast<WsSend *>(arg);
  if (httpd_ws_get_fd_info(job->hd, job->fd) == HTTPD_WS_CLIENT_WEBSOCKET) {
    httpd_ws_frame_t f{};
    f.final = true;
    f.type = HTTPD_WS_TYPE_TEXT;
    f.payload = reinterpret_cast<uint8_t *>(job->text.data());
    f.len = job->text.size();
    esp_err_t err = httpd_ws_send_frame_async(job->hd, job->fd, &f);
    if (err != ESP_OK)
      ESP_LOGW(TAG, "WS send to fd=%d failed: %s", job->fd, esp_err_to_name(err));
  } else {
    // Self-healing: a WS_CLOSE may have been lost to a full inbound queue.
    auto *self = static_cast<ShellyRpcServer *>(httpd_get_global_user_ctx(job->hd));
    if (self != nullptr)
      self->post_(new InboundMsg{InboundKind::WS_CLOSE, "", RpcOrigin{RpcTransport::WS, nullptr, job->fd, ""}});
  }
  delete job;
}

}  // namespace esphome::ef_pro3em_proxy

#endif  // USE_EF_LAN_RPC
