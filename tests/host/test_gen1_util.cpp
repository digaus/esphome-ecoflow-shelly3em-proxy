// Host-side tests for ef_pro3em_meter/gen1_util. Build + run: see PLAN_B2 V1.
// Optional: ./build/test_gen1_util <file> parses a captured Gen1 GET /status
// body and prints the resulting sample (exit 0 = parsed, 1 = rejected).
#include "gen1_util.h"
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

using namespace esphome::ef_pro3em_meter;

static int g_fail = 0;
#define CHECK_EQ(actual, expected)                                                              \
  do {                                                                                          \
    auto _a = (actual);                                                                         \
    auto _e = (expected);                                                                       \
    if (!(_a == _e)) {                                                                          \
      std::printf("FAIL %s:%d\n  expected: %s\n  actual:   %s\n", __FILE__, __LINE__,          \
                  std::string(_e).c_str(), std::string(_a).c_str());                           \
      g_fail++;                                                                                 \
    }                                                                                           \
  } while (0)
#define CHECK(cond)                                                                             \
  do {                                                                                          \
    if (!(cond)) {                                                                              \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                               \
      g_fail++;                                                                                 \
    }                                                                                           \
  } while (0)
#define CHECK_NEAR(actual, expected) CHECK(std::fabs(double(actual) - double(expected)) < 1e-3)

// Shape of the official "Shelly 3EM: /status" example (common /status keys +
// relays + emeters + total_power + fs_mounted), with non-zero, invented values.
// Replace or extend with a real device capture once one exists (V5 step 2).
static const char *GEN1_STATUS =
    R"({"wifi_sta":{"connected":true,"ssid":"Castle","ip":"192.168.2.65","rssi":-54},)"
    R"("cloud":{"enabled":false,"connected":false},"mqtt":{"connected":false},)"
    R"("time":"17:42","unixtime":1733580000,"serial":1,"has_update":false,"mac":"98F4ABB929CC",)"
    R"("update":{"status":"idle","has_update":false,"new_version":"20230913-114244/v1.14.0-gcb84623",)"
    R"("old_version":"20230913-114244/v1.14.0-gcb84623"},)"
    R"("relays":[{"ison":false,"has_timer":false,"timer_started":0,"timer_duration":0,)"
    R"("timer_remaining":0,"overpower":false,"is_valid":true,"source":"http"}],)"
    R"("emeters":[)"
    R"({"power":523.45,"pf":0.98,"current":2.31,"voltage":231.12,"is_valid":true,"total":123456.7,"total_returned":2345.6},)"
    R"({"power":-210.10,"pf":-0.75,"current":1.21,"voltage":229.80,"is_valid":true,"total":98765.4,"total_returned":34567.8},)"
    R"({"power":0,"pf":0,"current":0,"voltage":230.50,"is_valid":true,"total":0,"total_returned":0}],)"
    R"("total_power":313.35,"fs_mounted":true,"ram_total":50648,"ram_free":38376,"ram_lwm":32968,)"
    R"("fs_size":233681,"fs_free":174194,"uptime":39})";

static std::string with_emeters(const std::string &emeters) {
  return std::string(R"({"relays":[{"ison":false,"is_valid":true}],"emeters":)") + emeters +
         R"(,"total_power":0,"uptime":1})";
}
static const char *EM_OK = R"({"power":1,"pf":1,"current":0.1,"voltage":230,"is_valid":true,"total":1,"total_returned":0})";

static int parse_file(const char *path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) {
    std::printf("cannot open %s\n", path);
    return 1;
  }
  std::stringstream ss;
  ss << f.rdbuf();
  SampleIn s;
  const char *why = nullptr;
  if (!parse_gen1_status(ss.str(), &s, &why)) {
    std::printf("REJECTED: %s\n", why);
    return 1;
  }
  for (int i = 0; i < 3; i++)
    std::printf("phase %c: power=%.2f W voltage=%.2f V current=%.3f A pf=%.2f total=%.1f Wh total_returned=%.1f Wh\n",
                'a' + i, s.ph[i].power, s.ph[i].voltage, s.ph[i].current, s.ph[i].pf, s.en[i].act, s.en[i].act_ret);
  std::printf("PARSED\n");
  return 0;
}

