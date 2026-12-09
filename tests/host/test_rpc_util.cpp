// Host-side tests for rpc_util. Build + run: see Verification V1.
#include "rpc_util.h"
#include "log_redact.h"
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

using namespace esphome::ef_pro3em_proxy;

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

int main() {
  // --- existing semantics kept ---
  CHECK_EQ(extract_method(R"({"id":1,"method":"EM.GetStatus","params":{"id":0}})"), std::string("EM.GetStatus"));
  CHECK_EQ(extract_id_token(R"({"id":42,"method":"x"})"), std::string("42"));
  CHECK_EQ(extract_id_token(R"({"id":"abc","method":"x"})"), std::string("\"abc\""));
  CHECK_EQ(extract_id_token(R"({"method":"x"})"), std::string("0"));
  {
    std::string s = "shellypro3em-aabb x shellypro3em-aabb";
    replace_all(s, "shellypro3em-aabb", "ecoflowpro3em-aabb");
    CHECK_EQ(s, std::string("ecoflowpro3em-aabb x ecoflowpro3em-aabb"));
  }
  CHECK_EQ(to_upper("a1b2"), std::string("A1B2"));
  CHECK_EQ(to_lower("A1B2"), std::string("a1b2"));

  // --- extract_raw_value ---
  const std::string env = R"({"id":1,"src":"dev","result":{"a":{"b":[1,2,"}"]},"c":"x\"y"}})";
  CHECK_EQ(extract_raw_value(env, "result").value_or("<none>"), std::string(R"({"a":{"b":[1,2,"}"]},"c":"x\"y"})"));
  CHECK_EQ(extract_raw_value(env, "src").value_or("<none>"), std::string("\"dev\""));
  CHECK_EQ(extract_raw_value(env, "id").value_or("<none>"), std::string("1"));
  CHECK_EQ(extract_raw_value(R"({"k" : null })", "k").value_or("<none>"), std::string("null"));
  CHECK_EQ(extract_raw_value(R"({"k":-1.5e3,"z":0})", "k").value_or("<none>"), std::string("-1.5e3"));
  CHECK(!extract_raw_value(env, "missing").has_value());
  // a string VALUE equal to the key must not match
  CHECK_EQ(extract_raw_value(R"({"name":"sys","sys":{"unixtime":5}})", "sys").value_or("<none>"),
           std::string(R"({"unixtime":5})"));
  CHECK(!extract_raw_value(R"({"k":{"unterminated":1)", "k").has_value());

  // --- extract_str_raw (escape-aware, content stays escaped) ---
  CHECK_EQ(extract_str_raw(R"({"id":1,"src":"a\"b","method":"x"})", "src"), std::string(R"(a\"b)"));
  CHECK_EQ(extract_str_raw(R"({"src":5})", "src"), std::string(""));
  CHECK_EQ(extract_str_raw(R"({"id":1})", "src"), std::string(""));
  CHECK_EQ(inject_dst(R"({"id":1})", extract_str_raw(R"({"src":"a\"b"})", "src")),
           std::string(R"({"dst":"a\"b","id":1})"));

  // --- inject_dst ---
  CHECK_EQ(inject_dst(R"({"id":1,"result":{}})", "cli"), std::string(R"({"dst":"cli","id":1,"result":{}})"));
  CHECK_EQ(inject_dst(R"({})", "cli"), std::string(R"({"dst":"cli"})"));
  CHECK_EQ(inject_dst(R"({"dst":"old","id":1})", "cli"), std::string(R"({"dst":"old","id":1})"));
  CHECK_EQ(inject_dst(R"({"id":1})", ""), std::string(R"({"id":1})"));

  // dst is inserted verbatim (already-escaped content, no double escaping)
  CHECK_EQ(inject_dst(R"({"id":1})", R"(a\\b)"), std::string(R"({"dst":"a\\b","id":1})"));

  // --- bracket matching: mismatched closers are not a JSON value ---
  CHECK(!extract_raw_value(R"({"k":{"a":1]})", "k").has_value());
  CHECK_EQ(frame_from_get("X", "a=%7B%22a%22%3A1%5D", 1),
           std::string(R"({"id":1,"method":"X","params":{"a":"{\"a\":1]"}})"));

  // --- url_decode / json_escape ---
  CHECK_EQ(url_decode("a%20b+c%2Fd%zz"), std::string("a b c/d%zz"));
  CHECK_EQ(url_decode("%41"), std::string("A"));
  CHECK_EQ(url_decode("%4"), std::string("%4"));
  CHECK_EQ(json_escape("a\"b\\c\n\x01"), std::string("a\\\"b\\\\c\\n\\u0001"));

  // --- frame_from_get ---
  CHECK_EQ(frame_from_get("EM.GetStatus", "id=0", 7), std::string(R"({"id":7,"method":"EM.GetStatus","params":{"id":0}})"));
  CHECK_EQ(frame_from_get("Shelly.GetStatus", "", 1), std::string(R"({"id":1,"method":"Shelly.GetStatus"})"));
  CHECK_EQ(frame_from_get("X.Y", "on=true&name=hello%20world&cfg=%7B%22a%22%3A1%7D&neg=-2&q=%22s%22&flag", 3),
           std::string(R"({"id":3,"method":"X.Y","params":{"on":true,"name":"hello world","cfg":{"a":1},"neg":-2,"q":"s","flag":""}})"));
  // bracket-balanced values are embedded raw without validating nested content
  CHECK_EQ(frame_from_get("X", "cfg=%7Boops%7D", 1), std::string(R"({"id":1,"method":"X","params":{"cfg":{oops}}})"));
  CHECK_EQ(frame_from_get("X.Y", "v=1.2.3&w=01x", 4), std::string(R"({"id":4,"method":"X.Y","params":{"v":"1.2.3","w":"01x"}})"));

  // --- http_get_body ---
  {
    int st = 0;
    CHECK_EQ(http_get_body(R"({"id":1,"src":"d","result":{"x":1}})", 500, &st), std::string(R"({"x":1})"));
    CHECK(st == 200);
    CHECK_EQ(http_get_body(R"({"id":1,"result":null})", 500, &st), std::string("null"));
    CHECK(st == 200);
    CHECK_EQ(http_get_body(R"({"id":1,"src":"d","error":{"code":-103,"message":"m"}})", 500, &st),
             std::string(R"({"code":-103,"message":"m"})"));
    CHECK(st == 500);
    CHECK_EQ(http_get_body("garbage", 500, &st), std::string("garbage"));
    CHECK(st == 502);
  }

  // --- build_notify_status ---
  CHECK_EQ(build_notify_status(
               R"({"em:0":{"id":0,"a_act_power":1.5},"emdata:0":{"id":0},"sys":{"mac":"X","unixtime":1700000000}})",
               "ecoflowpro3em-aa", "cli")
               .value_or("<none>"),
           std::string(R"({"src":"ecoflowpro3em-aa","dst":"cli","method":"NotifyStatus","params":{"ts":1700000000,"em:0":{"id":0,"a_act_power":1.5},"emdata:0":{"id":0}}})"));
  CHECK_EQ(build_notify_status(R"({"em:0":{"id":0}})", "e", "c").value_or("<none>"),
           std::string(R"({"src":"e","dst":"c","method":"NotifyStatus","params":{"ts":0,"em:0":{"id":0}}})"));
  CHECK(!build_notify_status(R"({"sys":{"unixtime":1}})", "e", "c").has_value());

  // --- neutralize_available_updates ---
  {
    std::string s = R"({"sys":{"mac":"X","available_updates":{"stable":{"version":"1.5.0"},"beta":{"version":"1.6.0-b1"}},"uptime":5}})";
    neutralize_available_updates(s);
    CHECK_EQ(s, std::string(R"({"sys":{"mac":"X","available_updates":{},"uptime":5}})"));
    s = R"({"a":1})";
    neutralize_available_updates(s);
    CHECK_EQ(s, std::string(R"({"a":1})"));
    s = R"({"available_updates" : {"s":1}})";
    neutralize_available_updates(s);
    CHECK_EQ(s, std::string(R"({"available_updates" : {}})"));
    s = R"({"x":{"available_updates":{"s":1}},"y":{"available_updates":{"t":{"u":2}}}})";
    neutralize_available_updates(s);
    CHECK_EQ(s, std::string(R"({"x":{"available_updates":{}},"y":{"available_updates":{}}})"));
    s = R"({"note":"available_updates","available_updates":null})";
    neutralize_available_updates(s);
    CHECK_EQ(s, std::string(R"({"note":"available_updates","available_updates":null})"));
    s = R"({"available_updates":{"s":"}"}})";
    neutralize_available_updates(s);
    CHECK_EQ(s, std::string(R"({"available_updates":{}})"));
    s = R"({"available_updates":{"s":1)";  // malformed: left untouched
    neutralize_available_updates(s);
    CHECK_EQ(s, std::string(R"({"available_updates":{"s":1)"));
  }

  // --- Plan A3: MQTT EcoFlow CA ---
  {
    const std::string sc =
        R"({"id":7,"src":"app","method":"MQTT.SetConfig","params":{"config":{"enable":true,"server":"mqtt-e.ecoflow.com:8893","client_id":"SM3A","user":"device-x","pass":"p","ssl_ca":"ca.pem","topic_prefix":"/shelly/x"}}})";
    CHECK(mqtt_setconfig_wants_ecoflow_ca(sc));
    CHECK(mqtt_setconfig_wants_ecoflow_ca(
        R"({"id":1,"method":"mqtt.setconfig","params":{"config":{"ssl_ca" : "ca.pem","server":"MQTT-E.EcoFlow.com:8893"}}})"));
    // not matching
    CHECK(!mqtt_setconfig_wants_ecoflow_ca(
        R"({"id":1,"method":"MQTT.SetConfig","params":{"config":{"server":"mqtt-e.ecoflow.com:8883","ssl_ca":"*"}}})"));
    // 8883 + ca.pem validates against public DigiCert -> must pass through unchanged
    CHECK(!mqtt_setconfig_wants_ecoflow_ca(
        R"({"id":1,"method":"MQTT.SetConfig","params":{"config":{"server":"mqtt-e.ecoflow.com:8883","ssl_ca":"ca.pem"}}})"));
    // no port (default 8883) -> unchanged
    CHECK(!mqtt_setconfig_wants_ecoflow_ca(
        R"({"id":1,"method":"MQTT.SetConfig","params":{"config":{"server":"mqtt-e.ecoflow.com","ssl_ca":"ca.pem"}}})"));
    CHECK(!mqtt_setconfig_wants_ecoflow_ca(
        R"({"id":1,"method":"MQTT.SetConfig","params":{"config":{"server":"broker.local:8883","ssl_ca":"ca.pem"}}})"));
    CHECK(!mqtt_setconfig_wants_ecoflow_ca(R"({"id":1,"method":"MQTT.SetConfig","params":{"config":{"ssl_ca":"ca.pem"}}})"));
    CHECK(!mqtt_setconfig_wants_ecoflow_ca(
        R"({"id":1,"method":"MQTT.GetConfig","params":{"config":{"server":"mqtt-e.ecoflow.com","ssl_ca":"ca.pem"}}})"));
    CHECK(!mqtt_setconfig_wants_ecoflow_ca(
        R"({"id":1,"method":"MQTT.SetConfig","params":{"config":{"server":"mqtt-e.ecoflow.com","ssl_ca":null}}})"));
    CHECK(!mqtt_setconfig_wants_ecoflow_ca(R"({"id":1,"method":"MQTT.SetConfig","params":{"config":{"server":)"));
    // host must be ecoflow.com or *.ecoflow.com (not a substring match)
    CHECK(!mqtt_setconfig_wants_ecoflow_ca(
        R"({"id":1,"method":"MQTT.SetConfig","params":{"config":{"server":"evil-ecoflow.com.attacker.net:8893","ssl_ca":"ca.pem"}}})"));
    CHECK(!mqtt_setconfig_wants_ecoflow_ca(
        R"({"id":1,"method":"MQTT.SetConfig","params":{"config":{"server":"notecoflow.com:8893","ssl_ca":"ca.pem"}}})"));
    CHECK(mqtt_setconfig_wants_ecoflow_ca(
        R"({"id":1,"method":"MQTT.SetConfig","params":{"config":{"server":"ecoflow.com:8893","ssl_ca":"ca.pem"}}})"));
    // already rewritten (repeated SetConfig) -> unchanged
    CHECK(!mqtt_setconfig_wants_ecoflow_ca(
        R"({"id":1,"method":"MQTT.SetConfig","params":{"config":{"server":"ecoflow.com:8893","ssl_ca":"user_ca.pem"}}})"));
    // port suffix boundary
    CHECK(!mqtt_setconfig_wants_ecoflow_ca(
        R"({"id":1,"method":"MQTT.SetConfig","params":{"config":{"server":"mqtt-e.ecoflow.com:18893","ssl_ca":"ca.pem"}}})"));

    CHECK_EQ(rewrite_mqtt_ssl_ca(sc, "user_ca.pem").value_or("<none>"),
             std::string(R"({"id":7,"src":"app","method":"MQTT.SetConfig","params":{"config":{"enable":true,"server":"mqtt-e.ecoflow.com:8893","client_id":"SM3A","user":"device-x","pass":"p","ssl_ca":"user_ca.pem","topic_prefix":"/shelly/x"}}})"));
    CHECK_EQ(rewrite_mqtt_ssl_ca(R"({"params":{"config":{"ssl_ca" : "ca.pem"}}})", "*").value_or("<none>"),
             std::string(R"({"params":{"config":{"ssl_ca" : "*"}}})"));
    // "ssl_ca" outside config is not touched; only the one inside config
    CHECK_EQ(rewrite_mqtt_ssl_ca(R"({"note":"ssl_ca","params":{"config":{"ssl_ca":"ca.pem"}}})", "*").value_or("<none>"),
             std::string(R"({"note":"ssl_ca","params":{"config":{"ssl_ca":"*"}}})"));
    CHECK(!rewrite_mqtt_ssl_ca(R"({"params":{"config":{"server":"x"}}})", "*").has_value());
    CHECK(!rewrite_mqtt_ssl_ca(R"({"params":{"config":{"ssl_ca":null}}})", "*").has_value());

    CHECK_EQ(build_put_user_ca(3, "-----BEGIN\nAB\"C\n", true),
             std::string(R"({"id":3,"src":"ef_proxy","method":"Shelly.PutUserCA","params":{"data":"-----BEGIN\nAB\"C\n","append":true}})"));
    CHECK_EQ(build_put_user_ca(1, "x", false),
             std::string(R"({"id":1,"src":"ef_proxy","method":"Shelly.PutUserCA","params":{"data":"x","append":false}})"));

    CHECK(put_user_ca_len(R"({"id":1,"src":"shellypro3em-ec","result":{"len": 2815}})").value_or(0) == 2815);
    CHECK(put_user_ca_len(R"({"id":1,"result":{"len":1024}})").value_or(0) == 1024);
    CHECK(!put_user_ca_len(R"({"id":1,"error":{"code":-103,"message":"x"}})").has_value());
    CHECK(!put_user_ca_len(R"({"id":1,"result":{"len":"12"}})").has_value());
    CHECK(!put_user_ca_len("").has_value());
    CHECK(!put_user_ca_len(R"({"id":1,"result":{"len":4294967296}})").has_value());  // 10 digits: overflow guard

    CHECK(mqtt_status_connected(R"({"id":0,"result":{"connected":true}})").value_or(false) == true);
    CHECK(mqtt_status_connected(R"({"id":0,"result":{"connected": false}})").value_or(true) == false);
    CHECK(!mqtt_status_connected(R"({"id":0,"error":{"code":-114,"message":"x"}})").has_value());
    CHECK(!mqtt_status_connected("").has_value());

    // PLAN_B4 Task 10: rpc_accepted (request method, case-insensitive, + success envelope)
    CHECK(rpc_accepted(R"({"id":1,"method":"MQTT.SetConfig","params":{"config":{"server":"a:1"}}})",
                       R"({"id":1,"src":"x","result":{"restart_required":true}})", "mqtt.setconfig"));
    CHECK(rpc_accepted(R"({"id":1,"method":"mqtt.setconfig","params":{}})",
                       R"({"id":1,"src":"x","result":{"restart_required":true}})", "mqtt.setconfig"));
    CHECK(rpc_accepted(R"({"id":7,"src":"c","method":"Script.Start","params":{"id":1}})",
                       R"({"id":7,"src":"x","result":{"was_running":false}})", "script.start"));
    CHECK(!rpc_accepted(R"({"id":7,"method":"Script.Start","params":{"id":2}})",
                        R"({"id":7,"src":"x","error":{"code":-105,"message":"x"}})", "script.start"));
    CHECK(!rpc_accepted(R"({"id":1,"method":"MQTT.SetConfig","params":{}})",
                        R"({"id":1,"src":"x","error":{"code":-103,"message":"bad"}})", "mqtt.setconfig"));
    CHECK(!rpc_accepted(R"({"id":1,"method":"MQTT.GetConfig"})", R"({"id":1,"src":"x","result":{"server":"a"}})",
                        "mqtt.setconfig"));
    CHECK(!rpc_accepted(R"({"id":1,"method":"Script.Stop"})", R"({"id":1,"src":"x","result":{}})", "script.start"));
    CHECK(!rpc_accepted(R"({"id":1,"method":"MQTT.SetConfig"})", "", "mqtt.setconfig"));

    // --- install_ca_and_rewrite (fake transport) ---
    const std::string bundle = "AAAAABBBBBCC";  // 12 bytes, chunk 5 -> 3 pieces
    auto run = [&](std::function<std::string(int, const std::string &)> answer, bool *ok,
                   std::vector<std::string> *sent) {
      int n = 0;
      return install_ca_and_rewrite(
          sc, bundle, 5,
          [&](const std::string &f) {
            sent->push_back(f);
            return answer(n++, f);
          },
          ok);
    };
    {
      // success: cumulative len, exact append flags, user_ca.pem
      bool ok = false;
      std::vector<std::string> sent;
      const int tot[] = {5, 10, 12};
      auto out = run([&](int i, const std::string &) {
        return std::string(R"({"id":1,"result":{"len":)") + std::to_string(tot[i]) + "}}";
      }, &ok, &sent);
      CHECK(ok);
      CHECK(sent.size() == 3);
      CHECK_EQ(sent[0], build_put_user_ca(1, "AAAAA", false));
      CHECK_EQ(sent[1], build_put_user_ca(2, "BBBBB", true));
      CHECK_EQ(sent[2], build_put_user_ca(3, "CC", true));
      CHECK_EQ(out, rewrite_mqtt_ssl_ca(sc, "user_ca.pem").value_or("<none>"));
    }
    {
      // error envelope on chunk 2 -> abort, "*"
      bool ok = true;
      std::vector<std::string> sent;
      auto out = run([&](int i, const std::string &) {
        return i == 1 ? std::string(R"({"id":2,"error":{"code":-103,"message":"x"}})")
                      : std::string(R"({"id":1,"result":{"len":5}})");
      }, &ok, &sent);
      CHECK(!ok);
      CHECK(sent.size() == 2);
      CHECK_EQ(out, rewrite_mqtt_ssl_ca(sc, "*").value_or("<none>"));
    }
    {
      // short final len (old replace semantics) -> "*"
      bool ok = true;
      std::vector<std::string> sent;
      auto out = run([&](int i, const std::string &) {
        return std::string(R"({"id":1,"result":{"len":)") + std::to_string(i == 2 ? 2 : 5 * (i + 1)) + "}}";
      }, &ok, &sent);
      CHECK(!ok);
      CHECK(sent.size() == 3);
      CHECK_EQ(out, rewrite_mqtt_ssl_ca(sc, "*").value_or("<none>"));
    }
    {
      // transport failure on chunk 1 -> "*", nothing else sent
      bool ok = true;
      std::vector<std::string> sent;
      auto out = run([&](int, const std::string &) { return std::string(); }, &ok, &sent);
      CHECK(!ok);
      CHECK(sent.size() == 1);
      CHECK_EQ(out, rewrite_mqtt_ssl_ca(sc, "*").value_or("<none>"));
    }
    {
      // wrong intermediate len (replace semantics: chunk 2 reports 5) -> abort after chunk 2, "*"
      bool ok = true;
      std::vector<std::string> sent;
      auto out = run([&](int, const std::string &) { return std::string(R"({"id":1,"result":{"len":5}})"); }, &ok,
                     &sent);
      CHECK(!ok);
      CHECK(sent.size() == 2);
      CHECK_EQ(out, rewrite_mqtt_ssl_ca(sc, "*").value_or("<none>"));
    }
    {
      // empty bundle / chunk == 0 -> no send, "*", ok == false
      for (int mode = 0; mode < 2; mode++) {
        bool ok = true;
        std::vector<std::string> sent;
        auto out = install_ca_and_rewrite(
            sc, mode == 0 ? std::string() : bundle, mode == 0 ? 5 : 0,
            [&](const std::string &f) {
              sent.push_back(f);
              return std::string(R"({"id":1,"result":{"len":12}})");
            },
            &ok);
        CHECK(!ok);
        CHECK(sent.empty());
        CHECK_EQ(out, rewrite_mqtt_ssl_ca(sc, "*").value_or("<none>"));
      }
    }
    {
      // ssl_ca not rewritable -> no upload, req unchanged, ok == false
      const std::string bad = R"({"id":1,"method":"MQTT.SetConfig","params":{"config":{"x":1}}})";
      bool ok = true;
      std::vector<std::string> sent;
      auto out = install_ca_and_rewrite(
          bad, bundle, 5,
          [&](const std::string &f) {
            sent.push_back(f);
            return std::string(R"({"id":1,"result":{"len":5}})");
          },
          &ok);
      CHECK(!ok);
      CHECK(sent.empty());
      CHECK_EQ(out, bad);
    }
  }

  // --- redact_string_values (MQTT pass never in logs) ---
  {
    const std::string f =
        R"({"id":1,"method":"MQTT.SetConfig","params":{"config":{"user":"u","pass":"S3cret\"XYZ","server":"h:8893"}}})";
    const std::string r = redact_string_values(f, "pass");
    CHECK_EQ(r, std::string(R"({"id":1,"method":"MQTT.SetConfig","params":{"config":{"user":"u","pass":"***","server":"h:8893"}}})"));
    CHECK(r.find("S3cret") == std::string::npos);
    // every occurrence, whitespace around ':'
    CHECK_EQ(redact_string_values(R"({"pass" : "a","x":{"pass":"b"}})", "pass"),
             std::string(R"({"pass" : "***","x":{"pass":"***"}})"));
    // a string VALUE equal to the key, null / true / false and objects stay untouched
    CHECK_EQ(redact_string_values(R"({"k":"pass","pass":null})", "pass"), std::string(R"({"k":"pass","pass":null})"));
    CHECK_EQ(redact_string_values(R"({"pass":true,"x":{"pass":false},"y":{"pass":{"a":1}}})", "pass"),
             std::string(R"({"pass":true,"x":{"pass":false},"y":{"pass":{"a":1}}})"));
    // non-string scalars (numbers) are redacted as well
    CHECK_EQ(redact_string_values(R"({"pass":123456,"n":1})", "pass"), std::string(R"({"pass":"***","n":1})"));
    CHECK_EQ(redact_string_values(R"({"pass" : -1.5e3})", "pass"), std::string(R"({"pass" : "***"})"));
    CHECK_EQ(redact_string_values(R"({"pass":42)", "pass"), std::string(R"({"pass":"***")"));
    // unterminated string: the rest is cut, the secret does not survive
    CHECK_EQ(redact_string_values(R"({"pass":"abc)", "pass"), std::string(R"({"pass":"***")"));
    // no key -> unchanged
    CHECK_EQ(redact_string_values(R"({"id":1})", "pass"), std::string(R"({"id":1})"));
  }

  // --- redact_frame_for_log (credentials never in the VERBOSE raw log) ---
  {
    // Shelly.SetAuth: ha1 (password-equivalent digest) and pass
    CHECK_EQ(redact_frame_for_log(R"({"id":1,"method":"Shelly.SetAuth","params":{"user":"admin","realm":"r","ha1":"abcdef"}})",
                                  "shelly.setauth"),
             std::string(R"({"id":1,"method":"Shelly.SetAuth","params":{"user":"admin","realm":"r","ha1":"***"}})"));
    CHECK_EQ(redact_frame_for_log(R"({"params":{"config":{"pass":"x","ha1":null}}})", "mqtt.setconfig"),
             std::string(R"({"params":{"config":{"pass":"***","ha1":null}}})"));
    // key uploads: data redacted
    CHECK_EQ(redact_frame_for_log(R"({"id":2,"method":"Shelly.PutTLSClientKey","params":{"data":"-----BEGIN","append":false}})",
                                  "shelly.puttlsclientkey"),
             std::string(R"({"id":2,"method":"Shelly.PutTLSClientKey","params":{"data":"***","append":false}})"));
    CHECK_EQ(redact_frame_for_log(R"({"params":{"data":"PEM"}})", "shelly.putuserca"),
             std::string(R"({"params":{"data":"***"}})"));
    // other methods keep "data" (e.g. a certificate or a script chunk)
    CHECK_EQ(redact_frame_for_log(R"({"params":{"data":"PEM"}})", "shelly.puttlsclientcert"),
             std::string(R"({"params":{"data":"PEM"}})"));
    CHECK_EQ(redact_frame_for_log(R"({"params":{"data":"x"}})", "script.putcode"), std::string(R"({"params":{"data":"x"}})"));
  }

  // --- normalize_mac12 ---
  CHECK_EQ(normalize_mac12("AABBCCDDEEFF"), std::string("AABBCCDDEEFF"));
  CHECK_EQ(normalize_mac12("aa:bb:cc:dd:ee:0f"), std::string("AABBCCDDEE0F"));
  CHECK_EQ(normalize_mac12("aa-bb-cc-dd-ee-ff"), std::string("AABBCCDDEEFF"));
  CHECK_EQ(normalize_mac12(""), std::string(""));
  CHECK_EQ(normalize_mac12("AABBCCDDEEF"), std::string(""));     // 11 digits
  CHECK_EQ(normalize_mac12("AABBCCDDEEFF0"), std::string(""));   // 13 digits
  CHECK_EQ(normalize_mac12("AABBCCDDEEFG"), std::string(""));    // non-hex
  CHECK_EQ(normalize_mac12("AA BB CC DD EE FF"), std::string(""));

  if (g_fail == 0)
    std::printf("ALL TESTS PASSED\n");
  return g_fail == 0 ? 0 : 1;
}
