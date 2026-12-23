"""Network invites by code, end to end through a local stand-in for the meeting point: no files change hands.

Alice creates a network with only a name, invites Bob with a code, lets him in, and Bob becomes a member. A used code
is refused, a large history arrives in parts, a turned-away joiner is told so, and a cancelled code finds nothing.
"""
import json, os, platform, subprocess, sys, tempfile, time, zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mailbox_server  # noqa: E402

exe = Path(sys.argv[1]).resolve()
server, url = mailbox_server.start()
env = dict(os.environ, CRANE_RENDEZVOUS=url)
try:
    with tempfile.TemporaryDirectory() as tmp:
        base = Path(tmp)

        def run(*args, user="alice", fail=False):
            p = subprocess.run([exe, "--profile", base/user, *map(str, args)], text=True, capture_output=True,
                               timeout=90, env=env)
            if (p.returncode != 0) != fail:
                raise AssertionError((args, user, p.returncode, p.stderr, p.stdout))
            out = p.stdout.strip() if not fail else p.stderr + p.stdout
            return json.JSONDecoder().raw_decode(out)[0] if not fail else out

        for user, features in [("alice", ["admin", "studio", "packages"]), ("bob", ["networks", "packages"]),
                               ("carol", ["networks"]), ("dave", ["networks"])]:
            plan = run("plan", *features, user=user)
            run("apply", plan["approval"], *features, user=user)

        made = run("network-create", "Family photos")
        net = made["network"]
        assert Path(made["recovery"]).is_file() and Path(made["recovery"]).is_relative_to(base/"alice"), made
        assert run("network-overview") == [{"network": net, "name": "Family photos", "owner": True}]

        # Bob: one code, one approval.
        share = run("network-share", net)
        code = share["code"]
        assert len(code) == 36 and code[14] == "4", code
        joining = run("network-redeem", code, user="bob")
        assert joining["stage"] == "waiting" and joining["name"] == "Family photos" and "code" not in joining
        asked = run("network-check", share["invite"], 10)
        assert asked["stage"] == "approve", asked
        assert [i["stage"] for i in run("network-invites")] == ["approve"]
        assert run("network-let-in", share["invite"], "yes")["stage"] == "admitted"
        joined = run("network-check", joining["invite"], 10, user="bob")
        assert joined["stage"] == "joined", joined
        shown = run("network-show", net, user="bob")
        assert shown["name"] == "Family photos" and not shown["owner"]
        assert [shown["you"]] == shown["members"][0]["devices"], shown
        assert run("network-overview", user="bob")[0]["owner"] is False

        # People: names, visibility (off by default), presence, private file offers and friends.
        run("network-set-name", "Alice")
        run("network-set-name", "Bob", user="bob")
        assert run("network-me")["visible"] == {}
        assert run("network-announce", net)["visible"] is False
        assert run("network-online", net, user="bob") == [], "nobody is visible by default"
        run("network-visibility", net, "on")
        seen = run("network-online", net, user="bob")
        assert [(p["name"], p["you"]) for p in seen] == [("Alice", False)], seen
        alice_key = seen[0]["device"]
        assert alice_key == run("network-show", net)["admin"]
        run("network-visibility", net, "on", user="bob")
        both = sorted((p["name"], p["you"]) for p in run("network-online", net))
        assert both == [("Alice", True), ("Bob", False)], both
        run("network-visibility", net, "off")
        assert [p["name"] for p in run("network-online", net, user="bob")] == ["Bob"]
        bob_key = shown["you"]
        files = json.dumps([{"name": "holiday.jpg", "bytes": 2048}])
        run("network-dm-offer", net, bob_key, "00000000-0000-4000-8000-000000000000", files)
        inbox = run("network-inbox", net, user="bob")
        assert len(inbox) == 1 and inbox[0]["name"] == "Alice" and inbox[0]["from"] == alice_key, inbox
        assert inbox[0]["files"][0]["name"] == "holiday.jpg" and inbox[0]["network"] == net
        assert run("network-inbox", net, user="bob") == [], "an offer is read once"
        assert run("network-inbox", net) == [], "nothing for Alice"
        run("network-dm-offer", net, "ab" * 32, "x", files, fail=True)   # not a member
        friends = run("network-friend", net, alice_key, "Alice", "add", user="bob")["friends"]
        assert friends == [{"device": alice_key, "name": "Alice", "network": net}], friends
        assert run("network-friend", net, alice_key, "Alice", "remove", user="bob")["friends"] == []

        # The package catalog: categories and where members fetch each package.
        root_file = base / "root.json"
        root_file.write_text(json.dumps({"signed": {"_type": "root"}, "signatures": []}))
        run("network-bind", net, "acme", "paint", "stable", "Graphics", "https://example.invalid/repo", root_file)
        run("network-bind", net, "acme", "notes", "stable", "")
        run("network-export", net, base / "update.json")
        run("network-sync", net, base / "update.json", user="bob")
        listed = run("network-packages", net, user="bob")
        assert [(p["package"], p["category"], p["available"], p["installed"]) for p in listed] == \
            [("paint", "Graphics", True, False), ("notes", "", False, False)], listed

        # A real package: Alice publishes and installs it, adds it to the network, and Bob downloads it from there.
        proj = base / "project"
        (proj / "dist").mkdir(parents=True)
        payload = exe.with_name("cranectl.exe" if platform.system() == "Windows" else "cranectl")
        arch = "arm64" if platform.machine().lower() in ("arm64", "aarch64") else "x64"
        osname = {"Darwin": "macos", "Linux": "linux", "Windows": "windows"}[platform.system()]
        libc = 'libc = "glibc"\nmin_libc = "2.17"' if osname == "linux" else ""
        manifest = proj / "atlas.toml"
        manifest.write_text(f"""schema = 1
[package]
id = "studio.atlas"
name = "Atlas"
version = "1.0.0"
publisher = "studio"
license = "MIT"
minimum_client = "1.0.0"
[release]
branch = "beta"
notes = "First build"
visibility = "public"
sources = ["peers"]
allow_redistribution = true
[install]
kind = "portable"
entry = "{payload.name}"
[[artifact]]
os = "{osname}"
arch = "{arch}"
{libc}
file = "dist/atlas.zip"
[page]

summary = "Maps for the family"
[launch]
kind = "application"
target = "installed-entry"
default_profile = "standard"
[[launch.profile]]
id = "standard"
label = "Standard"
args = ["--help"]
""", encoding="utf8")
        with zipfile.ZipFile(proj / "dist" / "atlas.zip", "w", zipfile.ZIP_DEFLATED) as z:
            z.write(payload, payload.name)
        repo, keys = base / "repo", base / "keys"
        root = run("init", repo, keys)["root"]
        run("publish", manifest, proj / "dist", repo, keys, 0)
        review = run("review", repo, root, "studio.atlas", "beta")
        run("install", repo, root, "studio.atlas", "beta", review["approval"])
        assert [p["package"] for p in run("network-library")] == ["studio.atlas"]
        run("network-bind", net, "studio", "studio.atlas", "beta", "Maps")
        run("network-export", net, base / "update2.json")
        run("network-sync", net, base / "update2.json", user="bob")
        atlas = [p for p in run("network-packages", net, user="bob") if p["package"] == "studio.atlas"][0]
        assert atlas["category"] == "Maps" and atlas["available"] and not atlas["installed"], atlas
        offer = run("network-package-review", net, "studio", "studio.atlas", user="bob")
        assert offer["version"] == "1.0.0", offer
        assert run("network-package-install", net, "studio", "studio.atlas", offer["approval"], user="bob")["status"] == "Installed"
        assert [p for p in run("network-packages", net, user="bob") if p["package"] == "studio.atlas"][0]["installed"]

        # What Alice only published with Studio reaches Bob straight from her computer: no folder, code or key typed.
        album = base / "album"
        album.mkdir()
        (album / "one.bin").write_bytes(os.urandom(3 << 20))
        osname = {"Windows": "windows", "Darwin": "macos"}.get(platform.system(), "linux")
        cpu = "arm64" if platform.machine().lower() in ("arm64", "aarch64") else "x64"
        mine = run("studio-publish", json.dumps({"name": "Album", "publisher": "Alice", "version": "1.0.0", "kind": "archive",
                   "builds": [{"os": osname, "arch": cpu, "source": str(album)}]}))
        listed = [p for p in run("network-library") if p["package"] == mine["id"]]
        assert len(listed) == 1 and listed[0]["title"] == "Album", listed
        run("network-bind", net, listed[0]["publisher"], mine["id"], listed[0]["branch"], "Photos")
        run("network-export", net, base / "update3.json")
        run("network-sync", net, base / "update3.json", user="bob")
        entry = [p for p in run("network-packages", net, user="bob") if p["package"] == mine["id"]][0]
        assert (entry["title"], entry["category"], entry["available"]) == ("Album", "Photos", True), entry
        assert "Nobody is sharing" in run("network-package-review", net, "alice", mine["id"], user="bob", fail=True)
        sharing = subprocess.Popen([exe, "--profile", base/"alice", "share-serve", "60"], env=env, stdout=subprocess.DEVNULL)
        try:
            until = time.time() + 20
            while not server.store.doors:
                assert time.time() < until, "Alice never started sharing"
                time.sleep(0.1)
            offer = run("network-package-review", net, "alice", mine["id"], user="bob")
            to = base / "bobs album"
            assert run("network-package-install", net, "alice", mine["id"], offer["approval"], to, user="bob")["status"] == "Installed"
            assert (to / "versions/1.0.0/one.bin").read_bytes() == (album / "one.bin").read_bytes()
        finally:
            sharing.kill()
            sharing.wait()

        # The same code again: refused.
        out = run("network-redeem", code, user="carol", fail=True)
        assert "already used" in out or "No network invite" in out, out

        # A history larger than one mailbox arrives in parts.
        for i in range(25):
            run("network-post", net, "announcements", f"Note {i} " + "x" * 700)
        share = run("network-share", net)
        joining = run("network-redeem", share["code"], user="carol")
        assert run("network-check", share["invite"], 10)["stage"] == "approve"
        run("network-let-in", share["invite"], "yes")
        assert run("network-check", joining["invite"], 10, user="carol")["stage"] == "joined"
        assert len(run("network-show", net, user="carol")["announcements"]) == 25

        # Turned away.
        share = run("network-share", net)
        joining = run("network-redeem", share["code"], user="dave")
        assert run("network-check", share["invite"], 10)["stage"] == "approve"
        assert run("network-let-in", share["invite"], "no")["stage"] == "denied"
        assert run("network-check", joining["invite"], 10, user="dave")["stage"] == "denied"
        assert run("network-overview", user="dave") == []

        # Cancelled before use.
        share = run("network-share", net)
        run("network-cancel-invite", share["invite"])
        out = run("network-redeem", share["code"], user="dave", fail=True)
        assert "already used" in out or "No network invite" in out, out

        # Nothing left behind: no open invites, no stray files.
        for user in ("alice", "bob", "carol", "dave"):
            assert run("network-invites", user=user) == [], user
            leftovers = list((base/user/"invites").glob("*")) if (base/user/"invites").exists() else []
            assert leftovers == [], (user, leftovers)
        print("network invites by code: ok")
finally:
    server.shutdown()
