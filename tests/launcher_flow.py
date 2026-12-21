"""The launcher as a user meets it: after the first time it just starts Crane, and Uninstall removes Crane.

Works on a copy of the distribution folder (launcher, modules and a probe standing in for Crane), never on the
build output itself.
"""
import hashlib, json, os, platform, shutil, subprocess, sys, tempfile, time
from pathlib import Path

launcher, probe = (Path(p).resolve() for p in sys.argv[1:3])
exe = ".exe" if os.name == "nt" else ""
host_os = {"win32": "windows", "darwin": "macos"}.get(sys.platform, "linux")
host_cpu = {"amd64": "x64", "x86_64": "x64", "arm64": "arm64", "aarch64": "arm64"}[platform.machine().lower()]
plat = Path("releases") / host_os / host_cpu


def release_set(app):
    """releases/<os>/<cpu>/ copied from the build, with the probe standing in for Crane in it and its release.json."""
    dest = app / plat
    shutil.copytree(launcher.parent / plat, dest)
    shutil.copy2(probe, dest / ("Crane" + exe))
    manifest = json.loads((dest / "release.json").read_text())
    data = (dest / ("Crane" + exe)).read_bytes()
    manifest["files"]["Crane" + exe] = {"sha256": hashlib.sha256(data).hexdigest(), "length": len(data)}
    (dest / "release.json").write_text(json.dumps(manifest))


def distribution(root):
    """A Crane folder: the launcher and its release set with a probe in place of Crane."""
    app = root / "app"
    app.mkdir()
    shutil.copy2(launcher, app / launcher.name)
    release_set(app)
    (app / "notes-of-the-user.txt").write_text("not Crane's")
    return app


def run(app, profile, *args, env=None):
    return subprocess.run([app / launcher.name, "--profile", profile, *map(str, args)],
                          capture_output=True, text=True, timeout=60, env=env, cwd=app)  # as after a double-click


