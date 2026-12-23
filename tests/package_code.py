"""Package codes: Ann shares what she published, and Ben installs it with nothing but the code, straight from her computer.
Whoever installed it can then share it on under the same code, and nobody can pass off anything but what Ann signed."""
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

    for who in "ann", "ben", "cem", "dan":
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
        assert time.time() < until and host.poll() is None, ("the door never opened", host.poll(), host.poll() is not None and host.communicate())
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

    def waiting(n):
        until = time.time() + 20
        while sum(map(len, server.store.doors.values())) != n:
            assert time.time() < until, (n, server.store.doors)
            time.sleep(0.1)

    def stop(p):
        p.kill()
        p.wait()

    thief = start("ben", "share-serve", 90)
    waiting(2)
    for _ in range(3):          # with Ann there too, whoever is asked first, only hers is taken
        assert run("ben", "review-code", code)["package"] == made["id"]
    stop(host)
    waiting(1)
    assert "not signed by the person" in run("ann", "review-code", code, fail=True)
    stop(thief)
    waiting(0)
    (home["ben"] / "studio/shares.json").unlink()
    # Nor does it open anything else Ann signed.
    real = shares.read_text()
    shares.write_text(json.dumps({secret["id"] + "/stable": code}))
    host = start("ann", "share-serve", 30)
    waiting(1)
    assert "not signed by the person" in run("ben", "review-code", code, fail=True)
    stop(host)
    shares.write_text(real)
    waiting(0)

    # Ann is gone. Ben shares his copy on: it is packed again from what he installed, and is exactly what Ann signed.
    def app(who):
        return next((a for a in run(who, "list") if a["package"] == made["id"]), None)

    def ids(who):
        a = app(who)
        return [a["root"], a["publisher"], a["package"], a["branch"]]

    def kept(who):
        return [f for f in (next((base / who).rglob("features.json")).parent / "reshare").glob("*/targets/**/*") if f.stat().st_size > 1 << 20]

    assert app("ben")["reshare"] == {"code": code, "on": False} and not kept("ben")
    assert run("ben", "reshare", *ids("ben"))["code"] == code
    assert app("ben")["reshare"]["on"]
    signed = next(f for f in (home["ann"] / "studio/repository/targets" / made["id"] / "1.0.1").iterdir() if f.stat().st_size > 1 << 20)
    assert [f.read_bytes() == signed.read_bytes() for f in kept("ben")] == [True]
    ben = start("ben", "share-serve", 90)
    waiting(1)

    def get(who, *more):
        r = run(who, "review-code", code)
        place = base / ("Games of " + who)
        run(who, "install", r["location"], r["anchor"], r["package"], r["branch"], r["approval"], place, *more)
        for f in "data/big.bin", "read me.txt":
            assert (place / "versions" / r["version"] / f).read_bytes() == (game / f).read_bytes(), f
        return r["version"]

    # A damaged installation is fixed from whoever shares it, or from the copy kept for sharing.
    files = app("ben")["folder"]
    Path(files, "data/big.bin").unlink()
    assert run("ben", "repair", *ids("ben"))["restored"] == ["data/big.bin"]
    assert Path(files, "data/big.bin").read_bytes() == (game / "data/big.bin").read_bytes()

    # Cem, who never met Ann's computer, gets it from Ben with Ann's code, and shares it on from the start.
    assert get("cem", "", "share") == "1.0.1"
    assert app("cem")["reshare"]["on"] and len(kept("cem")) == 1

    run("cem", "unreshare", *ids("cem"))
    Path(app("cem")["folder"], "read me.txt").unlink()
    assert run("cem", "repair", *ids("cem"))["restored"] == ["read me.txt"]
    run("cem", "reshare", *ids("cem"))
    run("cem", "follow", *ids("cem"), "notify")
    assert run("cem", "refresh-subscriptions") == []

    # Ben's copy is damaged. Alone he can't give it to anyone; with Cem there too, the download is finished from Cem.
    with open(kept("ben")[0], "r+b") as f:
        f.seek(20 << 20)
        f.write(b"not what Ann signed")
    review = run("dan", "review-code", code)
    where = [review["location"], review["anchor"], review["package"], review["branch"], review["approval"], base / "Games of dan"]
    assert "verification" in run("dan", "install", *where, fail=True) and not app("dan")
    cem = start("cem", "share-serve", 90)
    waiting(2)
    assert get("dan") == "1.0.1"
    stop(ben)
    waiting(1)

    # Ann is back with a new version: people are sent to her first. Cem's update is shared on by itself.
    (game / "read me.txt").write_text("hello once more")
    run("ann", "studio-publish", json.dumps({**made, "version": "1.0.2"}))
    host = start("ann", "share-serve", 90)
    waiting(2)
    assert get("dan") == "1.0.2"
    assert get("cem") == "1.0.2" and app("cem")["reshare"]["on"] and len(kept("cem")) == 1
    assert "1.0.2" in str(kept("cem")[0])

    # Ann stops, and Cem still has it. When Cem stops or removes it, nothing is left behind.
    run("ann", "unshare", made["id"], "stable")
    waiting(1)
    assert run("ben", "review-code", code)["version"] == "1.0.2"
    run("cem", "unreshare", *ids("cem"))
    waiting(0)
    assert not app("cem")["reshare"]["on"] and not kept("cem")
    run("cem", "reshare", *ids("cem"))
    assert len(kept("cem")) == 1
    run("cem", "uninstall", *ids("cem"), "--confirm")
    assert not kept("cem") and json.loads(next((base / "cem").rglob("reshare/index.json")).read_text()) == {}
    stop(cem)

    assert json.loads(shares.read_text()) == {}
    assert "Nobody is sharing" in run("ben", "review-code", code, fail=True)
    host.kill(); host.wait()
    for log in base.rglob("*.log"):
        assert code not in log.read_text(encoding="utf8", errors="replace"), "codes stay out of the logs"
server.shutdown()
print("package codes: ok")
