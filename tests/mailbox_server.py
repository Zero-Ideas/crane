"""A local stand-in for Crane's meeting point (rendezvous/src/index.js) with the same rules, for tests.

PUT /v1/<box>/<slot> stores once (409 after), GET ?wait=N waits up to N seconds (404 when absent),
DELETE /v1/<box> closes the mailbox: later requests get 410. <box> is 64 hex characters, <slot> is offer or answer, 16 KiB at most.
"""
import re
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs

MAX_BYTES = 16 * 1024


class Store:
    def __init__(self):
        self.boxes = {}
        self.changed = threading.Condition()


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

        def do_PUT(self):
            r = self.route()
            if not r or not r[1]:
                return self.reply(404, b"Not found")
            length = int(self.headers.get("Content-Length", "0"))
            if length <= 0 or length > MAX_BYTES:
                return self.reply(413, b"Message too large or empty")
            body = self.rfile.read(length)
            with store.changed:
                box = store.boxes.setdefault(r[0], {})
                if box.get("closed"):
                    return self.reply(410, b"This code was already used")
                if r[1] in box:
                    return self.reply(409, b"Already written")
                box[r[1]] = body
                store.changed.notify_all()
            self.reply(201)

        def do_GET(self):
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
    server = ThreadingHTTPServer(("127.0.0.1", 0), make_handler(Store()))
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server, f"http://127.0.0.1:{server.server_address[1]}"
