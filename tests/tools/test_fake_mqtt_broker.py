#!/usr/bin/env python3
"""Self-test of tests/tools/fake_mqtt_broker.py (PLAN_B4 V1d).

Uses paho-mqtt from the ESPHome virtualenv (an ESPHome dependency, no extra
install): .venv/bin/python tests/tools/test_fake_mqtt_broker.py
Starts the broker as a subprocess (plain TCP and TLS with a throw-away
self-signed cert from `openssl`), connects like the ESP link (will, birth,
subscribe <prefix>/rpc, QoS 1 publish), checks injected RPC delivery, the
password redaction (CONNECT password, plain and nested/escaped "pass" values: only
the length is logged) and the will on an abrupt close. A raw-socket case covers
--refuse-rc (CONNACK rc, no will), --drop-after (drop event, then the will),
PINGREQ, a >= 16 KB client publish (3-byte remaining length, checked by the logged
len) and malformed input (5-byte remaining length, non-UTF-8 client id -> an
"error" line). Direct probes of redact_text() cover the regex fallback (unterminated
and once/twice-escaped pass values in non-JSON text). Prints ALL TESTS PASSED.
"""
import json
import os
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time

import paho.mqtt.client as mqtt

HERE = os.path.dirname(os.path.abspath(__file__))
BROKER = os.path.join(HERE, "fake_mqtt_broker.py")
PREFIX = "/shelly/thing/property/post/SM3ATEST"


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def wait_port(port, timeout=5.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            socket.create_connection(("127.0.0.1", port), 0.2).close()
            return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError("broker did not start")


def run_case(tmp, tls):
    port = free_port()
    log = os.path.join(tmp, "log_%s.jsonl" % ("tls" if tls else "tcp"))
    steps = os.path.join(tmp, "steps.jsonl")
    with open(steps, "w") as f:
        f.write(json.dumps({"after": 0.2, "method": "Script.List", "params": {"id": 1}}) + "\n")
        f.write(json.dumps({"after": 0.4, "method": "Script.PutCode",
                            "params": {"id": 1, "code": "MQTT.publish(\"/shelly/thing/property/{CID}/post\")"}}) + "\n")
    cmd = [sys.executable, BROKER, "--listen", "127.0.0.1:%d" % port, "--out", log, "--inject", steps]
    if tls:
        crt, key = os.path.join(tmp, "b.crt"), os.path.join(tmp, "b.key")
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", key, "-out", crt,
                        "-days", "2", "-subj", "/CN=fake-broker"], check=True, capture_output=True)
        cmd += ["--cert", crt, "--key", key]
    proc = subprocess.Popen(cmd)
    got, subacked = [], threading.Event()
    try:
        wait_port(port)
        c = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id="SM3ATEST", protocol=mqtt.MQTTv311,
                        clean_session=True)
        c.username_pw_set("device-test", "S3cretXYZ")
        c.will_set(PREFIX + "/online", "false", 0, True)
        if tls:
            c.tls_set(cert_reqs=ssl.CERT_NONE)
            c.tls_insecure_set(True)
        c.on_subscribe = lambda cl, ud, mid, rcs, props: subacked.set()
        c.on_message = lambda cl, ud, msg: got.append((msg.topic, msg.payload.decode()))
        c.connect("127.0.0.1", port, 60)
        c.loop_start()
        c.subscribe(PREFIX + "/rpc", 1)
        assert subacked.wait(3), "no SUBACK"
        info = c.publish(PREFIX + "/online", "true", 1, True)
        info.wait_for_publish(3)
        assert info.is_published(), "no PUBACK"
        c.publish(PREFIX + "/events/rpc", '{"x":1,"pass":"S3cretXYZ"}', 1).wait_for_publish(3)
        # nested: a JSON string that is itself JSON, two levels deep, and a numeric pass
        nested = json.dumps({"params": {"cfg": json.dumps({"pass": "Nested123",
                                                           "inner": json.dumps({"Password": "Deep4567"})}),
                                        "config": {"pass": 98765432}}})
        c.publish(PREFIX + "/events/rpc", nested, 1).wait_for_publish(3)
        time.sleep(1.0)
        # abrupt close -> will
        c.loop_stop()
        c.socket().close()
        time.sleep(0.5)
    finally:
        proc.terminate()
        proc.wait(5)
    recs = [json.loads(l) for l in open(log)]
    text = open(log).read()
    for secret in ("S3cretXYZ", "Nested123", "Deep4567", "98765432"):
        assert secret not in text, "secret %s leaked into the log" % secret
    assert "sha256" not in text, "a fingerprint was logged (length only)"
    pubs = [r for r in recs if r.get("type") == "PUBLISH" and r["dir"] == "client->broker"]
    assert any('"pass":"<redacted 9 bytes>"' in r["payload"] for r in pubs), pubs
    assert any(r"\"pass\":\"<redacted 9 bytes>\"" in r["payload"] for r in pubs), pubs
    con = [r for r in recs if r.get("type") == "CONNECT"][0]
    assert con["client_id"] == "SM3ATEST" and con["keepalive"] == 60 and con["clean_session"]
    assert con["will_topic"] == PREFIX + "/online" and con["will_payload"] == "false" and con["will_retain"]
    assert con["password"] == "<redacted 9 bytes>"
    sub = [r for r in recs if r.get("type") == "SUBSCRIBE"][0]
    assert sub["granted"] == [1]
    assert any(r.get("event") == "will" for r in recs), "no will on abrupt close"
    assert len(got) == 2, got
    f0 = json.loads(got[0][1])
    assert got[0][0] == PREFIX + "/rpc" and f0["method"] == "Script.List"
    assert f0["src"] == "/shelly/SM3ATEST/thing/property/set_reply" and isinstance(f0["id"], int)
    assert "/shelly/thing/property/SM3ATEST/post" in json.loads(got[1][1])["params"]["code"]


