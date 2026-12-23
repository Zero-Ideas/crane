"""Short invite codes end to end: a local meeting point, then two peers that connect with a UUID alone."""
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mailbox_protocol  # noqa: E402
import mailbox_server  # noqa: E402

crane_tests, base = sys.argv[1], Path(sys.argv[2])
base.mkdir(parents=True, exist_ok=True)
server, url = mailbox_server.start()
try:
    mailbox_protocol.check(url)
    env = dict(os.environ, CRANE_RENDEZVOUS=url)
    p = subprocess.run([crane_tests, "--short-code", str(base)], env=env, capture_output=True, text=True, timeout=100)
    print(p.stdout, p.stderr)
    assert p.returncode == 0, p.returncode
    # The only joiner must never hear that somebody else used the code: neither when its reply reached the host over
    # the local network first, nor when the response to its upload was lost and it tried again.
    for host, delay, lost in (("127.0.0.1", 1, 0), ("192.0.2.1", 0, 1)):
        server.store.answer_delay, server.store.lose_responses = delay, lost
        p = subprocess.run([crane_tests, "--only-joiner", host], env=env, capture_output=True, text=True, timeout=60)
        print(p.stdout, p.stderr)
        assert p.returncode == 0, (host, p.returncode)
        assert server.store.lose_responses == 0
finally:
    server.shutdown()
