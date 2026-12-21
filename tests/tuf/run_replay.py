"""Export fresh python-tuf vectors and replay them with the native client: usage run_replay.py <reference-python> <crane_tuf_replay>."""
import subprocess, sys, tempfile
from pathlib import Path

reference_python, replay = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
here = Path(__file__).resolve().parent
with tempfile.TemporaryDirectory() as tmp:
    export = Path(tmp) / "export"
    subprocess.run([str(reference_python), str(here / "reference.py"), "--export", str(export)], check=True, stdout=subprocess.DEVNULL)
    sys.exit(subprocess.run([sys.executable, str(here / "compare.py"), str(replay), str(export)]).returncode)
