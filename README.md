# ESPHome EcoFlow Pro3EM Proxy

An [ESPHome](https://esphome.io) external component that lets you drive an
**EcoFlow Stream / Stream Ultra** battery from a plain, off-the-shelf
**Shelly 3-phase energy meter** — instead of the branded *EcoFlow × Shelly*
meter EcoFlow normally requires.

The ESP32 running this component impersonates an `EcoFlowPro3EM` over
Bluetooth LE toward the EcoFlow app, and transparently forwards the Shelly mOS
BLE-RPC traffic to a **real** Shelly `Pro3EM` or `3EM Gen3` meter over HTTP on
your LAN. The EcoFlow app onboards the proxy as if it were a genuine
EcoFlow-branded meter; the real meter keeps its own network config and is never
touched.

> **Status:** working proof of concept. Onboarding in the EcoFlow app succeeds,
> the target meter survives reboots, and live energy data is forwarded. Use at
> your own risk — this is an independent reverse-engineering project, not
> affiliated with or endorsed by EcoFlow or Shelly / Allterco.

## How it works

```
 EcoFlow app  ──BLE (Shelly mOS RPC)──▶  ESP32 (this component)  ──HTTP /rpc──▶  real Shelly 3EM
                                           │
                                           ├─ advertises as EcoFlowPro3EM-<MAC>
                                           ├─ answers Shelly.GetDeviceInfo locally (spoofed EFPEM identity)
                                           ├─ stubs WiFi.SetConfig / WiFi.GetStatus locally
                                           └─ forwards everything else to the real meter, rewriting its id back to the EF id
```

- The impersonated EcoFlow identity is **derived from the chosen meter's own
  MAC**: it advertises as `EcoFlowPro3EM-<MAC>`.
- The real meter is discovered via **mDNS** (`_shelly._tcp`, filtered to the
  3-phase EM family) and picked through a Home Assistant / web `select`.
- The selected target is **persisted to flash**, so after a reboot the proxy
  re-advertises the same EcoFlow identity the app already onboarded.
- The blocking HTTP forward runs in a dedicated **FreeRTOS worker task** so BLE
  never stalls.

### Supported meters

| Meter | Status |
|-------|--------|
| Shelly `Pro3EM` (Gen2, `/rpc`) | ✅ working |
| Shelly `3EM Gen3` (`/rpc`) | ✅ working |
| Shelly `Pro 3EM Gen4` incl. `-120` / `-400` / `-3CT63` variants (`/rpc`) | 🧪 expected to work, untested |
| Shelly `3EM-63 Gen4` / `3EM-63 Slim Gen4` (`/rpc`) | 🧪 expected to work, untested |
| Shelly `3EM` **Gen1** (ESP8266, legacy REST, no `/rpc`) | ⛔ not supported — see *Roadmap* |

Gen4 meters speak the same `/rpc` API family as Gen2/Gen3 and are picked up by
the generic `3EM` mDNS filter, so no code changes are required. They have not
been verified against a real device yet — reports welcome.

## Requirements

- An **ESP32** board (tested on a generic `esp32dev` / ESP-IDF framework).
- A real Shelly `Pro3EM` or `3EM Gen3` on the same LAN, reachable by mDNS.
- ESPHome (the component targets the Bluedroid `esp32_ble_server` stack —
  **no Arduino, no NimBLE**).

## Usage

Add the component to your ESPHome config via `external_components`:

```yaml
external_components:
  - source: github://digaus/esphome-ecoflow-shelly3em-proxy
    components: [ef_pro3em_proxy]
```

Then configure it (see [`ef-pro3em-proxy.yaml`](ef-pro3em-proxy.yaml) for a
complete, flashable example):

```yaml
esp32_ble:
esp32_ble_server:
  manufacturer: "Allterco"
  model: "Pro3EM"

mdns:

ef_pro3em_proxy:
  id: ef_proxy
  rescan_interval: 30s

select:
  - platform: ef_pro3em_proxy
    ef_pro3em_proxy_id: ef_proxy
    name: "Proxy Target"
```

### Configuration options (`ef_pro3em_proxy`)

| Option | Default | Description |
|--------|---------|-------------|
| `rescan_interval` | `30s` | How often to re-run the mDNS meter scan. |
| `ef_model` | `EFPEM-003CEBEU120` | EFPEM model string reported in `Shelly.GetDeviceInfo`. |
| `ef_fw` | *(captured EFPEM value)* | EFPEM firmware id string. |
| `ef_ver` | `1.4.4-pro3emefprod0` | EFPEM version string. |
| `ef_app` | `Pro3EMEF` | EFPEM app string. |

The `ef_*` identity fields default to values captured from a genuine
EcoFlow × Shelly meter; override only if your app build expects different ones.

### First-time setup

1. Flash the example config to your ESP32. It boots into a WiFi AP
   `EcoFlow-Proxy Setup` with a captive portal — join it once and enter your
   home WiFi (ESPHome stores it in flash).
2. Open the node's web UI (port 80) or Home Assistant. Wait for mDNS to
   discover your meter(s), then pick one in the **Proxy Target** dropdown.
3. In the EcoFlow app, add a *Shelly Pro3EM* energy meter and let it onboard the
   proxy over Bluetooth. The selection is persisted across reboots.

## Repository layout

```
components/ef_pro3em_proxy/   the external component (Python config + C++)
ef-pro3em-proxy.yaml          complete example / reference config
```

## Roadmap / Enhancement ideas

- **Gen1 Shelly 3EM support (permanent translator proxy).** The Gen1 3EM
  (ESP8266) has no `/rpc` endpoint, no Bluetooth, and only the legacy REST API
  (`/status`, `/emeter/N`, `/settings`) plus CoIoT/MQTT. Supporting it would
  require a *translator* layer (REST → Shelly-RPC JSON) rather than the current
  transparent forwarder, and the ESP32 would have to stay permanently inline as
  the proxy. Not yet implemented.

## Credits

Ported from a proven NimBLE-Arduino ESP32 sketch (`ef_pro3em_proxy.ino` v2.1)
to a clean ESPHome external component on the ESP-IDF / Bluedroid BLE stack.

Key reverse-engineering findings during the port:
- ESPHome's `esp32_ble_server` does **not** auto-add a `0x2902` CCCD descriptor
  to NOTIFY characteristics (NimBLE does) — without it the EcoFlow app connects
  and instantly disconnects before any RPC. Fixed by explicitly adding a
  `BLE2902` descriptor to the Shelly-RPC `rx_ctl` characteristic.
- A runtime-created GATT service never advertises until the component calls
  `advertising_start()` itself.

## License

MIT — see [`LICENSE`](LICENSE).
