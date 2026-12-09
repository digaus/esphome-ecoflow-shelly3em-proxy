#pragma once
// Compile-time seam for an alternative RPC backend (Plan B1).
//
// ESPHome's generated esphome.h includes every header of a loaded component
// directory, so forward-only builds DO compile this file. Its body is therefore
// self-guarded (same pattern as shelly_rpc_server.h): it is empty unless
// USE_EF_RPC_BACKEND is defined, i.e. unless the ef_pro3em_meter component is
// in the YAML.

#include "esphome/core/defines.h"

#ifdef USE_EF_RPC_BACKEND

#include <cstdint>
#include <string>

namespace esphome::ef_pro3em_proxy {

// Views into the caller's locals (dispatch_sync(), virtual_notify_tick_()); valid
// for the duration of handle_rpc() only.
struct RpcCall {
  const std::string &frame;      // raw request JSON
  const std::string &method;     // as sent
  const std::string &method_lc;  // lower-case (Shelly method names are case-insensitive)
  const std::string &id_tok;     // raw "id" token ("0" if absent)
};

class RpcBackend {
 public:
  virtual ~RpcBackend() = default;
  // Main loop only, synchronous. true: *resp is the complete response envelope.
  // false: the base answers (Shelly.GetDeviceInfo, Shelly.CheckForUpdate,
  // Shelly.Update, WiFi.SetConfig) or, with no local answer, replies 404.
  // Must not call BLE / FreeRTOS APIs: EfPro3emProxy::dispatch_sync() (and with it
  // PLAN_B4's MQTT RPC path) relies on handle_rpc being plain synchronous code.
  virtual bool handle_rpc(const RpcCall &call, std::string *resp) = 0;
  // 12 upper-hex MAC of the impersonated identity; read once in EfPro3emProxy::setup().
  // Normalised there (':'/'-' and lower case accepted); anything that is not 12 hex
  // digits is logged as an error and replaced by the ESP's own MAC.
  virtual std::string identity_mac() = 0;
  virtual const char *backend_name() const = 0;
  virtual std::string status_detail() const { return ""; }
  // PLAN_B4 Task 10: inputs of the BLE onboarding auto-off. Main loop only, cheap (read every
  // loop). Defaults: no cloud MQTT link -> the auto-off never fires.
  // The stored MQTT config names a broker (enable and a non-empty server) and a cloud MQTT client is built in.
  virtual bool cloud_server_set() const { return false; }
  // The cloud MQTT session is up.
  virtual bool cloud_connected() const { return false; }
  // A cloud MQTT client is built in (mqtt_client:), whatever its stored config: the auto-off
  // can act at all (Task 10 review NB2, setup / dump_config lines only).
  virtual bool cloud_link_built() const { return false; }
  // PLAN_B5: fingerprint of the em:0 values a Shelly.GetStatus would carry now
  // (ef_pro3em_meter::em_fingerprint of current_em()); the virtual WS NotifyStatus is
  // sent when it changes. Main loop only, cheap (no JSON).
  virtual uint32_t em_change_token() = 0;
};

}  // namespace esphome::ef_pro3em_proxy

#endif  // USE_EF_RPC_BACKEND
