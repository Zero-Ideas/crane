"""Build Helper: a build on Ann's computer is compiled by her helpers, with the same results as compiling it herself.

build_helper.py <BuildHelper.exe> <bhcc.exe> [helpers for the crowd test]

All "computers" are background programs on this one, each with its own folder, and connect through a stand-in for the meeting
point. It needs Microsoft's compiler, found the way CMake finds it, and says so and stops when there is none."""
import concurrent.futures as cf
import ctypes, json, os, shutil, subprocess, sys, tempfile, time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mailbox_server  # noqa: E402

app, bhcc = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
crowd = int(sys.argv[3]) if len(sys.argv) > 3 else 0
root = Path(os.environ["ProgramFiles(x86)"], "Microsoft Visual Studio/Installer/vswhere.exe")
if not root.is_file():
    print("no Microsoft compiler here: skipped")
    sys.exit(0)
found = subprocess.run([root, "-latest", "-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath"], capture_output=True, text=True).stdout.strip()
clean = {k: v for k, v in os.environ.items() if k.upper() not in ("PATH", "INCLUDE", "LIB", "CL", "_CL_", "VSLANG", "EXTERNAL_INCLUDE")}
clean["PATH"] = str(Path(os.environ["SystemRoot"], "System32"))
text = subprocess.run(f'cmd /s /c ""{found}\\VC\\Auxiliary\\Build\\vcvars64.bat" >nul 2>nul && set"', capture_output=True, text=True, env=clean).stdout
vc = dict(line.split("=", 1) for line in text.splitlines() if "=" in line)
cl = shutil.which("cl", path=vc.get("PATH") or vc["Path"])
link = str(Path(cl).with_name("link.exe"))
server, url = mailbox_server.start()
base = Path(tempfile.mkdtemp(prefix="bh"))
env = {**vc, "CRANE_RENDEZVOUS": url, "CRANE_LOOPBACK_ONLY": "1"}
if crowd:
    env["BUILD_HELPER_NO_GPU"] = "1"
env.pop("BUILD_HELPER_HOME", None)
homes = []


def do(who, *args, fail=False):
    home = base / who
    if home not in homes:
        homes.append(home)
    # Not through pipes: the background program it starts would hold them open.
    with tempfile.TemporaryFile() as out:
        rc = subprocess.run([app, "--home", home, *map(str, args)], stdin=subprocess.DEVNULL, stdout=out, stderr=out, env=env, timeout=60).returncode
        out.seek(0)
        said = out.read().decode("utf8", "replace").strip()
    assert (rc != 0) == fail, (who, args, rc, said)
    return said


def ask(who, **j):
    return json.loads(do(who, "ask", json.dumps(j)))


def until(what, check, seconds=40):
    end = time.time() + seconds
    while True:
        got = check()
        if got:
            return got
        assert time.time() < end, f"{what} did not happen: {check()}"
        time.sleep(0.3)


def freeze(who, on):
    h = ctypes.windll.kernel32.OpenProcess(0x0800, False, pids[who])
    assert h and not getattr(ctypes.windll.ntdll, "NtSuspendProcess" if on else "NtResumeProcess")(ctypes.c_void_p(h))


pids = {}


def helpers():
    return {h["name"]: h for h in ask("ann", op="state")["boss"].get("helpers", [])}


def cc(*args, cwd, check=True, **more):
    r = subprocess.run([bhcc, cl, *map(str, args)], capture_output=True, cwd=cwd, env={**env, "BUILD_HELPER_HOME": str(base / "ann"), **more})
    assert not check or r.returncode == 0, (args, r.returncode, r.stdout[-600:], r.stderr[-600:])
    return r


def where(name):
    return next(r for r in ask("ann", op="state")["recent"] if r["what"] == name)


FLAGS = ["/nologo", "/EHsc", "/O2", "/std:c++20", "/MD", "/showIncludes"]


