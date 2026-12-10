import hashlib
import json
from pathlib import Path
import re

import esphome.codegen as cg
from esphome.components import socket
from esphome.components.esp32 import (
    add_idf_sdkconfig_option,
    include_builtin_idf_component,
)
import esphome.config_validation as cv
from esphome.const import CONF_ENABLE_ON_BOOT, CONF_ID, CONF_PORT
from esphome.core import CORE
import esphome.final_validate as fv
from esphome.helpers import cpp_string_escape

# Drives ESPHome's built-in Bluedroid BLE server (esp32_ble_server) directly,
# plus mDNS discovery and the network IP for the WiFi stub.
DEPENDENCIES = ["esp32_ble_server", "mdns", "network"]
CODEOWNERS = ["@local"]
MULTI_CONF = False

CONF_RESCAN_INTERVAL = "rescan_interval"
CONF_EF_MODEL = "ef_model"
CONF_EF_FW = "ef_fw"
CONF_EF_VER = "ef_ver"
CONF_EF_APP = "ef_app"
CONF_LAN_MODE = "lan_mode"
CONF_RPC_PORT = "rpc_port"
CONF_NOTIFY_INTERVAL = "notify_interval"
CONF_BLE_MODE = "ble_mode"
CONF_BLE_TIMEOUT = "ble_timeout"
CONF_BLE_ONBOARDING_AUTO_OFF = "ble_onboarding_auto_off"
CONF_BLE_ONBOARDING_TIMEOUT = "ble_onboarding_timeout"
CONF_IDENTITY_PATCH_SCRIPT = "identity_patch_script"

ef_pro3em_proxy_ns = cg.esphome_ns.namespace("ef_pro3em_proxy")
EfPro3emProxy = ef_pro3em_proxy_ns.class_("EfPro3emProxy", cg.Component)

# proxy: Shelly RPC (HTTP + WebSocket) served on the ESP's own LAN IP.
# direct: no LAN server -- identical to the pre-LAN firmware (default).
LanMode = ef_pro3em_proxy_ns.enum("LanMode", is_class=True)
LAN_MODES = {"proxy": LanMode.PROXY, "direct": LanMode.DIRECT}

# on_demand: BLE stack off after boot, on via the ef_pro3em_proxy switch, off again
# after ble_timeout without a connected client. always: BLE on (pre-B1b behaviour).
BleMode = ef_pro3em_proxy_ns.enum("BleMode", is_class=True)
BLE_MODES = {"always": BleMode.ALWAYS, "on_demand": BleMode.ON_DEMAND}


IDENTITY_PATCH_JS = Path(__file__).parent / "ef_identity_patch.js"
_EF_JS_CONSTS = (("EF_MODEL", CONF_EF_MODEL), ("EF_FW_ID", CONF_EF_FW), ("EF_VER", CONF_EF_VER), ("EF_APP", CONF_EF_APP))


def render_identity_patch(js, values):
    """values: {CONF_EF_*: str}. Returns the header line + JS with the constants injected."""
    for var, key in _EF_JS_CONSTS:
        val = values[key]
        if '"' in val or "\\" in val or "\n" in val:
            raise cv.Invalid(f"{key} must not contain quotes, backslashes or newlines (identity_patch_script)")
        js, n = re.subn(rf'^let {var} = "[^"\n]*";$', f"let {var} = {json.dumps(val)};", js, flags=re.M)
        if n != 1:
            raise cv.Invalid(f"ef_identity_patch.js: 'let {var} = \"...\";' found {n} times, expected 1")
    digest = hashlib.sha256(js.encode()).hexdigest()[:12]
    return f"// ef-identity-patch {digest}\n" + js


def _ble_timeout(value):
    value = cv.positive_time_period_milliseconds(value)
    ms = value.total_milliseconds
    if ms != 0 and not 10_000 <= ms <= 86_400_000:
        raise cv.Invalid("ble_timeout must be 0s (never) or between 10s and 24h")
    return value


def _ble_onboarding_timeout(value):
    # PLAN_B4 Task 10: delay after the onboarding trigger (default 5s: the app's follow-up BLE requests); 0s = at once.
    value = cv.positive_time_period_milliseconds(value)
    if value.total_milliseconds > 86_400_000:
        raise cv.Invalid("ble_onboarding_timeout must be between 0s and 24h")
    return value


