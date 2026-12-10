// Host-side tests for identity_patch (PLAN_C3 Task 2). Build + run: PLAN_C3 Task 2 commands / V1.
#include "identity_patch.h"
#include "rpc_util.h"

#include <cstdio>
#include <functional>
#include <string>
#include <vector>

using namespace esphome::ef_pro3em_proxy;

static int g_fail = 0;
#define CHECK(cond)                                                                             \
  do {                                                                                          \
    if (!(cond)) {                                                                              \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                               \
      g_fail++;                                                                                 \
    }                                                                                           \
  } while (0)

// Fake `send`: replays canned answers in order and records every request frame.
struct Fake {
  std::vector<std::string> answers;
  std::vector<std::string> reqs;
  size_t idx = 0;
  std::string call(const std::string &req) {
    reqs.push_back(req);
    return idx < answers.size() ? answers[idx++] : std::string();
  }
  std::function<std::string(const std::string &)> fn() {
    return [this](const std::string &r) { return this->call(r); };
  }
};

static std::string method_of(const std::string &req) { return extract_method(req); }

int main() {
  // ---------------------------------------------------------------------------
  // mqtt_setconfig_to_ecoflow
  // ---------------------------------------------------------------------------
  CHECK(mqtt_setconfig_to_ecoflow(
      "{\"id\":1,\"method\":\"MQTT.SetConfig\",\"params\":{\"config\":{\"enable\":true,"
      "\"server\":\"mqtt-e.ecoflow.com:8893\",\"ssl_ca\":\"ca.pem\",\"user\":\"u\"}}}"));
  // case-insensitive method
  CHECK(mqtt_setconfig_to_ecoflow(
      "{\"id\":1,\"method\":\"mqtt.setconfig\",\"params\":{\"config\":{\"enable\":true,"
      "\"server\":\"mqtt-e.ecoflow.com:8893\"}}}"));
  // bare host, different (public) port
  CHECK(mqtt_setconfig_to_ecoflow(
      "{\"id\":1,\"method\":\"MQTT.SetConfig\",\"params\":{\"config\":{\"server\":\"ecoflow.com:8883\"}}}"));
  // look-alike host: prefix, not a sub-domain
  CHECK(!mqtt_setconfig_to_ecoflow(
      "{\"id\":1,\"method\":\"MQTT.SetConfig\",\"params\":{\"config\":{\"server\":\"evil-ecoflow.com:8893\"}}}"));
  // ecoflow.com is only an inner label, not the suffix
  CHECK(!mqtt_setconfig_to_ecoflow(
      "{\"id\":1,\"method\":\"MQTT.SetConfig\",\"params\":{\"config\":{\"server\":\"mqtt-e.ecoflow.com.evil.net:8893\"}}}"));
  // enable == literal false -> not a candidate
  CHECK(!mqtt_setconfig_to_ecoflow(
      "{\"id\":1,\"method\":\"MQTT.SetConfig\",\"params\":{\"config\":{\"enable\":false,"
      "\"server\":\"mqtt-e.ecoflow.com:8893\"}}}"));
  // other method
  CHECK(!mqtt_setconfig_to_ecoflow(
      "{\"id\":1,\"method\":\"MQTT.GetConfig\",\"params\":{\"config\":{\"server\":\"mqtt-e.ecoflow.com:8893\"}}}"));
  // no config
  CHECK(!mqtt_setconfig_to_ecoflow("{\"id\":1,\"method\":\"MQTT.SetConfig\",\"params\":{}}"));
  // bonus: host without a port (whole string is the host)
  CHECK(mqtt_setconfig_to_ecoflow(
      "{\"id\":1,\"method\":\"MQTT.SetConfig\",\"params\":{\"config\":{\"server\":\"mqtt-e.ecoflow.com\"}}}"));

  // ---------------------------------------------------------------------------
  // find_script (spike list shape S5)
  // ---------------------------------------------------------------------------
  const std::string list_s5 =
      "{\"scripts\":[{\"id\":1,\"name\":\"3\",\"enable\":false,\"running\":true},"
      "{\"id\":2,\"name\":\"script_2\",\"enable\":true,\"running\":true}]}";
  {
    auto e = find_script(list_s5, "3");
    CHECK(e.has_value());
    CHECK(e && e->id == 1 && e->enable == false && e->running == true);
  }
  {
    auto e = find_script(list_s5, "script_2");
    CHECK(e.has_value());
    CHECK(e && e->id == 2 && e->enable == true && e->running == true);
  }
  CHECK(!find_script(list_s5, "ef-identity-patch").has_value());
  // fields in another order inside the entry
  {
    auto e = find_script(
        "{\"scripts\":[{\"name\":\"script_2\",\"running\":true,\"id\":2,\"enable\":true}]}", "script_2");
    CHECK(e.has_value());
    CHECK(e && e->id == 2 && e->enable == true && e->running == true);
  }
  // envelope-wrapped list (result.scripts[]) is handled too
  {
    auto e = find_script("{\"id\":9,\"result\":" + list_s5 + "}", "script_2");
    CHECK(e.has_value());
    CHECK(e && e->id == 2);
  }
  // error envelope -> nullopt
  CHECK(!find_script("{\"id\":5,\"error\":{\"code\":-105,\"message\":\"x\"}}", "3").has_value());

  // ---------------------------------------------------------------------------
  // build_script_rpc
  // ---------------------------------------------------------------------------
  CHECK(build_script_rpc(7, "Script.List", "{}") ==
        "{\"id\":7,\"src\":\"ef_proxy\",\"method\":\"Script.List\",\"params\":{}}");

  // ---------------------------------------------------------------------------
  // install_identity_patch
  // ---------------------------------------------------------------------------
  const std::string code = "// ef-identity-patch abc\nlet x = 1;\n";  // header 24 chars, total 36
  const std::string hdr = "// ef-identity-patch abc";

  // --- not installed: List (no name) -> Create id 5 -> Stop -> PutCode x5 -> SetConfig -> Start ---
  {
    Fake f;
    f.answers = {
        "{\"id\":1,\"result\":{\"scripts\":[{\"id\":1,\"name\":\"3\",\"enable\":false,\"running\":true}]}}",
        "{\"id\":2,\"result\":{\"id\":5}}",                     // Create (NB3: envelope id 2, result id 5)
        "{\"id\":3,\"result\":{\"was_running\":false}}",       // Stop
        "{\"id\":4,\"result\":{\"len\":8}}",                    // PutCode
        "{\"id\":5,\"result\":{\"len\":16}}",
        "{\"id\":6,\"result\":{\"len\":24}}",
        "{\"id\":7,\"result\":{\"len\":32}}",
        "{\"id\":8,\"result\":{\"len\":36}}",
        "{\"id\":9,\"result\":{\"restart_required\":false}}",   // SetConfig
        "{\"id\":10,\"result\":{\"was_running\":false}}",       // Start
    };
    auto r = install_identity_patch(code, 8, f.fn());
    CHECK(r.outcome == PatchOutcome::INSTALLED);
    CHECK(r.script_id == 5);  // NB3: the result.id, not the envelope id
    CHECK(std::string(r.failed_step).empty());
    CHECK(f.reqs.size() == 10);
    CHECK(method_of(f.reqs[0]) == "Script.List");
    CHECK(method_of(f.reqs[1]) == "Script.Create");
    CHECK(method_of(f.reqs[2]) == "Script.Stop");
    CHECK(method_of(f.reqs[3]) == "Script.PutCode");
    CHECK(method_of(f.reqs[4]) == "Script.PutCode");
    CHECK(method_of(f.reqs[5]) == "Script.PutCode");
    CHECK(method_of(f.reqs[6]) == "Script.PutCode");
    CHECK(method_of(f.reqs[7]) == "Script.PutCode");
    CHECK(method_of(f.reqs[8]) == "Script.SetConfig");
    CHECK(method_of(f.reqs[9]) == "Script.Start");
    // first PutCode append:false, later ones append:true
    CHECK(f.reqs[3].find("\"append\":false") != std::string::npos);
    CHECK(f.reqs[3].find("\"append\":true") == std::string::npos);
    for (size_t i = 4; i <= 7; i++)
      CHECK(f.reqs[i].find("\"append\":true") != std::string::npos);
    // the (escaped) code pieces concatenate back to the whole code
    std::string joined;
    for (size_t i = 3; i <= 7; i++)
      joined += extract_str_raw(f.reqs[i], "code");
    CHECK(joined == json_escape(code));
  }

  // --- installed, header equal, enable+running -> CURRENT with exactly 2 requests ---
  {
    Fake f;
    f.answers = {
        "{\"id\":1,\"result\":{\"scripts\":[{\"id\":3,\"name\":\"ef-identity-patch\",\"enable\":true,"
        "\"running\":true}]}}",
        "{\"id\":2,\"result\":{\"data\":\"" + hdr + "\",\"left\":0}}",
    };
    auto r = install_identity_patch(code, 8, f.fn());
    CHECK(r.outcome == PatchOutcome::CURRENT);
    CHECK(r.script_id == 3);
    CHECK(f.reqs.size() == 2);
    CHECK(method_of(f.reqs[0]) == "Script.List");
    CHECK(method_of(f.reqs[1]) == "Script.GetCode");
    CHECK(f.reqs[1].find("\"len\":24") != std::string::npos);
    CHECK(f.reqs[1].find("\"offset\":0") != std::string::npos);
  }

  // --- installed, header equal, enable:false + running:false -> SetConfig + Start, CURRENT ---
  {
    Fake f;
    f.answers = {
        "{\"id\":1,\"result\":{\"scripts\":[{\"id\":3,\"name\":\"ef-identity-patch\",\"enable\":false,"
        "\"running\":false}]}}",
        "{\"id\":2,\"result\":{\"data\":\"" + hdr + "\",\"left\":0}}",
        "{\"id\":3,\"result\":{\"restart_required\":false}}",  // SetConfig
        "{\"id\":4,\"result\":{\"was_running\":false}}",       // Start
    };
    auto r = install_identity_patch(code, 8, f.fn());
    CHECK(r.outcome == PatchOutcome::CURRENT);
    CHECK(r.script_id == 3);
    CHECK(f.reqs.size() == 4);
    CHECK(method_of(f.reqs[2]) == "Script.SetConfig");
    CHECK(method_of(f.reqs[3]) == "Script.Start");
  }

  // --- installed, header differs -> Stop/PutCode.../SetConfig/Start on the existing id, no Create ---
  {
    Fake f;
    f.answers = {
        "{\"id\":1,\"result\":{\"scripts\":[{\"id\":3,\"name\":\"ef-identity-patch\",\"enable\":true,"
        "\"running\":true}]}}",
        "{\"id\":2,\"result\":{\"data\":\"// ef-identity-patch OLD\",\"left\":0}}",  // differs
        "{\"id\":3,\"result\":{\"was_running\":true}}",   // Stop
        "{\"id\":4,\"result\":{\"len\":8}}",
        "{\"id\":5,\"result\":{\"len\":16}}",
        "{\"id\":6,\"result\":{\"len\":24}}",
        "{\"id\":7,\"result\":{\"len\":32}}",
        "{\"id\":8,\"result\":{\"len\":36}}",
        "{\"id\":9,\"result\":{\"restart_required\":false}}",
        "{\"id\":10,\"result\":{\"was_running\":true}}",
    };
    auto r = install_identity_patch(code, 8, f.fn());
    CHECK(r.outcome == PatchOutcome::INSTALLED);
    CHECK(r.script_id == 3);  // existing id, not a new Create
    bool any_create = false;
    for (const auto &q : f.reqs)
      if (method_of(q) == "Script.Create")
        any_create = true;
    CHECK(!any_create);
    CHECK(method_of(f.reqs[2]) == "Script.Stop");
    CHECK(method_of(f.reqs[3]) == "Script.PutCode");
  }

  // --- List transport failure ("") -> FAILED "list" ---
  {
    Fake f;
    f.answers = {""};
    auto r = install_identity_patch(code, 8, f.fn());
    CHECK(r.outcome == PatchOutcome::FAILED);
    CHECK(std::string(r.failed_step) == "list");
  }

  // --- Create error envelope -> FAILED "create" ---
  {
    Fake f;
    f.answers = {
        "{\"id\":1,\"result\":{\"scripts\":[{\"id\":1,\"name\":\"3\",\"enable\":false,\"running\":true}]}}",
        "{\"id\":2,\"error\":{\"code\":-105,\"message\":\"nope\"}}",
    };
    auto r = install_identity_patch(code, 8, f.fn());
    CHECK(r.outcome == PatchOutcome::FAILED);
    CHECK(std::string(r.failed_step) == "create");
  }

  // --- second PutCode error -> FAILED "put", no SetConfig/Start sent ---
  {
    Fake f;
    f.answers = {
        "{\"id\":1,\"result\":{\"scripts\":[{\"id\":1,\"name\":\"3\",\"enable\":false,\"running\":true}]}}",
        "{\"id\":2,\"result\":{\"id\":5}}",                 // Create
        "{\"id\":3,\"result\":{\"was_running\":false}}",   // Stop
        "{\"id\":4,\"result\":{\"len\":8}}",               // PutCode 1 ok
        "{\"id\":5,\"error\":{\"code\":-103,\"message\":\"boom\"}}",  // PutCode 2 fails
    };
    auto r = install_identity_patch(code, 8, f.fn());
    CHECK(r.outcome == PatchOutcome::FAILED);
    CHECK(std::string(r.failed_step) == "put");
    CHECK(r.script_id == 5);
    for (const auto &q : f.reqs) {
      CHECK(method_of(q) != "Script.SetConfig");
      CHECK(method_of(q) != "Script.Start");
    }
  }

  // --- GetCode transport failure ("") -> FAILED "get" (NB6, no rewrite) ---
  {
    Fake f;
    f.answers = {
        "{\"id\":1,\"result\":{\"scripts\":[{\"id\":3,\"name\":\"ef-identity-patch\",\"enable\":true,"
        "\"running\":true}]}}",
        "",  // GetCode transport failure
    };
    auto r = install_identity_patch(code, 8, f.fn());
    CHECK(r.outcome == PatchOutcome::FAILED);
    CHECK(std::string(r.failed_step) == "get");
    CHECK(f.reqs.size() == 2);  // no fall-through to Stop/PutCode
  }

  // --- code with a quote and a newline is carried escaped in the PutCode frames ---
  {
    const std::string tricky = "// ef-identity-patch q\nlet s = \"a\\nb\";\n";
    Fake f;
    // one chunk big enough to hold all of `tricky`
    f.answers = {
        "{\"id\":1,\"result\":{\"scripts\":[]}}",   // empty list -> Create
        "{\"id\":2,\"result\":{\"id\":5}}",
        "{\"id\":3,\"result\":{\"was_running\":false}}",
        "{\"id\":4,\"result\":{\"len\":" + std::to_string(tricky.size()) + "}}",
        "{\"id\":5,\"result\":{\"restart_required\":false}}",
        "{\"id\":6,\"result\":{\"was_running\":false}}",
    };
    auto r = install_identity_patch(tricky, 4096, f.fn());
    CHECK(r.outcome == PatchOutcome::INSTALLED);
    // the PutCode frame carries the escaped quote and newline
    CHECK(f.reqs[3].find("\\\"") != std::string::npos);  // an escaped quote
    CHECK(f.reqs[3].find("\\n") != std::string::npos);   // an escaped newline
    CHECK(extract_str_raw(f.reqs[3], "code") == json_escape(tricky));
  }

  if (g_fail == 0)
    std::printf("ALL TESTS PASSED\n");
  return g_fail == 0 ? 0 : 1;
}
