#!/usr/bin/env python3
"""Self-test of tests/tools/fake_mqtt_broker.py (PLAN_B4 V1d).

Uses paho-mqtt from the ESPHome virtualenv (an ESPHome dependency, no extra
install): .venv/bin/python tests/tools/test_fake_mqtt_broker.py
Starts the broker as a subprocess (plain TCP and TLS with a throw-away
self-signed cert from `openssl`), connects like the ESP link (will, birth,
subscribe <prefix>/rpc, QoS 1 publish), checks injected RPC delivery, the
password redaction and the will on an abrupt close. Prints ALL TESTS PASSED.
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
    assert "S3cretXYZ" not in text, "secret leaked into the log"
    con = [r for r in recs if r.get("type") == "CONNECT"][0]
    assert con["client_id"] == "SM3ATEST" and con["keepalive"] == 60 and con["clean_session"]
    assert con["will_topic"] == PREFIX + "/online" and con["will_payload"] == "false" and con["will_retain"]
    assert con["password"].startswith("<redacted 9 bytes")
    sub = [r for r in recs if r.get("type") == "SUBSCRIBE"][0]
    assert sub["granted"] == [1]
    assert any(r.get("event") == "will" for r in recs), "no will on abrupt close"
    assert len(got) == 2, got
    f0 = json.loads(got[0][1])
    assert got[0][0] == PREFIX + "/rpc" and f0["method"] == "Script.List"
    assert f0["src"] == "/shelly/SM3ATEST/thing/property/set_reply" and isinstance(f0["id"], int)
    assert "/shelly/thing/property/SM3ATEST/post" in json.loads(got[1][1])["params"]["code"]


def main():
    with tempfile.TemporaryDirectory() as tmp:
        run_case(tmp, tls=False)
        run_case(tmp, tls=True)
    print("ALL TESTS PASSED")


if __name__ == "__main__":
    main()
