#!/usr/bin/env python3
"""Minimal MQTT 3.1.1 test broker for the ESP MQTT client (PLAN_B4). Stdlib only.

Plays the EcoFlow cloud broker locally: accepts one or more clients (plain TCP,
or TLS with --cert/--key), grants every subscription with QoS <= 1, PUBACKs
QoS 1 publishes, answers PINGREQ, routes publishes to exact-topic subscribers,
logs every packet as one JSON line, and can inject cloud RPC requests
(--inject) on the client's "<prefix>/rpc" subscription, drop connections
(--drop-after) or refuse CONNECT (--refuse-rc). The CONNECT password and the
value of any JSON key containing "pass" (also nested, and inside JSON strings that
are themselves JSON) are never logged in cleartext: only their length is logged
(no hash: an unsalted hash prefix would help a dictionary attack on the log).

  fake_mqtt_broker.py --listen 0.0.0.0:8893 [--cert C --key K] --out log.jsonl
                      [--inject steps.jsonl] [--drop-after S] [--refuse-rc N]

--inject: JSON lines {"after": <s after the rpc SUBACK>, "method": "...", "params": {...}}.
"{CID}" anywhere in params is replaced by the client id. Each request is sent as
{"method":..,"src":"/shelly/<cid>/thing/property/set_reply","id":<n>,"params":..}
(QoS 0), the shape the EcoFlow cloud uses (docs/research/ecoflow_mqtt_protocol.md).
"""
import argparse
import asyncio
import datetime
import json
import re
import ssl
import sys

# Fallback patterns for payloads that do not parse as JSON (truncated, binary, ...):
# a "pass"-like key with a string or number value. PASS_RE: the plain form; a string
# value without a closing quote (truncated payload) is redacted to the end of the text.
# PASS_ESC_RE: the escaped form of a JSON string inside JSON, at any depth (\"pass\":
# \"...\" once escaped, \\\"pass\\\":\\\"...\\\" twice, ...): the key's
# backslash run (\2) is the escape level; the value ends at the next quote preceded by
# exactly that run (a deeper, longer run is part of the value) or at the end of the text.
# A value ending in a literal backslash makes the match run on to a later terminator:
# over-redaction, fail-safe. Values that are already a placeholder are left alone.
PASS_RE = re.compile(
    r'("[^"\\]*pass[^"\\]*"\s*:\s*)'
    r'("(?!<redacted \d+ bytes>")(?:[^"\\]|\\.)*"|"(?:[^"\\]|\\.)*\\?\Z|-?[0-9][0-9.eE+-]*)', re.I | re.S)
PASS_ESC_RE = re.compile(
    r'((?<!\\)(\\+)"[^"\\]*pass[^"\\]*\2"\s*:\s*\2")(?!<redacted \d+ bytes>\\+")'
    r'(.*?)((?<!\\)\2"|\Z)', re.I | re.S)


def now_ts():
    return datetime.datetime.now().astimezone().isoformat(timespec="milliseconds")


def redact(n):
    """Placeholder for a secret of n bytes: the length only, no fingerprint."""
    return "<redacted %d bytes>" % n


def _is_pass_key(k):
    return isinstance(k, str) and "pass" in k.lower()


def _redact_obj(o):
    """(redacted copy, changed). Values of pass-like keys -> placeholder (null / true /
    false stay visible: "pass cleared" remains diagnosable); strings that parse as a JSON
    object or array are redacted recursively and re-serialised."""
    if isinstance(o, dict):
        out, changed = {}, False
        for k, v in o.items():
            if _is_pass_key(k) and v is not None and not isinstance(v, bool):
                raw = v if isinstance(v, str) else json.dumps(v, separators=(",", ":"))
                out[k], changed = redact(len(raw.encode())), True
            else:
                out[k], c = _redact_obj(v)
                changed |= c
        return out, changed
    if isinstance(o, list):
        items = [_redact_obj(v) for v in o]
        return [v for v, _ in items], any(c for _, c in items)
    if isinstance(o, str) and o[:1] in ("{", "[") and "pass" in o.lower():
        try:
            inner = json.loads(o)
        except ValueError:
            return _redact_str_fallback(o)
        r, c = _redact_obj(inner)
        return (json.dumps(r, separators=(",", ":"), ensure_ascii=False), True) if c else (o, False)
    return o, False


def _esc_len(v, run):
    """Length of the decoded value of the escaped-form fallback: a key run of 2^n - 1
    backslashes is escape level n, the value is unescaped n + 1 times."""
    try:
        for _ in range((len(run) + 1).bit_length()):
            v = json.loads('"%s"' % v)
        return len(v.encode())
    except ValueError:
        return len(v.encode())


