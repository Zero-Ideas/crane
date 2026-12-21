"""Exercise broker signaling over loopback on an ephemeral port."""
import subprocess
import sys

with subprocess.Popen([sys.argv[1], "0"], stdout=subprocess.PIPE, text=True) as broker:
    try:
        endpoint = broker.stdout.readline().strip().removeprefix("Crane signaling on ")
        if not endpoint.startswith("127.0.0.1:"):
            raise RuntimeError("Broker did not report a loopback address")
        subprocess.run([sys.argv[2], "ws://" + endpoint], check=True, timeout=90)
    finally:
        broker.terminate()
