"""Build, test and package Crane on the host platform with pinned dependencies."""
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile
import zipfile

os.chdir(Path(__file__).resolve().parent)
system = platform.system()
target = {"Windows": "windows-static", "Darwin": "osx", "Linux": "linux"}[system]
arch = {"amd64": "x64", "x86_64": "x64", "arm64": "arm64", "aarch64": "arm64"}[platform.machine().lower()]
triplet = f"{arch}-{target}"
deps = Path("deps").resolve()
deps.mkdir(exist_ok=True)
ports = deps / "vcpkg"
revision = "9818f30a97c7d9a6e00fc86708cd065773d16ec8"


def run(*args):
    subprocess.run(args, check=True)


def write_manifest(staging, archive_name):
    """Write build/Crane-<OS>-<CPU>.manifest.json: this host's artifacts array with the staged inventory.

    Only the launcher consumes it, and only through the signed manifest that carries it (publish-native).
    Reads the staging folder; never changes what goes into the archive.
    """
    os_name = {"Windows": "windows", "Darwin": "macos", "Linux": "linux"}[system]
    entry = {"Windows": f"releases/{os_name}/{arch}/Crane.exe", "Darwin": "Crane.app", "Linux": f"releases/{os_name}/{arch}/Crane"}[system]
    inventory = []
    for path in sorted(staging.rglob("*")):
        if path.is_file() and not path.is_symlink():
            digest = hashlib.sha256()
            length = 0
            with open(path, "rb") as handle:
                for block in iter(lambda: handle.read(1 << 20), b""):
                    digest.update(block)
                    length += len(block)
            inventory.append({"path": path.relative_to(staging).as_posix(), "sha256": digest.hexdigest(), "length": length})
    artifacts = [{"os": {"Windows": "windows", "Darwin": "macos", "Linux": "linux"}[system],
                  "arch": arch, "min_os": "", "file": archive_name, "entry": entry, "inventory": inventory}]
    (Path("build") / (Path(archive_name).stem + ".manifest.json")).write_text(json.dumps(artifacts, indent=1), encoding="utf-8")


def download(name, url, digest):
    dest = deps / name
    if not dest.exists():
        run("curl", "-fLsS", "--retry", "3", url, "-o", dest)
    if hashlib.sha256(dest.read_bytes()).hexdigest() != digest.lower():
        raise SystemExit(f"Checksum failed for {dest}")
    return dest


imgui = download("imgui.zip", "https://codeload.github.com/ocornut/imgui/zip/refs/tags/v1.92.9b",
                 "E1C46D676C2BCB7CED847BA27F50553E33A19DB97B3CADAEC7F8BE64449139F8")
if not (deps / "imgui-1.92.9b/imgui.h").exists():
    with zipfile.ZipFile(imgui) as archive:
        archive.extractall(deps)
download("json.hpp", "https://github.com/nlohmann/json/releases/download/v3.12.0/json.hpp",
         "AAF127C04CB31C406E5B04A63F1AE89369FCCDE6D8FA7CDDA1ED4F32DFC5DE63")
download("json-license.txt", "https://raw.githubusercontent.com/nlohmann/json/v3.12.0/LICENSE.MIT",
         "46A65CFFD1EA955132D95A8DD921640714A8D6B537D2E4E482D31145AE95B603")

if not (ports / ".git").exists():
    run("git", "init", ports)
    run("git", "-C", ports, "fetch", "--depth=1", "https://github.com/microsoft/vcpkg.git", revision)
    run("git", "-C", ports, "checkout", "--detach", revision)
if subprocess.check_output(["git", "-C", ports, "rev-parse", "HEAD"], text=True).strip() != revision:
    raise SystemExit(f"Expected vcpkg {revision} in {ports}")

windows = system == "Windows"
vcpkg = ports / ("vcpkg.exe" if windows else "vcpkg")
os.environ["VCPKG_ROOT"] = str(ports)
if not vcpkg.exists():
    run(ports / ("bootstrap-vcpkg.bat" if windows else "bootstrap-vcpkg.sh"), "-disableMetrics")
sdl = "sdl3[core,x11,wayland,dbus]" if system == "Linux" else "sdl3"
ours = f"--overlay-ports={Path('ports').resolve().as_posix()}"   # our patched ngtcp2
run(vcpkg, "install", ours, "--recurse", *(f"{name}:{triplet}" for name in ("libdatachannel", "libsodium", "sqlite3", "zlib", "openssl", "curl[core,ssl,websockets]", "ngtcp2[openssl]", sdl)))
run(vcpkg, "upgrade", "--no-dry-run", ours, f"ngtcp2:{triplet}")   # an older checkout has it unpatched

build = Path("build/desktop")
flags = ["-A", "ARM64" if arch == "arm64" else "x64"] if windows else []
run("cmake", "-S", ".", "-B", build, *flags, "-DCMAKE_BUILD_TYPE=Release",
    f"-DCMAKE_TOOLCHAIN_FILE={ports.as_posix()}/scripts/buildsystems/vcpkg.cmake",
    f"-DVCPKG_TARGET_TRIPLET={triplet}")
run("cmake", "--build", build, "--config", "Release", "--parallel", "4")
run("ctest", "--test-dir", build, "-C", "Release", "--output-on-failure")
name = "macOS" if system == "Darwin" else system
with tempfile.TemporaryDirectory(prefix="crane-package-", dir=build.parent) as staging:
    package = Path(staging)
    run("cmake", "--install", build, "--config", "Release", "--prefix", package)
    licenses = package / "licenses"
    licenses.mkdir(exist_ok=True)
    for notice in (ports / "installed" / triplet / "share").glob("*/copyright"):
        shutil.copyfile(notice, licenses / (notice.parent.name + ".txt"))
    shutil.copyfile(deps / "imgui-1.92.9b/LICENSE.txt", licenses / "imgui.txt")
    shutil.copyfile(deps / "json-license.txt", licenses / "json.txt")
    shutil.copyfile("README.md", package / "README.md")
    (package / "docs/distribution").mkdir(parents=True, exist_ok=True)
    for guide in ("launcher-preview.md", "conformance.md"):
        shutil.copyfile(Path("docs/distribution") / guide, package / "docs/distribution" / guide)
    archive_name = f"Crane-{name}-{arch}.zip" if windows else f"Crane-{name}-{arch}.tar.gz"
    write_manifest(package, archive_name)
    archive = shutil.make_archive(f"build/Crane-{name}-{arch}", "zip" if windows else "gztar", package)
if os.environ.get("GITHUB_OUTPUT"):
    with open(os.environ["GITHUB_OUTPUT"], "a", encoding="utf-8") as output:
        output.write(f"archive={Path(archive).resolve().as_posix()}\n")
print(archive)
