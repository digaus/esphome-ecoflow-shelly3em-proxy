#pragma once
// Shelly 3EM Gen1 data source of the virtual meter (PLAN_B2): polls the Gen1's
// HTTP GET /status from a FreeRTOS worker task and hands each result to the main
// loop through a length-1 queue. Compiled only with `shelly_gen1:` (USE_EF_METER_GEN1).
#include "esphome/core/defines.h"

#if defined(USE_ESP32) && defined(USE_EF_METER_GEN1)

#include "em_source.h"
#include "gen1_http.h"

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include <cstdint>
#include <string>

namespace esphome::ef_pro3em_meter {

class Gen1Source : public EmSource {
 public:
  // ---- codegen (before setup) ----
  void set_host(const std::string &ipv4) { this->host_ = ipv4; }
  void set_port(uint16_t port) { this->port_ = port; }
  void set_update_interval(uint32_t ms) { this->interval_ms_ = ms; }
  void set_timeout(uint32_t ms) { this->timeout_ms_ = ms; }
  // Stores only base64("user:pass") for the Authorization header; the plain
  // password is not kept. Neither value is ever logged.
  void set_credentials(const std::string &username, const std::string &password);

  // ---- EmSource ----
  void setup(EfPro3emMeter *meter) override;
  void loop() override;
  const char *source_name() const override { return "shelly_gen1"; }
  void dump_config() override;

 protected:
  // What one poll produced. Trivially copyable: copied by value through the queue.
  enum class Kind : uint8_t { SAMPLE, FETCH_FAILED, BAD_HTTP, HTTP_STATUS, BAD_STATUS_JSON };
  struct Result {
    Kind kind;
    FetchStatus fetch;  // FETCH_FAILED
    int http_status;    // HTTP_STATUS (non-200)
    const char *why;    // BAD_STATUS_JSON: static string from parse_gen1_status
    SampleIn sample;    // SAMPLE
  };

  static void task_(void *arg);
  void poll_once_(Result *r);  // worker task only
  bool start_worker_();        // main loop, after App.is_setup_complete()
  void handle_(const Result &r);
  void log_failure_(const Result &r);

  EfPro3emMeter *meter_{nullptr};
  std::string host_;
  uint16_t port_{80};
  uint32_t interval_ms_{2000};
  uint32_t timeout_ms_{3000};
  std::string auth_b64_;  // "" = no Authorization header
  std::string request_;   // built once in setup(); read-only afterwards (worker reads it)

  TaskHandle_t task_handle_{nullptr};
  QueueHandle_t result_q_{nullptr};
  bool worker_failed_{false};    // task/queue creation failed -> retry after 5 s
  uint32_t worker_retry_at_{0};
  bool in_flight_{false};        // a poll was triggered and its result is not in yet
  bool polled_once_{false};
  uint32_t last_poll_ms_{0};

  // Logging state: log a failure once per kind change, a recovery once.
  bool last_ok_{true};
  Kind last_fail_kind_{Kind::SAMPLE};
  int last_fail_detail_{0};
  const char *last_fail_why_{nullptr};  // BAD_STATUS_JSON reason (static string, pointer compare)
  uint32_t ok_count_{0};
  uint32_t fail_count_{0};
  bool stack_logged_{false};
};

}  // namespace esphome::ef_pro3em_meter

#endif  // USE_ESP32 && USE_EF_METER_GEN1
