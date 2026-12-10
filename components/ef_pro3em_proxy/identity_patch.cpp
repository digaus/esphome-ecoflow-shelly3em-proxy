#include "identity_patch.h"

#include <string_view>
#include <vector>

namespace esphome::ef_pro3em_proxy {

static constexpr size_t NPOS = std::string::npos;

// Parse a bare JSON integer token (no exponent/decimal). false on anything else.
static bool parse_int(const std::string &tok, int &out) {
  if (tok.empty())
    return false;
  size_t i = 0;
  bool neg = false;
  if (tok[0] == '-') {
    neg = true;
    i = 1;
  }
  if (i >= tok.size())
    return false;
  long v = 0;
  for (; i < tok.size(); i++) {
    if (tok[i] < '0' || tok[i] > '9')
      return false;
    v = v * 10 + (tok[i] - '0');
  }
  out = static_cast<int>(neg ? -v : v);
  return true;
}

// A success envelope is any response that carries a "result" value (D6 helper).
static bool is_success(const std::string &resp) { return extract_raw_value(resp, "result").has_value(); }

// A List response is served either as the raw result object ({"scripts":[...]}, spike S5) or as a
// full envelope ({"id":N,"result":{"scripts":[...]}}). Return the body that holds "scripts".
static std::string list_body(const std::string &resp) {
  auto res = extract_raw_value(resp, "result");
  return res ? *res : resp;
}

// Split a JSON array string into its top-level {...} object members (script entries carry no nested
// arrays, so brace tracking with string-awareness is enough).
static std::vector<std::string> array_objects(const std::string &arr) {
  std::vector<std::string> out;
  bool in_str = false;
  int depth = 0;
  size_t start = 0;
  for (size_t i = 0; i < arr.size(); i++) {
    char c = arr[i];
    if (in_str) {
      if (c == '\\') {
        i++;
        continue;
      }
      if (c == '"')
        in_str = false;
      continue;
    }
    if (c == '"') {
      in_str = true;
    } else if (c == '{') {
      if (depth == 0)
        start = i;
      depth++;
    } else if (c == '}') {
      if (depth > 0 && --depth == 0)
        out.push_back(arr.substr(start, i - start + 1));
    }
  }
  return out;
}

bool mqtt_setconfig_to_ecoflow(const std::string &frame) {
  if (to_lower(extract_method(frame)) != "mqtt.setconfig")
    return false;
  auto cfg = extract_raw_value(frame, "config");
  if (!cfg || cfg->empty() || cfg->front() != '{')
    return false;
  // "enable" must not be the literal false (absent or true -> candidate).
  if (auto en = extract_raw_value(*cfg, "enable"); en && *en == "false")
    return false;
  std::string server = to_lower(extract_str_raw(*cfg, "server"));
  if (server.empty())
    return false;
  // Host part: everything before the last ':', or the whole string when there is none.
  size_t colon = server.rfind(':');
  std::string host = (colon == NPOS) ? server : server.substr(0, colon);
  static constexpr std::string_view EF_DOMAIN = "ecoflow.com";
  static constexpr std::string_view EF_SUFFIX = ".ecoflow.com";
  if (host == EF_DOMAIN)
    return true;
  return host.size() > EF_SUFFIX.size() &&
         host.compare(host.size() - EF_SUFFIX.size(), EF_SUFFIX.size(), EF_SUFFIX) == 0;
}

std::optional<ScriptEntry> find_script(const std::string &list_resp, const std::string &name) {
  const std::string body = list_body(list_resp);
  auto scripts = extract_raw_value(body, "scripts");
  if (!scripts || scripts->empty() || scripts->front() != '[')
    return std::nullopt;
  for (const std::string &obj : array_objects(*scripts)) {
    if (extract_str_raw(obj, "name") != name)
      continue;
    ScriptEntry e{};
    auto idv = extract_raw_value(obj, "id");
    if (!idv || !parse_int(*idv, e.id))
      return std::nullopt;  // entry without a usable id is malformed
    auto en = extract_raw_value(obj, "enable");
    auto run = extract_raw_value(obj, "running");
    e.enable = en && *en == "true";
    e.running = run && *run == "true";
    return e;
  }
  return std::nullopt;
}

std::string build_script_rpc(uint32_t id, const char *method, const std::string &params_json) {
  return std::string("{\"id\":") + std::to_string(id) + ",\"src\":\"ef_proxy\",\"method\":\"" + method +
         "\",\"params\":" + params_json + "}";
}

// Step 4-6: Stop, chunked PutCode, SetConfig, Start on `sid`. `id` is the running RPC counter.
static PatchResult rewrite_and_start(const std::string &code, size_t chunk, int sid, uint32_t &id,
                                     const std::function<std::string(const std::string &)> &send) {
  // Step 4: Stop (F5: success whether running or not; result ignored) then PutCode in pieces.
  send(build_script_rpc(id++, "Script.Stop", "{\"id\":" + std::to_string(sid) + "}"));
  if (chunk == 0)
    return {PatchOutcome::FAILED, sid, "put"};
  bool first = true;
  for (size_t off = 0; off < code.size(); off += chunk) {
    const std::string piece = code.substr(off, chunk);
    const std::string params = "{\"id\":" + std::to_string(sid) + ",\"code\":\"" + json_escape(piece) +
                               "\",\"append\":" + (first ? "false" : "true") + "}";
    // Reuse the CA upload's cumulative-len check (F2): result.len == bytes sent so far.
    auto len = put_user_ca_len(send(build_script_rpc(id++, "Script.PutCode", params)));
    if (!len.has_value() || *len != off + piece.size())
      return {PatchOutcome::FAILED, sid, "put"};
    first = false;
  }
  // Step 5: SetConfig enable:true.
  if (!is_success(send(build_script_rpc(
          id++, "Script.SetConfig", "{\"id\":" + std::to_string(sid) + ",\"config\":{\"enable\":true}}"))))
    return {PatchOutcome::FAILED, sid, "enable"};
  // Step 6: Start.
  if (!is_success(send(build_script_rpc(id++, "Script.Start", "{\"id\":" + std::to_string(sid) + "}"))))
    return {PatchOutcome::FAILED, sid, "start"};
  return {PatchOutcome::INSTALLED, sid, ""};
}

PatchResult install_identity_patch(const std::string &code, size_t chunk,
                                   const std::function<std::string(const std::string &)> &send) {
  uint32_t id = 1;
  const size_t nl = code.find('\n');
  const std::string header = (nl == NPOS) ? code : code.substr(0, nl);

  // Step 1: Script.List. "" or an error (no scripts array) -> FAILED "list".
  const std::string list_resp = send(build_script_rpc(id++, "Script.List", "{}"));
  if (list_resp.empty())
    return {PatchOutcome::FAILED, 0, "list"};
  {
    auto scripts = extract_raw_value(list_body(list_resp), "scripts");
    if (!scripts || scripts->empty() || scripts->front() != '[')
      return {PatchOutcome::FAILED, 0, "list"};
  }
  auto found = find_script(list_resp, IDENTITY_PATCH_NAME);

  int sid;
  if (found) {
    sid = found->id;
    // Step 2: compare the header line.
    const std::string params =
        "{\"id\":" + std::to_string(sid) + ",\"offset\":0,\"len\":" + std::to_string(header.size()) + "}";
    const std::string gc = send(build_script_rpc(id++, "Script.GetCode", params));
    if (gc.empty())
      return {PatchOutcome::FAILED, sid, "get"};  // NB6: transport failure, do not rewrite blindly
    if (auto res = extract_raw_value(gc, "result"); res && extract_str_raw(*res, "data") == header) {
      // Header matches: only make sure it is enabled and running.
      if (!found->enable &&
          !is_success(send(build_script_rpc(
              id++, "Script.SetConfig", "{\"id\":" + std::to_string(sid) + ",\"config\":{\"enable\":true}}"))))
        return {PatchOutcome::FAILED, sid, "enable"};
      if (!found->running &&
          !is_success(send(build_script_rpc(id++, "Script.Start", "{\"id\":" + std::to_string(sid) + "}"))))
        return {PatchOutcome::FAILED, sid, "start"};
      return {PatchOutcome::CURRENT, sid, ""};
    }
    // GetCode error envelope or different data -> rewrite our own idempotent watcher (safe).
  } else {
    // Step 3: Create.
    const std::string cr =
        send(build_script_rpc(id++, "Script.Create", std::string("{\"name\":\"") + IDENTITY_PATCH_NAME + "\"}"));
    auto res = extract_raw_value(cr, "result");
    auto idv = res ? extract_raw_value(*res, "id") : std::nullopt;  // NB3: result.id, not envelope id
    if (!idv || !parse_int(*idv, sid))
      return {PatchOutcome::FAILED, 0, "create"};
  }

  return rewrite_and_start(code, chunk, sid, id, send);
}

}  // namespace esphome::ef_pro3em_proxy
