"""release.py end to end on fake build artifacts: collect, hash, verify, and every refusal.
Usage: test_release_collect.py <path to release.py>"""
import importlib.util
import io
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
import zipfile
from pathlib import Path

spec = importlib.util.spec_from_file_location("release", sys.argv[1])
release = importlib.util.module_from_spec(spec)
spec.loader.exec_module(release)
ARCHIVES, COMMIT = release.ARCHIVES, "a" * 40
root = Path(tempfile.mkdtemp(prefix="CraneRelease-"))

# A stand-in for the GitHub CLI: each call prints the next reply. Set through CRANE_GH, which release.py reads.
(root / "gh.py").write_text(
    "import os,sys\n"
    "queue=os.environ['GH_QUEUE']; n=int(open(queue+'.n').read()) if os.path.exists(queue+'.n') else 0\n"
    "open(queue+'.n','w').write(str(n+1)); print(open(f'{queue}.{n}.json').read())\n")


def call(*args, replies=()):
    env = dict(os.environ)
    if replies:
        q = root / f"q{len(list(root.glob('q*')))}"
        for i, r in enumerate(replies):
            Path(f"{q}.{i}.json").write_text(json.dumps(r))
        env.update(CRANE_GH=f'"{sys.executable}" "{root / "gh.py"}"', GH_QUEUE=str(q))
    return subprocess.run([sys.executable, sys.argv[1], *map(str, args)], capture_output=True, text=True, env=env, timeout=120)


def archive(path, entry=None):
    """A valid zip or tar.gz holding the entry and one other file. The entry defaults to the one each OS needs."""
    if entry is None:   # Windows: the executable. macOS: the bundle. Linux: the executable.
        entry = {"windows": "Crane.exe", "macos": "Crane.app/Contents/MacOS/Crane", "linux": "Crane"}[path.name.split("-")[1].lower()]
    path.parent.mkdir(parents=True, exist_ok=True)
    body = os.urandom(48)
    folder = "Crane-win64" if path.suffix == ".zip" else "Crane"
    if path.suffix == ".zip":
        with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
            z.writestr(f"{folder}/{entry}", b"MZ" + body)
            z.writestr(f"{folder}/README.md", "crane")
    else:
        with tarfile.open(path, "w:gz") as t:
            for name, data in ((f"{folder}/{entry}", b"\x7fELF" + body), (f"{folder}/README.md", b"crane")):
                info = tarfile.TarInfo(name)
                info.size = len(data)
                t.addfile(info, io.BytesIO(data))


def artifacts(where, skip=(), entry=None):
    for runner, name in ARCHIVES.items():
        if runner not in skip:
            archive(where / f"Crane-{runner}" / name, entry)
    return where


def refused(what, *args, **kw):
    r = call(*args, **kw)
    assert r.returncode != 0 and what in r.stdout + r.stderr, (what, r.returncode, r.stdout, r.stderr)


REPO = {"full_name": "example/crane"}
RUN = {"name": "Desktop builds", "status": "completed", "conclusion": "success", "head_sha": COMMIT}
JOBS = {"jobs": [{"name": f"desktop ({r})", "conclusion": "success"} for r in ARCHIVES]}

r = call("check-run", "--run-id", "7", "--commit", COMMIT, replies=[REPO, RUN, JOBS])
assert r.returncode == 0, r.stderr
refused("not a successful", "check-run", "--run-id", "7", "--commit", COMMIT,
        replies=[REPO, dict(RUN, conclusion="failure"), JOBS])
refused("not aaaaaaaaaaaa", "check-run", "--run-id", "7", "--commit", COMMIT,
        replies=[REPO, dict(RUN, head_sha="b" * 40), JOBS])
refused("targets without a passing job: ubuntu-24.04-arm", "check-run", "--run-id", "7", "--commit", COMMIT,
        replies=[REPO, RUN, {"jobs": JOBS["jobs"][:-1]}])
print("check-run OK")

COLLECT = ("collect", "--run-id", "7", "--commit", COMMIT, "--version", "0.2.0")
dist = root / "dist"
r = call(*COLLECT, "--from", artifacts(root / "good"), "--to", dist)
assert r.returncode == 0, r.stderr
assert sorted(p.name for p in dist.iterdir()) == sorted([*ARCHIVES.values(), *release.RECORDS])
provenance = json.loads((dist / "provenance.json").read_text())
assert provenance["commit"] == COMMIT and provenance["run_id"] == 7 and len(provenance["artifacts"]) == 6
assert (dist / "SHA256SUMS").read_text().count("\n") == 6
assert call("verify", dist).returncode == 0
print("collect and verify OK")

refused("windows-11-arm: expected exactly one", *COLLECT, "--from", artifacts(root / "missing", skip=("windows-11-arm",)), "--to", root / "d2")
twice = artifacts(root / "twice")
archive(twice / "Crane-windows-2022" / "nested" / ARCHIVES["windows-2022"], "Crane.exe")
refused("windows-2022: expected exactly one Crane-Windows-x64.zip, found 2", *COLLECT, "--from", twice, "--to", root / "d3")
refused("does not contain Crane.exe", *COLLECT, "--from", artifacts(root / "noentry", entry="Other.exe"), "--to", root / "d4")
truncated = artifacts(root / "truncated")
cut = truncated / "Crane-macos-15" / ARCHIVES["macos-15"]
cut.write_bytes(cut.read_bytes()[:cut.stat().st_size // 2])
refused("cannot be read", *COLLECT, "--from", truncated, "--to", root / "d5")
refused("is not empty", *COLLECT, "--from", root / "good", "--to", dist)
print("collect refusals OK")


def copy(name):
    target = root / name
    shutil.copytree(dist, target)
    return target


tampered = copy("tampered")
f = tampered / ARCHIVES["windows-2022"]
f.write_bytes(f.read_bytes()[:-1] + bytes([f.read_bytes()[-1] ^ 1]))
refused("hash differs", "verify", tampered)
gone = copy("gone")
(gone / ARCHIVES["ubuntu-24.04"]).unlink()
refused("missing", "verify", gone)
extra = copy("extra")
(extra / "notes.txt").write_text("unlisted")
refused("unlisted files: notes.txt", "verify", extra)
records = copy("records")
(records / "provenance.json").unlink()
refused("unreadable records", "verify", records)
print("verify refusals OK")

# Signing replaces an archive: hashing again records the new bytes and verification passes.
archive(dist / ARCHIVES["ubuntu-24.04-arm"], "Crane")
assert call("verify", dist).returncode == 1, "a replaced archive must fail verification until rehashed"
r = call("hash", "--run-id", "7", "--commit", COMMIT, "--version", "0.2.0", "--to", dist)
assert r.returncode == 0 and call("verify", dist).returncode == 0, r.stderr
print("rehash after signing OK")
