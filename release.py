"""Collect the archives a completed test build produced, hash the final bytes and record where they came from.
Nothing here signs, publishes or decides trust. The release workflow calls these steps in order.

    python release.py check-run --run-id N --commit SHA        the build run passed on every target, at this commit
    python release.py collect --run-id N --commit SHA --version V --from DIR --to DIR
                                                                every target's archive is present and readable
    python release.py hash --run-id N --commit SHA --version V --to DIR
                                                                SHA256SUMS and provenance.json for the files in DIR
    python release.py verify DIR                               the files in DIR match SHA256SUMS and provenance.json
"""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tarfile
import zipfile
from datetime import datetime, timezone
from pathlib import Path

# One build.py archive per target. The name is fixed by build.py for each OS and CPU.
ARCHIVES = {
    "windows-2022": "Crane-Windows-x64.zip",
    "windows-11-arm": "Crane-Windows-arm64.zip",
    "macos-15-intel": "Crane-macOS-x64.tar.gz",
    "macos-15": "Crane-macOS-arm64.tar.gz",
    "ubuntu-24.04": "Crane-Linux-x64.tar.gz",
    "ubuntu-24.04-arm": "Crane-Linux-arm64.tar.gz",
}
ENTRY = {"windows": "Crane.exe", "macos": "Crane.app", "linux": "Crane"}   # by the OS in the archive name
# Records that are uploaded beside the archives. They are not hashed themselves.
RECORDS = ("SHA256SUMS", "provenance.json")
WORKFLOW = "Desktop builds"
GH = [t.strip('"') for t in os.environ.get("CRANE_GH", "gh").split()]   # tests substitute a stand-in for the GitHub CLI


def gh_api(url):
    return json.loads(subprocess.run([*GH, "api", url], check=True, capture_output=True, text=True).stdout)


def sha256(file):
    h = hashlib.sha256()
    with open(file, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def members(archive):
    """Lists and decompresses the whole archive, so a truncated upload is refused. Returns the member names."""
    try:
        if archive.suffix == ".zip":
            with zipfile.ZipFile(archive) as z:
                bad = z.testzip()
                if bad is not None:
                    raise zipfile.BadZipFile(f"corrupt member {bad}")
                return [i.filename.replace("\\", "/") for i in z.infolist()]
        with tarfile.open(archive, "r:gz") as t:
            names = []
            while member := t.next():
                names.append(member.name)
                if member.isfile():
                    with t.extractfile(member) as f:
                        while f.read(1 << 20):
                            pass
            return names
    except (OSError, zipfile.BadZipFile, tarfile.TarError, EOFError) as e:
        raise SystemExit(f"{archive.name} cannot be read: {e}")


def entry_in(names, archive):
    os_name = archive.name.split("-")[1].lower()
    entry = ENTRY[os_name]
    return any(n == entry or n.startswith(entry + "/") or n.endswith("/" + entry) or "/" + entry + "/" in n for n in names)


def check_run(run_id, commit):
    """Refuse anything but a fully successful test build of the commit that is about to be released."""
    repo = gh_api("repos/{owner}/{repo}")["full_name"]
    info = gh_api(f"repos/{repo}/actions/runs/{run_id}")
    if info["name"] != WORKFLOW or info["status"] != "completed" or info["conclusion"] != "success":
        raise SystemExit(f"run {run_id} is not a successful {WORKFLOW} run")
    if info["head_sha"] != commit:
        raise SystemExit(f"run {run_id} built {info['head_sha'][:12]}, not {commit[:12]}")
    jobs = gh_api(f"repos/{repo}/actions/runs/{run_id}/jobs?per_page=100")["jobs"]
    passed = {j["name"].removeprefix("desktop (").removesuffix(")") for j in jobs if j["conclusion"] == "success"}
    missing = sorted(set(ARCHIVES) - passed)
    if missing:
        raise SystemExit("targets without a passing job: " + ", ".join(missing))


def hash(run_id, commit, version, output):
    """Record the final bytes: after any signing step, never before it."""
    rows = []
    for runner, name in ARCHIVES.items():
        file = output / name
        if not file.is_file():
            raise SystemExit(f"missing {name}")
        rows.append({"runner": runner, "file": name, "bytes": file.stat().st_size, "sha256": sha256(file)})
    lines = [f"{r['sha256']}  {r['file']}" for r in rows]
    (output / "SHA256SUMS").write_text("\n".join(lines) + "\n", encoding="utf8", newline="\n")
    provenance = {"workflow": WORKFLOW, "run_id": int(run_id), "commit": commit, "version": version,
                  "created_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"), "artifacts": rows}
    (output / "provenance.json").write_text(json.dumps(provenance, indent=2) + "\n", encoding="utf8", newline="\n")


