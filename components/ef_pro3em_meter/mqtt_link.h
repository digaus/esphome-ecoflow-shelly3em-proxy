#pragma once
// MQTT client hook of the virtual meter. Implemented by PLAN_B4 (ESP MQTT
// client to the EcoFlow cloud). B1 has no implementation: without a link,
// MQTT.GetStatus and Shelly.GetStatus "mqtt" report {"connected":false}.
#include "meter_rpc_util.h"

namespace esphome::ef_pro3em_meter {

class MqttLink {
 public:
  virtual ~MqttLink() = default;
  // Current broker session state (MQTT.GetStatus / Shelly.GetStatus "mqtt").
  virtual bool connected() const = 0;
  // Main loop. Called once from EfPro3emMeter::setup() with the stored config
  // (also when nothing is stored: defaults, enable=false) and after every
  // persisted MQTT.SetConfig. May arrive before the link's own setup(): only
  // store the config / flag a reconnect here. The virtual meter ignores
  // Shelly.Reboot, so the link must apply a changed config itself.
  virtual void on_config_changed(const MqttConfig &cfg) = 0;
};

}  // namespace esphome::ef_pro3em_meter
