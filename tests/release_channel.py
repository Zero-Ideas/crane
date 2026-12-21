"""The update channel end to end, on a local signed repository instead of GitHub.

CranePublish creates keys (outside the project), signs a releases folder and exports GitHub asset names; the launcher
checks the channel, downloads the newer set, verifies every file, installs modules from it and starts Crane from it.
A changed file in the repository is refused. A launcher with its own releases folder works with no channel at all.
"""
import hashlib, json, os, platform, shutil, subprocess, sys, tempfile
from pathlib import Path

launcher, publish = (Path(p).resolve() for p in sys.argv[1:3])
exe = ".exe" if os.name == "nt" else ""
suffix = ".dll" if os.name == "nt" else (".dylib" if sys.platform == "darwin" else ".so")
host_os = {"win32": "windows", "darwin": "macos"}.get(sys.platform, "linux")
host_cpu = {"amd64": "x64", "x86_64": "x64", "arm64": "arm64", "aarch64": "arm64"}[platform.machine().lower()]
plat = f"{host_os}/{host_cpu}"
built = launcher.parent / "releases" / host_os / host_cpu


def tool(*args, fail=False):
    p = subprocess.run([publish, *map(str, args)], capture_output=True, text=True, timeout=120)
    assert (p.returncode != 0) == fail, (args, p.returncode, p.stdout, p.stderr)
    return p if fail else json.loads(p.stdout)