def everything():
    code = do("ann", "create", "Ann's builds", "--pass", "sesame")
    assert code.startswith("bh-") and "already" in do("ann", "create", "Another", fail=True)
    assert "Check the code" in do("ben", "join", "bh-1234", fail=True)
    ask("ann", op="set", homePercent=5)

    # The passphrase first, then Ann's approval.
    do("ben", "join", code, "--name", "Ben")
    until("being refused", lambda: "passphrase" in ask("ben", op="state")["joined"][0]["why"])
    do("ben", "join", code, "--pass", "sesame", "--percent", "20")
    until("asking", lambda: "Ben" in helpers())
    assert not helpers()["Ben"]["approved"] and ask("ben", op="state")["joined"][0]["status"] == "Waiting for approval"
    src = base / "p r o j"
    (src / "inc").mkdir(parents=True)
    (src / "inc/shared.h").write_text('#pragma once\n#include <string>\n#include <vector>\ninline const char* header() { return __FILE__; }\n')
    n = 10
    for i in range(n):
        (src / f"f{i}.cpp").write_text(f'#include "inc/shared.h"\n#include <regex>\nnamespace {{ struct Own {{ int v = {i}; }}; auto hidden = [](int x) {{ return x + Own().v; }}; }}\n'
                                       f'std::string f{i}() {{ std::regex r("a+"); return std::regex_match("aa", r) ? __FILE__ + std::to_string(hidden({i})) : ""; }}\n')
    (src / "main.cpp").write_text('#include "inc/shared.h"\n#include <cstdio>\n' + "".join(f"std::string f{i}();\n" for i in range(n)) + "int main() { puts(header()); " + "".join(f"puts(f{i}().c_str()); " for i in range(n)) + "}\n")
    cc(*FLAGS, "/Foearly.obj", "/c", "main.cpp", cwd=src)
    assert where("main.cpp")["where"] == "", "a stranger got work"
    do("ann", "approve")
    until("the compiler arriving", lambda: helpers()["Ben"].get("tools"))
    jobs = subprocess.run([bhcc, "--jobs"], capture_output=True, text=True, env={**env, "BUILD_HELPER_HOME": str(base / "ann")}).stdout
    assert int(jobs) > 4, (jobs, helpers())

    names = [f"f{i}" for i in range(n)] + ["main"]
    with cf.ThreadPoolExecutor(n + 1) as pool:
        got = dict(zip(names, pool.map(lambda x: cc(*FLAGS, f"/Fo{x}.obj", "/c", f"{x}.cpp", cwd=src), names)))
    away = [x for x in names if where(x + ".cpp")["where"] == "Ben"]
    assert len(away) >= n // 2, [where(x + ".cpp") for x in names]
    # The same words for ninja, and a program that does the same.
    plain = subprocess.run([cl, *FLAGS, "/Foplain.obj", "/c", f"{away[0]}.cpp"], capture_output=True, cwd=src, env=env)
    assert plain.stdout == got[away[0]].stdout and b"including file" in plain.stdout, (plain.stdout[:300], got[away[0]].stdout[:300])
    r = subprocess.run([bhcc, link, "/nologo", "/OUT:there.exe", *[x + ".obj" for x in names]], capture_output=True, cwd=src, env={**env, "BUILD_HELPER_HOME": str(base / "ann")})
    assert r.returncode == 0, r.stdout
    assert subprocess.run([cl, "/nologo", "/EHsc", "/O2", "/std:c++20", "/MD", "/Fehere.exe", *[x + ".cpp" for x in names]], capture_output=True, cwd=src, env=env).returncode == 0
    a, b = (subprocess.run([src / x], capture_output=True, env=env).stdout for x in ("here.exe", "there.exe"))
    assert a == b and b.count(b"\n") == n + 1, (a, b)

    # Again: from what was made before. A changed header: compiled again, with the change.
    x = away[0]
    (src / f"{x}.obj").unlink()
    assert cc(*FLAGS, f"/Fo{x}.obj", "/c", f"{x}.cpp", cwd=src).stdout == plain.stdout and (src / f"{x}.obj").is_file() and where(f"{x}.cpp")["where"] == "cache"
    (src / "inc/shared.h").write_text((src / "inc/shared.h").read_text() + "inline int added() { return 1; }\n")
    (src / f"{x}.cpp").write_text((src / f"{x}.cpp").read_text() + "int used() { return added(); }\n")
    until("compiling on Ben's computer again", lambda: cc(*FLAGS, f"/Fo{x}.obj", "/c", f"{x}.cpp", cwd=src) and where(f"{x}.cpp")["where"] in ("Ben", "cache"))
    # Errors and warnings read as they do at home.
    (src / "bad.cpp").write_text('#include "inc/shared.h"\nint x = nothing;\n')
    r, p = cc(*FLAGS, "/Fobad.obj", "/c", "bad.cpp", cwd=src, check=False), subprocess.run([cl, *FLAGS, "/Fobad.obj", "/c", "bad.cpp"], capture_output=True, cwd=src, env=env)
    assert r.returncode == p.returncode == 2 and r.stdout == p.stdout, r.stdout
    (src / "warns.cpp").write_text('#include "inc/shared.h"\nint warns() { int unused; long long a = 5; int b = a; return b; }\n')
    r = until("a helper passing a warning on", lambda: (r := cc(*FLAGS, "/W4", "/Fowarns.obj", "/c", "warns.cpp", cwd=src)) and where("warns.cpp")["where"] == "Ben" and r)
    p = subprocess.run([cl, *FLAGS, "/W4", "/Fowarns.obj", "/c", "warns.cpp"], capture_output=True, cwd=src, env=env)
    assert r.stdout == p.stdout and (b"C4189" in r.stdout or b"C4101" in r.stdout), (r.stdout[-400:], p.stdout[-400:])
    cc("/nologo", "/Zi", "/Foz.obj", "/Fdz.pdb", "/c", "main.cpp", cwd=src)
    assert "debug" in where("main.cpp")["why"]

    # Tests: only when Ben allows them. They see their files, and none of his.
    (src / "data").mkdir()
    (src / "data/in.txt").write_text("forty two")
    (base / "ben/private.txt").write_text("private")
    (src / "test.cpp").write_text('#include <cstdio>\n#include <cstdlib>\n#include <string>\nint main(int c, char** v) { char b[99] = {}; if (FILE* f = fopen("data/in.txt", "r")) fgets(b, 98, f); printf("%s %s\\n", v[1], b); if (FILE* f = fopen("out.txt", "w")) { fputs("written", f); fclose(f); }'
                                  ' system((std::string("mklink /J way ") + v[3] + " >nul 2>nul").c_str()); printf("%s\\n", fopen(v[2], "r") ? "READ IT" : "locked"); fputs("err", stderr); return 7; }\n')
    cc("/nologo", "/D_CRT_SECURE_NO_WARNINGS", "/Fetest.exe", "test.cpp", cwd=src)
    go = lambda: subprocess.run([bhcc, "run", "--with", "data", "--out", "out.txt", "--out", "way/private.txt", "--", "test.exe", "a b", str(base / "ben/private.txt"), str(base / "ben")], capture_output=True, cwd=src, env={**env, "BUILD_HELPER_HOME": str(base / "ann")})
    r = go()
    assert (r.returncode, r.stderr) == (7, b"err") and b"READ IT" in r.stdout and where("test.exe")["where"] == "", r
    (src / "out.txt").unlink()
    os.rmdir(src / "way")       # a way out of the folder that worked here must not work on Ben's computer
    ask("ben", op="set", share={"programs": True})
    until("Ben allowing tests", lambda: helpers()["Ben"]["state"].get("programs"))
    r = go()
    assert (r.returncode, r.stderr) == (7, b"err") and r.stdout.split(b"\n")[0].strip() == b"a b forty two" and b"locked" in r.stdout and where("test.exe")["where"] == "Ben", (r, where("test.exe"))
    assert (src / "out.txt").read_text() == "written" and not (src / "way").exists()

    # An invitation lets as many in as it says. The next one has to ask.
    # Cem would get the compiler from Ben, whose computer hangs just then: Ann's sends it after a while.
    many = do("ann", "invite", 1)
    pids["ben"] = ask("ben", op="state")["pid"]
    freeze("ben", True)
    do("cem", "join", many, "--name", "Cem", "--pass", "sesame", "--percent", "20")
    until("Cem being let in", lambda: helpers().get("Cem", {}).get("approved"))
    until("Cem getting the compiler", lambda: helpers()["Cem"].get("tools"))
    freeze("ben", False)
    until("Ben answering again", lambda: helpers()["Ben"]["online"])
    # Ben's computer dies in the middle of a build. Nothing is lost.
    for i in range(n):
        (src / f"f{i}.cpp").write_text((src / f"f{i}.cpp").read_text() + f"int more{i}() {{ return {i}; }}\n")
    with cf.ThreadPoolExecutor(n) as pool:
        jobs = [pool.submit(cc, *FLAGS, f"/Fof{i}.obj", "/c", f"f{i}.cpp", cwd=src) for i in range(n)]
        until("Ben working", lambda: helpers()["Ben"]["running"], 10)
        subprocess.run(["taskkill", "/PID", str(ask("ben", op="state")["pid"]), "/F"], capture_output=True)
        [j.result() for j in jobs]
    until("Ben being gone", lambda: not helpers()["Ben"]["online"], 60)
    # He starts again, and is known. Then Ann removes him.
    do("ben", "status")
    until("Ben coming back", lambda: helpers()["Ben"]["online"] and helpers()["Ben"]["approved"])
    ask("ann", op="block", key=helpers()["Ben"]["key"])
    until("Ben being told", lambda: "removed" in ask("ben", op="state")["joined"][0]["why"])
    s = ask("ann", op="state", statistics=True)
    assert sum(h["remote"] for h in s["statistics"]["hours"].values() if "remote" in h) >= 10 and helpers()["Ben"]["total"]["jobs"] >= 5
    mine = ask("cem", op="state")
    assert "network" not in mine and not mine["boss"].get("helpers") and sum(d["jobs"] for d in mine["mine"].values()) >= 1
    # Without the background program a build goes on.
    do("ann", "stop")
    time.sleep(1)
    cc(*FLAGS, "/Foalone.obj", "/c", "main.cpp", cwd=src)
    print("one network: ok")


