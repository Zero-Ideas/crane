"""Crane's update channel on GitHub: one release, tag "updates", whose assets are the signed repository.

  python tools/channel.py upload ASSETS [--releases releases] [--repo OWNER/REPO] [--tag updates]
      Uploads the folder CranePublish export wrote, timestamp last, then deletes assets that are no longer part of
      the channel. Needs the GitHub CLI (gh), signed in with write access.
  python tools/channel.py refresh [--repo OWNER/REPO] [--tag updates] [--days 14]
      Re-signs only timestamp.json with the timestamp key in the TIMESTAMP_KEY environment variable (the hex
      contents of timestamp.key) and uploads it. The scheduled workflow runs this; it needs the cryptography package.
"""
import argparse, hashlib, json, os, shutil, subprocess, sys, tempfile, time
from datetime import datetime, timezone
from pathlib import Path

TIMESTAMP = "crane-" + hashlib.sha256(b"metadata/timestamp.json").hexdigest() + ".json"


def gh(*args, capture=True):
    if not shutil.which("gh"):
        raise SystemExit("The GitHub CLI (gh) is required: https://cli.github.com, then run: gh auth login")
    p = subprocess.run(["gh", *args], capture_output=capture, text=True)
    if p.returncode != 0:
        raise SystemExit(f"gh {' '.join(args[:3])} failed: {(p.stderr or '').strip()}")
    return p.stdout


def ensure_release(repo, tag):
    if subprocess.run(["gh", "release", "view", tag, "-R", repo], capture_output=True).returncode != 0:
        gh("release", "create", tag, "-R", repo, "--title", "Crane updates", "--latest=false",
           "--notes", "Signed update channel for the Crane launcher. These files are checked by the launcher; "
                      "download Crane from a versioned release instead.")


def existing_assets(repo, tag):
    """What is fully uploaded: name -> size."""
    return {a["name"]: a["size"] for a in json.loads(gh("release", "view", tag, "-R", repo, "--json", "assets"))["assets"]
            if a.get("state", "uploaded") == "uploaded"}


def launchers(releases):
    """CraneLauncher from each releases/<os>/<cpu>/, under a name people can find: CraneLauncher-<os>-<cpu>[.exe]."""
    out = []
    for manifest in sorted(Path(releases).glob("*/*/release.json")):
        folder = manifest.parent
        for name in ("CraneLauncher.exe", "CraneLauncher"):
            if (folder / name).is_file():
                suffix = ".exe" if name.endswith(".exe") else ""
                out.append((folder / name, f"CraneLauncher-{folder.parent.name}-{folder.name}{suffix}"))
    return out


def upload(folder, repo, tag, releases=None):
    files = sorted(p for p in folder.iterdir() if p.is_file() and p.name.startswith("crane-"))
    if not any(p.name == TIMESTAMP for p in files):
        raise SystemExit(f"{folder} is not a CranePublish export (no timestamp asset)")
    if any(p.suffix == ".key" or p.name.endswith(".key") for p in folder.iterdir()):
        raise SystemExit("Refusing to upload key material")
    # The launcher people download must be the one in this release, not one a running Crane kept a build from replacing.
    for source, _ in launchers(releases) if releases else []:
        platform = f"{source.parent.parent.name}/{source.parent.name}"
        newest = folder / ("crane-" + hashlib.sha256(f"targets/{platform}/release.json".encode()).hexdigest() + ".bin")
        if json.loads(newest.read_text())["files"][source.name]["sha256"] != hashlib.sha256(source.read_bytes()).hexdigest():
            raise SystemExit(f"{source} is not the launcher of this release. Build again, or pass --releases")
    ensure_release(repo, tag)
    # Targets and versioned metadata first; the timestamp that points at them last, as a reader expects.
    # The big files belong to one version and never change once signed, so those already there stay.
    there = existing_assets(repo, tag)
    rest = [p for p in files if p.name != TIMESTAMP and not (p.stat().st_size > 256 * 1024 and there.get(p.name) == p.stat().st_size)]
    for i in range(0, len(rest), 20):
        gh("release", "upload", tag, "-R", repo, "--clobber", *map(str, rest[i:i + 20]))
    gh("release", "upload", tag, "-R", repo, "--clobber", str(folder / TIMESTAMP))
    keep = {p.name for p in files}
    # The launchers themselves, to download and send: on its own each one installs the newest signed Crane.
    with tempfile.TemporaryDirectory() as tmp:
        for source, name in launchers(releases) if releases else []:
            copy = Path(tmp) / name
            shutil.copy2(source, copy)
            gh("release", "upload", tag, "-R", repo, "--clobber", str(copy))
            keep.add(name)
    stale = sorted(n for n in existing_assets(repo, tag) if (n.startswith("crane-") or n.startswith("CraneLauncher-")) and n not in keep)
    for name in stale:
        gh("release", "delete-asset", tag, name, "-R", repo, "-y")
    print(json.dumps({"uploaded": len(rest) + 1, "already_there": len(files) - len(rest) - 1, "removed": len(stale), "release": f"{repo}@{tag}"}, indent=2))


