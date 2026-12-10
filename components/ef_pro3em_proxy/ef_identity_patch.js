// Installed by the ESPHome ef_pro3em_proxy component (identity_patch_script), or by hand.
// Rewrites deviceInfo in the EcoFlow cloud's heartbeat script, so the cloud sees the
// EcoFlow identity the ESP advertised during onboarding instead of shelly*-<mac>.
// id = "ecoflowpro3em-" + lower-case MAC (same rule as the ESP); the constants below
// are the component's ef_model / ef_fw / ef_ver / ef_app.
let EF_MODEL = "EFPEM-003CEBEU120";
let EF_FW_ID = "20261113-111618/2.2.1-gffa2ea1";
let EF_VER = "2.2.1";
let EF_APP = "Pro3EMEF";

let NEEDLE = "let device_info = Shelly.getDeviceInfo();";
let MARK = "/*ef-patched:3*/";
let SELF = Shelly.getCurrentScriptId();
let busy = false;

let PATCH = NEEDLE + " " + MARK +
  ' device_info.id = "ecoflowpro3em-" + device_info.mac.toLowerCase();' +
  ' device_info.slot = 1;' +
  ' device_info.model = "' + EF_MODEL + '";' +
  ' device_info.fw_id = "' + EF_FW_ID + '";' +
  ' device_info.ver = "' + EF_VER + '";' +
  ' device_info.app = "' + EF_APP + '";';

function patch(id) {
  if (busy) return;
  busy = true;
  Shelly.call("Script.GetCode", { id: id }, function (r, err, msg) {
    if (err !== 0 || !r || r.left > 0) {
      print("ef-patch: GetCode", id, err, msg);
      busy = false;
      return;
    }
    let code = r.data;
    // Only the EcoFlow heartbeat script.
    if (code.indexOf("/shelly/thing/property/") < 0) {
      busy = false;
      return;
    }
    let i = code.indexOf(NEEDLE);
    if (i < 0) {
      print("ef-patch: script", id, "has no getDeviceInfo line, left alone");
      busy = false;
      return;
    }
    // Replace the whole device_info line: covers the original and older patches.
    let nl = code.indexOf("\n", i);
    if (nl < 0) nl = code.length;
    if (code.slice(i, nl) === PATCH) {
      busy = false;
      return;
    }
    let out = code.slice(0, i) + PATCH + code.slice(nl);
    Shelly.call("Script.Stop", { id: id }, function () {
      Shelly.call("Script.PutCode", { id: id, code: out }, function (r2, e2, m2) {
        if (e2 !== 0) {
          print("ef-patch: PutCode", id, e2, m2);
          busy = false;
          return;
        }
        Shelly.call("Script.Start", { id: id }, function (r3, e3, m3) {
          print("ef-patch: script", id, "patched, start:", e3, m3);
          busy = false;
        });
      });
    });
  });
}

// The cloud (re)installs its script as List -> Stop -> PutCode -> Start.
Shelly.addStatusHandler(function (ev) {
  if (ev.component.indexOf("script:") !== 0 || ev.id === SELF) return;
  if (ev.delta && ev.delta.running === true) patch(ev.id);
});

// Script already running when this one starts (boot, manual start).
Shelly.call("Script.List", {}, function (r, err) {
  if (err !== 0 || !r || !r.scripts) return;  // NB4a: tolerate a transient List failure (handler still armed)
  for (let i = 0; i < r.scripts.length; i++) {
    let s = r.scripts[i];
    if (s.id !== SELF && s.running) patch(s.id);
  }
});
