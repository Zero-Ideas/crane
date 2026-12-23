"""Package codes: Ann shares what she published, and Ben installs it with nothing but the code, straight from her computer."""
import json, os, platform, re, subprocess, sys, tempfile, time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mailbox_server  # noqa: E402

exe, payload = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
osname = {"Windows": "windows", "Darwin": "macos"}.get(platform.system(), "linux")
arch = "arm64" if platform.machine().lower() in ("arm64", "aarch64") else "x64"
server, url = mailbox_server.start()
started = []


class Tidy(tempfile.TemporaryDirectory):
    def __exit__(self, *failure):
        for p in started:           # a sharing Crane would hold its files open
            p.kill()
            p.wait()
        super().__exit__(*failure)


with Tidy() as tmp:
    base = Path(tmp).resolve()
    env = dict(os.environ, CRANE_RENDEZVOUS=url, CRANE_LOOPBACK_ONLY="1", CRANE_SHORTCUT_DIR=str(base / "links"))

    def start(who, *args):
        started.append(subprocess.Popen([exe, "--profile", base / who, *map(str, args)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env))
        return started[-1]

    def finish(p, fail=False):
        out, err = (b.decode("utf8", "replace") for b in p.communicate(timeout=100))
        assert (p.returncode != 0) == fail, (p.args[3:], p.returncode, err[:600], out[:600])
        return err + out if fail else json.JSONDecoder().raw_decode(out.strip())[0]

    def run(who, *args, fail=False):
        return finish(start(who, *args), fail)

    for who in "ann", "ben":
        run(who, "apply", run(who, "plan", "studio", "packages")["approval"], "studio", "packages")
    game = base / "game"
    (game / "data").mkdir(parents=True)
    (game / "data/big.bin").write_bytes(os.urandom(40 * 1024 * 1024))
    (game / "read me.txt").write_text("hello")
    build = [{"os": osname, "arch": arch, "source": str(game)}]
    spec = {"name": "Far Game", "publisher": "Ann", "version": "1.0.0", "kind": "archive", "builds": build}
    made = run("ann", "studio-publish", json.dumps(spec))
    secret = run("ann", "studio-publish", json.dumps({**spec, "name": "Private Thing"}))

    # Only what she published can be shared. The code stays the same until she stops.
    assert "Publish" in run("ann", "share", "ann.nothing", "stable", fail=True)
    code = run("ann", "share", made["id"], "stable")["code"]
    assert re.fullmatch(r"pkg(-[0-9a-hjkmnp-tv-z]{8}){4}", code), code
    assert run("ann", "share", made["id"], "stable")["code"] == code

    assert "Nobody is sharing" in run("ben", "review-code", code, fail=True)
    assert "Check the package code" in run("ben", "review-code", "pkg-1234", fail=True)

    host = start("ann", "share-serve", 90)
    until = time.time() + 20
    while not server.store.doors:
        assert time.time() < until and host.poll() is None, "the door never opened"
        time.sleep(0.1)

    # Typed in capitals with spaces, it still works, and shows what the package is before anything is installed.
    t = time.time()
    review = run("ben", "review-code", " " + code.upper().replace("-", " "))
    print(f"review {time.time() - t:.1f} s")
    assert (review["package"], review["version"], review["location"]) == (made["id"], "1.0.0", "crane:" + code), review
    assert review["facts"]["file_count"] == 2 and not review["installed"], review["facts"]
    where = [review["location"], review["anchor"], review["package"], review["branch"]]
    t = time.time()
    assert run("ben", "install", *where, review["approval"], base / "Games")["status"] == "Installed"
    print(f"40 MB installed in {time.time() - t:.1f} s")
    assert (base / "Games/versions/1.0.0/data/big.bin").read_bytes() == (game / "data/big.bin").read_bytes()

    # The code gives that package and nothing else she has.
    assert run("ben", "review", *where[:2], secret["id"], "stable", fail=True)

    # Two people at once.
    both = [start(who, "review-code", code) for who in ("ben", "ann")]
    assert [finish(p)["package"] for p in both] == [made["id"]] * 2

    # A new version comes through the same code.
    (game / "read me.txt").write_text("hello again")
    run("ann", "studio-publish", json.dumps(made))
    review = run("ben", "review-code", code)
    assert (review["installed_version"], review["version"]) == ("1.0.0", "1.0.1"), review
    run("ben", "install", *where, review["approval"])
    assert (base / "Games/versions/1.0.1/read me.txt").read_text() == "hello again"

    # Somebody who has the code can't use it to offer a package of their own: it names Ann's signing key.
    home = {who: next((base / who).rglob("features.json")).parent for who in ("ann", "ben")}
    shares = home["ann"] / "studio/shares.json"
    run("ben", "studio-publish", json.dumps({**spec, "publisher": "Ben"}))
    (home["ben"] / "studio/shares.json").write_text(json.dumps({"ben.far-game/stable": code}))
    thief = start("ben", "share-serve", 30)     # the newest one at the door is asked
    before = next(iter(server.store.doors.values()))
    while next(iter(server.store.doors.values()), before) is before:
        time.sleep(0.1)
    run("ann", "unshare", secret["id"], "stable")
    assert "not signed by the person" in run("ann", "review-code", code, fail=True)
    thief.kill(); thief.wait()

    run("ann", "unshare", made["id"], "stable")
    assert json.loads(shares.read_text()) == {}
    until = time.time() + 20
    while server.store.doors:
        assert time.time() < until, "still shared"
        time.sleep(0.1)
    assert "Nobody is sharing" in run("ben", "review-code", code, fail=True)
    host.kill(); host.wait()
    for log in base.rglob("*.log"):
        assert code not in log.read_text(encoding="utf8", errors="replace"), "codes stay out of the logs"
server.shutdown()
print("package codes: ok")
