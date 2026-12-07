#!/usr/bin/env python3
"""Fake Shelly 3EM Gen1 for PLAN_B2 tests (Python stdlib only, no pip).

Serves GET /status on eight consecutive ports, one behaviour each:
  base+0  ok         HTTP/1.0, Content-Length, 3 valid emeters
  base+1  auth       HTTP Basic auth required (--auth user:pass); 401 otherwise
  base+2  chunked    HTTP/1.1 + Transfer-Encoding: chunked (ignores the HTTP/1.0 request)
  base+3  hang       reads the request, never answers (client timeout path)
  base+4  invalid    phase b reports "is_valid": false
  base+5  big        40 KB body (client size cap path)
  base+6  keepalive  HTTP/1.1 + Content-Length, then keeps the socket open
                     (ignores "Connection: close"; client must stop on its own)
  base+7  keepchunk  HTTP/1.1 chunked, then keeps the socket open

Usage:
  python3 -I tests/fake_gen1/fake_gen1.py [--bind 127.0.0.1] [--base-port 18080]
         [--auth admin:s3cret] [--status-file FILE]
--bind 0.0.0.0 makes it reachable from the ESP. --status-file serves a captured
/status body on the ok and auth ports instead of the built-in one.
Requests are logged without the Authorization value.
"""
import argparse
import base64
import http.server
import json
import threading
import time

STATUS = {
    "wifi_sta": {"connected": True, "ssid": "Castle", "ip": "192.168.2.65", "rssi": -54},
    "cloud": {"enabled": False, "connected": False},
    "mqtt": {"connected": False},
    "time": "17:42",
    "unixtime": 1733580000,
    "serial": 1,
    "has_update": False,
    "mac": "98F4ABB929CC",
    "relays": [{"ison": False, "has_timer": False, "timer_started": 0, "timer_duration": 0,
                "timer_remaining": 0, "overpower": False, "is_valid": True, "source": "http"}],
    "emeters": [
        {"power": 523.45, "pf": 0.98, "current": 2.31, "voltage": 231.12, "is_valid": True,
         "total": 123456.7, "total_returned": 2345.6},
        {"power": -210.10, "pf": -0.75, "current": 1.21, "voltage": 229.80, "is_valid": True,
         "total": 98765.4, "total_returned": 34567.8},
        {"power": 0, "pf": 0, "current": 0, "voltage": 230.50, "is_valid": True,
         "total": 0, "total_returned": 0},
    ],
    "total_power": 313.35,
    "fs_mounted": True,
    "uptime": 39,
}


def make_handler(mode, body, auth):
    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1" if mode in ("chunked", "keepalive", "keepchunk") else "HTTP/1.0"

        def log_message(self, fmt, *args):
            has_auth = "yes" if self.headers.get("Authorization") else "no"
            print(f"[{mode}:{self.server.server_port}] {self.requestline} auth-header={has_auth}", flush=True)

        def _send(self, code, payload, ctype="application/json", conn="close"):
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(payload)))
            self.send_header("Connection", conn)
            self.end_headers()
            self.wfile.write(payload)

        def do_GET(self):
            if self.path.split("?")[0] != "/status":
                self._send(404, b"Not Found", "text/plain")
                return
            if mode == "hang":
                time.sleep(30)
                return
            if mode == "auth":
                expected = "Basic " + base64.b64encode(auth.encode()).decode()
                if self.headers.get("Authorization") != expected:
                    self.send_response(401)
                    self.send_header("WWW-Authenticate", 'Basic realm="shelly"')
                    self.send_header("Content-Type", "text/plain")
                    self.send_header("Content-Length", "3")
                    self.send_header("Connection", "close")
                    self.end_headers()
                    self.wfile.write(b"401")
                    return
            payload = body
            if mode == "invalid":
                doc = json.loads(body)
                doc["emeters"][1]["is_valid"] = False
                payload = json.dumps(doc).encode()
            elif mode == "big":
                doc = json.loads(body)
                doc["padding"] = "x" * 40000
                payload = json.dumps(doc).encode()
            keep = mode in ("keepalive", "keepchunk")
            conn = "keep-alive" if keep else "close"
            if mode in ("chunked", "keepchunk"):
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Transfer-Encoding", "chunked")
                self.send_header("Connection", conn)
                self.end_headers()
                for i in range(0, len(payload), 100):
                    part = payload[i:i + 100]
                    self.wfile.write(b"%x\r\n%s\r\n" % (len(part), part))
                self.wfile.write(b"0\r\n\r\n")
            else:
                self._send(200, payload, conn=conn)
            if keep:
                self.wfile.flush()
                time.sleep(30)  # hold the socket open: the client must stop on its own
            self.close_connection = True

    return Handler


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bind", default="127.0.0.1")
    ap.add_argument("--base-port", type=int, default=18080)
    ap.add_argument("--auth", default="admin:s3cret", help="user:pass expected on base+1")
    ap.add_argument("--status-file", help="serve this /status body instead of the built-in one")
    a = ap.parse_args()
    if a.status_file:
        with open(a.status_file, "rb") as f:
            body = f.read()
        json.loads(body)  # fail early on a broken capture
    else:
        body = json.dumps(STATUS).encode()
    servers = []
    for off, mode in enumerate(["ok", "auth", "chunked", "hang", "invalid", "big", "keepalive", "keepchunk"]):
        srv = http.server.ThreadingHTTPServer((a.bind, a.base_port + off), make_handler(mode, body, a.auth))
        srv.daemon_threads = True
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        servers.append(srv)
        print(f"{mode:8s} http://{a.bind}:{a.base_port + off}/status", flush=True)
    print("READY", flush=True)
    try:
        while True:
            time.sleep(3600)
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
