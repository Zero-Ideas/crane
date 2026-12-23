"""Crash both endpoints, reconnect in new processes and check the published bytes."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def run(mode, expected=0):
    result = subprocess.run([sys.argv[1], "--recovery", ".", mode], cwd=root, timeout=40)
    assert result.returncode == expected, (mode, result.returncode)


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    (root / "first.txt").write_bytes(b"first")
    folder = root / "folder"
    folder.mkdir()
    data = os.urandom(16 * 1024 * 1024 + 51)
    (folder / "data.bin").write_bytes(data)
    run("interrupt", 42)
    run("other")
    run("accept")
    delivery, = (root / "dest").iterdir()
    assert (delivery / "folder/data.bin").read_bytes() == data
    assert (delivery / "first.txt").read_bytes() == b"first"
    for mode in ["deny", "deny-send", "damaged"]:
        (folder / "data.bin").write_bytes(os.urandom(len(data)))   # the delivered one would be reused, too fast to interrupt
        run("interrupt", 42)
        if mode == "damaged":
            partial, = (root / "dest").glob(".crane-part-*")
            with (partial / "folder/data.bin").open("r+b") as stream:
                first = stream.read(1)[0]
                stream.seek(0)
                stream.write(bytes([first ^ 1]))
        run(mode)
        assert list((root / "dest").iterdir()) == [delivery]
        for peer in ["sender", "receiver"]:
            assert not list((root / peer / "Resume").iterdir())
