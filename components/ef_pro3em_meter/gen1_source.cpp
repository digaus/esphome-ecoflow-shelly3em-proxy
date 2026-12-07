#include "gen1_source.h"

#if defined(USE_ESP32) && defined(USE_EF_METER_GEN1)

#include "ef_pro3em_meter.h"
#include "gen1_util.h"

#include "esphome/components/network/util.h"
#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

namespace esphome::ef_pro3em_meter {

ESPHOME_LOG_TAG(TAG, "ef_pro3em_meter.gen1");

// A Gen1 3EM /status body is a few KB (conjecture; measured in V5 step 1). The
// cap bounds the worker's heap use if the target is something else (peak
// ~33 KB at this cap, see PLAN_B2 Task 2 design notes). Pre-approved: 8192 if
// the measured body is below 4 KB.
static constexpr size_t MAX_RESPONSE_BYTES = 16 * 1024;
// Stack of the poll worker. Measured high-water mark is logged once (V5 step 3);
// raise to 6144 if fewer than 1024 bytes stay free.
static constexpr uint32_t WORKER_STACK = 4096;
static constexpr uint32_t WORKER_RETRY_MS = 5000;

void Gen1Source::set_credentials(const std::string &username, const std::string &password) {
  this->auth_b64_ = base64_encode(username + ":" + password);
}

void Gen1Source::setup(EfPro3emMeter *meter) {
  // EmSource contract: no sockets / tasks here (runs at setup_priority::DATA,
  // before WiFi). The worker starts lazily in loop().
  this->meter_ = meter;
  this->request_ = gen1_status_request(this->host_, this->port_, this->auth_b64_);
}

void Gen1Source::dump_config() {
  ESP_LOGCONFIG(TAG, "  Shelly 3EM Gen1: http://%s:%u/status every %u ms (timeout %u ms), auth: %s", this->host_.c_str(),
                this->port_, (unsigned) this->interval_ms_, (unsigned) this->timeout_ms_,
                this->auth_b64_.empty() ? "no" : "yes");
}

bool Gen1Source::start_worker_() {
  this->result_q_ = xQueueCreate(1, sizeof(Result));
  if (this->result_q_ == nullptr)
    return false;
  if (xTaskCreate(&Gen1Source::task_, "ef_gen1", WORKER_STACK, this, 5, &this->task_handle_) != pdPASS) {
    vQueueDelete(this->result_q_);
    this->result_q_ = nullptr;
    this->task_handle_ = nullptr;
    return false;
  }
  ESP_LOGD(TAG, "Gen1 poll worker started");
  return true;
}

// Worker: wait for a trigger from loop(), run one blocking poll (bounded by
// timeout_ms_), overwrite the single result slot. Never touches the meter.
void Gen1Source::task_(void *arg) {
  auto *self = static_cast<Gen1Source *>(arg);
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    Result r{};
    self->poll_once_(&r);
    xQueueOverwrite(self->result_q_, &r);
  }
}

void Gen1Source::poll_once_(Result *r) {
  std::string raw;
  r->fetch = http_exchange(this->host_.c_str(), this->port_, this->request_, this->timeout_ms_, MAX_RESPONSE_BYTES, &raw);
  if (r->fetch != FetchStatus::OK) {
    r->kind = Kind::FETCH_FAILED;
    return;
  }
  std::string body;
  if (!parse_http_response(raw, &r->http_status, &body)) {
    r->kind = Kind::BAD_HTTP;
    return;
  }
  std::string().swap(raw);  // free the receive buffer before parsing the body (heap peak)
  if (r->http_status != 200) {
    r->kind = Kind::HTTP_STATUS;
    return;
  }
  r->kind = parse_gen1_status(body, &r->sample, &r->why) ? Kind::SAMPLE : Kind::BAD_STATUS_JSON;
}

