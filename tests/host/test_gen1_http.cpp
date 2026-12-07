// Host integration test for ef_pro3em_meter/gen1_http + gen1_util against the
// fake Gen1 server. Start tests/fake_gen1/fake_gen1.py first (see PLAN_B2 V2),
// then run: ./build/test_gen1_http <base_port>
#include "gen1_http.h"
#include "gen1_util.h"

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>

using namespace esphome::ef_pro3em_meter;

static int g_fail = 0;
#define CHECK(cond)                                                                             \
  do {                                                                                          \
    if (!(cond)) {                                                                              \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                               \
      g_fail++;                                                                                 \
    }                                                                                           \
  } while (0)

static constexpr size_t MAX_BYTES = 16 * 1024;

// One poll as the device does it: exchange, HTTP parse, /status parse.
struct Poll {
  FetchStatus fetch;
  bool http_ok = false;
  int status = 0;
  bool parsed = false;
  SampleIn s;
  long ms = 0;
};
static Poll poll(uint16_t port, const std::string &auth_b64, uint32_t timeout_ms) {
  Poll p;
  std::string raw, body;
  const auto t0 = std::chrono::steady_clock::now();
  p.fetch = http_exchange("127.0.0.1", port, gen1_status_request("127.0.0.1", port, auth_b64), timeout_ms, MAX_BYTES,
                          &raw);
  p.ms = static_cast<long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
  if (p.fetch == FetchStatus::OK)
    p.http_ok = parse_http_response(raw, &p.status, &body);
  const char *why = nullptr;
  if (p.http_ok && p.status == 200)
    p.parsed = parse_gen1_status(body, &p.s, &why);
  std::printf("port %u: fetch=%s http_ok=%d status=%d parsed=%d (%ld ms)\n", port, fetch_status_str(p.fetch),
              p.http_ok, p.status, p.parsed, p.ms);
  return p;
}

int main(int argc, char **argv) {
  if (argc < 2) {
    std::printf("usage: %s <fake_gen1 base port>\n", argv[0]);
    return 2;
  }
  std::signal(SIGPIPE, SIG_IGN);  // a peer that closes early must not kill the test
  const uint16_t base = static_cast<uint16_t>(std::atoi(argv[1]));
  const std::string good = base64_encode("admin:s3cret");

  // ok: HTTP/1.0 + Content-Length
  Poll p = poll(base + 0, "", 3000);
  CHECK(p.fetch == FetchStatus::OK && p.status == 200 && p.parsed);
  CHECK(p.s.ph[1].power < -210.0f && p.s.ph[1].power > -210.2f);
  // auth: no header -> 401; wrong -> 401; right -> 200 + parsed
  p = poll(base + 1, "", 3000);
  CHECK(p.fetch == FetchStatus::OK && p.status == 401 && !p.parsed);
  p = poll(base + 1, base64_encode("admin:wrong"), 3000);
  CHECK(p.status == 401);
  p = poll(base + 1, good, 3000);
  CHECK(p.status == 200 && p.parsed);
  // chunked: de-chunked and parsed
  p = poll(base + 2, "", 3000);
  CHECK(p.status == 200 && p.parsed);
  // hang: bounded by the timeout (1000 ms, generous upper bound for CI noise)
  p = poll(base + 3, "", 1000);
  CHECK(p.fetch == FetchStatus::TIMEOUT && p.ms >= 900 && p.ms < 2000);
  // invalid: HTTP fine, parser rejects
  p = poll(base + 4, "", 3000);
  CHECK(p.status == 200 && !p.parsed);
  // big: size cap
  p = poll(base + 5, "", 3000);
  CHECK(p.fetch == FetchStatus::TOO_LARGE);
  // keep-alive: the peer ignores "Connection: close" and holds the socket after
  // the response -> complete on Content-Length / last chunk, well under the timeout
  p = poll(base + 6, "", 3000);
  CHECK(p.fetch == FetchStatus::OK && p.status == 200 && p.parsed && p.ms < 1000);
  p = poll(base + 7, "", 3000);
  CHECK(p.fetch == FetchStatus::OK && p.status == 200 && p.parsed && p.ms < 1000);
  // closed port (base + 8 has no listener): connect failed, fast
  p = poll(base + 8, "", 3000);
  CHECK(p.fetch == FetchStatus::CONNECT_FAILED && p.ms < 1000);
  // bad address
  std::string raw;
  CHECK(http_exchange("not-an-ip", 80, "x", 1000, MAX_BYTES, &raw) == FetchStatus::BAD_ADDRESS);

  if (g_fail == 0)
    std::printf("ALL TESTS PASSED\n");
  return g_fail == 0 ? 0 : 1;
}