def _str_len(v):
    try:
        return len(json.loads(v).encode()) if v.startswith('"') else len(v.encode())
    except ValueError:  # unterminated (truncated) string: without its opening quote
        return len(v[1:].encode()) if v.startswith('"') else len(v.encode())


def _redact_str_fallback(t):
    t2 = PASS_ESC_RE.sub(lambda m: m.group(1) + redact(_esc_len(m.group(3), m.group(2))) + (m.group(4) or m.group(2) + '"'), t)
    t2 = PASS_RE.sub(lambda m: m.group(1) + '"' + redact(_str_len(m.group(2))) + '"', t2)
    return t2, t2 != t


def redact_text(t):
    """Payload text for the log with every pass-like value replaced by its length.
    Parsable JSON is redacted structurally (re-serialised compactly only if something
    was redacted, otherwise logged verbatim); the regexes cover the rest."""
    try:
        o = json.loads(t)
    except ValueError:
        return _redact_str_fallback(t)[0]
    r, changed = _redact_obj(o)
    if not changed:
        return _redact_str_fallback(t)[0]
    return _redact_str_fallback(json.dumps(r, separators=(",", ":"), ensure_ascii=False))[0]


def enc_str(s):
    b = s.encode()
    return len(b).to_bytes(2, "big") + b


def enc_len(n):
    out = bytearray()
    while True:
        d, n = n % 128, n // 128
        out.append(d | (0x80 if n else 0))
        if not n:
            return bytes(out)


def packet(first, body):
    return bytes([first]) + enc_len(len(body)) + body


