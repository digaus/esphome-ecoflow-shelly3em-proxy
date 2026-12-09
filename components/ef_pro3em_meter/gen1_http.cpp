#include "gen1_http.h"
#include "gen1_util.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>

namespace esphome::ef_pro3em_meter {

const char *fetch_status_str(FetchStatus s) {
  switch (s) {
    case FetchStatus::OK: return "ok";
    case FetchStatus::BAD_ADDRESS: return "bad address";
    case FetchStatus::SOCKET_FAILED: return "socket failed";
    case FetchStatus::CONNECT_FAILED: return "connect failed";
    case FetchStatus::TIMEOUT: return "timeout";
    case FetchStatus::IO_ERROR: return "I/O error";
    case FetchStatus::TOO_LARGE: return "response too large";
  }
  return "?";
}

using Clock = std::chrono::steady_clock;

static constexpr size_t INITIAL_RESERVE = 4096;

enum class Wait { READY, TIMEOUT, FAILED };

// Waits until fd is readable (want_write=false) or writable. Retries on EINTR
// with the remaining time; any other select() failure is FAILED (-> IO_ERROR), not TIMEOUT.
static Wait wait_fd(int fd, bool want_write, Clock::time_point deadline) {
  for (;;) {
    const auto left = std::chrono::duration_cast<std::chrono::microseconds>(deadline - Clock::now()).count();
    if (left <= 0)
      return Wait::TIMEOUT;
    fd_set set;
    FD_ZERO(&set);
    FD_SET(fd, &set);
    struct timeval tv {};
    tv.tv_sec = static_cast<time_t>(left / 1000000);
    tv.tv_usec = static_cast<suseconds_t>(left % 1000000);
    // ::select -- inside namespace esphome, plain `select` names the ESPHome select component.
    const int n = ::select(fd + 1, want_write ? nullptr : &set, want_write ? &set : nullptr, nullptr, &tv);
    if (n > 0)
      return Wait::READY;
    if (n == 0)
      return Wait::TIMEOUT;
    if (errno != EINTR)
      return Wait::FAILED;
  }
}

static FetchStatus wait_status(Wait w) {
  return w == Wait::TIMEOUT ? FetchStatus::TIMEOUT : FetchStatus::IO_ERROR;
}

static FetchStatus exchange_(int fd, const char *ipv4, uint16_t port, const std::string &request,
                             Clock::time_point deadline, size_t max_bytes, std::string *raw) {
  struct sockaddr_in dest;
  std::memset(&dest, 0, sizeof(dest));
  dest.sin_family = AF_INET;
  dest.sin_port = htons(port);
  if (inet_pton(AF_INET, ipv4, &dest.sin_addr) != 1)
    return FetchStatus::BAD_ADDRESS;
  if (::connect(fd, reinterpret_cast<struct sockaddr *>(&dest), sizeof(dest)) != 0) {
    if (errno != EINPROGRESS)
      return FetchStatus::CONNECT_FAILED;
    const Wait w = wait_fd(fd, true, deadline);
    if (w != Wait::READY)
      return wait_status(w);
    int err = 0;
    socklen_t len = sizeof(err);
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0)
      return FetchStatus::CONNECT_FAILED;
  }
  size_t sent = 0;
  while (sent < request.size()) {
    const ssize_t w = ::send(fd, request.data() + sent, request.size() - sent, 0);
    if (w > 0) {
      sent += static_cast<size_t>(w);
    } else if (w < 0 && errno == EINTR) {
      continue;
    } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      const Wait ws = wait_fd(fd, true, deadline);
      if (ws != Wait::READY)
        return wait_status(ws);
    } else {
      return FetchStatus::IO_ERROR;
    }
  }
  char buf[512];
  for (;;) {
    const ssize_t r = ::recv(fd, buf, sizeof(buf), 0);
    if (r > 0) {
      // Size check before the append: *raw never grows past max_bytes.
      if (raw->size() + static_cast<size_t>(r) > max_bytes)
        return FetchStatus::TOO_LARGE;
      raw->append(buf, static_cast<size_t>(r));
      // Done once Content-Length / the last chunk is in, even if the peer keeps
      // the socket open (ignores "Connection: close").
      if (http_response_complete(*raw))
        return FetchStatus::OK;
    } else if (r == 0) {
      return FetchStatus::OK;  // Connection: close -> EOF ends the response
    } else if (errno == EINTR) {
      continue;
    } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
      const Wait ws = wait_fd(fd, false, deadline);
      if (ws != Wait::READY)
        return wait_status(ws);
    } else {
      return FetchStatus::IO_ERROR;
    }
  }
}

FetchStatus http_exchange(const char *ipv4, uint16_t port, const std::string &request, uint32_t timeout_ms,
                          size_t max_bytes, std::string *raw) {
  raw->clear();
  // A typical Gen1 /status fits; larger bodies grow 4 -> 8 -> 16 KB (heap peak:
  // see the design notes below).
  raw->reserve(max_bytes < INITIAL_RESERVE ? max_bytes : INITIAL_RESERVE);
  const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
  const int fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (fd < 0)
    return FetchStatus::SOCKET_FAILED;
  const int fl = ::fcntl(fd, F_GETFL, 0);
  if (fl < 0 || ::fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
    ::close(fd);
    return FetchStatus::SOCKET_FAILED;
  }
  const FetchStatus st = exchange_(fd, ipv4, port, request, deadline, max_bytes, raw);
  ::close(fd);
  return st;
}

}  // namespace esphome::ef_pro3em_meter