def _consume_proxy_sockets(config):
    # Only proxy mode opens sockets, so direct builds keep the old lwIP sizing.
    # 5 TCP = up to 4 LAN clients + the concurrent outbound forward socket;
    # 2 UDP = httpd control socket pair.
    if config[CONF_LAN_MODE] == "proxy":
        socket.consume_sockets(5, "ef_pro3em_proxy")(config)
        socket.consume_sockets(
            1, "ef_pro3em_proxy", socket.SocketType.TCP_LISTEN
        )(config)
        socket.consume_sockets(2, "ef_pro3em_proxy", socket.SocketType.UDP)(config)
    return config


# ef_model / ef_app: captured from a real EcoFlow x Shelly meter (2025). ef_fw / ef_ver: current Pro3EMEF stable from updates.shelly.cloud (2.2.1, 2026-11-13); previous capture 20250314-130719/1.4.4-pro3emefprod0-gaa89aeb / 1.4.4-pro3emefprod0.
CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(EfPro3emProxy),
            cv.Optional(
                CONF_RESCAN_INTERVAL, default="30s"
            ): cv.positive_time_period_milliseconds,
            cv.Optional(CONF_EF_MODEL, default="EFPEM-003CEBEU120"): cv.string,
            cv.Optional(
                CONF_EF_FW,
                default="20261113-111618/2.2.1-gffa2ea1",
            ): cv.string,
            cv.Optional(CONF_EF_VER, default="2.2.1"): cv.string,
            cv.Optional(CONF_EF_APP, default="Pro3EMEF"): cv.string,
            cv.Optional(CONF_LAN_MODE, default="direct"): cv.enum(
                LAN_MODES, lower=True
            ),
            cv.Optional(CONF_RPC_PORT, default=80): cv.port,
            # Forward: NotifyStatus poll period (default 1s). Virtual meter
            # (ef_pro3em_meter present): minimum cadence of the change-driven WS
            # NotifyStatus, 1s-300s, absent = only on change (PLAN_B5; validated and
            # applied by ef_pro3em_meter).
            cv.Optional(CONF_NOTIFY_INTERVAL): cv.positive_time_period_milliseconds,
            cv.Optional(CONF_BLE_MODE, default="on_demand"): cv.enum(
                BLE_MODES, lower=True
            ),
            cv.Optional(CONF_BLE_TIMEOUT, default="10min"): _ble_timeout,
            # PLAN_B4 Task 10: on_demand + virtual meter with mqtt_client: only; no effect otherwise.
            cv.Optional(CONF_BLE_ONBOARDING_AUTO_OFF, default=True): cv.boolean,
            cv.Optional(CONF_BLE_ONBOARDING_TIMEOUT, default="5s"): _ble_onboarding_timeout,
            # PLAN_C3: forward only; no effect with the virtual meter.
            cv.Optional(CONF_IDENTITY_PATCH_SCRIPT, default=True): cv.boolean,
        }
    ).extend(cv.COMPONENT_SCHEMA),
    _consume_proxy_sockets,
    cv.only_on_esp32,
)


