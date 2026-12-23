"""Publishing from the Studio form's settings, and installing into a folder the person chose.

A nested game folder is published without a manifest, keys or paths typed by hand, installed into a chosen folder,
updated in place and removed, and files somebody added beside it survive all of it.
"""
import json, os, platform, shutil, subprocess, sys, tempfile, time
from datetime import datetime, timezone
from pathlib import Path

exe, payload = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
osname = {"Windows": "windows", "Darwin": "macos"}.get(platform.system(), "linux")
arch = "arm64" if platform.machine().lower() in ("arm64", "aarch64") else "x64"

with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp).resolve()
    os.environ["CRANE_SHORTCUT_DIR"] = str(base / "links")   # never the real desktop

    def run(*args, fail=False):
        p = subprocess.run([exe, "--profile", base / "me", *map(str, args)], capture_output=True, timeout=120)
        out, err = p.stdout.decode("utf8", "replace"), p.stderr.decode("utf8", "replace")
        if (p.returncode != 0) != fail:
            raise AssertionError((args, p.returncode, err, out[:2000]))
        return json.JSONDecoder().raw_decode(out.strip())[0] if not fail else err + out

    plan = run("plan", "studio", "packages")
    run("apply", plan["approval"], "studio", "packages")
    home = next(p for p in base.rglob("features.json")).parent

    game = base / "My Game"
    program = "bin/win64/Game" + payload.suffix
    (game / "bin/win64").mkdir(parents=True)
    shutil.copy2(payload, game / program)
    (game / "bin/unins000.exe").write_bytes(b"not the game")
    (game / "data/levels/world 1/área").mkdir(parents=True)
    (game / "data/levels/world 1/área/mapa é.txt").write_text("deep", encoding="utf8")
    (game / "data/empty.txt").write_bytes(b"")
    for i in range(60):
        d = game / "data" / f"set{i % 25}"
        d.mkdir(exist_ok=True)
        (d / f"asset{i}.dat").write_text(f"asset {i}")

    spec = {"name": "My Game", "publisher": "Test Studio!", "version": "1.0.0", "kind": "portable", "folder": "My Game",
            "about": 'Line one\nLine "two" \\ done', "highlights": ["Fast", "Small"], "notes": "First one", "license": "MIT",
            "shortcuts": ["desktop"],
            "profiles": [{"label": "Standard", "args": "--help"}, {"label": "Other way", "args": '--name "two words"'}],
            "builds": [{"os": osname, "arch": arch, "source": str(game), "entry": program}]}

    def bad(expect, **change):
        why = run("studio-publish", json.dumps({**spec, **change}), fail=True)
        assert expect in why, why

    bad("Enter a name", name=" ")
    bad("three numbers", version="1.0")
    bad("https://", support="http://example.com")
    bad("can't contain", folder="..\\up")
    bad("can't contain", folder="CON")
    bad("Choose which program", builds=[{**spec["builds"][0], "entry": ""}])
    bad("same system", builds=spec["builds"] * 2)
    assert not list(home.rglob("metadata/timestamp.json")), "a refused form must not publish"
    assert run("studio-projects") == []

    # A draft is kept, then the first publish creates the repository and keys by itself.
    draft = run("studio-save", json.dumps(spec))
    assert draft["id"] == "test-studio.my-game", draft
    done = run("studio-publish", json.dumps(draft))
    assert (done["published"], done["version"]) == ("1.0.0", "1.0.1"), done
    studio = home / "studio"
    assert (studio / "keys/root.key").is_file() and not list((studio / "repository").rglob("*.key"))
    assert not list(studio.glob("work-*")), "temporary files left behind"
    signed = json.loads((studio / "repository/metadata/timestamp.json").read_text())["signed"]
    expires = datetime.strptime(signed["expires"], "%Y-%m-%dT%H:%M:%SZ").replace(tzinfo=timezone.utc)
    assert expires.timestamp() - time.time() > 170 * 86400, "published packages must not stop installing after a week"
    assert "already published" in run("studio-publish", json.dumps({**done, "version": "1.0.0"}), fail=True)

    # Installing: the publisher's folder name is only a suggestion.
    mine = run("published")[0]
    where = [mine["location"], mine["root"], mine["package"], mine["branch"]]
    review = run("review", *where)
    assert review["folder_name"] == "My Game" and Path(review["install_folder"]).name == "My Game", review
    assert not review["installed"] and review["page"]["title"] == "My Game", review

    # Everything the person is told before installing comes from the signed release.
    facts = review["facts"]
    assert (facts["license"], facts["notes"], facts["entry"], facts["key"]) == ("MIT", "First one", program, review["root"]), facts
    assert facts["system"]["os"] == osname and facts["file_count"] == 64 == len(facts["files"]), facts
    assert facts["installed_bytes"] == sum(p.stat().st_size for p in game.rglob("*") if p.is_file()) and facts["download_bytes"] > 0
    assert [(p["label"], p["args"], p["default"]) for p in facts["launch"]] == [
        ("Standard", ["--help"], True), ("Other way", ["--name", "two words"], False)], facts
    assert "bin/unins000.exe" in facts["programs"]
    assert review["shortcuts"] == ["desktop"] and review["installed_version"] == ""

    occupied = base / "Occupied"
    occupied.mkdir()
    (occupied / "mine.txt").write_text("keep")
    assert "already has other files" in run("install", *where, review["approval"], occupied, fail=True)
    assert [p.name for p in occupied.iterdir()] == ["mine.txt"]
    assert "own data" in run("install", *where, review["approval"], home / "apps" / "x", fail=True)
    assert "starting with the drive" in run("install", *where, review["approval"], "Games", fail=True)
    assert run("list") == []

    chosen = base / "Games é" / "My Game"
    assert run("install", *where, review["approval"], str(chosen) + os.sep)["status"] == "Installed"
    at = chosen / "versions/1.0.0"
    assert (at / program).is_file() and (at / "data/levels/world 1/área/mapa é.txt").read_text(encoding="utf8") == "deep"
    assert sum(p.is_file() for p in at.rglob("*")) == 64
    app = run("list")[0]
    assert Path(app["folder"]) == at, app
    ident = [app["root"], app["publisher"], app["package"], app["branch"]]
    run("verify", *ident)
    assert run("launch", *ident)["pid"] > 0
    time.sleep(2)

    # What the program writes beside itself doesn't stop it. A changed or planted program does, until it is fixed.
    (at / "settings.ini").write_text("volume=3")
    (at / "data/levels/world 1/área/mapa é.txt").write_text("edited", encoding="utf8")
    (at / "bin/unins000.exe").unlink()
    assert "unins000.exe" in run("verify", *ident, fail=True) and "Fix the installation" in run("launch", *ident, fail=True)
    fixed = run("repair", *ident)
    assert fixed["restored"] == ["bin/unins000.exe"] and fixed["kept"] == ["data/levels/world 1/área/mapa é.txt"], fixed
    checked = run("verify", *ident)
    assert checked["added"] == ["settings.ini"] and checked["changed"] and not checked["missing"], checked
    assert run("launch", *ident)["pid"] > 0
    time.sleep(2)
    assert run("repair", *ident)["restored"] == []
    assert (at / "settings.ini").read_text() == "volume=3"
    run("repair", *ident, "everything")
    assert not (at / "settings.ini").exists() and run("verify", *ident) == {"added": [], "changed": [], "missing": [], "verified": True}

    # Updates are followed from where it was installed from.
    assert app["policy"] == "off" and run("newest", *ident)["version"] == "1.0.0"
    for policy in "pin", "off", "notify":
        run("follow", *ident, policy)
        assert run("list")[0]["policy"] == policy
    assert run("refresh-subscriptions") == []

    # Shortcuts: one with a name that is taken gets another, and the other file is left alone.
    links = base / "links"
    canLink = osname != "macos"
    ext = ".lnk" if osname == "windows" else ".desktop"
    if canLink:
        (links / "Desktop").mkdir(parents=True)
        theirs = links / "Desktop" / ("My Game" + ext)
        theirs.write_bytes(b"theirs")
        assert app["shortcuts"] == []
        assert "Shortcuts are" in run("shortcuts", *ident, "taskbar", fail=True)
        run("shortcuts", *ident, "desktop,applications")
        desktop, menu = links / "Desktop" / ("My Game (2)" + ext), links / "Start Menu" / ("My Game" + ext)
        assert desktop.is_file() and menu.is_file() and theirs.read_bytes() == b"theirs"
        assert run("list")[0]["shortcuts"] == ["applications", "desktop"]
        run("shortcuts", *ident, "desktop")
        assert desktop.is_file() and not menu.exists()

    def target(link):
        if osname != "windows":
            return next(l[16:] for l in link.read_text().splitlines() if l.startswith("X-Crane-Program=")), ""
        script = ("[Console]::OutputEncoding=[Text.Encoding]::UTF8;$s=(New-Object -ComObject Shell.Application).NameSpace($env:D)"
                  ".ParseName($env:N).GetLink;$s.Path;$s.Arguments")
        out = subprocess.run(["powershell", "-NoProfile", "-Command", script], capture_output=True, timeout=60,
                             env={**os.environ, "D": str(link.parent), "N": link.name}).stdout.decode("utf8").splitlines()
        return out[0], out[1]

    if canLink:
        where_to, args = target(desktop)
        assert Path(where_to) == at / program and (osname != "windows" or args == '"--help"'), (where_to, args)

    # An update goes where the application already is, and cannot be sent elsewhere by accident.
    (chosen / "my notes.txt").write_text("keep")
    (game / "data/new.txt").write_text("new in 1.0.1")
    done = run("studio-publish", json.dumps(done))
    found = run("refresh-subscriptions")
    assert [(f["package"], f["version"], f["downloaded"]) for f in found] == [(ident[2], "1.0.1", False)], found
    assert run("newest", *ident)["version"] == "1.0.1"
    review = run("review", *where)
    assert review["installed"] and Path(review["current_folder"]) == chosen, review
    assert "another folder" in run("install", *where, review["approval"], base / "Elsewhere", fail=True)
    assert not (base / "Elsewhere").exists()
    assert review["installed_version"] == "1.0.0" and (not canLink or review["shortcuts"] == ["desktop"]), review
    run("install", *where, review["approval"])
    assert (chosen / "versions/1.0.1/data/new.txt").is_file()
    if canLink:   # the shortcut follows the update
        assert Path(target(desktop)[0]) == chosen / "versions/1.0.1" / program and not menu.exists()

    # Removing deletes Crane's files only. Afterwards another folder can be chosen, or none.
    run("uninstall", *ident, "--confirm")
    assert [p.name for p in chosen.iterdir()] == ["my notes.txt"], list(chosen.iterdir())
    if canLink:
        assert not desktop.exists() and theirs.read_bytes() == b"theirs"
    run("install", *where, review["approval"], "", "applications")
    assert not canLink or (menu.is_file() and not desktop.exists())
    assert Path(run("list")[0]["folder"]).is_relative_to(home / "apps")
    run("uninstall", *ident, "--confirm")
    assert not canLink or not menu.exists()

    # Files only: no program and no launch options, and a listing longer than the 256 KB that used to be the limit.
    songs = base / "songs"
    songs.mkdir()
    for i in range(1200):
        (songs / f"{'n' * 100}{i}.txt").write_text(f"la {i}")
    files = run("studio-publish", json.dumps({"name": "Songs", "publisher": "Test Studio!", "version": "1.0.0", "kind": "archive",
                "builds": [{"os": osname, "arch": arch, "source": str(songs)}]}))
    other = next(p for p in run("published") if p["package"] == files["id"])
    where = [other["location"], other["root"], other["package"], other["branch"]]
    review = run("review", *where)
    assert review["install_folder"] == "" and not review["can_shortcut"] and review["facts"]["license"] == "All rights reserved", review["facts"]["license"]
    assert review["facts"]["file_count"] == 1200 and len(review["facts"]["files"]) == 1000
    run("install", *where, review["approval"], base / "S")
    assert (base / f"S/versions/1.0.0/{'n' * 100}1199.txt").read_text() == "la 1199"
    assert any(f.stat().st_size > 262144 for f in (studio / "repository").rglob("*lock.json"))
    assert len(run("studio-remove", files["id"], "--confirm")) == 1
print("studio form: ok")