void Gen1Source::loop() {
  // EmSource contract: network work only after setup is complete (lwIP up).
  if (!App.is_setup_complete())
    return;
  const uint32_t now = millis();
  if (this->task_handle_ == nullptr) {
    if (this->worker_failed_ && static_cast<int32_t>(now - this->worker_retry_at_) < 0)
      return;
    if (!this->start_worker_()) {
      ESP_LOGE(TAG, "Gen1 poll worker could not be created (low heap?); retrying in 5 s");
      this->worker_failed_ = true;
      this->worker_retry_at_ = now + WORKER_RETRY_MS;
      return;
    }
    this->worker_failed_ = false;
  }

  Result r;
  if (xQueueReceive(this->result_q_, &r, 0) == pdTRUE) {
    this->in_flight_ = false;
    this->handle_(r);
  }
  if (!this->stack_logged_ && this->ok_count_ > 0) {
    // ESP-IDF FreeRTOS counts the stack in bytes.
    ESP_LOGD(TAG, "Gen1 poll worker stack: %u of %u bytes never used", (unsigned) uxTaskGetStackHighWaterMark(this->task_handle_),
             (unsigned) WORKER_STACK);
    this->stack_logged_ = true;
  }

  // Trigger the next poll: one request at a time, start-to-start interval, only
  // while the network is up (no data while WiFi is down -> the meter goes stale).
  if (this->in_flight_ || !network::is_connected())
    return;
  if (this->polled_once_ && now - this->last_poll_ms_ < this->interval_ms_)  // wrap-safe
    return;
  this->last_poll_ms_ = now;
  this->polled_once_ = true;
  this->in_flight_ = true;
  xTaskNotifyGive(this->task_handle_);
}

void Gen1Source::handle_(const Result &r) {
  if (r.kind == Kind::SAMPLE) {
    this->ok_count_++;
    if (!this->last_ok_ || this->ok_count_ == 1)
      ESP_LOGI(TAG, "Gen1 %s: data ok (a=%.1f W, b=%.1f W, c=%.1f W)", this->host_.c_str(), r.sample.ph[0].power,
               r.sample.ph[1].power, r.sample.ph[2].power);
    this->last_ok_ = true;
    this->meter_->publish_sample(r.sample);
    return;
  }
  this->fail_count_++;
  this->log_failure_(r);
  // A single failed poll does NOT call meter_->mark_stale(): one dropped request
  // (busy ESP8266, WiFi hiccup) must not zero the served power. stale_timeout
  // (> update_interval + timeout, enforced by config validation) decides staleness.
  this->meter_->publish_failure();
}

void Gen1Source::log_failure_(const Result &r) {
  int detail = 0;
  if (r.kind == Kind::FETCH_FAILED)
    detail = static_cast<int>(r.fetch);
  else if (r.kind == Kind::HTTP_STATUS)
    detail = r.http_status;
  const char *why = r.kind == Kind::BAD_STATUS_JSON ? r.why : nullptr;
  if (!this->last_ok_ && r.kind == this->last_fail_kind_ && detail == this->last_fail_detail_ &&
      why == this->last_fail_why_) {
    ESP_LOGV(TAG, "Gen1 poll failed again (%u failures)", (unsigned) this->fail_count_);
    return;  // same failure as last time: already logged
  }
  this->last_ok_ = false;
  this->last_fail_kind_ = r.kind;
  this->last_fail_detail_ = detail;
  this->last_fail_why_ = why;
  const char *h = this->host_.c_str();
  switch (r.kind) {
    case Kind::FETCH_FAILED:
      ESP_LOGW(TAG, "Gen1 %s:%u: %s", h, this->port_, fetch_status_str(r.fetch));
      break;
    case Kind::BAD_HTTP:
      ESP_LOGW(TAG, "Gen1 %s: malformed HTTP response", h);
      break;
    case Kind::HTTP_STATUS:
      if (r.http_status == 401) {
        ESP_LOGW(TAG, "Gen1 %s: HTTP 401 - %s", h,
                 this->auth_b64_.empty() ? "authentication required: set username/password under shelly_gen1"
                                         : "username/password rejected");
      } else {
        ESP_LOGW(TAG, "Gen1 %s: HTTP status %d", h, r.http_status);
      }
      break;
    case Kind::BAD_STATUS_JSON:
      ESP_LOGW(TAG, "Gen1 %s: /status rejected: %s", h, r.why != nullptr ? r.why : "?");
      break;
    case Kind::SAMPLE:
      break;
  }
}

}  // namespace esphome::ef_pro3em_meter

#endif  // USE_ESP32 && USE_EF_METER_GEN1