def many(count):
    """A room full of helpers: all come in with one code, get the compiler mostly from each other, and share one build."""
    code = do("ann", "create", "Room")
    invite = do("ann", "invite", count)
    ask("ann", op="set", homePercent=5, cache=0)
    src = base / "crowd"
    src.mkdir()
    for i in range(count * 3):
        (src / f"c{i}.cpp").write_text(f"#include <string>\nstd::string c{i}() {{ return std::to_string({i}); }}\n")
    cc(*FLAGS, "/Foc0.obj", "/c", "c0.cpp", cwd=src)
    t = time.time()
    with cf.ThreadPoolExecutor(6) as pool:
        list(pool.map(lambda i: do(f"h{i}", "join", invite, "--name", f"PC {i}", "--percent", "5"), range(count)))
    until("everybody being let in", lambda: sum(h["approved"] and h["online"] for h in helpers().values()) == count, 90)
    print(f"{count} in after {time.time() - t:.0f} s")
    until("everybody having the compiler", lambda: sum(bool(h.get("tools")) for h in helpers().values()) == count, 120)
    sent = [h["total"]["sent"] for h in helpers().values()]
    print(f"{count} ready after {time.time() - t:.0f} s; the admin sent {sum(sent) / 1e6:.0f} MB")
    t = time.time()
    with cf.ThreadPoolExecutor(count * 2) as pool:
        list(pool.map(lambda i: cc(*FLAGS, f"/Foc{i}.obj", "/c", f"c{i}.cpp", cwd=src), range(count * 3)))
    used = sum(h["total"]["jobs"] > 0 for h in helpers().values())
    print(f"{count * 3} files in {time.time() - t:.0f} s on {used} helpers")
    assert used >= count * 0.6, used


try:
    many(crowd) if crowd else everything()
finally:
    for home in homes:
        try:
            pid = json.loads(do(home.name, "ask", '{"op":"state"}'))["pid"] if (home / "settings.json").is_file() else 0
            do(home.name, "stop")
        except Exception:   # noqa: BLE001
            pass
    time.sleep(2)
    if "--keep" not in sys.argv:
        shutil.rmtree(base, ignore_errors=True)