def collect(run_id, commit, version, source, output):
    """Copy exactly one readable archive per target out of the downloaded artifacts, then hash them."""
    if output.exists() and any(output.iterdir()):
        raise SystemExit(f"{output} is not empty")
    output.mkdir(parents=True, exist_ok=True)
    for runner, name in ARCHIVES.items():
        found = sorted(p for p in (source / f"Crane-{runner}").rglob(name) if p.is_file())
        if len(found) != 1:
            raise SystemExit(f"{runner}: expected exactly one {name}, found {len(found)}")
        names = members(found[0])
        if not entry_in(names, found[0]):
            raise SystemExit(f"{name} does not contain {ENTRY[name.split('-')[1].lower()]}")
        shutil.copyfile(found[0], output / name)
        if members(output / name) != names:
            raise SystemExit(f"{name} changed while it was copied")
    hash(run_id, commit, version, output)


def verify(output):
    """Every listed file is present with its recorded hash, and nothing unlisted is there. Exit 1 otherwise."""
    problems = []
    try:
        sums = {}
        for line in (output / "SHA256SUMS").read_text(encoding="utf8").splitlines():
            digest, _, name = line.partition("  ")
            sums[name] = digest
        listed = {r["file"]: r["sha256"] for r in json.loads((output / "provenance.json").read_text(encoding="utf8"))["artifacts"]}
    except (OSError, ValueError, KeyError) as e:
        print(f"PROBLEM: missing or unreadable records: {e}")
        return 1
    if listed != sums:
        problems.append("SHA256SUMS and provenance.json disagree")
    if set(sums) != set(ARCHIVES.values()):
        problems.append("the listed files are not exactly one archive per target")
    for name, digest in sorted(sums.items()):
        file = output / name
        if not file.is_file():
            problems.append(f"missing {name}")
        elif sha256(file) != digest:
            problems.append(f"hash differs for {name}")
        else:
            try:
                members(file)
            except SystemExit as e:
                problems.append(str(e))
    extra = sorted(p.name for p in output.iterdir() if p.is_file() and p.name not in sums and p.name not in RECORDS)
    if extra:
        problems.append("unlisted files: " + ", ".join(extra))
    for p in problems:
        print("PROBLEM:", p)
    return 1 if problems else 0


def main(argv):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="command", required=True)
    c = sub.add_parser("check-run")
    c.add_argument("--run-id", required=True)
    c.add_argument("--commit", required=True)
    for name in ("collect", "hash"):
        s = sub.add_parser(name)
        s.add_argument("--run-id", required=True)
        s.add_argument("--commit", required=True)
        s.add_argument("--version", required=True)
        if name == "collect":
            s.add_argument("--from", dest="source", required=True)
        s.add_argument("--to", dest="output", required=True)
    v = sub.add_parser("verify")
    v.add_argument("output")
    a = p.parse_args(argv)
    if a.command == "check-run":
        check_run(a.run_id, a.commit)
        print(f"run {a.run_id} passed on all {len(ARCHIVES)} targets at {a.commit[:12]}")
    elif a.command == "collect":
        collect(a.run_id, a.commit, a.version, Path(a.source), Path(a.output))
        print(f"collected {len(ARCHIVES)} archives into {a.output}")
    elif a.command == "hash":
        hash(a.run_id, a.commit, a.version, Path(a.output))
        print(f"hashed {len(ARCHIVES)} archives in {a.output}")
    else:
        return verify(Path(a.output))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
