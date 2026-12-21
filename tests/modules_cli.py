"""Install modules through the launcher CLI into a fresh profile, then attach them the way the desktop does."""
import hashlib, json, platform, subprocess, sys, tempfile
from pathlib import Path

launcher, check = map(lambda s: Path(s).resolve(), sys.argv[1:3])
host_os = {"win32": "windows", "darwin": "macos"}.get(sys.platform, "linux")
host_cpu = {"amd64": "x64", "x86_64": "x64", "arm64": "arm64", "aarch64": "arm64"}[platform.machine().lower()]
bundle = launcher.parent / "releases" / host_os / host_cpu         # the release set the build stages
suffix = ".dll" if sys.platform == "win32" else (".dylib" if sys.platform == "darwin" else ".so")

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp) / "profile"
    def run(*args, fail=False):
        p = subprocess.run([launcher, "--profile", root, *map(str, args)], text=True, capture_output=True, timeout=60)
        if (p.returncode != 0) != fail:
            raise AssertionError((args, p.returncode, p.stderr, p.stdout))
        return None if fail else json.loads(p.stdout)
    def attach():
        p = subprocess.run([check, root], text=True, capture_output=True, timeout=60)
        if p.returncode != 0:
            raise AssertionError((p.returncode, p.stderr, p.stdout))
        return json.loads(p.stdout)
    def apply(*features):
        plan = run("plan", *features)
        assert not plan["blockers"], plan
        return run("apply", plan["approval"], *features)

    run("list", fail=True)                                   # nothing installed yet
    state = apply("admin", "packages")
    assert set(state["installed"]) == {"packages", "networks", "admin"}, state
    for name in ("packages", "networks"):
        file = f"crane_module_{name}{suffix}"
        digest = hashlib.sha256((bundle / file).read_bytes()).hexdigest()
        installed = root / "modules" / name / digest / file
        assert installed.read_bytes() == (bundle / file).read_bytes(), installed
        record = json.loads((root / "modules" / name / "active.json").read_text())
        assert record["sha256"] == digest and record["file"] == file, record
    assert not (root / "modules" / "studio").exists()
    assert run("list") == []                                 # dispatched into the installed packages module
    assert run("network-list") == []

    found = attach()
    assert found["loaded"] == ["packages", "networks"] and not found["problems"], found
    assert found["results"] == {"packages": [], "networks": []}, found

    apply("packages")                                        # networks and admin switched off, files kept
    assert not (root / "modules" / "networks" / "active.json").exists()
    assert any((root / "modules" / "networks").rglob(f"crane_module_networks{suffix}"))
    run("network-list", fail=True)
    assert attach()["loaded"] == ["packages"]

    installed = next((root / "modules" / "packages").rglob(f"crane_module_packages{suffix}"))
    installed.write_bytes(installed.read_bytes() + b"tampered")
    found = attach()
    assert found["loaded"] == [] and "changed on disk" in found["problems"][0], found
    run("list", fail=True)
    print("Launcher installed modules, the host attached them through the ABI, and a changed file was refused")
