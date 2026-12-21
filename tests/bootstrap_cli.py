"""CraneLauncher --login serves, headless, the engine endpoint that cranectl reaches for the same profile."""
import json, subprocess, sys, tempfile, time
from pathlib import Path

launcher, ctl = map(lambda s: Path(s).resolve(), sys.argv[1:3])
with tempfile.TemporaryDirectory() as tmp:
    profile = Path(tmp) / "profile"
    host = subprocess.Popen([str(launcher), "--profile", str(profile), "--login"],
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        assert json.loads(host.stdout.readline())["serving"]
        deadline = time.monotonic() + 20
        while True:
            p = subprocess.run([str(ctl), "--profile", str(profile), "--json", "--no-ice", "status"],
                               text=True, capture_output=True, timeout=20)
            if p.returncode == 0:
                status = json.loads(p.stdout)["result"]
                break
            if time.monotonic() > deadline:
                raise AssertionError("cranectl never reached the login engine: " + p.stdout + " " + p.stderr)
            time.sleep(.05)
        assert status["phase"] and "journal" in status
    finally:
        host.terminate()
        host.wait(timeout=15)
    # the engine is gone: a new client reports that instead of serving anything
    p = subprocess.run([str(ctl), "--profile", str(profile), "--json", "--no-ice", "status"],
                       text=True, capture_output=True, timeout=20)
    assert p.returncode == 5
print("CraneLauncher --login serves an engine that cranectl reaches, and exits on termination")
