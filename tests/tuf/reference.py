"""Generate public, throwaway TUF fixtures and replay them with python-tuf."""
import argparse
from datetime import datetime, timedelta, timezone
import json
from pathlib import Path
from tempfile import TemporaryDirectory

from securesystemslib.signer import CryptoSigner
from tuf.api import exceptions
from tuf.api.metadata import (
    DelegatedRole, Delegations, MetaFile, Metadata, Root, Snapshot,
    TargetFile, Targets, Timestamp,
)
from tuf.ngclient import Updater
from tuf.ngclient.fetcher import FetcherInterface

BASE = "https://test.invalid/"
PATH = "apps/atlas.bin"
PAYLOAD = b"Crane test artifact\n"


class Local(FetcherInterface):
    def __init__(self, files):
        self.files = files
        self.requests = []

    def _fetch(self, url):
        name = url.removeprefix(BASE)
        self.requests.append(name)
        if name not in self.files:
            raise exceptions.DownloadHTTPError("absent", 404)
        yield self.files[name]


def sign(role, *signers):
    envelope = Metadata(role)
    for signer in signers:
        envelope.sign(signer, append=True)
    return envelope.to_bytes()


def repository():
    now = datetime.now(timezone.utc)
    future = now + timedelta(days=7)
    keys = {name: CryptoSigner.generate_ed25519() for name in
            ("root", "timestamp", "snapshot", "targets", "studio", "next")}

    def root(version, owner):
        role = Root(version=version, expires=future)
        for name in role.roles:
            role.add_key(keys[owner if name == "root" else name].public_key, name)
        return role

    anchor = sign(root(1, "root"), keys["root"])
    rotated = root(2, "next")
    studio = keys["studio"].public_key
    delegation = DelegatedRole("studio", [studio.keyid], 1, True, paths=["apps/*"])
    rules = Delegations({studio.keyid: studio}, {"studio": delegation})
    top = sign(Targets(expires=future, delegations=rules), keys["targets"])
    items = {p: TargetFile.from_data(p, PAYLOAD, ["sha256"])
             for p in (PATH, "private/outside.bin")}
    child = sign(Targets(expires=future, targets=items), keys["studio"])
    meta = {name: MetaFile.from_data(1, data, ["sha256"])
            for name, data in (("targets.json", top), ("studio.json", child))}
    snapshot = sign(Snapshot(expires=future, meta=meta), keys["snapshot"])

    def timestamp(version, expires):
        info = MetaFile.from_data(1, snapshot, ["sha256"])
        return sign(Timestamp(version=version, expires=expires, snapshot_meta=info),
                    keys["timestamp"])

    files = {
        "2.root.json": sign(rotated, keys["root"], keys["next"]),
        "timestamp.json": timestamp(2, future),
        "1.snapshot.json": snapshot, "1.targets.json": top, "1.studio.json": child,
    }
    variants = {
        "old-only.json": sign(rotated, keys["root"]),
        "new-only.json": sign(rotated, keys["next"]),
        "expired.json": timestamp(3, now - timedelta(days=1)),
        "older.json": timestamp(1, future),
    }
    return anchor, files, variants


def run(output):
    anchor, files, variants = repository()
    inputs = {**files, **variants, "1.root.json": anchor, "payload.bin": PAYLOAD,
              "changed.bin": PAYLOAD[:-1] + b"!"}
    results = []

    def check(name, expected, profile, replace=None, path=PATH, payload="payload.bin"):
        mapping = {key: key for key in files}
        mapping.update(replace or {})
        source = Local({k: inputs[v] for k, v in mapping.items()})
        cache = cache_root / profile
        fresh = not cache.exists()
        cache.mkdir(exist_ok=True)
        stage = "refresh"
        try:
            client = Updater(str(cache), BASE, bootstrap=anchor if fresh else None,
                             fetcher=source)
            client.refresh()
            stage = "lookup"
            target = client.get_targetinfo(path)
            result = "absent"
            if target is not None:
                stage = "verify"
                target.verify_length_and_hashes(inputs[payload])
                result = "accepted"
        except exceptions.RepositoryError as err:
            result = type(err).__name__
        if result != expected:
            raise AssertionError(f"{name}: expected {expected}, got {result}")
        versions = {p.stem: Metadata.from_bytes(p.read_bytes()).signed.version
                    for p in sorted(cache.glob("*.json"))}
        results.append(dict(case=name, profile=profile, bootstrap=fresh, files=mapping,
                            path=path, payload=payload, result=result, stage=stage,
                            versions=versions, requests=source.requests))
        print(name, result)

    with TemporaryDirectory() as tmp:
        cache_root = Path(tmp)
        check("rotation-and-delegation", "accepted", "persistent")
        check("restart-rollback", "BadVersionNumberError", "persistent",
              {"timestamp.json": "older.json"})
        check("restart-recovery", "accepted", "persistent")
        check("old-signer-only", "UnsignedMetadataError", "old",
              {"2.root.json": "old-only.json"})
        check("new-signer-only", "UnsignedMetadataError", "new",
              {"2.root.json": "new-only.json"})
        check("expired", "ExpiredMetadataError", "expiry",
              {"timestamp.json": "expired.json"})
        check("outside-scope", "absent", "scope", path="private/outside.bin")
        check("changed-content", "LengthOrHashMismatchError", "content",
              payload="changed.bin")
    if output:
        output.mkdir(parents=True, exist_ok=False)
        for name, data in inputs.items():
            (output / name).write_bytes(data)
        (output / "cases.json").write_text(json.dumps(results, indent=2), encoding="utf8")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--export", type=Path, help="New directory for public test vectors")
    run(parser.parse_args().export)