with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    project, keys, repo = tmp / "project", tmp / "keys", tmp / "repository"
    # A releases folder holding the built set as version 9.0.0.
    staged = project / "releases" / host_os / host_cpu
    shutil.copytree(built, staged)
    manifest = json.loads((staged / "release.json").read_text())
    manifest["version"] = "9.0.0"
    (staged / "release.json").write_text(json.dumps(manifest, indent=2))

    # Keys inside the project are refused; outside they are created with the repository and the trusted root.
    r = tool("init", "--keys", project / "keys", "--repo", repo, "--project", project, "--source", "github:o/r/updates", fail=True)
    assert "outside" in r.stderr, r.stderr
    init = tool("init", "--keys", keys, "--repo", repo, "--project", project, "--source", "github:o/r/updates")
    root = project / "releases" / "root.json"
    assert root.exists() and (project / "releases" / "source.txt").read_text().strip() == "github:o/r/updates"
    assert sorted(p.name for p in keys.iterdir()) == ["publisher.key", "root.key", "snapshot.key", "targets.key", "timestamp.key"]
    signed = tool("sign", "--keys", keys, "--repo", repo, "--releases", project / "releases")
    assert signed["signed"][0]["platform"] == plat and signed["signed"][0]["version"] == "9.0.0", signed
    assert (repo / "targets" / host_os / host_cpu / "9.0.0" / ("Crane" + exe)).exists()

    # The timestamp can be re-signed alone, and its version never goes down.
    before = json.loads((repo / "metadata" / "timestamp.json").read_text())["signed"]["version"]
    after = tool("refresh", "--repo", repo, "--key", keys / "timestamp.key", "--days", "14")["timestamp"]
    assert after > before, (before, after)

    # Export: GitHub asset names, no key material, every file the client asks for.
    exported = tool("export", "--repo", repo, "--out", tmp / "assets")
    names = set(exported["files"].values())
    assert "metadata/timestamp.json" in names and "metadata/1.root.json" in names, names
    assert f"targets/{plat}/release.json" in names and f"targets/{plat}/9.0.0/Crane{exe}" in names, names
    for asset, name in exported["files"].items():
        assert asset == "crane-" + hashlib.sha256(name.encode()).hexdigest() + (".json" if name.startswith("metadata/") else ".bin")
        assert (tmp / "assets" / asset).read_bytes() == (repo / name).read_bytes()
    assert not any(n.endswith(".key") for n in names)

    # A launcher with no releases folder of its own, pointed at the channel.
    app, profile = tmp / "app", tmp / "profile"
    app.mkdir()
    shutil.copy2(launcher, app / launcher.name)
    env = dict(os.environ, CRANE_UPDATE_SOURCE=str(repo), CRANE_UPDATE_ANCHOR=str(root))

    def run(*args, fail=False, prof=profile, environment=env):
        p = subprocess.run([app / launcher.name, "--profile", prof, *map(str, args)], capture_output=True, text=True,
                           timeout=120, env=environment, cwd=tmp)
        assert (p.returncode != 0) == fail, (args, p.returncode, p.stdout, p.stderr)
        return p if fail else json.loads(p.stdout)

    info = run("release-info")
    assert info["version"] is None and info["channel"] == str(repo), info
    check = run("release-check")
    assert check["update"] and check["available"] == "9.0.0" and check["current"] is None, check
    module = f"crane_module_networks{suffix}"
    is_module = lambda name: name.startswith("crane_module_")
    core = {n for n in manifest["files"] if not is_module(n)}
    assert check["sizes"]["crane"] == sum(manifest["files"][n]["length"] for n in core), check
    assert check["sizes"]["modules"]["networks"] == manifest["files"][module]["length"], check
    assert check["sizes"]["modules"]["admin"] == 0, check   # it uses the Networks library

    # Choose a module first, so the download also moves it onto the new set.
    plan = run("plan", "networks")
    assert plan["blockers"], plan                      # nothing to install from yet
    got = run("release-download")
    assert got["status"] == "downloaded" and got["downloaded"] > 0, got
    cache = profile / "releases" / host_os / host_cpu / "9.0.0"
    assert (cache / "complete").exists()
    log = (profile / "logs" / "install.log").read_text(encoding="utf-8")
    assert "Downloading" in log and "Verified" in log and "Finished" in log, log
    # Only Crane itself: no module was chosen, so no module library is downloaded.
    for name, meta in manifest["files"].items():
        if is_module(name):
            assert not (cache / name).exists(), name
        else:
            assert hashlib.sha256((cache / name).read_bytes()).hexdigest() == meta["sha256"], name
    info = run("release-info")
    assert info["version"] == "9.0.0" and info["downloaded"], info
    assert not run("release-check")["update"]

    plan = run("plan", "networks")
    assert not plan["blockers"], plan
    run("apply", plan["approval"], "networks")          # downloads the Networks library now, verified
    assert (cache / module).exists()
    assert not (cache / f"crane_module_studio{suffix}").exists()
    digest = manifest["files"][module]["sha256"]
    assert (profile / "modules" / "networks" / digest / module).read_bytes() == (cache / module).read_bytes()

    # The scheduled workflow's timestamp signer (tools/channel.py) makes files the launcher accepts. It needs the
    # cryptography package; without it this step is skipped and says so.
    sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
    try:
        import cryptography  # noqa: F401
        import channel
        ts = repo / "metadata" / "timestamp.json"
        ts.write_text(channel.resign_timestamp(ts.read_text(), (keys / "timestamp.key").read_text(), 14), encoding="utf-8")
        assert not run("release-check")["update"]
        print("timestamp re-signed by tools/channel.py was accepted")
    except ImportError:
        print("SKIPPED: the cryptography package is not installed, so tools/channel.py refresh was not checked")

    # The launcher sent on its own to someone else: Install downloads the newest signed set and installs it.
    sent = tmp / "sent"
    sent.mkdir()
    shutil.copy2(launcher, sent / launcher.name)
    target, subkey = tmp / "Programs" / "Crane", "Software\\CraneChannelTest-" + str(os.getpid())
    env_install = dict(env, CRANE_INSTALL_DIR=str(target), CRANE_SHORTCUT_DIR=str(tmp / "links"), CRANE_UNINSTALL_SUBKEY=subkey)
    try:
        p = subprocess.run([sent / launcher.name, "--profile", tmp / "friend", "install-crane", "--modules", "packages"], capture_output=True,
                           text=True, timeout=180, env=env_install, cwd=tmp)
        assert p.returncode == 0, (p.stdout, p.stderr)
        done = json.loads(p.stdout)
        assert done["version"] == "9.0.0" and done["downloaded"] and done["channel_problem"] is None, done
        log = (tmp / "friend" / "logs" / "install.log").read_text(encoding="utf-8")
        assert "Installing Crane" in log and "Installed" in log and "Finished" in log, log
        installed = target / "releases" / host_os / host_cpu
        packages = f"crane_module_packages{suffix}"
        for name, meta in manifest["files"].items():
            if is_module(name) and name != packages:
                assert not (installed / name).exists(), name    # not chosen, not downloaded
            else:
                assert hashlib.sha256((installed / name).read_bytes()).hexdigest() == meta["sha256"], name
        friend = json.loads((tmp / "friend" / "features.json").read_text())
        assert "packages" in friend["installed"] and "networks" not in friend["installed"], friend
        assert "Installing module Packages" in log, log
        assert (target / launcher.name).read_bytes() == (staged / launcher.name).read_bytes()
    finally:
        if os.name == "nt":
            import winreg
            try:
                winreg.DeleteKey(winreg.HKEY_CURRENT_USER, subkey)
            except OSError:
                pass
    # With no channel and nothing beside it, it says why instead of installing nothing.
    p = subprocess.run([sent / launcher.name, "--profile", tmp / "friend2", "install-crane"], capture_output=True, text=True,
                       timeout=60, env=dict(env_install, CRANE_UPDATE_SOURCE=str(tmp / "missing-channel")), cwd=tmp)
    assert p.returncode != 0 and "Could not download Crane" in p.stderr, p.stderr
    assert "Failed:" in (tmp / "friend2" / "logs" / "install.log").read_text(encoding="utf-8")

    # A file changed in the channel after signing is refused and nothing is marked complete.
    target = repo / "targets" / host_os / host_cpu / "9.0.0" / module
    data = bytearray(target.read_bytes())
    data[len(data) // 2] ^= 0xFF                       # same length, one byte changed
    target.write_bytes(bytes(data))
    bad = tmp / "profile-bad"
    r = run("release-download", "networks", fail=True, prof=bad)
    assert not (bad / "releases" / host_os / host_cpu / "9.0.0" / "complete").exists(), r.stderr

    # Offline: a launcher beside its own releases folder installs from it with the channel switched off.
    shutil.copytree(built, app / "releases" / host_os / host_cpu)
    offline = dict(os.environ, CRANE_UPDATE_SOURCE="off")
    local = tmp / "profile-local"
    info = run("release-info", prof=local, environment=offline)
    assert info["folder"] == str(app / "releases" / host_os / host_cpu) and not info["downloaded"], info
    plan = run("plan", "packages", prof=local, environment=offline)
    assert not plan["blockers"], plan
    run("apply", plan["approval"], "packages", prof=local, environment=offline)
    run("release-check", fail=True, prof=local, environment=offline)   # no channel in this mode
    print("signed channel: init, sign, refresh, export, check, download, verify, install, tamper refused, offline OK")
