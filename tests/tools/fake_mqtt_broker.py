#!/usr/bin/env python3
"""Minimal MQTT 3.1.1 test broker for the ESP MQTT client (PLAN_B4). Stdlib only.

Plays the EcoFlow cloud broker locally: accepts one or more clients (plain TCP,
or TLS with --cert/--key), grants every subscription with QoS <= 1, PUBACKs
QoS 1 publishes, answers PINGREQ, routes publishes to exact-topic subscribers,
logs every packet as one JSON line, and can inject cloud RPC requests
(--inject) on the client's "<prefix>/rpc" subscription, drop connections
(--drop-after) or refuse CONNECT (--refuse-rc). The CONNECT password and any
"pass" JSON value are never logged in cleartext (length + sha256 prefix).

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
import hashlib
import json
import re
import ssl
import sys

PASS_RE = re.compile(r'("pass"\s*:\s*)"(?:[^"\\]|\\.)*"')


def now_ts():
    return datetime.datetime.now().astimezone().isoformat(timespec="milliseconds")


def redact(b):
    return "<redacted %d bytes sha256:%s>" % (len(b), hashlib.sha256(b).hexdigest()[:8])


def redact_text(t):
    return PASS_RE.sub(lambda m: m.group(1) + '"' + redact(m.group(0).encode()) + '"', t)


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
        while True:
            d = (await r.readexactly(1))[0]
            n += (d & 0x7F) * mult
            if not d & 0x80:
                break
            mult *= 128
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
                             username=user, password=redact(pw) if pw is not None else None)
                    rc = self.args.refuse_rc
                    w.write(packet(0x20, bytes([0, rc])))
                    self.log(conn=conn, dir="broker->client", type="CONNACK", return_code=rc)
                    if rc:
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
        except (asyncio.IncompleteReadError, ConnectionError, ssl.SSLError) as e:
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