int main(int argc, char **argv) {
  if (argc > 1)
    return parse_file(argv[1]);

  // --- base64_vectors (RFC 4648 section 10 + the Basic-auth example) ---
  CHECK_EQ(base64_encode(""), std::string(""));
  CHECK_EQ(base64_encode("f"), std::string("Zg=="));
  CHECK_EQ(base64_encode("fo"), std::string("Zm8="));
  CHECK_EQ(base64_encode("foo"), std::string("Zm9v"));
  CHECK_EQ(base64_encode("foob"), std::string("Zm9vYg=="));
  CHECK_EQ(base64_encode("fooba"), std::string("Zm9vYmE="));
  CHECK_EQ(base64_encode("foobar"), std::string("Zm9vYmFy"));
  CHECK_EQ(base64_encode("admin:pass"), std::string("YWRtaW46cGFzcw=="));
  CHECK_EQ(base64_encode("Aladdin:open sesame"), std::string("QWxhZGRpbjpvcGVuIHNlc2FtZQ=="));  // RFC 7617
  CHECK_EQ(base64_encode(std::string("\xff\xfe\x00", 3)), std::string("//4A"));                // high bytes, NUL

  // --- request_without_auth / request_with_auth / request_port ---
  CHECK_EQ(gen1_status_request("192.168.1.50", 80, ""),
           std::string("GET /status HTTP/1.0\r\nHost: 192.168.1.50\r\nConnection: close\r\n\r\n"));
  CHECK_EQ(gen1_status_request("192.168.1.50", 80, base64_encode("admin:pass")),
           std::string("GET /status HTTP/1.0\r\nHost: 192.168.1.50\r\nAuthorization: Basic YWRtaW46cGFzcw==\r\n"
                       "Connection: close\r\n\r\n"));
  CHECK_EQ(gen1_status_request("127.0.0.1", 18080, ""),
           std::string("GET /status HTTP/1.0\r\nHost: 127.0.0.1:18080\r\nConnection: close\r\n\r\n"));

  // --- http_200_body / http_401 / http_no_header_end / content-length / chunked ---
  {
    int st = 0;
    std::string body;
    CHECK(parse_http_response("HTTP/1.0 200 OK\r\nContent-Type: application/json\r\n\r\n{\"a\":1}", &st, &body));
    CHECK(st == 200);
    CHECK_EQ(body, std::string("{\"a\":1}"));
    CHECK(parse_http_response("HTTP/1.1 401 Unauthorized\r\nWWW-Authenticate: Basic realm=\"x\"\r\n\r\n401", &st, &body));
    CHECK(st == 401);
    CHECK(!parse_http_response("HTTP/1.0 200 OK\r\nContent-Type: x\r\n", &st, &body));  // no header end
    CHECK(!parse_http_response("garbage", &st, &body));
    CHECK(!parse_http_response("HTTP/1.0 2x0 OK\r\n\r\n", &st, &body));
    // Content-Length: exact, extra bytes cut, truncated rejected, case-insensitive name
    CHECK(parse_http_response("HTTP/1.1 200 OK\r\ncontent-LENGTH: 3\r\n\r\nabcdef", &st, &body));
    CHECK_EQ(body, std::string("abc"));
    CHECK(!parse_http_response("HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nabc", &st, &body));
    CHECK(!parse_http_response("HTTP/1.1 200 OK\r\nContent-Length: x\r\n\r\nabc", &st, &body));
    // chunked (in case the device ignores HTTP/1.0): two chunks, extension, last chunk
    CHECK(parse_http_response("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                              "4\r\n{\"a\"\r\n3;x=y\r\n:1}\r\n0\r\n\r\n",
                              &st, &body));
    CHECK(st == 200);
    CHECK_EQ(body, std::string("{\"a\":1}"));
    CHECK(!parse_http_response("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n10\r\nabc\r\n", &st, &body));
    CHECK(!parse_http_response("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\nabc\r\n0\r\n\r\n", &st, &body));
    // malformed chunk sizes: negative, size_t-max, overflow (> 16 hex digits)
    {
      const std::string H = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
      CHECK(!parse_http_response(H + "-1\r\nab\r\n0\r\n\r\n", &st, &body));
      CHECK(!parse_http_response(H + "ffffffffffffffff\r\nab\r\n0\r\n\r\n", &st, &body));
      CHECK(!parse_http_response(H + "ffffffffffffffffffff\r\nab\r\n0\r\n\r\n", &st, &body));
    }
  }

  // --- http_response_complete (http_exchange stops without waiting for EOF) ---
  CHECK(!http_response_complete("HTTP/1.1 200 OK\r\nContent-Length: 3\r\n"));       // header not complete
  CHECK(!http_response_complete("HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nab"));  // body short
  CHECK(http_response_complete("HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nabc"));
  CHECK(http_response_complete("HTTP/1.1 401 Unauthorized\r\ncontent-length: 0\r\n\r\n"));
  CHECK(!http_response_complete("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n"));  // no last chunk
  CHECK(http_response_complete("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\n\r\n"));
  CHECK(!http_response_complete("HTTP/1.0 200 OK\r\nContent-Type: x\r\n\r\n{\"a\":1}"));  // no length: EOF decides
  CHECK(!http_response_complete("HTTP/1.1 200 OK\r\nContent-Length: x\r\n\r\nabc"));      // malformed: EOF/timeout
  {
    const std::string H = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
    CHECK(!http_response_complete(H + "-1\r\nab\r\n0\r\n\r\n"));
    CHECK(!http_response_complete(H + "ffffffffffffffff\r\nab\r\n0\r\n\r\n"));
    CHECK(!http_response_complete(H + "ffffffffffffffffffff\r\nab\r\n0\r\n\r\n"));
  }

  // --- parse_gen1_typical (docs-shaped fixture) ---
  {
    SampleIn s;
    const char *why = nullptr;
    CHECK(parse_gen1_status(GEN1_STATUS, &s, &why));
    CHECK_NEAR(s.ph[0].power, 523.45);
    CHECK_NEAR(s.ph[0].voltage, 231.12);
    CHECK_NEAR(s.ph[0].current, 2.31);
    CHECK_NEAR(s.ph[0].pf, 0.98);
    CHECK_NEAR(s.en[0].act, 123456.7);
    CHECK_NEAR(s.en[0].act_ret, 2345.6);
    CHECK_NEAR(s.ph[1].power, -210.10);  // export stays negative (import positive)
    CHECK_NEAR(s.ph[1].pf, -0.75);       // raw sign kept: derive_phase takes |pf|
    CHECK_NEAR(s.en[1].act_ret, 34567.8);
    CHECK_NEAR(s.ph[2].power, 0.0);
    CHECK_NEAR(s.ph[2].voltage, 230.50);
    for (const auto &ph : s.ph)
      CHECK(std::isnan(ph.freq));  // Gen1 has no frequency -> meter option
    // end-to-end through the B1 model: totals and emdata
    const EmOut em = derive_em(s, DeriveOpts{});
    CHECK_EQ(fmt_num(em.total_act_power, 3), std::string("313.350"));
    CHECK_EQ(fmt_num(em.ph[1].pf, 2), std::string("0.75"));
    CHECK_EQ(fmt_num(em.ph[1].freq, 1), std::string("50.0"));
    const EmDataOut ed = derive_emdata(s);
    CHECK(ed.valid);
    CHECK_EQ(fmt_num(ed.total_act, 2), std::string("222222.10"));
    CHECK_EQ(fmt_num(ed.total_act_ret, 2), std::string("36913.40"));
  }

  // --- parse_gen1_whitespace_and_order (pretty-printed, keys reordered) ---
  {
    const std::string body =
        "{\n  \"emeters\" : [\n    { \"is_valid\" : true, \"total_returned\" : 5, \"total\" : 10, \"power\" : 100.5 },\n"
        "    {\"power\":-1,\"total\":0,\"total_returned\":0},\n    {\"power\":2,\"total\":0,\"total_returned\":0}\n  ]\n}";
    SampleIn s;
    const char *why = nullptr;
    CHECK(parse_gen1_status(body, &s, &why));
    CHECK_NEAR(s.ph[0].power, 100.5);
    CHECK_NEAR(s.en[0].act, 10.0);  // "total" not confused with "total_returned"
    CHECK_NEAR(s.en[0].act_ret, 5.0);
    CHECK(std::isnan(s.ph[0].voltage));  // absent optional field -> NAN (meter derives)
    CHECK(std::isnan(s.ph[1].pf));
  }

  // --- rejections ---
  {
    SampleIn s;
    const char *why = nullptr;
    const std::string ok3 = std::string("[") + EM_OK + "," + EM_OK + "," + EM_OK + "]";
    CHECK(parse_gen1_status(with_emeters(ok3), &s, &why));

    // parse_gen1_is_valid_false
    std::string bad = ok3;
    bad.replace(bad.rfind("\"is_valid\":true"), 15, "\"is_valid\":false");
    CHECK(!parse_gen1_status(with_emeters(bad), &s, &why));
    CHECK_EQ(std::string(why), std::string("an emeter reports is_valid:false"));
    // parse_gen1_two_emeters / four_emeters / empty
    CHECK(!parse_gen1_status(with_emeters(std::string("[") + EM_OK + "," + EM_OK + "]"), &s, &why));
    CHECK_EQ(std::string(why), std::string("expected 3 emeters (Shelly 3EM)"));
    CHECK(!parse_gen1_status(with_emeters(std::string("[") + EM_OK + "," + EM_OK + "," + EM_OK + "," + EM_OK + "]"),
                             &s, &why));
    CHECK(!parse_gen1_status(with_emeters("[]"), &s, &why));
    // parse_gen1_missing_power / null power / string power
    const std::string no_power = R"({"pf":1,"current":0.1,"voltage":230,"is_valid":true,"total":1,"total_returned":0})";
    CHECK(!parse_gen1_status(with_emeters(std::string("[") + EM_OK + "," + no_power + "," + EM_OK + "]"), &s, &why));
    CHECK_EQ(std::string(why), std::string("an emeter has no numeric \"power\""));
    CHECK(!parse_gen1_status(with_emeters(std::string("[") + EM_OK + ",{\"power\":null}," + EM_OK + "]"), &s, &why));
    CHECK(!parse_gen1_status(with_emeters(std::string("[") + EM_OK + ",{\"power\":\"12\"}," + EM_OK + "]"), &s, &why));
    // parse_gen1_no_emeters / not an array / truncated body / element not an object
    CHECK(!parse_gen1_status(R"({"relays":[],"total_power":0})", &s, &why));
    CHECK_EQ(std::string(why), std::string("no \"emeters\" array"));
    CHECK(!parse_gen1_status(R"({"emeters":{"power":1}})", &s, &why));
    {
      const std::string full = GEN1_STATUS;  // cut inside the third emeter
      CHECK(!parse_gen1_status(full.substr(0, full.find("\"total_power\"") - 20), &s, &why));
    }
    CHECK(!parse_gen1_status(with_emeters("[1,2,3]"), &s, &why));
    // the relay's is_valid / "power" text inside a string must not leak into emeters
    CHECK(parse_gen1_status(R"({"relays":[{"is_valid":false,"source":"\"power\":5"}],"emeters":[)" + std::string(EM_OK) +
                                "," + EM_OK + "," + EM_OK + "]}",
                            &s, &why));
  }

  if (g_fail == 0)
    std::printf("ALL TESTS PASSED\n");
  return g_fail == 0 ? 0 : 1;
}
