"""Drive two fresh profiles using only the installed launcher's public commands."""
import json, platform, subprocess, sys, tempfile, zipfile, time, sqlite3
from pathlib import Path

exe, payload = map(lambda s: Path(s).resolve(), sys.argv[1:3])
with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp)
    def run(*args, user="alice", fail=False):
        p = subprocess.run([exe, "--profile", base/user, *map(str,args)],
                           text=True, capture_output=True, timeout=30)
        if (p.returncode != 0) != fail:
            raise AssertionError((args, p.returncode, p.stderr, p.stdout))
        if not fail:
            return json.JSONDecoder().raw_decode(p.stdout.strip())[0]

    for user, features in [("alice", ["admin","studio"]), ("bob", ["networks"])]:
        plan = run("plan", *features, user=user)
        run("apply", "stale", *features, user=user, fail=True)
        run("apply", plan["approval"], *features, user=user)
    run("list",user="bob",fail=True)
    private=run("network-create","Private",base/"private.key")["network"]
    run("network-code",private,1,base/"code")
    owner_state=base/"alice"/"networks"/private/"state.json"
    before_use=json.loads(owner_state.read_text())["issuer"]
    request=run("network-request",private,base/"code",base/"request",user="bob")
    assert run("network-review",private,base/"request")["decision"]=="pending"
    assert run("network-show",private)["pending"][0]["device"]==request["device"]
    assert run("network-approve",private,request["request"])["decision"]=="granted"
    run("network-export",private,base/"accepted")
    assert "issuer" not in json.loads((base/"accepted").read_text())
    joined=run("network-accept",private,base/"accepted",user="bob")
    assert joined["members"][0]["devices"]==[request["device"]]
    run("network-request",private,base/"code",base/"second")
    assert run("network-review",private,base/"second")["decision"]=="denied"
    run("network-remove",private,joined["members"][0]["id"])
    run("network-export",private,base/"removed")
    assert not run("network-sync",private,base/"removed",user="bob")["members"]
    restored=json.loads(owner_state.read_text())
    restored["issuer"]=before_use
    owner_state.write_text(json.dumps(restored))
    assert run("network-show",private)["issuer_locked"]
    run("network-code",private,1,base/"blocked",fail=True)
    run("network-rotate",private,base/"code","--confirm",fail=True)
    assert run("network-rotate",private,base/"private.key","--confirm")["epoch"]==2
    assert run("network-review",private,base/"request")["decision"]=="denied"
    net=run("network-create","Workshop",base/"offline.key")["network"]
    run("network-invite",net,"open")
    run("network-post",net,"announcements","Welcome")
    run("network-export",net,base/"invite")
    state=run("network-join",net,base/"invite","open",user="bob")
    assert len(state["members"])==1 and state["announcements"][0]["markdown"]=="Welcome"
    run("network-post",net,"announcements","forged",user="bob",fail=True)
    def ctl(user,*args,stdin=None):
        data=subprocess.check_output([payload,"--profile",base/user,"--json","--no-ice",*args],text=True,input=stdin,timeout=20)   # loopback only: no public STUN lookup
        return json.loads(data)["result"]
    def wait_status(user,ready):
        deadline=time.monotonic()+20
        while time.monotonic()<deadline:
            status=ctl(user,"status")
            if ready(status):
                return status
            time.sleep(.05)
        raise AssertionError("peer synchronization timed out")
    hosts=[]
    try:
        for user in ("alice","bob"):
            host=subprocess.Popen([payload,"--profile",base/user,"serve"],stdout=subprocess.PIPE,text=True)
            hosts.append(host)
            assert json.loads(host.stdout.readline())["serving"]
        ctl("alice","host")
        code=wait_status("alice",lambda s:s.get("code"))["code"]
        ctl("bob","join",stdin=code+"\n")
        wait_status("alice",lambda s:s["phase"]=="approval")
        ctl("alice","--yes","approve")
        wait_status("alice",lambda s:s["phase"]=="online")
        run("network-post",net,"announcements","Across the tunnel")
        run("network-send",net)
        incoming=wait_status("bob",lambda s:s["incoming"] and s["incoming"]["pending"] and s["incoming"]["id"])
        ctl("bob","--yes","accept",incoming["incoming"]["id"])
        wait_status("bob",lambda s:s["received"] and not s["incoming"])
        state=run("network-receive",net,user="bob")
        assert any(x["markdown"]=="Across the tunnel" for x in state["announcements"])
    finally:
        for host in hosts:
            host.terminate()
            host.wait(timeout=15)
    run("network-export",net,base/"reply",user="bob")
    assert len(run("network-sync",net,base/"reply")["members"])==1
    run("network-revoke",net,"open")
    run("network-export",net,base/"revoked")
    assert not run("network-sync",net,base/"revoked",user="bob")["members"]
    repo,keys,proj=base/"repo",base/"keys",base/"project"
    dist=proj/"dist"
    dist.mkdir(parents=True)
    manifest=proj/"atlas.toml"
    osname={"Darwin":"macos","Linux":"linux","Windows":"windows"}[platform.system()]
    arch="arm64" if platform.machine().lower() in ("arm64","aarch64") else "x64"
    libc='libc = "glibc"\nmin_libc = "2.17"' if osname=="linux" else ""
    manifest.write_text(f'''schema = 1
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
summary = "Signed page"
[launch]
kind = "application"
target = "installed-entry"
default_profile = "standard"
[[launch.profile]]
id = "standard"
label = "Standard"
args = ["--help"]
''',encoding="utf8")
    with zipfile.ZipFile(dist/"atlas.zip","w",zipfile.ZIP_DEFLATED) as z:
        z.write(payload,payload.name)
    run("validate",manifest)
    root=run("init",repo,keys)["root"]
    for version in ("1.0.0","1.1.0"):
        run("publish-native",repo,keys,"launcher",version,exe)
        check=run("check-update",repo,root,"launcher")
        assert check["version"]==version
        run("update",repo,root,"launcher","stale",fail=True)
        run("update",repo,root,"launcher",check["approval"])
    assert run("status",check["root"])["current"]["launcher"]=="1.1.0"
    assert run("rollback",check["root"],"launcher","--confirm")["current"]["launcher"]=="1.0.0"
    if osname=="windows":
        desktop=exe.with_name("Crane.exe")
        run("publish-native",repo,keys,"core","1.0.0",desktop)
        candidate=run("check-update",repo,root,"core")
        run("update",repo,root,"core",candidate["approval"])
    db=sqlite3.connect(base/"alice"/"journal.db")
    try:
        prior=db.execute("PRAGMA user_version").fetchone()[0]
        db.execute("PRAGMA user_version=999")
        repair=run("status",check["root"])
        assert repair["phase"]=="read-only repair" and repair["profile_schema"]==999
        run("rollback",check["root"],"launcher","--confirm",fail=True)
        assert db.execute("PRAGMA user_version").fetchone()[0]==999
        db.execute(f"PRAGMA user_version={prior}")
    finally:
        db.close()
    run("publish",manifest,dist,repo,keys,0)
    out=base/"assets"
    assert run("github-export",repo,out)["assets"]==len(list(out.glob("crane-*")))>3
    args=[repo,root,"studio.atlas","beta"]
    review=run("review",*args)
    assert review["page"]["summary"]=="Signed page"
    run("install",*args,"stale",fail=True)
    assert run("list")==[]
    run("subscribe",*args,review["approval"])
    assert run("updates",repo,root)[0]["version"]=="1.0.0"
    run("subscribe",*args,review["approval"],"auto")
    assert run("refresh-subscriptions")[0]["downloaded"]
    assert run("list")==[]
    staged=next((base/"alice"/"staging").rglob("*.staged"))
    partial=staged.with_suffix(".part")
    partial.write_bytes(staged.read_bytes()[:1024])
    staged.unlink()
    checkpoint=partial.read_bytes()
    plan=run("plan","admin")
    run("apply",plan["approval"],"admin")
    run("list",fail=True)
    assert partial.read_bytes()==checkpoint
    plan=run("plan","admin","studio")
    run("apply",plan["approval"],"admin","studio")
    run("install",*args,review["approval"])
    logs=list(base.rglob("packages.log"))
    assert logs and "Installing studio.atlas" in logs[0].read_text(encoding="utf-8"), logs
    assert "Finished" in logs[0].read_text(encoding="utf-8")
    assert run("updates",repo,root)==[]
    item=run("list")[0]
    assert item["page"]["summary"]=="Signed page"
    slot=[item[k] for k in ("root","publisher","package","branch")]
    run("verify",*slot)
    assert run("launch",*slot)["pid"]>0
    run("withdraw",repo,keys,"studio.atlas","1.0.0")
    run("review",*args,fail=True)
    print("Signed publish, review, installation, launch and two-profile network exchange passed")