def enc_str(b):
    return len(b).to_bytes(2, "big") + b


def mqtt_packet(first, body):
    out, n = bytearray([first]), len(body)
    while True:
        d, n = n % 128, n // 128
        out.append(d | (0x80 if n else 0))
        if not n:
            return bytes(out) + body


def raw_connect(port, cid=b"SM3ARAW"):
    """CONNECT 3.1.1, clean session, will <prefix>/online "false" QoS0 retain, user + password."""
    s = socket.create_connection(("127.0.0.1", port), 3)
    s.settimeout(3)
    flags = 0x80 | 0x40 | 0x20 | 0x04 | 0x02
    body = (enc_str(b"MQTT") + bytes([4, flags]) + (60).to_bytes(2, "big") + enc_str(cid)
             + enc_str((PREFIX + "/online").encode()) + enc_str(b"false") + enc_str(b"u") + enc_str(b"S3cretXYZ"))
    s.sendall(mqtt_packet(0x10, body))
    return s


def recv_exact(s, n):
    b = b""
    while len(b) < n:
        chunk = s.recv(n - len(b))
        if not chunk:
            raise EOFError("closed after %d bytes" % len(b))
        b += chunk
    return b


def run_broker(tmp, name, *extra):
    port = free_port()
    log = os.path.join(tmp, "log_%s.jsonl" % name)
    proc = subprocess.Popen([sys.executable, BROKER, "--listen", "127.0.0.1:%d" % port, "--out", log, *extra])
    wait_port(port)
    return proc, port, log


def read_log(proc, log):
    proc.terminate()
    proc.wait(5)
    text = open(log).read()
    assert "S3cretXYZ" not in text, "secret leaked into the log"
    return [json.loads(l) for l in text.splitlines()]


def by_conn(recs):
    """Records per connection, without conn 1 (the wait_port() probe)."""
    out = {}
    for r in recs:
        if r.get("conn", 1) != 1:
            out.setdefault(r["conn"], []).append(r)
    return out


def run_refuse(tmp):
    proc, port, log = run_broker(tmp, "refuse", "--refuse-rc", "5")
    try:
        s = raw_connect(port)
        assert recv_exact(s, 4) == bytes([0x20, 2, 0, 5]), "no CONNACK rc 5"
        assert s.recv(1) == b"", "broker kept a refused connection open"
        s.close()
        time.sleep(0.3)
    finally:
        recs = read_log(proc, log)
    conns = by_conn(recs)
    assert len(conns) == 1, conns
    c = list(conns.values())[0]
    assert [r for r in c if r.get("type") == "CONNACK"][0]["return_code"] == 5
    assert not any(r.get("event") == "will" for r in c), "will logged for a refused CONNECT"
    assert c[-1].get("event") == "close"


