"""A local stand-in for Crane's meeting point (rendezvous/src/index.js) with the same rules, for tests.

PUT /v1/<box>/<slot> stores once (409 after), GET ?wait=N waits up to N seconds (404 when absent),
DELETE /v1/<box> closes the mailbox: later requests get 410. <box> is 64 hex characters, <slot> is offer or answer, 16 KiB at most.
Hubs and inboxes (/v1/hub/, /v1/inbox/), rooms (/v1/room/) and doors (/v1/door/, a WebSocket to wait on and POST to knock) follow the Worker too.
"""
import base64
import hashlib
import json
import os
import re
import threading
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlparse, parse_qs

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ed25519  # noqa: E402

MAX_BYTES = 16 * 1024
ROOM_ENTRY_BYTES = 8 * 1024
ROOM_ENTRIES = 256
KNOCK_BYTES = 4 * 1024
HUB_BYTES = 16 * 1024
HUB_ENTRIES = 500
BOARD_BYTES = 1024 * 1024


def ws_send(f, data, opcode=2):
    head = bytes([0x80 | opcode]) + (bytes([len(data)]) if len(data) < 126 else b"\x7e" + len(data).to_bytes(2, "big"))
    f.write(head + data)
    f.flush()


def ws_read(f):
    """One frame: (opcode, bytes), or (8, b"") when the connection ended."""
    head = f.read(2)
    if len(head) < 2:
        return 8, b""
    n = head[1] & 127
    if n == 126:
        n = int.from_bytes(f.read(2), "big")
    elif n == 127:
        n = int.from_bytes(f.read(8), "big")
    mask = f.read(4) if head[1] & 128 else b"\0" * 4
    return head[0] & 15, bytes(b ^ mask[i % 4] for i, b in enumerate(f.read(n)))


def ws_accept(key):
    return base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()


class Hub:
    def __init__(self):
        self.last, self.messages, self.board, self.version, self.sockets = 0, {}, None, 0, {}

    def tell(self, message):
        for s in list(self.sockets):
            try:
                ws_send(s.wfile, json.dumps(message).encode(), 1)
            except OSError:
                pass

    def present(self):
        return {"t": "here", "list": [h for h in self.sockets.values() if h]}


class Store:
    def __init__(self):
        self.boxes = {}
        self.rooms = {}
        self.doors = {}             # door -> the handlers waiting there
        self.knocks = {}            # id -> answer
        self.hubs = {}

        self.changed = threading.Condition()
        self.answer_delay = 0       # seconds before an answer is stored, to let a local reply win
        self.lose_responses = 0     # answers to store and then report as failed

    def live(self, room):
        now = time.monotonic()
        entries = self.rooms.setdefault(room, {})
        for k in [k for k, (_, until) in entries.items() if until <= now]:
            del entries[k]
        return entries


