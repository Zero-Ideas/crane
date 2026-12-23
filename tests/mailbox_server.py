"""A local stand-in for Crane's meeting point (rendezvous/src/index.js) with the same rules, for tests.

PUT /v1/<box>/<slot> stores once (409 after), GET ?wait=N waits up to N seconds (404 when absent),
DELETE /v1/<box> closes the mailbox: later requests get 410. <box> is 64 hex characters, <slot> is offer or answer, 16 KiB at most.
"""
import base64
import json
import re
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs

MAX_BYTES = 16 * 1024
ROOM_ENTRY_BYTES = 8 * 1024
ROOM_ENTRIES = 256


class Store:
    def __init__(self):
        self.boxes = {}
        self.rooms = {}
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

        def reply(self, status, body=b"", kind="text/plain"):
            self.send_response(status)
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

        def do_PUT(self):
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
