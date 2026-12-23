"""Package downloads: several parts at once, on connections that stay open, from a server that is far away and unreliable."""
import json, os, platform, re, subprocess, sys, tempfile, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

download, launcher, payload = (Path(p).resolve() for p in sys.argv[1:4])
RTT = 0.04
BLOB = 32 * 1024 * 1024 + 12345


class State:
    root = None          # serves these files, or the test pattern when a name is "blob"
    connections = requests = now = most = 0
    cut = busy = 0       # how many more answers to break off half way, or to refuse with 503
    ranges = True
    lock = threading.Lock()


pattern = bytes((i * 7 + (i >> 8)) & 255 for i in range(65536))   # repeats every 65536


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    disable_nagle_algorithm = True

    def setup(self):
        super().setup()
        with State.lock:
            State.connections += 1
        time.sleep(3 * RTT)      # what opening a secure connection takes

    def log_message(self, *a):
        pass

    def do_GET(self):
        with State.lock:
            State.requests += 1; State.now += 1; State.most = max(State.most, State.now)
            cut = State.cut > 0 and self.path.startswith("/targets/"); State.cut -= cut
            busy = not cut and State.busy > 0 and self.path.startswith("/targets/"); State.busy -= busy
        try:
            time.sleep(RTT)
            self.answer(cut, busy)
        except OSError:
            self.close_connection = True
        finally:
            with State.lock:
                State.now -= 1

    def answer(self, cut, busy):
        if busy:
            self.send_response(503); self.send_header("Content-Length", "0"); self.end_headers(); return
        blob = self.path == "/targets/blob"
        file = None if blob else State.root and State.root / self.path.lstrip("/")
        if not blob and (not file or not file.is_file()):
            self.send_response(404); self.send_header("Content-Length", "0"); self.end_headers(); return
        size = BLOB if blob else file.stat().st_size
        m = State.ranges and re.fullmatch(r"bytes=(\d+)-(\d+)", self.headers.get("Range", ""))
        first, last = (int(m[1]), min(int(m[2]), size - 1)) if m else (0, size - 1)
        n = last - first + 1
        if blob:
            shift = first % 65536
            body = (pattern * (n // 65536 + 2))[shift:shift + n]
        else:
            with open(file, "rb") as f:
                f.seek(first); body = f.read(n)
        self.send_response(206 if m else 200)
        self.send_header("Content-Length", str(n))
        if m:
            self.send_header("Content-Range", f"bytes {first}-{last}/{size}")
        self.end_headers()
        self.wfile.write(body[: max(1, n * 2 // 3)] if cut else body)
        if cut:
            self.close_connection = True


class Server(ThreadingHTTPServer):
    daemon_threads = True
    request_queue_size = 64

    def handle_error(self, *a):
        pass                    # the other side hanging up is part of the test


server = Server(("127.0.0.1", 0), Handler)
threading.Thread(target=server.serve_forever, daemon=True).start()
url = f"http://127.0.0.1:{server.server_address[1]}"


def fetch(*extra, fail=False, size=BLOB):
    State.connections = State.requests = State.most = 0
    p = subprocess.run([download, url, "blob", str(size), *extra], capture_output=True, text=True, timeout=100)
    assert (p.returncode != 0) == fail, (p.returncode, p.stdout, p.stderr)
    return p.stderr if fail else float(p.stdout)


fast = fetch()
assert State.connections <= 8 and 4 <= State.most <= 8, (State.connections, State.most)
slow = fetch("serial", size=4 * 1024 * 1024)
print(f"{RTT * 1000:.0f} ms away: {slow:.1f} MB/s one part at a time, {fast:.1f} MB/s now")
assert fast > 4 * slow
State.cut, State.busy = 5, 2
fetch()
assert State.cut == State.busy == 0
State.cut = 10 ** 6                      # still gets there: every try brings some more
fetch(size=4 * 1024 * 1024)
State.cut, State.busy = 0, 10 ** 6
assert "keeps stopping" in fetch(fail=True, size=1024 * 1024)
State.busy, State.ranges = 0, False
assert "partial downloads" in fetch(fail=True)
State.ranges = True

# A whole package, published with the Studio form and installed from the web by somebody else.
with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp).resolve()
    os.environ["CRANE_SHORTCUT_DIR"] = str(base / "links")

    def run(who, *args):
        p = subprocess.run([launcher, "--profile", base / who, *map(str, args)], capture_output=True, timeout=120)
        out = p.stdout.decode("utf8", "replace")
        assert p.returncode == 0, (args[0], p.stderr.decode("utf8", "replace")[:500], out[:300])
        return json.JSONDecoder().raw_decode(out.strip())[0]

    for who in "maker", "user":
        run(who, "apply", run(who, "plan", "studio", "packages")["approval"], "studio", "packages")
    game = base / "game"
    game.mkdir()
    (game / "data.bin").write_bytes(os.urandom(20 * 1024 * 1024))
    osname = {"Windows": "windows", "Darwin": "macos"}.get(platform.system(), "linux")
    arch = "arm64" if platform.machine().lower() in ("arm64", "aarch64") else "x64"
    done = run("maker", "studio-publish", json.dumps({"name": "Far", "publisher": "Test", "version": "1.0.0", "kind": "archive",
               "builds": [{"os": osname, "arch": arch, "source": str(game)}]}))
    State.root = next((base / "maker").rglob("studio/repository"))
    anchor = State.root / "metadata/1.root.json"
    review = run("user", "review", url, anchor, done["id"], "stable")
    State.cut = 2
    t = time.time()
    run("user", "install", url, anchor, done["id"], "stable", review["approval"], base / "Far")
    print(f"20 MB package installed in {time.time() - t:.1f} s")
    assert (base / "Far/versions/1.0.0/data.bin").read_bytes() == (game / "data.bin").read_bytes()
print("downloads: ok")
