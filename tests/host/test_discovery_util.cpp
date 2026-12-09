// Host-side tests for discovery_util (PLAN_C1). Build + run: PLAN_C1 Task 1 Step 4 / V1.
#include "discovery_util.h"
#include <cstdio>
#include <string>

using namespace esphome::ef_pro3em_proxy;

static int g_fail = 0;
#define CHECK(cond)                                                                             \
  do {                                                                                          \
    if (!(cond)) {                                                                              \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                               \
      g_fail++;                                                                                 \
    }                                                                                           \
  } while (0)

static std::string devinfo(const std::string &id, const std::string &mac, const std::string &app) {
  return "{\"id\":0,\"src\":\"" + id + "\",\"result\":{\"name\":null,\"id\":\"" + id + "\",\"mac\":\"" + mac +
         "\",\"slot\":1,\"model\":\"S3EM-003CXCEU63\",\"gen\":3,\"fw_id\":\"20250101-000000/1.6.1-g\",\"ver\":\"1.6.1\","
         "\"app\":\"" + app + "\",\"auth_en\":false,\"auth_domain\":null}}";
}

int main() {
  // --- mac_from_instance: same rule as before PLAN_C1 ---
  CHECK(mac_from_instance("shelly3em63g3-8cbfea9a1b90") == "8CBFEA9A1B90");
  CHECK(mac_from_instance("shellypro3em-EC6260976478") == "EC6260976478");
  CHECK(mac_from_instance("shellypro3em") == "");                // no '-'
  CHECK(mac_from_instance("shellypro3em-ec626097647") == "");    // 11 chars
  CHECK(mac_from_instance("shellypro3em-ec62609764780") == "");  // 13 chars
  CHECK(mac_from_instance("a-b-ec6260976478") == "EC6260976478");  // last '-'
  CHECK(mac_from_instance("") == "");

  // --- parse_ipv4 ---
  CHECK(parse_ipv4("192.168.3.10").value_or(0) == 0xC0A8030Au);
  CHECK(parse_ipv4("0.0.0.0").value_or(1) == 0u);
  CHECK(parse_ipv4("255.255.255.255").value_or(0) == 0xFFFFFFFFu);
  CHECK(!parse_ipv4("").has_value());
  CHECK(!parse_ipv4("192.168.3").has_value());
  CHECK(!parse_ipv4("192.168.3.10.1").has_value());
  CHECK(!parse_ipv4("192.168.3.256").has_value());
  CHECK(!parse_ipv4("192.168.3.0010").has_value());  // leading zero (also 4 digits)
  CHECK(!parse_ipv4("192.168..10").has_value());
  CHECK(!parse_ipv4("192.168.3.010").has_value());  // leading zero = octal in inet_aton
  CHECK(!parse_ipv4("192.168.003.10").has_value());
  CHECK(parse_ipv4("10.0.0.1").value_or(0) == 0x0A000001u);
  CHECK(!parse_ipv4(" 192.168.3.10").has_value());
  CHECK(!parse_ipv4("192.168.3.10 ").has_value());
  CHECK(!parse_ipv4("192.168.3.-1").has_value());
  CHECK(!parse_ipv4("fe80::1").has_value());  // IPv4 only (limitations entry 6)

  // --- saved_ip_for ---
  CHECK(saved_ip_for("shelly3em63g3-8cbfea9a1b90", "192.168.3.10", "shelly3em63g3-8cbfea9a1b90") == "192.168.3.10");
  CHECK(saved_ip_for("SHELLY3EM63G3-8CBFEA9A1B90", "192.168.3.10", "shelly3em63g3-8cbfea9a1b90") == "192.168.3.10");
  CHECK(saved_ip_for("shellypro3em-ec6260976478", "192.168.1.126", "shelly3em63g3-8cbfea9a1b90") == "");  // other meter
  CHECK(saved_ip_for("", "192.168.3.10", "shelly3em63g3-8cbfea9a1b90") == "");
  CHECK(saved_ip_for("shelly3em63g3-8cbfea9a1b90", "192.168.3.10", "") == "");
  CHECK(saved_ip_for("shelly3em63g3-8cbfea9a1b90", "", "shelly3em63g3-8cbfea9a1b90") == "");
  CHECK(saved_ip_for("shelly3em63g3-8cbfea9a1b90", "0.0.0.0", "shelly3em63g3-8cbfea9a1b90") == "");
  CHECK(saved_ip_for("shelly3em63g3-8cbfea9a1b90", "255.255.255.255", "shelly3em63g3-8cbfea9a1b90") == "");
  CHECK(saved_ip_for("shelly3em63g3-8cbfea9a1b90", "192.168.3.x", "shelly3em63g3-8cbfea9a1b90") == "");

  // --- check_device_info ---
  const std::string inst = "shelly3em63g3-8cbfea9a1b90";
  {
    auto r = check_device_info(devinfo(inst, "8CBFEA9A1B90", "S3EMG3"), inst);
    CHECK(r.verdict == ProbeVerdict::MATCH);
    CHECK(r.app == "S3EMG3");
  }
  {
    // case-insensitive id and mac
    auto r = check_device_info(devinfo("Shelly3EM63G3-8CBFEA9A1B90", "8cbfea9a1b90", "S3EMG3"), inst);
    CHECK(r.verdict == ProbeVerdict::MATCH);
  }
  {
    // another Shelly at the old IP (DHCP reassigned): never a match
    auto r = check_device_info(devinfo("shellypro3em-ec6260976478", "EC6260976478", "Pro3EM"), inst);
    CHECK(r.verdict == ProbeVerdict::MISMATCH);
    CHECK(r.app.empty());
  }
  {
    // right id, wrong mac (spoofed / corrupted): no match
    auto r = check_device_info(devinfo(inst, "8CBFEA9A1B91", "S3EMG3"), inst);
    CHECK(r.verdict == ProbeVerdict::MISMATCH);
  }
  {
    // right mac, wrong id: no match
    auto r = check_device_info(devinfo("shelly3em63g3-8cbfea9a1b9", "8CBFEA9A1B90", "S3EMG3"), inst);
    CHECK(r.verdict == ProbeVerdict::MISMATCH);
  }
  CHECK(check_device_info("", inst).verdict == ProbeVerdict::NO_ANSWER);
  CHECK(check_device_info("<html>router login</html>", inst).verdict == ProbeVerdict::MISMATCH);
  CHECK(check_device_info("{\"id\":0,\"error\":{\"code\":404,\"message\":\"No handler\"}}", inst).verdict ==
        ProbeVerdict::MISMATCH);
  CHECK(check_device_info("{\"id\":0,\"result\":null}", inst).verdict == ProbeVerdict::MISMATCH);
  // the envelope "id" (request id 0) and "src" must not be taken for result.id
  CHECK(check_device_info("{\"id\":\"" + inst + "\",\"src\":\"" + inst + "\",\"result\":{\"mac\":\"8CBFEA9A1B90\"}}",
                          inst)
            .verdict == ProbeVerdict::MISMATCH);
  // a "name" string that contains "id" text does not shadow the id key
  CHECK(check_device_info("{\"id\":0,\"result\":{\"name\":\"\\\"id\\\":\\\"x\\\"\",\"id\":\"" + inst +
                              "\",\"mac\":\"8CBFEA9A1B90\",\"app\":\"S3EMG3\"}}",
                          inst)
            .verdict == ProbeVerdict::MATCH);
  // instance without a usable MAC never matches
  CHECK(check_device_info(devinfo("shellypro3em", "8CBFEA9A1B90", "Pro3EM"), "shellypro3em").verdict ==
        ProbeVerdict::MISMATCH);

  // --- answer_from_other_device (selected target's IP now held by another device) ---
  CHECK(!answer_from_other_device("{\"id\":7,\"src\":\"" + inst + "\",\"result\":{}}", inst));
  CHECK(!answer_from_other_device("{\"id\":7,\"src\":\"SHELLY3EM63G3-8CBFEA9A1B90\",\"result\":{}}", inst));
  CHECK(answer_from_other_device("{\"id\":7,\"src\":\"shellypro3em-ec6260976478\",\"result\":{}}", inst));
  CHECK(answer_from_other_device("{\"id\":7,\"src\":\"shellyplusplugs-aabbccddeeff\",\"error\":{\"code\":404}}", inst));
  // no src = unverified (NB3): a real Shelly names itself in result and error answers
  CHECK(answer_from_other_device("{\"id\":7,\"result\":{}}", inst));
  CHECK(answer_from_other_device("{\"id\":7,\"error\":{\"code\":404,\"message\":\"No handler\"}}", inst));
  CHECK(answer_from_other_device("<html><body>404 Not Found</body></html>", inst));  // router / printer
  CHECK(answer_from_other_device("{\"id\":7,\"src\":\"\",\"result\":{}}", inst));  // empty src
  CHECK(!answer_from_other_device("<html>router login</html>", ""));           // no expected id
  // real Pro 3EM HTTP answers (build/c1/real_meter_rpc_src.txt): accepted for their own id only
  const std::string pro = "shellypro3em-ec6260976478";
  CHECK(!answer_from_other_device("{\"id\":2,\"src\":\"shellypro3em-ec6260976478\",\"error\":{\"code\":404,"
                                  "\"message\":\"No handler for Foo.Bar\"}}", pro));
  CHECK(!answer_from_other_device("{\"id\":4,\"src\":\"shellypro3em-ec6260976478\",\"error\":{\"code\":-103,"
                                  "\"message\":\"Missing required argument 'id'!\"}}", pro));
  CHECK(!answer_from_other_device("{\"id\":7,\"src\":\"x\",\"result\":{}}", ""));  // no expected id
  // a string VALUE "src" inside the result does not count as the key
  CHECK(!answer_from_other_device("{\"id\":7,\"result\":{\"name\":\"src\"},\"src\":\"" + inst + "\"}", inst));

  // --- pick_target_ip: keep the target IP if the meter still announces it ---
  CHECK(pick_target_ip({}, "") == "");
  CHECK(pick_target_ip({}, "192.168.1.10") == "");
  CHECK(pick_target_ip({"192.168.1.10"}, "") == "192.168.1.10");
  CHECK(pick_target_ip({"192.168.1.10"}, "192.168.1.10") == "192.168.1.10");
  CHECK(pick_target_ip({"192.168.1.20"}, "192.168.1.10") == "192.168.1.20");  // moved (DHCP)
  // dual-homed meter (Ethernet + WiFi), record order differs between rescans: no flip
  CHECK(pick_target_ip({"192.168.1.20", "192.168.1.10"}, "192.168.1.10") == "192.168.1.10");
  CHECK(pick_target_ip({"192.168.1.10", "192.168.1.20"}, "192.168.1.10") == "192.168.1.10");
  CHECK(pick_target_ip({"192.168.1.20", "192.168.1.10"}, "192.168.1.20") == "192.168.1.20");
  // none of them is the current one: first announced (unchanged rule)
  CHECK(pick_target_ip({"192.168.1.30", "192.168.1.20"}, "192.168.1.10") == "192.168.1.30");
  CHECK(pick_target_ip({"192.168.1.1"}, "192.168.1.10") == "192.168.1.1");  // no prefix match

  // --- browse_max_results ---
  CHECK(browse_max_results(0) == BROWSE_MIN_RESULTS);
  CHECK(browse_max_results(BROWSE_HEAP_RESERVE) == BROWSE_MIN_RESULTS);
  CHECK(browse_max_results(BROWSE_HEAP_RESERVE + 20 * BROWSE_RESULT_BYTES - 1) == BROWSE_MIN_RESULTS);
  CHECK(browse_max_results(BROWSE_HEAP_RESERVE + 21 * BROWSE_RESULT_BYTES) == 21);
  CHECK(browse_max_results(BROWSE_HEAP_RESERVE + 64 * BROWSE_RESULT_BYTES + 511) == 64);
  CHECK(browse_max_results(BROWSE_HEAP_RESERVE + 100 * BROWSE_RESULT_BYTES) == BROWSE_MAX_RESULTS);
  CHECK(browse_max_results(0xFFFFFFFFu) == BROWSE_MAX_RESULTS);
  CHECK(BROWSE_MAX_RESULTS <= 255);  // mdns search_init() stores max_results as uint8_t

  // --- wifi_status_ip (PLAN_C2) ---
  // direct + known, healthy target -> the Shelly's IP
  CHECK(wifi_status_ip(true, "192.168.3.227", "192.168.3.10", false) == "192.168.3.10");
  // direct, ESP has no IP -> still the Shelly's IP
  CHECK(wifi_status_ip(true, "", "192.168.3.10", false) == "192.168.3.10");
  // direct, target IP answers as another device -> own IP (never point at a foreign host)
  CHECK(wifi_status_ip(true, "192.168.3.227", "192.168.3.10", true) == "192.168.3.227");
  // proxy -> own IP, also with a known target
  CHECK(wifi_status_ip(false, "192.168.3.227", "192.168.3.10", false) == "192.168.3.227");
  // defensive: direct without target IP -> own IP
  CHECK(wifi_status_ip(true, "192.168.3.227", "", false) == "192.168.3.227");
  // nothing usable -> 0.0.0.0 (as before PLAN_C2)
  CHECK(wifi_status_ip(true, "", "", false) == "0.0.0.0");
  CHECK(wifi_status_ip(false, "", "192.168.3.10", false) == "0.0.0.0");
  CHECK(wifi_status_ip(true, "", "192.168.3.10", true) == "0.0.0.0");

  if (g_fail == 0)
    std::printf("ALL TESTS PASSED\n");
  return g_fail == 0 ? 0 : 1;
}