def canonical(value):
    # Matches tuf::canonical for this metadata: sorted keys, no spaces, ASCII strings, integers.
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=False).encode()


def resign_timestamp(text, key_hex, days, now=None):
    """A new timestamp for the same snapshot, signed with the timestamp key. Returns the file's text."""
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
    from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat
    key_hex = key_hex.strip()
    if len(key_hex) != 128:
        raise SystemExit("Set TIMESTAMP_KEY to the contents of timestamp.key")
    key = Ed25519PrivateKey.from_private_bytes(bytes.fromhex(key_hex)[:32])   # libsodium keys are seed + public
    public = key.public_key().public_bytes(Encoding.Raw, PublicFormat.Raw).hex()
    keyid = hashlib.sha256(canonical({"keytype": "ed25519", "scheme": "ed25519", "keyval": {"public": public}})).hexdigest()
    doc = json.loads(text)
    body = doc["signed"]
    if body.get("_type") != "timestamp":
        raise SystemExit("The channel's timestamp asset is not a timestamp")
    if keyid not in [s["keyid"] for s in doc["signatures"]]:
        raise SystemExit("TIMESTAMP_KEY is not the key that signed the current timestamp")
    now = int(time.time()) if now is None else now
    body["version"] = max(int(body["version"]) + 1, now)
    body["expires"] = datetime.fromtimestamp(now + days * 86400, timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    sig = key.sign(canonical(body)).hex()
    return json.dumps({"signed": body, "signatures": [{"keyid": keyid, "sig": sig}]})


def refresh(repo, tag, days):
    with tempfile.TemporaryDirectory() as tmp:
        gh("release", "download", tag, "-R", repo, "-p", TIMESTAMP, "-D", tmp)
        text = resign_timestamp((Path(tmp) / TIMESTAMP).read_text(encoding="utf-8"), os.environ.get("TIMESTAMP_KEY", ""), days)
        out = Path(tmp) / "out" / TIMESTAMP
        out.parent.mkdir()
        out.write_text(text, encoding="utf-8")
        gh("release", "upload", tag, "-R", repo, "--clobber", str(out))
    body = json.loads(text)["signed"]
    print(json.dumps({"timestamp": body["version"], "expires": body["expires"]}))

def main(argv):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="command", required=True)
    u = sub.add_parser("upload")
    u.add_argument("assets")
    u.add_argument("--releases", default="releases", help="also upload CraneLauncher from each releases/<os>/<cpu>/")
    r = sub.add_parser("refresh")
    r.add_argument("--days", type=int, default=14)
    for s in (u, r):
        s.add_argument("--repo", default=os.environ.get("GITHUB_REPOSITORY", "Zero-Ideas/crane"))
        s.add_argument("--tag", default="updates")
    a = p.parse_args(argv)
    if a.command == "upload":
        upload(Path(a.assets), a.repo, a.tag, a.releases)
    else:
        if not 1 <= a.days <= 60:
            raise SystemExit("--days must be between 1 and 60")
        refresh(a.repo, a.tag, a.days)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