def _final_validate(config):
    full = fv.full_config.get()
    n_switches = sum(
        1 for sw in (full.get("switch") or []) if sw.get("platform") == "ef_pro3em_proxy"
    )
    if n_switches > 1:
        raise cv.Invalid(
            "Only one 'switch: - platform: ef_pro3em_proxy' is supported "
            "(the proxy publishes the BLE state to one switch)."
        )
    if config[CONF_BLE_MODE] == "on_demand" and n_switches == 0:
        raise cv.Invalid(
            "ef_pro3em_proxy ble_mode 'on_demand' (the default) keeps BLE off after boot. "
            "Add 'switch: - platform: ef_pro3em_proxy' to switch it on for onboarding, "
            "or set 'ble_mode: always'."
        )
    # always starts the BLE stack on the first loop pass, which would silently
    # override enable_on_boot: false.
    ble = full.get("esp32_ble") or {}
    if config[CONF_BLE_MODE] == "always" and not ble.get(CONF_ENABLE_ON_BOOT, True):
        raise cv.Invalid(
            "ef_pro3em_proxy ble_mode 'always' starts BLE at boot, which contradicts "
            "'esp32_ble: enable_on_boot: false'. Remove 'enable_on_boot: false', or use "
            "'ble_mode: on_demand' (BLE off after boot, switched on by the BLE switch)."
        )
    if config[CONF_LAN_MODE] != "proxy":
        return config
    web = full.get("web_server")
    if web is not None and web.get(CONF_PORT, 80) == config[CONF_RPC_PORT]:
        raise cv.Invalid(
            f"ef_pro3em_proxy lan_mode 'proxy' serves the Shelly RPC on port {config[CONF_RPC_PORT]}, "
            "which web_server also uses. Set 'web_server: port: 8080' (or another free port), "
            "or set 'lan_mode: direct'."
        )
    # Any web_server_base user without web_server (captive_portal, prometheus,
    # ota platform web_server, ...): web_server_base keeps its hard-coded port 80
    # (only web_server calls set_port). Auto-loaded components appear in the full
    # config, so checking web_server_base covers all of them.
    if web is None and "web_server_base" in full and config[CONF_RPC_PORT] == 80:
        raise cv.Invalid(
            "ef_pro3em_proxy lan_mode 'proxy' needs port 80, which web_server_base "
            "(captive_portal / prometheus / web_server OTA) uses when no web_server is "
            "configured. Add 'web_server: port: 8080', or set 'lan_mode: direct'."
        )
    return config


FINAL_VALIDATE_SCHEMA = _final_validate


async def to_code(config):
    from esphome.components import esp32_ble

    esp32_ble.register_bt_logger(esp32_ble.BTLoggers.GATT)

    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    # PLAN_B4 Task 5a: GATTS events on the main loop -> log the central's address.
    # esp32_ble is present: esp32_ble_server (a DEPENDENCY) requires it.
    ble = await cg.get_variable(CORE.config["esp32_ble"][CONF_ID])
    esp32_ble.register_gatts_event_handler(ble, var)

    cg.add(var.set_rescan_interval(config[CONF_RESCAN_INTERVAL]))
    cg.add(var.set_ef_model(config[CONF_EF_MODEL]))
    cg.add(var.set_ef_fw(config[CONF_EF_FW]))
    cg.add(var.set_ef_ver(config[CONF_EF_VER]))
    cg.add(var.set_ef_app(config[CONF_EF_APP]))

    if config[CONF_IDENTITY_PATCH_SCRIPT] and "ef_pro3em_meter" not in CORE.config:
        code = render_identity_patch(IDENTITY_PATCH_JS.read_text(encoding="utf-8"), config)
        cg.add_define("USE_EF_IDENTITY_PATCH")
        cg.add(var.set_identity_patch_script(cg.RawExpression(cpp_string_escape(code))))

    cg.add(var.set_lan_mode(config[CONF_LAN_MODE]))
    cg.add(var.set_rpc_port(config[CONF_RPC_PORT]))
    if "ef_pro3em_meter" not in CORE.config:
        # Forward mode only; the virtual meter sets it itself (PLAN_B5). Same generated
        # call as before (set_notify_interval(1000) by default): forward stays identical.
        cg.add(
            var.set_notify_interval(
                config.get(CONF_NOTIFY_INTERVAL, cv.positive_time_period_milliseconds("1s"))
            )
        )
    cg.add(var.set_ble_mode(config[CONF_BLE_MODE]))
    cg.add(var.set_ble_timeout(config[CONF_BLE_TIMEOUT]))
    if config[CONF_BLE_ONBOARDING_AUTO_OFF]:
        cg.add(var.set_ble_onboarding_timeout(config[CONF_BLE_ONBOARDING_TIMEOUT]))
    else:
        cg.add(var.disable_ble_onboarding_auto_off())
    web = CORE.config.get("web_server")
    cg.add(var.set_web_port(web.get(CONF_PORT, 80) if web is not None else 0))
    if config[CONF_LAN_MODE] == "proxy":
        # Registered only for proxy: direct builds stay identical to the pre-LAN firmware.
        include_builtin_idf_component("esp_http_server")
        add_idf_sdkconfig_option("CONFIG_HTTPD_WS_SUPPORT", True)
        # ws_post_handshake_cb: registers WebSocket sessions right after the handshake.
        add_idf_sdkconfig_option("CONFIG_HTTPD_WS_POST_HANDSHAKE_CB_SUPPORT", True)
        cg.add_define("USE_EF_LAN_RPC")