def run_drop(tmp):
    proc, port, log = run_broker(tmp, "drop", "--drop-after", "1.5")
    try:
        # malformed input first: 5 remaining-length bytes, then a non-UTF-8 client id
        s = socket.create_connection(("127.0.0.1", port), 3)
        s.sendall(bytes([0x10, 0x80, 0x80, 0x80, 0x80, 0x01]))
        s.settimeout(3)
        assert s.recv(1) == b""
        s.close()
        s = raw_connect(port, cid=b"\xff\xfe")
        assert s.recv(1) == b""
        s.close()
        # accepted connection: PINGREQ, a 20000-byte QoS 1 publish, then the broker drops it
        s = raw_connect(port)
        assert recv_exact(s, 4) == bytes([0x20, 2, 0, 0]), "no CONNACK rc 0"
        s.sendall(bytes([0xC0, 0]))
        assert recv_exact(s, 2) == bytes([0xD0, 0]), "no PINGRESP"
        payload = b"x" * 20000
        s.sendall(mqtt_packet(0x32, enc_str((PREFIX + "/events/rpc").encode()) + (7).to_bytes(2, "big") + payload))
        assert recv_exact(s, 4) == bytes([0x40, 2, 0, 7]), "no PUBACK"
        assert s.recv(1) == b"", "not dropped"
        s.close()
        time.sleep(0.3)
    finally:
        recs = read_log(proc, log)
    conns = by_conn(recs)
    assert len(conns) == 3, conns
    bad_len, bad_cid, ok = (conns[k] for k in sorted(conns))
    for c, err in ((bad_len, "ValueError"), (bad_cid, "UnicodeDecodeError")):
        assert any(r.get("event") == "error" and r.get("error") == err for r in c), c
        assert c[-1].get("event") == "close"
    assert any(r.get("type") == "PINGREQ" for r in ok)
    pub = [r for r in ok if r.get("type") == "PUBLISH"]
    assert len(pub) == 1 and pub[0]["len"] == 20000 and pub[0]["qos"] == 1, pub
    ev = [r.get("event") for r in ok if r.get("event")]
    assert "drop" in ev and "will" in ev and ev.index("drop") < ev.index("will"), ev
    will = [r for r in ok if r.get("event") == "will"][0]
    assert will["topic"] == PREFIX + "/online" and will["payload"] == "false" and will["retain"]


def run_redact_probes():
    """Regex fallback of redact_text() on payloads that do not parse as JSON: an
    unterminated pass value (plain and escaped) is redacted to the end of the text, and
    the once- and twice-escaped forms (JSON string inside JSON inside JSON) are matched."""
    sys.path.insert(0, HERE)
    import fake_mqtt_broker as broker
    lvl1 = json.dumps(json.dumps({"pass": "Lvl1ab\"c"}))[1:-1]
    lvl2 = json.dumps(json.dumps(json.dumps({"pass": "Lvl2xyz"})))[1:-1]
    probes = [
        ('{"pass":"Trunc999', "Trunc999", '{"pass":"<redacted 8 bytes>"'),
        ('junk \\"pass\\":\\"EscTrunc', "EscTrunc", None),
        ('junk \\\\\\"pass\\\\\\":\\\\\\"DblTrunc', "DblTrunc", None),
        ("junk " + lvl1 + " tail", "Lvl1ab", "<redacted 8 bytes>"),
        ("junk " + lvl2 + " tail", "Lvl2xyz", "<redacted 7 bytes>"),
    ]
    for text, secret, expect in probes:
        out = broker.redact_text(text)
        assert secret not in out, "secret leaked: %r -> %r" % (text, out)
        assert expect is None or expect in out, (text, out)
    assert broker.redact_text('{"pass":null}') == '{"pass":null}'


def main():
    run_redact_probes()
    with tempfile.TemporaryDirectory() as tmp:
        run_case(tmp, tls=False)
        run_case(tmp, tls=True)
        run_refuse(tmp)
        run_drop(tmp)
    print("ALL TESTS PASSED")


if __name__ == "__main__":
    main()
