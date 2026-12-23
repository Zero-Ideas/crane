"""Checks a meeting point against the rules Crane relies on. Runs against the local stand-in in the test suite,
or against the deployed Worker:   python tests/mailbox_protocol.py https://crane-rendezvous.<account>.workers.dev
"""
import base64
import json
import os
import socket
import ssl
import sys
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path
from urllib.parse import urlparse

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mailbox_server import ws_accept, ws_read  # noqa: E402


def call(method, url, body=None):
    req = urllib.request.Request(url, data=body, method=method, headers={"Content-Type": "application/octet-stream",
                                                                         "User-Agent": "Crane-test/1"})
    try:
        with urllib.request.urlopen(req, timeout=40) as r:
            return r.status, r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()


class Waiting:
    """A WebSocket waiting at a door."""

    def __init__(self, url):
        u = urlparse(url)
        s = socket.create_connection((u.hostname, u.port or (443 if u.scheme == "https" else 80)), timeout=30)
        self.s = ssl.create_default_context().wrap_socket(s, server_hostname=u.hostname) if u.scheme == "https" else s
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall((f"GET {u.path} HTTP/1.1\r\nHost: {u.netloc}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                        f"User-Agent: Crane-test/1\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
        self.f = self.s.makefile("rb")
        head = b""
        while not head.endswith(b"\r\n\r\n"):
            line = self.f.readline()
            assert line, head
            head += line
        assert head.startswith(b"HTTP/1.1 101") and ws_accept(key).encode() in head, head

    def read(self):
        return ws_read(self.f)

    def send(self, data):       # a client masks what it sends
        mask = os.urandom(4)
        size = bytes([0x80 | len(data)]) if len(data) < 126 else b"\xfe" + len(data).to_bytes(2, "big")
        self.s.sendall(b"\x82" + size + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

    def close(self):
        self.f.close()
        self.s.close()


def check_doors(base):
    door = f"{base}/v1/door/{os.urandom(32).hex()}"
    assert call("POST", door, b"anyone?")[0] == 404, "nobody waits there yet"
    assert call("POST", door, b"x" * 4097)[0] == 413
    assert call("GET", door)[0] == 405 and call("POST", f"{base}/v1/door/nope", b"x")[0] == 404
    host = Waiting(door)
    got = {}
    for message in b"hello", os.urandom(4096):
        visitor = threading.Thread(target=lambda: got.update(r=call("POST", door, message)))
        visitor.start()
        kind, data = host.read()
        assert kind == 2 and data[16:] == message, (kind, data[:40])
        host.send(b"0" * 16 + b"an answer to nobody")
        host.send(data[:16] + b"sealed" + message[:3000])
        visitor.join()
        assert got["r"] == (200, b"sealed" + message[:3000]), got["r"][0]
    host.close()
    until = time.time() + 15
    while call("POST", door, b"still there?")[0] != 404:
        assert time.time() < until, "a door stays open after its owner left"
        time.sleep(0.5)
    print(f"meeting point at {base}: doors OK")


def check(base):
    box = os.urandom(32).hex()
    mail = f"{base}/v1/{box}"
    assert call("GET", f"{mail}/offer")[0] == 404
    assert call("PUT", f"{mail}/offer", b"sealed-offer")[0] == 201
    assert call("PUT", f"{mail}/offer", b"someone else")[0] == 409, "slots must be write-once"
    assert call("GET", f"{mail}/offer") == (200, b"sealed-offer")
    # A waiting read returns as soon as the message arrives, not at the end of its wait.
    got = {}
    reader = threading.Thread(target=lambda: got.update(r=call("GET", f"{mail}/answer?wait=20")))
    started = time.time()
    reader.start()
    time.sleep(1.5)
    assert call("PUT", f"{mail}/answer", b"sealed-answer")[0] == 201
    reader.join()
    assert got["r"] == (200, b"sealed-answer") and time.time() - started < 10, (got, time.time() - started)
    # Limits and names.
    assert call("PUT", f"{mail}/other", b"x")[0] == 404
    assert call("PUT", f"{base}/v1/not-a-box/offer", b"x")[0] == 404
    assert call("PUT", f"{base}/v1/{os.urandom(32).hex()}/offer", b"x" * (16 * 1024 + 1))[0] == 413
    # Closing deletes the messages and turns everyone after away at once, including a reader already waiting.
    other = f"{base}/v1/{os.urandom(32).hex()}"
    assert call("PUT", f"{other}/offer", b"o")[0] == 201
    waiting = {}
    waiter = threading.Thread(target=lambda: waiting.update(r=call("GET", f"{other}/answer?wait=20")))
    waiter.start()
    time.sleep(1.5)
    assert call("DELETE", other)[0] == 204
    waiter.join()
    assert waiting["r"][0] == 410, waiting
    assert call("DELETE", mail)[0] == 204
    assert call("GET", f"{mail}/offer")[0] == 410
    assert call("PUT", f"{mail}/answer", b"late")[0] == 410
    # Rooms: entries that can be replaced, listed and removed, with limits.
    room = f"{base}/v1/room/{os.urandom(32).hex()}"
    status, body = call("GET", room)
    assert status == 200 and json.loads(body)["entries"] == {}, (status, body)
    assert call("PUT", f"{room}/ab12?ttl=60", b"first")[0] == 201
    assert call("PUT", f"{room}/ab12?ttl=60", b"second")[0] == 201, "room entries can be replaced"
    assert call("PUT", f"{room}/cd34", b"other")[0] == 201
    entries = json.loads(call("GET", room)[1])["entries"]
    assert {k: base64.b64decode(v) for k, v in entries.items()} == {"ab12": b"second", "cd34": b"other"}, entries
    assert call("DELETE", f"{room}/cd34")[0] == 204
    assert list(json.loads(call("GET", room)[1])["entries"]) == ["ab12"]
    assert call("PUT", f"{room}/ef56", b"x" * (8 * 1024 + 1))[0] == 413
    assert call("PUT", f"{room}/NOT-HEX", b"x")[0] == 404
    assert call("PUT", room, b"x")[0] in (404, 405)
    check_doors(base)
    print(f"meeting point at {base}: write-once slots, waiting reads, limits, delete and rooms OK")


if __name__ == "__main__":
    check(sys.argv[1].rstrip("/"))
