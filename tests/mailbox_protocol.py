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
import ed25519  # noqa: E402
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
        self.s.sendall((f"GET {u.path}{'?' + u.query if u.query else ''} HTTP/1.1\r\nHost: {u.netloc}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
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

    def line(self, kind="m"):
        """The next message of one kind."""
        while True:
            op, data = self.read()
            assert op == 1, (op, data)
            m = json.loads(data) if data != b"pong" else {"t": "pong"}
            if m["t"] == kind:
                return m

    def send(self, data, kind=2):       # a client masks what it sends
        mask = os.urandom(4)
        size = bytes([0x80 | len(data)]) if len(data) < 126 else b"\xfe" + len(data).to_bytes(2, "big")
        self.s.sendall(bytes([0x80 | kind]) + size + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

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

    # Several wait at one door. The newest copy is asked first, a silent one is passed over, and a visitor can ask for others.
    names = {who: os.urandom(8).hex() for who in ("old", "new", "mute")}
    old, new = (Waiting(f"{door}?me={names[w]}&at={at}") for w, at in (("old", 3), ("new", 7)))

    def ask(host, query=""):
        visitor = threading.Thread(target=lambda: got.update(r=call("POST", door + query, b"who?")))
        visitor.start()
        _, data = host.read()
        host.send(data[:16] + b"me")
        visitor.join()
        assert got["r"] == (200, b"me"), got["r"]

    ask(new)
    ask(old, "?not=" + names["new"])
    assert call("POST", f"{door}?not={names['new']},{names['old']}", b"anyone else?")[0] == 404
    again = Waiting(f"{door}?me={names['new']}&at=7")       # reconnected: the older connection is not asked any more
    ask(again)
    mute = Waiting(f"{door}?me={names['mute']}&at=9")
    t = time.time()
    ask(again)
    assert 4 < time.time() - t < 12, "the next one is asked after a few seconds"
    mute.close()
    old.send(b"at:8")                                       # its copy was updated
    time.sleep(1)
    ask(old)
    for w in old, new, again:
        w.close()
    print(f"meeting point at {base}: doors OK")


def check_hubs(base):
    b64 = lambda b: base64.b64encode(b).decode()
    hub = f"{base}/v1/hub/{os.urandom(32).hex()}"
    assert call("POST", hub, b"one") == (201, b"1") and call("POST", hub, b"two") == (201, b"2")
    a, b = Waiting(hub), Waiting(hub + "?after=1")
    assert [a.line()["d"], a.line()["d"]] == [b64(b"one"), b64(b"two")] and b.line() == {"t": "m", "n": 2, "d": b64(b"two")}
    began = time.time()
    assert call("POST", hub + "?keep=0", b"now") == (201, b"0")
    assert a.line()["d"] == b.line()["d"] == b64(b"now")
    print(f"  pushed in {(time.time() - began) * 1000:.0f} ms, including the request")
    # The board: replaced only by somebody who saw the newest one.
    assert call("GET", hub + "/board")[0] == 404
    assert call("PUT", hub + "/board?over=0", b"B1" * 200000) == (201, b"1")
    assert call("PUT", hub + "/board?over=0", b"late")[0] == 409
    while a.line("board")["v"] != 1:
        pass
    assert call("GET", hub + "/board") == (200, b"B1" * 200000)
    assert call("PUT", hub + "/board?over=1", b"x" * (1024 * 1024 + 1))[0] == 413
    # Who is here, and who left.
    a.send(json.dumps({"here": "ann"}).encode(), 1)
    while b.line("here")["list"] != ["ann"]:
        pass
    a.send(b"ping", 1)
    a.line("pong")
    a.close()
    while b.line("here")["list"]:
        pass
    b.close()
    # An inbox: anyone writes, only its owner reads, and what was read is gone.
    seed = os.urandom(32)
    key = ed25519.public(seed)
    inbox = f"{base}/v1/inbox/{key}"

    def mine(by=seed, at=None):
        t = int(time.time()) if at is None else at
        return f"{inbox}?time={t}&sig=" + ed25519.sign(by, f"crane-inbox\n{key}\n{t}".encode())

    assert call("POST", inbox, b"hi") == (201, b"1") and call("POST", inbox, b"x" * (16 * 1024 + 1))[0] == 413
    for wrong in inbox, mine(os.urandom(32)), mine(at=int(time.time()) - 3600):
        try:
            Waiting(wrong)
        except AssertionError as e:
            assert b"403" in e.args[0], e
        else:
            raise AssertionError("somebody else can read this inbox")
    me = Waiting(mine())
    assert me.line()["d"] == b64(b"hi")
    me.send(b'{"done":1}', 1)
    assert call("POST", inbox, b"again") == (201, b"2") and me.line()["n"] == 2
    me.close()
    me = Waiting(mine())
    assert me.line()["n"] == 2
    me.close()
    assert call("PUT", inbox + "/board?over=0", b"x")[0] == 404
    print(f"meeting point at {base}: hubs and inboxes OK")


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
    check_hubs(base)
    print(f"meeting point at {base}: write-once slots, waiting reads, limits, delete and rooms OK")


if __name__ == "__main__":
    check(sys.argv[1].rstrip("/"))
