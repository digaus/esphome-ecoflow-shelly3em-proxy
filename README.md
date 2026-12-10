# ESPHome EcoFlow Pro3EM Proxy

An [ESPHome](https://esphome.io) external component that lets you drive an
**EcoFlow Stream / Stream Ultra** battery from a plain, off-the-shelf
**Shelly 3-phase energy meter** — instead of the branded *EcoFlow × Shelly*
meter EcoFlow normally requires.

The ESP32 running this component impersonates an `EcoFlowPro3EM` over
Bluetooth LE toward the EcoFlow app. It works in one of two modes:

- **Forwarding (`ef_pro3em_proxy`):** the ESP transparently forwards the
  Shelly mOS RPC traffic to a **real** Shelly 3EM meter with `/rpc` (e.g.
  `Pro3EM`, `3EM Gen3`) over HTTP on your LAN. The real meter keeps its own
  network config and is never touched. With the default `lan_mode: direct`
  the ESP is needed for onboarding only: it reports the real meter's IP, so
  the storage then talks to the real meter itself (switching the ESP off
  afterwards is untested). If the storage refuses the real meter, `lan_mode:
  proxy` serves the meter under the EcoFlow identity on the ESP's own IP —
  see [LAN RPC interface](#lan-rpc-interface-opt-in-lan_mode-proxy).
- **Virtual meter (`ef_pro3em_meter`, preview):** the ESP **is** the meter. It
  serves its own values from Home Assistant / ESPHome sensors or a Shelly 3EM
  **Gen1**, and connects to the EcoFlow cloud itself. No real Pro3EM / 3EM
  Gen3 needed — see [Virtual meter](#virtual-meter-ef_pro3em_meter-preview).

Either way, the EcoFlow app onboards the ESP as if it were a genuine
EcoFlow-branded meter.

> **Status:** working proof of concept. Forwarding: onboarding in the EcoFlow
> app succeeds, the target meter survives reboots, and live energy data is
> forwarded. Virtual meter: onboarding, live values and import/export counting
> verified with the real EcoFlow cloud; battery control on the virtual values
> is not verified yet. Use at your own risk — this is an independent
> reverse-engineering project, not affiliated with or endorsed by EcoFlow or
> Shelly / Allterco.

## How it works

**Forwarding proxy** (`ef_pro3em_proxy`) — details below, plus
[Usage](#usage), [Configuration options](#configuration-options-ef_pro3em_proxy)
and [LAN RPC interface](#lan-rpc-interface-opt-in-lan_mode-proxy):

![Forwarding mode: the EcoFlow app onboards the ESP over BLE, the ESP forwards RPC to the real Shelly 3EM over HTTP, the Shelly reports to the EcoFlow cloud over MQTT; dashed: the storage's LAN access per lan_mode](images/how-it-works-forward.svg)

**Virtual meter** (`ef_pro3em_meter`) — see [Virtual meter](#virtual-meter-ef_pro3em_meter-preview)
with the data sources [ESPHome / Home Assistant sensors](#data-source-esphome--home-assistant-sensors-sensors)
and [Shelly 3EM Gen1](#data-source-shelly-3em-gen1-shelly_gen1):

![Virtual meter: Home Assistant / ESPHome sensors or a Shelly 3EM Gen1 feed the ESP, which is the meter; the EcoFlow app onboards it over BLE and it reports to the EcoFlow cloud over MQTT; dashed: LAN access with lan_mode: proxy](images/how-it-works-virtual.svg)

The points below describe the forwarding mode; the virtual meter answers all
RPCs from its own values instead.

- The impersonated EcoFlow identity is **derived from the chosen meter's own
  MAC**: it advertises as `EcoFlowPro3EM-<MAC>`.
- The real meter is discovered via **mDNS** (`_shelly._tcp`, filtered to the
  3-phase EM family) and picked through a Home Assistant / web `select`.
  After a reboot the proxy first asks the saved meter's last known IP directly
  and accepts the answer only if `Shelly.GetDeviceInfo` returns the saved
  meter's id and MAC; then it asks mDNS for exactly that meter. The full scan
  (up to 100 answers, depending on free memory) fills the select list. When
  mDNS reports a new address for the meter, the proxy follows it; if another
  Shelly device answers at the meter's old address (its answer names a
  different device id), or the answer names no device id at all (e.g. a
  router's web page), the proxy forwards nothing until it has found the
  meter again.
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
| Shelly `3EM` **Gen1** (ESP8266, legacy REST, no `/rpc`) | 🧪 as data source of the virtual meter (`ef_pro3em_meter: shelly_gen1:`), not forwardable — see *Virtual meter* |

Gen4 meters speak the same `/rpc` API family as Gen2/Gen3 and are picked up by
the generic `3EM` mDNS filter, so no code changes are required. They have not
been verified against a real device yet — reports welcome.

## Requirements

- An **ESP32** board (tested on a generic `esp32dev` / ESP-IDF framework).
- A data source for the meter values, one of:
  - **Forwarding (`ef_pro3em_proxy`):** a real Shelly 3EM meter with `/rpc`
    (see *Supported meters*) on the same LAN, reachable by mDNS.
  - **Virtual meter (`ef_pro3em_meter`):** Home Assistant / ESPHome sensors,
    or a Shelly 3EM **Gen1** reachable over HTTP. No real Pro3EM / 3EM Gen3
    needed. For the import/export view in the EcoFlow app the source must
    also provide energy counters (see *Virtual meter*).
- ESPHome (the component targets the Bluedroid `esp32_ble_server` stack —
  **no Arduino, no NimBLE**).

## Usage

Add the component to your ESPHome config via `external_components`:

```yaml
external_components:
  - source: github://digaus/esphome-ecoflow-shelly3em-proxy
    components: [ef_pro3em_proxy]
```

For the [virtual meter](#virtual-meter-ef_pro3em_meter-preview), load both
components (`ef_pro3em_meter` builds on `ef_pro3em_proxy`):

```yaml
external_components:
  - source: github://digaus/esphome-ecoflow-shelly3em-proxy
    components: [ef_pro3em_proxy, ef_pro3em_meter]
```

The example YAMLs in this repository load the components the same way. To
build against a local checkout instead, replace the source with
`type: local` / `path: components`.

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

switch:
  - platform: ef_pro3em_proxy
    ef_pro3em_proxy_id: ef_proxy
    name: "BLE"
```

### Configuration options (`ef_pro3em_proxy`)

| Option | Default | Description |
|--------|---------|-------------|
| `rescan_interval` | `30s` | How often to re-run the full mDNS meter scan (fills the select list; the saved meter is looked up directly first). |
| `ef_model` | `EFPEM-003CEBEU120` | EFPEM model string reported in `Shelly.GetDeviceInfo`. |
| `ef_fw` | `20261113-111618/2.2.1-gffa2ea1` | EFPEM firmware id string. |
| `ef_ver` | `2.2.1` | EFPEM version string. |
| `ef_app` | `Pro3EMEF` | EFPEM app string. |
| `lan_mode` | `direct` | `direct`: no LAN server; `WiFi.GetStatus` reports the real meter's IP, so the EcoFlow storage talks to the real meter directly; the ESP is then needed only for onboarding (switching it off afterwards is untested, see *LAN RPC interface*). `proxy`: serve Shelly RPC (HTTP + WebSocket) on the ESP's own IP under the EcoFlow identity, see *LAN RPC interface*. |
| `rpc_port` | `80` | Port of the Shelly RPC server (`proxy` only). |
| `notify_interval` | `1s` (forward) | Forward mode: how often `NotifyStatus` is pushed to WebSocket clients (`proxy` only). Virtual meter: optional minimum cadence (1s–300s); `NotifyStatus` is sent when the values change (at most once per second) and when a client identifies itself; absent = only on change. |
| `ble_mode` | `on_demand` | `on_demand`: the BLE stack is off after boot; turn it on with the BLE switch (needed for EcoFlow onboarding); it turns itself off after `ble_timeout` (the virtual meter with cloud MQTT also about 5 s after onboarding, `ble_onboarding_auto_off`). `always`: BLE on from boot, no auto-off (behaviour before this option existed); cannot be combined with `esp32_ble: enable_on_boot: false` (config error). `on_demand` requires `switch: - platform: ef_pro3em_proxy`. |
| `ble_timeout` | `10min` | `on_demand` only: BLE turns off this long after it was switched on or after the last BLE client disconnected; never while a client is connected. `0s` = never; otherwise 10s – 24h. |
| `ble_onboarding_auto_off` | `true` | `on_demand` with the virtual meter and `mqtt_client:` only: switch BLE off once the EcoFlow cloud has finished onboarding, i.e. after the app stored the cloud broker over BLE (`MQTT.SetConfig`), the cloud connection came up and the cloud sent `Script.Start` (or 30 s after the cloud connected without it). If the app is still connected over BLE, the ESP restarts once and comes up with BLE off. No effect with `ble_mode: always` or the forwarding proxy. `false` = only `ble_timeout` / the switch. |
| `ble_onboarding_timeout` | `5s` | Delay between the end of onboarding and the BLE switch-off (0s – 24h), so the app's last requests over BLE are still answered; ignored with `ble_onboarding_auto_off: false`. |
| `identity_patch_script` | `true` | Forward mode: after onboarding, install a small watcher script (`ef-identity-patch`) on the real meter that rewrites `deviceInfo` in EcoFlow's cloud heartbeat script, so the cloud sees the same EcoFlow identity the ESP advertised (the real meter otherwise reports its own `shelly*-<mac>` id there). The script source is [`components/ef_pro3em_proxy/ef_identity_patch.js`](components/ef_pro3em_proxy/ef_identity_patch.js) and can be installed by hand. `false` = do not install it. No effect with the virtual meter. |

`ef_model` and `ef_app` default to values captured from a genuine EcoFlow ×
Shelly meter (2025); `ef_fw` and `ef_ver` default to the current Pro3EMEF stable
firmware from the Shelly update server (2.2.1, 2026-11-13). Override only if your
app build expects different ones. The previous capture values were
`ef_fw: 20250314-130719/1.4.4-pro3emefprod0-gaa89aeb` and
`ef_ver: 1.4.4-pro3emefprod0`.

**Firmware updates:** `Shelly.CheckForUpdate` is answered by the proxy with
"no update", `Shelly.Update` is rejected (error `-109`), and `available_updates`
in responses from the real meter is blanked. Update the real meter's firmware
directly on the meter (its own web UI or the Shelly app).

**EcoFlow cloud (MQTT):** with the 2.2.1 identity the EcoFlow app configures the
real meter for `mqtt-e.ecoflow.com:8893` with `ssl_ca: "ca.pem"`. That broker uses
a private EcoFlow CA which only the genuine EcoFlow firmware ships, so a standard
meter could not connect. When the proxy forwards such an `MQTT.SetConfig`, it
first uploads the EcoFlow CA (root + intermediate, public certificates taken from
the Pro3EMEF firmware) to the real meter via `Shelly.PutUserCA` and sets
`ssl_ca: "user_ca.pem"` — the meter then connects with full certificate
validation. This replaces any CA you had stored in the meter's `user_ca.pem`.
Other EcoFlow servers/ports (e.g. `:8883`, public certificate) are left untouched. If the upload fails, it falls back to `ssl_ca: "*"` (TLS without
validation) and logs a warning. The real meter's MQTT state is shown by the
"Meter MQTT" text sensor (polled every 60 s; `connected` / `disconnected` /
`unknown`). The proxy never reboots or reconfigures the meter on its own.

**WiFi and Bluetooth share one radio:** on the ESP32 the running BLE stack slows
WiFi down (measured: ping avg 663 ms with BLE on vs 39 ms with BLE off), and an
active BLE connection can keep WiFi from (re)connecting (`Auth Expired` in the
log). Therefore BLE runs **on demand** by default: switch **BLE** on before
onboarding in the EcoFlow app; it switches itself off `ble_timeout` (10 min)
after the last BLE client disconnected (the virtual meter with `mqtt_client:`
already about 5 s after the onboarding, see *Cloud MQTT* below), and is off
again after every reboot.
While BLE is on and WiFi has been down for more than 2 s, the proxy stops BLE
advertising and disconnects BLE clients until WiFi is back. The status text
shows `BLE off` while the stack is off. Only one `ef_pro3em_proxy` switch is
allowed (config validation). The switch restores no state: `restore_mode`
other than `DISABLED`, `restore_state` and `initial_state` are rejected; for BLE
on from boot use `ble_mode: always`. If the BLE stack fails to start, the switch
shows off. The Bluetooth stack can be started safely only right after boot,
while most memory is free: starting it later (for example while the cloud MQTT
session and WebSocket clients use memory, or after it was switched off) can
crash the ESP. So **switching BLE on restarts the ESP**: the log shows a
warning, the switch shows on, and about 1 s later the ESP restarts and comes up
with BLE on (with the normal `ble_timeout`). The restart interrupts everything
for about 10 seconds: meter data (HTTP, WebSocket, BLE RPC), the cloud MQTT
session (it reconnects by itself) and the Home Assistant connection. If even the
fresh start does not have enough memory, BLE stays off, the Status text shows
`BLE refused (low memory)`, and the ESP does not restart again by itself; a
later switch-on in that boot is refused too, until the ESP is restarted. With
`ble_mode: always` BLE starts at boot without a restart; switching it off and on
again later restarts the ESP as described. Switching BLE off while a phone or
other BLE device is still connected also restarts the ESP (switching the
Bluetooth stack off with a connection open hangs it); after that restart BLE is
off, also with `ble_mode: always` for that one boot. Disconnect in the app first
to avoid the restart (the ESP then waits up to 5 s after the last disconnect
before it switches the stack off); the automatic switch-off after `ble_timeout`
only happens without a connection and normally does not restart (only if a
device connects in the second it takes to switch off); the switch-off after
onboarding restarts if the app is still connected. Do not combine the switch
with your own `ble.enable` / `ble.disable` automations: the proxy follows them,
but its timer then starts over, and a `ble.enable` at runtime bypasses the
restart and can crash the ESP.

The example configs set `wifi: power_save_mode: none`: with ESPHome's light
modem sleep the ping rose from ~19 ms to ~200 ms in a measurement (BLE off).

### First-time setup

1. Flash the example config to your ESP32. It boots into a WiFi AP
   `EcoFlow-Proxy Setup` with a captive portal — join it once and enter your
   home WiFi (ESPHome stores it in flash).
2. Open the node's web UI (port 80; port 8080 if you enabled `lan_mode: proxy`)
   or Home Assistant. Wait for mDNS to
   discover your meter(s), then pick one in the **Proxy Target** dropdown.
   On later boots the saved meter is reconnected within seconds.
3. Turn on the **BLE** switch, then add a *Shelly Pro3EM* energy meter in the EcoFlow app and let it onboard the proxy over Bluetooth. The selection is persisted across reboots; BLE switches itself off again `ble_timeout` (10 min) after the app disconnected.

### Identity patch script (forward mode)

The real Shelly reports to the EcoFlow cloud over MQTT itself; the ESP is not in
that path. EcoFlow installs a heartbeat script on the meter that publishes the
meter's own identity (`shelly*-<mac>`). With `identity_patch_script: true`
(default) the proxy installs `ef-identity-patch` on the meter after onboarding;
it rewrites that heartbeat to carry the EcoFlow identity the ESP advertised,
matching the rest of the proxy. Whether the cloud keeps accepting the rewritten
heartbeat over long periods is not verified yet. To undo it, delete the
`ef-identity-patch` script in the meter's web UI (Scripts); EcoFlow restores its
original on the next cloud reconnect or meter reboot. A copy installed by hand
under a different name is left untouched — delete it to avoid two watchers.

## LAN RPC interface (opt-in: `lan_mode: proxy`)

With the default `lan_mode: direct` the ESP speaks only BLE toward the EcoFlow
app, no extra server runs, and the ESPHome web UI stays on port 80.
`WiFi.GetStatus` reports the selected real meter's IP (the ESP's own IP only
once the proxy has detected that another device answers at the meter's
address), so a storage that talks to the meter over the LAN reaches the real meter directly.
This works as long as the storage accepts the real meter as it is: over the LAN
the real meter answers with its own identity (`Shelly.GetDeviceInfo`: its own
id, model and app), not the EcoFlow one. If the storage refuses it (e.g. it
checks the device type), use `lan_mode: proxy`. Give the meter a fixed address
(DHCP reservation): after an address change the storage keeps the old one until
it asks again.

In `direct` mode the ESP is meant for **onboarding only**: it gives the EcoFlow
app the EcoFlow identity over BLE and passes the app's configuration (e.g.
`MQTT.SetConfig` for the EcoFlow cloud) on to the real meter. Afterwards the
storage talks to the real meter itself (over the LAN, and via the cloud
connection the real meter then holds), so in theory the ESP can be switched
off after onboarding. **Not tested yet:** whether the storage keeps working
with the ESP off, and what happens when the app asks the meter over BLE again
(e.g. re-onboarding or settings) — then the ESP has to be on.

With `lan_mode: proxy` the ESP additionally answers Shelly Gen2 RPC on its own
LAN IP under the spoofed EcoFlow identity, backed by the real meter (same
forwarder and id rewrite as over BLE). Use it if the storage refuses the real meter in
`direct` mode. Whether EcoFlow talks to the meter over the LAN at all is not verified yet.

Enable it like this (the web UI must leave port 80 first; config validation
rejects `proxy` while `web_server`, or `captive_portal` / `prometheus` /
web-server OTA without a `web_server` block, still uses port 80):

```yaml
web_server:
  version: 3
  port: 8080

ef_pro3em_proxy:
  id: ef_proxy
  lan_mode: proxy
  # rpc_port: 80
  # notify_interval: 1s
```

Afterwards the web UI is at `http://<esp>:8080/`; any other `GET` on port 80
(e.g. `http://<esp>/`) answers `302` to the same path on port 8080.

| Endpoint | Behaviour |
|----------|-----------|
| `POST /rpc` | Body = JSON-RPC frame (max 4096 bytes). Answer `200` with the full frame `{"id":…,"src":"<ef id>","result":…}` or `…"error":…}`. `400` empty body, `413` body too large, `408` body not received within ~3–5 s. |
| `GET /rpc/<Method>?k=v&…` | Query parameters become `params` (JSON literals such as numbers, `true`/`false`/`null`, `{…}`, `[…]`, `"…"` are taken as-is, everything else as string). Answer `200` with only the `result` value; on an RPC error the `error` object with status `500` (the exact status a real Shelly uses is not documented and not yet confirmed on a device). |
| `GET /shelly` | Device info, same content as the `Shelly.GetDeviceInfo` result. |
| `ws://<esp>/rpc` | WebSocket, one JSON-RPC frame per text message. Clients send `"src":"<client id>"`; answers carry `"dst":"<client id>"`. After a client has sent at least one frame with `src`, it gets `NotifyStatus` frames (`{"src":"<ef id>","dst":…,"method":"NotifyStatus","params":{"ts":…,"em:0":{…},"emdata:0":{…}}}`) every `notify_interval` (forward mode) / when the values change, at most once per second (virtual meter, see `notify_interval`). A plain `GET /rpc` without WebSocket upgrade gets `400` (`WebSocket upgrade required`). Binary and fragmented messages close the session, as does a frame that is not fully received within ~3 s. PING is answered; unsolicited PONG is ignored. |

For all RPC endpoints the ESP answers `503` (`{"code":-114,"message":"proxy busy"}`)
when its request queue is full and `504` (`"proxy timeout"`) when no answer
arrived within 6 s. In `proxy` mode the real meter's IP in forwarded answers is
replaced by the ESP's IP.

**Limitations**

- All port-80 clients (HTTP and WebSocket) are served by a single server task.
  An HTTP request waits up to 6 s for the forwarded answer, during which other
  traffic on port 80 stalls. Fine for one EcoFlow client.
- 6 s is a practical bound, not a guarantee: all forwards (BLE, LAN,
  `NotifyStatus` polling) share one worker, so under load a caller can get
  `504` while the meter's answer arrives later (it is then discarded).
- At most 4 simultaneous LAN connections. A further connection closes the least
  recently active one, which can be a WebSocket client (a WebSocket client counts
  as active whenever it sends a frame or receives one, e.g. `NotifyStatus`).
- A WebSocket client that stops reading is disconnected after its first failed
  send (up to ~5 s, during which port 80 stalls).
- PING/CLOSE control frames are read by ESP-IDF itself with only a 2 s timeout per
  read, so a LAN client trickling such a frame byte by byte can stall port 80 for
  a few minutes. Data frames are bounded to ~3 s.

**Security:** in `proxy` mode any client on your LAN can call every RPC of the
real meter through the ESP (including `Sys.Reboot` or `Shelly.FactoryReset`),
without authentication. This equals the exposure of the meter itself with auth
disabled. If that matters, enable authentication on the real meter (the proxy
does not authenticate, so forwarded calls are then rejected by the meter, over
BLE as well) or keep `lan_mode: direct`.

## Virtual meter (`ef_pro3em_meter`, preview)

Instead of forwarding to a real Shelly, the ESP can **be** the meter: add the
`ef_pro3em_meter:` block (see `ef-pro3em-meter.yaml`). The ESP then answers the
EcoFlow app (BLE) and LAN clients (HTTP/WebSocket, `lan_mode: proxy`) from its
own `em:0` / `emdata:0` values. BLE is on demand here too (BLE switch, see above). No mDNS discovery, no target select, no
forwarding.

![Virtual meter: Home Assistant / ESPHome sensors or a Shelly 3EM Gen1 feed the ESP, which is the meter; the EcoFlow app onboards it over BLE and it reports to the EcoFlow cloud over MQTT; dashed: LAN access with lan_mode: proxy](images/how-it-works-virtual.svg)

Verified with the real EcoFlow cloud: onboarding, live values and import/export
counting (see *Status* below).

**Status:** preview. Data sources: ESPHome / Home Assistant sensors
(`sensors:`) and Shelly 3EM **Gen1** over HTTP (`shelly_gen1:`), see below.
The example `ef-pro3em-meter.yaml` feeds a fixed test sample from a lambda
(`id(virt_meter).publish_sample(...)`, behind the "Test Feed" switch). The
ESP can connect to the EcoFlow cloud itself (`mqtt_client:`, see below).

**Cloud MQTT (`mqtt_client:`):** with the `mqtt_client:` sub-block the ESP
connects to the broker the EcoFlow app stores via `MQTT.SetConfig` (EcoFlow
cloud), answers the cloud's RPC on `<prefix>/rpc` and publishes `em:0` whenever
its values change (at most once per second; optional `em_notify_interval:
1s`–`300s` = send at least that often without a change, default off),
`emdata:0` and the per-minute data record. A source whose values change all the
time (e.g. Gen1 polling) still produces about one `em:0` per second. If the
meter looks offline in the EcoFlow app while the values are constant, set
`em_notify_interval: 15s` (about the rate of a real meter);
`em_notify_interval: 1s` restores the old fixed 1 Hz stream.
**Energy counters are needed for the app's import/export view:** without
energy counters from the source (no `emdata:0`), the EcoFlow app counted no
grid import ("Gesamtbezug") or export ("Einspeisung") at all in our test.
Installation totals split equally onto the phases (`energy` /
`energy_returned` at the `sensors:` level next to per-phase power) are enough:
the app distributes the counted energy onto the phases itself, apparently by
per-phase power (observed behaviour, not documented by EcoFlow).
The "Cloud MQTT" text sensor shows the connection state. Settings are applied
live (`Shelly.Reboot` stays ignored). Verified on 2026-12-09 with the real
EcoFlow cloud: onboarding, live values and import/export counting in the app
(phase mode, Home Assistant sources). Battery control on the virtual values is
not verified yet. The sub-block configures with every data source; heap was
measured with the test feed. Only `ef-pro3em-meter.yaml` has it: add the same
`mqtt_client:` lines to the `ef_pro3em_meter:` block of
`ef-pro3em-meter-gen1.yaml` / `-ha.yaml`, and the "Cloud MQTT" text sensor to
their `text_sensor:` block:

```yaml
  - platform: template
    name: "Cloud MQTT"
    id: meter_cloud_mqtt
    update_interval: 5s
    lambda: |-
      return id(virt_mqtt).state_text();
```

Turn the BLE switch on before onboarding (see above). BLE switches itself off
about 5 s after the cloud has finished onboarding (`ble_onboarding_auto_off`,
`ble_onboarding_timeout`, see the option table); if the app is still connected
over BLE, the ESP restarts once for that (about 10 s). Until then no live data
is sent, so the app shows the meter offline for that short time. If you turn the
automatic switch-off off, switch BLE off yourself after onboarding: with BLE on
and heavy LAN load (WebSocket clients plus frequent HTTP polling) the network
can stall for minutes, and `ble_mode: always` is not recommended under such load
(the ESP can run out of memory and restart).

TLS: as long as a password is stored the ESP only talks to a broker whose
certificate is issued by the bundled EcoFlow CA for the configured host name,
whatever `ssl_ca` says. `allow_insecure_tls: true` is for local tests only: it
allows `ssl_ca: "*"` while **no** password is stored.

`Script.*`: the cloud installs a small script. The ESP cannot run Shelly
scripts; it stores the script, recognises the timer interval and the publish
topic, and publishes the same heartbeat natively. Other scripts are stored
but only emulated as far as the ESP understands them: a script with a
repeating `Timer.set` and an `MQTT.publish` topic gets the captured EcoFlow
heartbeat on that topic (warning in the log); any other script does nothing
(warning in the log on `Script.Start`).

If `identity_mac` is the MAC of a real meter that is still online, both fight
for the same MQTT client id.

| Option | Default | Meaning |
|--------|---------|---------|
| `identity_mac` | ESP WiFi MAC | 12 hex digits; the meter appears as `EcoFlowPro3EM-<MAC>` / `ecoflowpro3em-<mac>` |
| `nominal_voltage` | `230.0` | V, used when the source has no voltage (current = \|P\| / V) (allowed: 100 – 400) |
| `frequency` | `50.0` | Hz, used when the source has no frequency (allowed: 45 – 65) |
| `stale_timeout` | `15s` | no valid sample for this long → stale (allowed: 5s – 24h) |
| `on_stale` | `zero` | `zero`: power, apparent power, current and power factor go to 0 (voltage/frequency kept); `hold`: keep the last values. Energy counters are always held. Before the first sample the meter reports 0 W |
| `mdns_announce` | `false` | `true`: announce the EcoFlow identity (`ecoflowpro3em-<mac>`) via mDNS as `_shelly._tcp` and `_http._tcp` on the Shelly RPC port (needs `lan_mode: proxy`). Off by default: Home Assistant's Shelly integration may discover the ESP and offer it as a Shelly device. Whether EcoFlow devices use mDNS is unknown. |

Behaviour differences to the forwarding proxy:
- `WiFi.GetStatus` / `WiFi.Scan` report the ESP's real WiFi (no scan: only the connected AP).
- `WiFi.SetConfig` is acknowledged; the ESP's WiFi is not touched.
- `Shelly.Update` is rejected (error `-109`).
- `Shelly.Reboot` is acknowledged but **ignored**.
- `BLE.SetConfig` / `Sys.SetConfig` are acknowledged without effect.
- `EMData.GetStatus` returns an error until the source delivers energy counters.
- Methods the virtual meter does not implement (e.g. `Shelly.GetConfig`) answer `404`; `Script.List/Create/PutCode/Start/Stop` are emulated (see above), other `Script.*` methods answer `404`.
- `select: - platform: ef_pro3em_proxy` is rejected by config validation.
- The identity is the ESP's own MAC: a setup onboarded in forwarding mode must be re-onboarded in the app.

**Security:** the MQTT password from `MQTT.SetConfig` is stored unencrypted in
the ESP's flash (NVS) and is never logged or returned by `MQTT.GetConfig`. Like
the LAN RPC in general, `MQTT.SetConfig` has no authentication: any client on
your LAN can overwrite the stored credentials.

**Updating an onboarded device to firmware with the MQTT client (`mqtt_client:`):**
an MQTT config that the EcoFlow app stored under older firmware is kept, but the
ESP does **not** connect with it: "Cloud MQTT" shows `not armed` and
`MQTT.GetStatus` reports `connected:false`. This prevents an updated test or
spare device from going online with a real meter's cloud identity unnoticed.
To use the stored config, re-arm it once:
`curl -X POST http://<esp>/rpc -d '{"id":1,"method":"MQTT.SetConfig","params":{"config":{"enable":true}}}'`
(keeps all other settings), or onboard the meter again in the EcoFlow app. To
drop it instead, send `MQTT.SetConfig` with `"enable":false` and the strings
set to `null`. A config stored by a build without `mqtt_client:` (e.g. the Gen1
or Home Assistant example) is not armed either: after switching to a build with
`mqtt_client:`, send `MQTT.SetConfig` again.

**While BLE is on, the virtual meter sends no live data notifications** (with
`ble_mode: on_demand`, the default): from switching BLE on until it is off again
there are no `em:0` / `emdata:0` notifications to the cloud and no
`NotifyStatus` to WebSocket clients; requests (`EM.GetStatus`,
`Shelly.GetStatus` over BLE, HTTP, WebSocket or MQTT) are still answered.
Onboarding in the EcoFlow app needs only BLE and the cloud MQTT connection, and
the ESP has too little memory for BLE, TLS and the full notification stream at
the same time. BLE switches itself off about 5 s after onboarding
(`ble_onboarding_auto_off`; otherwise switch it off or let `ble_timeout` do it):
the notifications resume at once. With `ble_timeout: 0s` and
`ble_onboarding_auto_off: false` they stay paused until you switch BLE off. With
`ble_mode: always` nothing is paused. If memory runs low, single periodic
notifications are skipped (log warning `… skipped for low memory`) instead of
crashing the ESP.

**Behaviour changes in this version:** `em:0` to the cloud and `NotifyStatus`
to WebSocket clients are sent when the values change (restore the old 1 Hz
stream with `em_notify_interval: 1s` / `notify_interval: 1s`); a `total_power`
sensor is split equally onto the phases, power and energy counters (the
per-phase energy counters step once at the update, totals unchanged; restore
with `total_split: phase_a`).

### Data source: ESPHome / Home Assistant sensors (`sensors:`)

Any ESPHome sensor can feed the virtual meter, including Home Assistant
entities via `platform: homeassistant` (see `ef-pro3em-meter-ha.yaml`).

```yaml
ef_pro3em_meter:
  sensors:
    phase_a: {power: ha_power_l1}   # + optional voltage, current, power_factor,
    phase_b: {power: ha_power_l2}   #   frequency, energy, energy_returned
    phase_c: {power: ha_power_l3}
```

Only one total-power sensor? Use `total_power: <id>` instead of the phase
blocks (optional `voltage`, `frequency`, `energy`, `energy_returned` next to
it). Power and energy are split equally onto phases a, b and c
(`total_split: equal`, the default; currents and power factors follow from the
share). `total_split: phase_a` puts everything on phase a (b and c 0 W) — the
behaviour before this version.

| Value | Accepted `unit_of_measurement` of the referenced sensor |
|-------|---------------------------------------------------------|
| `power` / `total_power` | `W` or `kW` (**required**) |
| `energy` / `energy_returned` | `Wh` or `kWh` (**required**) |
| `voltage` | `V` (or none) |
| `current` | `A`, `mA` (or none = A) |
| `power_factor` | none (0..1) or `%` |
| `frequency` | `Hz` (or none) |

- Home Assistant does not send units to ESPHome: declare the unit on each
  `homeassistant` sensor yourself. A wrong unit is not detectable at runtime.
- **Sign:** import from the grid is positive. If your sensor uses the other
  sign, add `filters: - multiply: -1` to it.
- `energy` must be set for all three phases or none. Without energy sensors,
  `EMData.GetStatus` answers with an error and the EcoFlow app shows no
  import/export (see "Cloud MQTT" above). A missing `energy_returned` counts as 0.
- Only installation-wide energy counters (e.g. grid import/export of a smart
  meter)? With the phase blocks, put `energy` / `energy_returned` at the
  `sensors:` level instead of into the phase blocks; they are split equally
  onto the three phases (the totals stay exact, the per-phase split is an
  approximation). Per-phase and sensors-level energy cannot be combined.

  ```yaml
  ef_pro3em_meter:
    sensors:
      phase_a: {power: ha_power_l1}
      phase_b: {power: ha_power_l2}
      phase_c: {power: ha_power_l3}
      energy: ha_energy_import            # Wh or kWh, installation total
      energy_returned: ha_energy_export   # optional
  ```
- **Publishing:** a power change is published 100 ms after it arrives (so the
  three phases of one Home Assistant update land in one sample). Unchanged
  values are re-published every `update_interval` (default `1s`, 200 ms–10 s,
  at most half of `stale_timeout`).
- **Unavailable values:** an `unavailable` / `unknown` power entity is
  tolerated for `stale_timeout`, then the meter is stale (`on_stale`). An
  unavailable energy entity keeps the last energy counters.
- **Frozen sensors:** a power sensor that stops publishing without going
  `unavailable` is detected, too.
  - Local sensors (any platform other than `homeassistant`) must publish at
    least once per `stale_timeout`. If one does not, nothing is published
    and the meter turns stale. That takes up to about 2 × `stale_timeout`
    (30 s by default). Give local power sensors an `update_interval` well
    below `stale_timeout`, and avoid filters that drop unchanged values
    (`delta`, `throttle`, …) on them. A power sensor whose own
    `update_interval` is not shorter than `stale_timeout` is rejected at
    validation; most polling platforms default to `60s` when it is not set.
    Not checked: sensors declared inside another sensor's block (e.g.
    `pzemac` / `ina219` `power:`) — set that platform's `update_interval`
    yourself; and push-fed sensors with `update_interval: never` (e.g. a
    template sensor fed by `sensor.template.publish`), which are only caught
    at runtime if they stop publishing. Filters (e.g. `heartbeat`) are not
    considered by the check; if a sensor with a `heartbeat` filter is
    rejected, give the sensor itself a shorter `update_interval`.
  - `homeassistant` sensors are exempt from this age check, because Home
    Assistant sends a value only when it changes. Reference them directly:
    a `copy` or template sensor around a `homeassistant` sensor counts as a
    local sensor and turns stale when the Home Assistant value stays constant
    for `stale_timeout`.
- **Home Assistant disconnects** (only when a `power` / `total_power`
  sensor is `homeassistant`): the meter is stale as soon as ESPHome notices the
  disconnect. That is at once when Home Assistant closes the connection
  (restart, device disabled). On a silent loss (Home Assistant host loses
  power or network) ESPHome notices it only through its API keepalive, after
  up to ~150 s. Until then the last Home Assistant values are served as
  valid; `stale_timeout` does not shorten this. After a reconnect, the meter
  stays stale until Home Assistant has sent a fresh value for every power
  sensor.
- **Optional values from Home Assistant** (`voltage`, `energy`, …) with local
  power sensors do not make the meter stale. An `unavailable` value is left
  out (nominal voltage / frequency, last energy counters held); during a
  Home Assistant disconnect the last received value stays in use.
- Sensor filters that drop values (e.g. `throttle`) can also delay an
  `unavailable` (NaN) state.

### Data source: Shelly 3EM Gen1 (`shelly_gen1`)

The virtual meter can mirror a Shelly 3EM **Gen1** (the ESP8266 model without
`/rpc` and Bluetooth): the ESP polls the Gen1's HTTP `GET /status` and serves
its three phases (power, voltage, current, power factor, energy counters) as
the Pro3EM's `em:0` / `emdata:0`. See `ef-pro3em-meter-gen1.yaml`.

```yaml
ef_pro3em_meter:
  id: virt_meter
  shelly_gen1:
    host: 192.0.2.10        # IPv4 of the Gen1 (no hostnames)
    # port: 80
    # update_interval: 2s   # update_interval + timeout < stale_timeout
    # timeout: 3s           # whole request
    # username: admin       # only if login is enabled on the Gen1
    # password: !secret gen1_password
```

| Option | Default | Meaning |
|--------|---------|---------|
| `host` | – (required) | IPv4 address of the Gen1. Give it a fixed address (DHCP reservation) |
| `port` | `80` | HTTP port |
| `update_interval` | `2s` | poll period (min 500 ms) |
| `timeout` | `3s` | limit for one request (connect + send + receive), 0.5–10 s. `update_interval + timeout` must be shorter than `stale_timeout` |
| `username` / `password` | – | HTTP Basic auth, only if login is enabled on the Gen1 (both or neither) |

Mapping: `emeters[0..2]` → phases a, b, c. `power` → active power (sign
passed through: positive = import), `voltage`, `current`, `pf` (served as
`|pf|`), `total` / `total_returned` (Wh) → energy counters. The Gen1 reports no
frequency, so the `frequency` option is served. Apparent power is V·I.

- A poll fails if the Gen1 is unreachable, answers with an HTTP error (401:
  wrong or missing credentials), does not list exactly three `emeters`, or any
  phase reports `is_valid: false`. A failed poll is logged once and counted; the
  served values only change once no valid poll arrived for `stale_timeout`
  (then the `on_stale` policy applies).
- Nothing is polled while the ESP's WiFi is down.
- **Security:** `password` is compiled into the firmware (like the WiFi
  password) and sent as HTTP Basic auth over plain HTTP on your LAN (the
  authentication the Gen1 API documents). It is never logged.

## Repository layout

```
components/ef_pro3em_proxy/   the external component (Python config + C++)
components/ef_pro3em_meter/   virtual meter backend (preview)
ef-pro3em-proxy.yaml          complete example / reference config (forwarding proxy)
ef-pro3em-meter.yaml          example config for the virtual meter
ef-pro3em-meter-gen1.yaml     virtual meter fed by a Shelly 3EM Gen1
ef-pro3em-meter-ha.yaml       virtual meter fed by Home Assistant sensors
tests/host/                   host-side unit tests (plain C++, no framework)
tests/fake_gen1/              stdlib fake Shelly 3EM Gen1 for tests
tests/tools/                  fake MQTT broker for device tests (stdlib Python)
images/                       README diagrams (SVG)
```

## Roadmap / Enhancement ideas

- **Gen1 Shelly 3EM: forwarding mode.** The Gen1 3EM is supported as a data
  source of the virtual meter (see *Virtual meter*). Forwarding to it is not
  possible: it has no `/rpc` endpoint and no Bluetooth.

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