def make_handler(store):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *args):
            pass

        def reply(self, status, body=b"", kind="text/plain", door=None):
            if status == 413:   # closing on an unread body makes Windows abort the connection before the reply is read
                self.rfile.read(min(max(int(self.headers.get("Content-Length", "0")), 0), 8 * BOARD_BYTES))
            self.send_response(status)
            if door is not None:
                self.send_header("x-crane-door", door)
            self.send_header("Content-Type", kind)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            if body:
                self.wfile.write(body)

        def route(self):
            url = urlparse(self.path)
            parts = [p for p in url.path.split("/") if p]
            if len(parts) < 2 or parts[0] != "v1" or not re.fullmatch(r"[0-9a-f]{64}", parts[1]):
                return None
            if len(parts) == 3 and parts[2] not in ("offer", "answer"):
                return None
            if len(parts) > 3:
                return None
            return parts[1], (parts[2] if len(parts) == 3 else None), parse_qs(url.query)

        def room(self):
            url = urlparse(self.path)
            parts = [p for p in url.path.split("/") if p]
            if len(parts) < 3 or parts[:2] != ["v1", "room"] or not re.fullmatch(r"[0-9a-f]{64}", parts[2]):
                return None
            if len(parts) == 4 and not re.fullmatch(r"[0-9a-f]{1,64}", parts[3]):
                return None
            if len(parts) > 4:
                return None
            return parts[2], (parts[3] if len(parts) == 4 else None), parse_qs(url.query)

        def door(self):
            m = re.fullmatch(r"/v1/door/([0-9a-f]{64})", urlparse(self.path).path)
            return m and m[1]

        def wait_at_door(self, door):
            key = self.headers.get("Sec-WebSocket-Key")
            if not key:
                return self.reply(405, b"Method not allowed")
            me = self.query("me", "")
            self.me = me if re.fullmatch(r"[0-9a-f]{16}", me) else ""
            self.at = int(self.query("at", "0")) if self.me else 1 << 53
            self.since = time.monotonic()
            self.send_response(101)
            for k, v in (("Upgrade", "websocket"), ("Connection", "Upgrade"), ("Sec-WebSocket-Accept", ws_accept(key))):
                self.send_header(k, v)
            self.end_headers()
            self.wfile.flush()
            self.close_connection = True
            with store.changed:
                store.doors[door] = [h for h in store.doors.get(door, []) if h.me != self.me] + [self]
            try:
                while True:
                    kind, data = ws_read(self.rfile)
                    if kind == 8:
                        break
                    if kind == 9:
                        ws_send(self.wfile, data, 10)
                    if kind == 2 and self.me and re.fullmatch(rb"at:[0-9]{1,13}", data):
                        self.at = int(data[3:])
                    if kind == 2 and len(data) > 16:
                        with store.changed:
                            store.knocks.setdefault(data[:16], (data[16:], self.me))
                            store.changed.notify_all()
            except OSError:
                pass
            with store.changed:
                left = [h for h in store.doors.get(door, []) if h is not self]
                if left:
                    store.doors[door] = left
                else:
                    store.doors.pop(door, None)

        def hub(self):
            m = re.fullmatch(r"/v1/(?:hub/([0-9a-f]{64})(/board)?|inbox/([0-9a-f]{64}))", urlparse(self.path).path)
            if not m:
                return None
            with store.changed:
                return store.hubs.setdefault(m[1] or "inbox:" + m[3], Hub()), bool(m[2]), m[3]

        def query(self, key, other):
            return (parse_qs(urlparse(self.path).query).get(key) or [other])[0]

        def stay(self, hub, inbox):
            key = self.headers.get("Sec-WebSocket-Key")
            if not key:
                return self.reply(405, b"Method not allowed")
            if inbox:
                t = self.query("time", "0")
                if abs(time.time() - int(t)) > 600 or not ed25519.verify(inbox, f"crane-inbox\n{inbox}\n{t}".encode(), self.query("sig", "")):
                    return self.reply(403, b"That inbox is not yours")
            self.send_response(101)
            for k, v in (("Upgrade", "websocket"), ("Connection", "Upgrade"), ("Sec-WebSocket-Accept", ws_accept(key))):
                self.send_header(k, v)
            self.end_headers()
            self.wfile.flush()
            self.close_connection = True
            with store.changed:
                for n, d in sorted(hub.messages.items()):
                    if n > int(self.query("after", "0")):
                        ws_send(self.wfile, json.dumps({"t": "m", "n": n, "d": d}).encode(), 1)
                ws_send(self.wfile, json.dumps({"t": "board", "v": hub.version}).encode(), 1)
                if inbox:
                    for old in list(hub.sockets):
                        ws_send(old.wfile, b"", 8)
                    hub.sockets.clear()
                hub.sockets[self] = None
                if not inbox:
                    ws_send(self.wfile, json.dumps(hub.present()).encode(), 1)
            try:
                while True:
                    kind, data = ws_read(self.rfile)
                    if kind == 8:
                        break
                    with store.changed:
                        if kind == 9:
                            ws_send(self.wfile, data, 10)
                        elif kind == 1 and data == b"ping":
                            ws_send(self.wfile, b"pong", 1)
                        elif kind == 1:
                            m = json.loads(data)
                            if inbox:
                                hub.messages = {n: d for n, d in hub.messages.items() if n > m.get("done", 0)}
                            elif self in hub.sockets:
                                hub.sockets[self] = m.get("here")
                                hub.tell(hub.present())
            except OSError:
                pass
            with store.changed:
                if hub.sockets.pop(self, None):
                    hub.tell(hub.present())

        def do_POST(self):
            if h := self.hub():
                length = int(self.headers.get("Content-Length", "0"))
                if h[1]:
                    return self.reply(405, b"Method not allowed")
                if length <= 0 or length > HUB_BYTES:
                    return self.reply(413, b"Message too large or empty")
                data = base64.b64encode(self.rfile.read(length)).decode()
                with store.changed:
                    n = 0
                    if self.query("keep", "1") != "0":
                        if len(h[0].messages) >= HUB_ENTRIES:
                            if h[2]:
                                return self.reply(507, b"This inbox is full")
                            del h[0].messages[min(h[0].messages)]
                        n = h[0].last = h[0].last + 1
                        h[0].messages[n] = data
                    h[0].tell({"t": "m", "n": n, "d": data})
                return self.reply(201, str(n).encode())
            door = self.door()
            if not door:
                return self.reply(404, b"Not found")
            length = int(self.headers.get("Content-Length", "0"))
            if length <= 0 or length > KNOCK_BYTES:
                return self.reply(413, b"Message too large or empty")
            body, knock = self.rfile.read(length), os.urandom(8).hex().encode()
            with store.changed:
                skip = self.query("not", "").split(",")
                hosts = [h for h in store.doors.get(door, []) if not h.me or h.me not in skip]
                if not hosts:
                    return self.reply(404, b"Nobody is there")
                hosts.sort(key=lambda h: (-h.at, os.urandom(4) if h.at and h.me else b"", -h.since))
                hosts, end = hosts[:4], time.monotonic() + 20
                while hosts and knock not in store.knocks:
                    try:
                        ws_send(hosts.pop(0).wfile, knock + body)
                    except OSError:
                        continue
                    store.changed.wait_for(lambda: knock in store.knocks, timeout=5 if hosts else end - time.monotonic())
                answer = store.knocks.pop(knock, None)
            if answer is None:
                return self.reply(504, b"No answer")
            self.reply(200, answer[0], "application/octet-stream", answer[1])

        def do_PUT(self):
            if h := self.hub():
                length = int(self.headers.get("Content-Length", "0"))
                if not h[1]:
                    return self.reply(405, b"Method not allowed")
                if length <= 0 or length > BOARD_BYTES:
                    return self.reply(413, b"Board too large or empty")
                body = self.rfile.read(length)
                with store.changed:
                    if self.query("over", "0") != str(h[0].version):
                        return self.reply(409, b"Changed meanwhile")
                    h[0].board, h[0].version = body, h[0].version + 1
                    h[0].tell({"t": "board", "v": h[0].version})
                return self.reply(201, str(h[0].version).encode())
            if self.path.startswith("/v1/room/"):
                r = self.room()
                if not r or not r[1]:
                    return self.reply(404, b"Not found")
                length = int(self.headers.get("Content-Length", "0"))
                if length <= 0 or length > ROOM_ENTRY_BYTES:
                    return self.reply(413, b"Entry too large or empty")
                body = self.rfile.read(length)
                ttl = min(86400, max(10, int((r[2].get("ttl") or ["120"])[0] or 120)))
                with store.changed:
                    entries = store.live(r[0])
                    if r[1] not in entries and len(entries) >= ROOM_ENTRIES:
                        return self.reply(507, b"Room is full")
                    entries[r[1]] = (body, time.monotonic() + ttl)
                return self.reply(201)
            r = self.route()
            if not r or not r[1]:
                return self.reply(404, b"Not found")
            length = int(self.headers.get("Content-Length", "0"))
            if length <= 0 or length > MAX_BYTES:
                return self.reply(413, b"Message too large or empty")
            body = self.rfile.read(length)
            if r[1] == "answer":
                time.sleep(store.answer_delay)
            with store.changed:
                box = store.boxes.setdefault(r[0], {})
                if box.get("closed"):
                    return self.reply(410, b"This code was already used")
                if r[1] in box:
                    return self.reply(409, b"Already written")
                box[r[1]] = body
                store.changed.notify_all()
                lost = r[1] == "answer" and store.lose_responses > 0
                store.lose_responses -= lost
            if lost:
                time.sleep(0.5)
                return self.reply(503, b"Lost")
            self.reply(201)

        def do_GET(self):
            if self.door():
                return self.wait_at_door(self.door())
            if h := self.hub():
                if not h[1]:
                    return self.stay(h[0], h[2])
                with store.changed:
                    board, version = h[0].board, h[0].version
                self.send_response(200 if board else 404)
                board = board or b"Empty"
                for k, v in (("Content-Length", len(board)), ("x-version", version)):
                    self.send_header(k, str(v))
                self.end_headers()
                return self.wfile.write(board)
            if self.path.startswith("/v1/room/"):
                r = self.room()
                if not r or r[1]:
                    return self.reply(404, b"Not found")
                with store.changed:
                    entries = {k: base64.b64encode(v).decode() for k, (v, _) in store.live(r[0]).items()}
                return self.reply(200, json.dumps({"entries": entries}).encode(), "application/json")
            r = self.route()
            if not r or not r[1]:
                return self.reply(404, b"Not found")
            wait = min(25, max(0, int((r[2].get("wait") or ["0"])[0] or 0)))
            with store.changed:
                store.changed.wait_for(lambda: r[1] in store.boxes.get(r[0], {}) or "closed" in store.boxes.get(r[0], {}),
                                       timeout=wait)
                if store.boxes.get(r[0], {}).get("closed"):
                    return self.reply(410, b"This code was already used")
                found = store.boxes.get(r[0], {}).get(r[1])
            if found is None:
                return self.reply(404, b"Not here yet")
            self.reply(200, found, "application/octet-stream")

        def do_DELETE(self):
            if self.path.startswith("/v1/room/"):
                r = self.room()
                if not r or not r[1]:
                    return self.reply(404, b"Not found")
                with store.changed:
                    store.live(r[0]).pop(r[1], None)
                return self.reply(204)
            r = self.route()
            if not r or r[1]:
                return self.reply(404, b"Not found")
            with store.changed:
                store.boxes[r[0]] = {"closed": True}
                store.changed.notify_all()
            self.reply(204)

    return Handler


def start():
    """Starts the server on a free local port. Returns (server, base URL)."""
    store = Store()
    server = ThreadingHTTPServer(("127.0.0.1", 0), make_handler(store))
    server.store = store
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server, f"http://127.0.0.1:{server.server_address[1]}"