def wait_for(path, what, seconds=60):
    end = time.time() + seconds
    while time.time() < end:
        if path.exists() and path.stat().st_size:
            time.sleep(0.2)
            return path.read_text()
        time.sleep(0.1)
    raise AssertionError("timed out: " + what)


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    app, profile = distribution(root), root / "profile"

    # After the first time, starting the launcher starts Crane directly, with this launcher and profile.
    profile.mkdir()
    (profile / "launcher-seen").write_text("1")
    out = root / "args.txt"
    env = dict(os.environ, CRANE_PROBE_OUT=str(out))
    r = run(app, profile, env=env)
    assert r.returncode == 0, r
    args = wait_for(out, "Crane started").splitlines()
    assert args[0] == "--managed-launcher" and Path(args[1]) == app / launcher.name, args
    assert args[2:] == ["--profile", str(profile)], args

    # Enable a module so there is launcher state to remove, and leave user data and received files.
    plan = json.loads(run(app, profile, "plan", "networks").stdout)
    assert run(app, profile, "apply", plan["approval"], "networks").returncode == 0
    assert (profile / "modules" / "networks").is_dir()
    (profile / "profile.txt").write_text("Alice\n")
    received = profile / "Cache" / "Received" / "delivery-1"
    received.mkdir(parents=True)
    (received / "photo.jpg").write_text("from a friend")

    # Uninstall needs explicit confirmation.
    r = run(app, profile, "uninstall")
    assert r.returncode != 0 and "--confirm" in r.stderr, r

    # Default uninstall: Crane, the launcher and modules go; the user's data and received files stay.
    log = root / "uninstall.json"
    r = run(app, profile, "uninstall", "--confirm", "--log", log)
    assert r.returncode == 0 and json.loads(r.stdout)["scheduled"], r
    result = json.loads(wait_for(log, "uninstall finished"))
    assert result["removed"] and not result["failed"], result
    for gone in [launcher.name, "releases"]:
        assert not (app / gone).exists(), gone
    assert (app / "notes-of-the-user.txt").exists(), "removed a file that is not Crane's"
    for gone in ["modules", "features.json", "launcher-seen"]:
        assert not (profile / gone).exists(), gone
    assert (profile / "profile.txt").exists() and (received / "photo.jpg").exists(), "kept data was removed"

    # Removing everything, data and received files included.
    app2, profile2 = root / "app2", root / "profile2"
    app2.mkdir()
    release_set(app2)
    shutil.copy2(launcher, app2 / launcher.name)
    shutil.copytree(profile, profile2)
    log2 = root / "uninstall2.json"
    r = run(app2, profile2, "uninstall", "--data", "--received", "--confirm", "--log", log2)
    assert r.returncode == 0, r
    result = json.loads(wait_for(log2, "full uninstall finished"))
    assert result["removed"] and not profile2.exists() and not app2.exists(), result

    # Installing: a copy run from a download folder installs itself and its release set into the installation
    # folder, with shortcuts and a Settings > Apps entry (redirected here so the real ones are never touched).
    app3, profile3 = root / "download", root / "profile3"
    app3.mkdir()
    shutil.copy2(launcher, app3 / launcher.name)
    release_set(app3)
    target, links = root / "Programs" / "Crane", root / "links"
    subkey = "Software\\CraneInstallTest-" + str(os.getpid())
    env3 = dict(os.environ, CRANE_INSTALL_DIR=str(target), CRANE_SHORTCUT_DIR=str(links), CRANE_UNINSTALL_SUBKEY=subkey,
                CRANE_PROBE_OUT=str(root / "args3.txt"))
    try:
        r = run(app3, profile3, "install-crane", "--desktop-shortcut", "--modules", "studio", env=env3)
        assert r.returncode == 0, r
        done = json.loads(r.stdout)
        assert Path(done["installed"]) == target, done
        assert (target / launcher.name).read_bytes() == launcher.read_bytes()
        manifest = json.loads((app3 / plat / "release.json").read_text())
        # Crane itself and the chosen module with what it needs (Studio brings Packages); not the others.
        for name, meta in manifest["files"].items():
            if name.startswith("crane_module_") and not any(k in name for k in ("studio", "packages")):
                assert not (target / plat / name).exists(), name
            else:
                assert hashlib.sha256((target / plat / name).read_bytes()).hexdigest() == meta["sha256"], name
        chosen = json.loads((profile3 / "features.json").read_text())
        assert {"studio", "packages"} <= set(chosen["installed"]) and "networks" not in chosen["installed"], chosen
        if os.name == "nt":
            import winreg
            assert (links / "Start Menu" / "Crane.lnk").exists() and (links / "Desktop" / "Crane.lnk").exists()
            with winreg.OpenKey(winreg.HKEY_CURRENT_USER, subkey) as key:
                assert Path(winreg.QueryValueEx(key, "InstallLocation")[0]) == target
                assert winreg.QueryValueEx(key, "UninstallString")[0] == f'"{target / launcher.name}" --uninstall'

        # The installed launcher refuses to install over itself and starts Crane from the installed set.
        r = run(target, profile3, "install-crane", env=env3)
        assert r.returncode != 0 and "already installed" in r.stderr, r
        (profile3 / "launcher-seen").write_text("1")
        r = run(target, profile3, env=env3)
        assert r.returncode == 0, r
        args = wait_for(root / "args3.txt", "installed Crane started").splitlines()
        assert Path(args[1]) == target / launcher.name, args

        # Uninstalling the installed copy removes the folder, the shortcuts and the Settings > Apps entry.
        log3 = root / "uninstall3.json"
        r = run(target, profile3, "uninstall", "--confirm", "--log", log3, env=env3)
        assert r.returncode == 0, r
        result = json.loads(wait_for(log3, "installed uninstall finished"))
        assert result["removed"] and not result["failed"], result
        assert not target.exists(), list(target.rglob("*"))
        if os.name == "nt":
            assert not (links / "Start Menu" / "Crane.lnk").exists() and not (links / "Desktop" / "Crane.lnk").exists()
            try:
                winreg.OpenKey(winreg.HKEY_CURRENT_USER, subkey).Close()
                raise AssertionError("the Settings > Apps entry was left behind")
            except FileNotFoundError:
                pass
    finally:
        if os.name == "nt":
            import winreg
            try:
                winreg.DeleteKey(winreg.HKEY_CURRENT_USER, subkey)
            except OSError:
                pass

    # A launcher started from inside a release set finds that set.
    inside = root / "inside"
    release_set(inside)
    shutil.copy2(launcher, inside / plat / launcher.name)
    r = subprocess.run([inside / plat / launcher.name, "--profile", root / "profile4", "release-info"],
                       capture_output=True, text=True, timeout=60, cwd=inside / plat)
    assert r.returncode == 0 and Path(json.loads(r.stdout)["folder"]) == inside / plat, r
    print("launcher start-up, install and uninstall OK")
