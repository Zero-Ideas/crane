"""Checks a meeting point against the rules Crane relies on. Runs against the local stand-in in the test suite,
or against the deployed Worker:   python tests/mailbox_protocol.py https://crane-rendezvous.<account>.workers.dev
"""
import base64
import json
import os
import sys
import threading
import time
import urllib.error
import urllib.request


def call(method, url, body=None):
    req = urllib.request.Request(url, data=body, method=method, headers={"Content-Type": "application/octet-stream",
                                                                         "User-Agent": "Crane-test/1"})
    try:
        with urllib.request.urlopen(req, timeout=40) as r:
            return r.status, r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()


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
    print(f"meeting point at {base}: write-once slots, waiting reads, limits, delete and rooms OK")


if __name__ == "__main__":
    check(sys.argv[1].rstrip("/"))
