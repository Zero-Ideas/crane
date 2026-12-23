"""One long file through a package code or to a friend, over a simulated line, losing its fast connection once on the way.
    share_speed.py crane_speed [RTT_MS LOSS MBIT] [share]     "share" doesn't break it. LINE_* as in speed.cpp"""
import os, re, subprocess, sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mailbox_server  # noqa: E402

server, url = mailbox_server.start()
line = sys.argv[2:5] if len(sys.argv) > 4 else ["20", "20", "200"]
mode = sys.argv[5] if len(sys.argv) > 5 else "share-break"
r = subprocess.run([str(Path(sys.argv[1]).resolve()), "4000", *line, "1", mode], env=dict(os.environ, CRANE_RENDEZVOUS=url), capture_output=True, text=True, timeout=60)
print(r.stdout + r.stderr)
server.shutdown()
assert r.returncode == 0
if len(sys.argv) < 5:
    assert float(re.search(r"([0-9.]+) at the end", r.stdout)[1]) > 10, "it stayed slow after the fast connection broke"
