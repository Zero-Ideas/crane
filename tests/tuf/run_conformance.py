"""Run with a venv containing upstream tuf-conformance and its pytest dependencies."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

suite, client = (Path(arg).resolve(strict=True) for arg in sys.argv[1:3])
with tempfile.TemporaryDirectory() as temp:
    env = os.environ.copy()
    if os.name == "nt":
        shutil.copyfile(client, Path(temp, "faketime.exe"))
        env["PATH"] = temp + os.pathsep + env["PATH"]
    sys.exit(subprocess.call(
        [sys.executable, "-m", "pytest", "tuf_conformance", "--entrypoint", str(client),
         "-q", "--tb=short", *sys.argv[3:]], env=env, cwd=suite,
    ))