class Broker:
    def __init__(self, args):
        self.args = args
        self.out = open(args.out, "a", buffering=1) if args.out else sys.stdout
        self.subs = {}  # topic -> set of writers
        self.seq = 0
        self.rpc_id = 2421652170000000000
        self.steps = []
        if args.inject:
            with open(args.inject) as f:
                self.steps = [json.loads(l) for l in f if l.strip()]

    def log(self, **kw):
        self.out.write(json.dumps({"ts": now_ts(), **kw}) + "\n")

    async def read_packet(self, r):
        first = (await r.readexactly(1))[0]
        mult, n = 1, 0
        for k in range(4):  # MQTT 3.1.1 2.2.3: at most 4 remaining-length bytes
            d = (await r.readexactly(1))[0]
            n += (d & 0x7F) * mult
            if not d & 0x80:
                break
            mult *= 128
        else:
            raise ValueError("malformed remaining length")
        return first, await r.readexactly(n) if n else b""

    def send_publish(self, w, topic, payload, conn):
        w.write(packet(0x30, enc_str(topic) + payload.encode()))
        self.log(conn=conn, dir="broker->client", type="PUBLISH", qos=0, topic=topic, payload=redact_text(payload))

    async def inject(self, w, conn, cid, rpc_topic):
        t0 = asyncio.get_running_loop().time()
        for st in self.steps:
            await asyncio.sleep(max(0.0, t0 + float(st.get("after", 0)) - asyncio.get_running_loop().time()))
            self.rpc_id += 1
            params = json.loads(json.dumps(st.get("params", {})).replace("{CID}", cid))
            frame = json.dumps({"method": st["method"], "src": "/shelly/%s/thing/property/set_reply" % cid,
                                "id": self.rpc_id, "params": params}, separators=(",", ":"))
            self.send_publish(w, rpc_topic, frame, conn)
            await w.drain()

    async def handle(self, r, w):
        self.seq += 1
        conn = self.seq
        peer = w.get_extra_info("peername")
        self.log(conn=conn, event="accept", peer="%s:%s" % peer[:2])
        cid, will, clean, tasks, my_topics = "", None, False, [], set()
        try:
            while True:
                first, body = await self.read_packet(r)
                ptype = first >> 4
                if ptype == 1:  # CONNECT
                    i = 2 + int.from_bytes(body[0:2], "big")
                    level, flags = body[i], body[i + 1]
                    keepalive = int.from_bytes(body[i + 2:i + 4], "big")
                    i += 4

                    def take():
                        nonlocal i
                        n = int.from_bytes(body[i:i + 2], "big")
                        v = body[i + 2:i + 2 + n]
                        i += 2 + n
                        return v
                    cid = take().decode()
                    if flags & 0x04:
                        will = (take().decode(), take().decode(), (flags >> 3) & 3, bool(flags & 0x20))
                    user = take().decode() if flags & 0x80 else None
                    pw = take() if flags & 0x40 else None
                    self.log(conn=conn, dir="client->broker", type="CONNECT", level=level,
                             clean_session=bool(flags & 0x02), keepalive=keepalive, client_id=cid,
                             will_topic=will[0] if will else None, will_payload=will[1] if will else None,
                             will_qos=will[2] if will else None, will_retain=will[3] if will else None,
                             username=user, password=redact(len(pw)) if pw is not None else None)
                    rc = self.args.refuse_rc
                    w.write(packet(0x20, bytes([0, rc])))
                    self.log(conn=conn, dir="broker->client", type="CONNACK", return_code=rc)
                    if rc:
                        will = None  # refused: no session, so no will (MQTT 3.1.1 3.1.2.5)
                        await w.drain()
                        break
                    if self.args.drop_after:
                        tasks.append(asyncio.create_task(self.drop_later(w, conn)))
                elif ptype == 3:  # PUBLISH
                    qos, retain = (first >> 1) & 3, bool(first & 1)
                    n = int.from_bytes(body[0:2], "big")
                    topic = body[2:2 + n].decode()
                    i = 2 + n
                    pid = None
                    if qos:
                        pid = int.from_bytes(body[i:i + 2], "big")
                        i += 2
                    payload = body[i:].decode("utf-8", "replace")
                    self.log(conn=conn, dir="client->broker", type="PUBLISH", qos=qos, retain=retain, topic=topic,
                             len=len(body) - i, payload=redact_text(payload))
                    if qos == 1:
                        w.write(packet(0x40, pid.to_bytes(2, "big")))
                    for ow in list(self.subs.get(topic, ())):
                        if ow is not w:
                            self.send_publish(ow, topic, payload, conn)
                elif ptype == 8:  # SUBSCRIBE
                    pid = body[0:2]
                    i, codes, topics = 2, [], []
                    while i < len(body):
                        n = int.from_bytes(body[i:i + 2], "big")
                        t = body[i + 2:i + 2 + n].decode()
                        codes.append(min(body[i + 2 + n], 1))
                        topics.append(t)
                        i += 3 + n
                        self.subs.setdefault(t, set()).add(w)
                        my_topics.add(t)
                    w.write(packet(0x90, pid + bytes(codes)))
                    self.log(conn=conn, dir="client->broker", type="SUBSCRIBE", topics=topics, granted=codes)
                    for t in topics:
                        if t.endswith("/rpc") and self.steps:
                            tasks.append(asyncio.create_task(self.inject(w, conn, cid, t)))
                elif ptype == 12:  # PINGREQ
                    w.write(packet(0xD0, b""))
                    self.log(conn=conn, dir="client->broker", type="PINGREQ")
                elif ptype == 14:  # DISCONNECT
                    clean = True
                    self.log(conn=conn, dir="client->broker", type="DISCONNECT")
                    break
                else:
                    self.log(conn=conn, dir="client->broker", type="TYPE%d" % ptype, len=len(body))
                await w.drain()
        except (asyncio.IncompleteReadError, ConnectionError, ssl.SSLError, UnicodeDecodeError, IndexError,
                ValueError) as e:
            self.log(conn=conn, event="error", error=type(e).__name__)
        finally:
            for t in tasks:
                t.cancel()
            for t in my_topics:
                self.subs.get(t, set()).discard(w)
            if will and not clean:
                self.log(conn=conn, event="will", topic=will[0], payload=will[1], retain=will[3])
            self.log(conn=conn, event="close", clean=clean)
            w.close()

    async def drop_later(self, w, conn):
        await asyncio.sleep(self.args.drop_after)
        self.log(conn=conn, event="drop")
        w.transport.abort()

    async def run(self):
        host, port = self.args.listen.rsplit(":", 1)
        ctx = None
        if self.args.cert:
            ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            ctx.load_cert_chain(self.args.cert, self.args.key)
        srv = await asyncio.start_server(self.handle, host, int(port), ssl=ctx)
        self.log(event="listen", listen=self.args.listen, tls=bool(ctx))
        async with srv:
            await srv.serve_forever()


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--listen", required=True)
    ap.add_argument("--cert")
    ap.add_argument("--key")
    ap.add_argument("--out")
    ap.add_argument("--inject")
    ap.add_argument("--drop-after", type=float, default=0)
    ap.add_argument("--refuse-rc", type=int, default=0)
    args = ap.parse_args(argv)
    if bool(args.cert) != bool(args.key):
        ap.error("--cert and --key go together")
    try:
        asyncio.run(Broker(args).run())
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
