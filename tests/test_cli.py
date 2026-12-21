"""cranectl end to end: two real engine processes, driven only through the CLI."""
import json, os, subprocess, sys, tempfile, time
from pathlib import Path

ctl = str(Path(sys.argv[1]).resolve())
root = Path(tempfile.mkdtemp(prefix="CraneCli-"))
a, b = root / "a", root / "b"


def run(profile, *args, stdin=None, expect=0):
    r = subprocess.run([ctl, "--profile", str(profile), "--json", "--no-ice", *args], input=stdin, capture_output=True, text=True, timeout=30)   # loopback only: no public STUN lookup
    assert r.returncode == expect, f"{args}: exit {r.returncode}, wanted {expect}\n{r.stdout}\n{r.stderr}"
    return json.loads(r.stdout) if r.stdout.strip() else None


def until(profile, pred, what):
    end = time.time() + 30
    while time.time() < end:
        s = run(profile, "status")["result"]
        if pred(s):
            return s
        time.sleep(0.05)
    raise AssertionError("timed out: " + what)


# No engine: a clear error and its own exit code.
r = run(a, "status", expect=5)
assert r["error"]["code"] == "ENGINE_NOT_RUNNING"

procs = []
try:
    c = root / "c"
    for p in (a, b, c):
        p.mkdir(parents=True)
        procs.append(subprocess.Popen([ctl, "--profile", str(p), "serve"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True))
    for pr in procs:
        assert json.loads(pr.stdout.readline())["serving"] is True

    run(a, "host", "--name", "Alice")   # LAN mode: the engine learns its address on its own
    code = until(a, lambda s: s["phase"] == "waiting" and s.get("code"), "host waiting")["code"]
    run(b, "join", "--name", "Bob", stdin=code + "\n")
    until(a, lambda s: s["phase"] == "approval", "approval")

    # Noninteractive without consent: no change, exit 3, and a review of what would be approved.
    r = run(a, "--no-input", "approve", expect=3)
    assert r["error"]["code"] == "APPROVAL_REQUIRED" and r["error"]["review"]["peer"] == "Bob"
    assert run(a, "status")["result"]["phase"] == "approval"
    run(a, "--yes", "approve")
    until(a, lambda s: s["phase"] == "online", "A online")
    until(b, lambda s: s["phase"] == "online", "B online")

    src = root / "hello.txt"
    src.write_text("hello from the cli")
    run(a, "offer", str(src), "--key", "send-1")
    again = run(a, "offer", str(src), "--key", "send-1")          # a retry is not a second send
    assert again.get("replayed") is True
    s = until(b, lambda s: s["incoming"] and s["incoming"]["pending"] and s["incoming"]["id"], "pending offer")
    job = s["incoming"]["id"]
    rev = s["incoming"]["revision"]

    run(b, "--no-input", "accept", job, expect=3)
    r = run(b, "--yes", "--rev", str(rev + 5), "accept", job, expect=4)
    assert r["error"]["code"] == "STALE_REVISION"
    run(b, "--yes", "--rev", str(rev), "accept", job)
    until(b, lambda s: not s["incoming"] and s["received"], "delivered")
    until(a, lambda s: not s["outgoing"], "sender idle")
    jobs = run(b, "jobs", "--state", "completed")["result"]["jobs"]
    assert len(jobs) == 1 and jobs[0]["title"] == "hello.txt", jobs
    assert (Path(jobs[0]["location"]) / "hello.txt").read_text() == "hello from the cli"
    ev = run(b, "events", "--after", "0")["result"]
    assert ev["events"] and ev["cursor"] >= ev["events"][-1]["seq"]
    assert run(b, "events", "--after", "99999", expect=4)["error"]["code"] == "CURSOR_EXPIRED"

    run(a, "close")
    until(a, lambda s: s["phase"] == "idle", "closed")
    until(b, lambda s: s["phase"] == "idle", "peer closed after first tunnel")

    # The internet path: no same-network listener, so the joiner's reply code goes back to the host by hand.
    run(a, "host", "--name", "Alice", "--address", "192.0.2.1")   # binding fails: nothing is delivered locally
    s = until(a, lambda s: s["phase"] == "waiting" and s.get("code"), "direct host waiting")
    assert s["via"] == "direct" and not s["endpoint"], s
    run(b, "join", "--name", "Bob", stdin=s["code"] + "\n")
    reply = until(b, lambda s: s.get("reply"), "reply code")["reply"]
    r = run(a, "answer", stdin=s["code"] + "\n", expect=1)          # an invite is not a reply
    assert "invite code" in r["error"]["message"], r
    run(a, "answer", stdin=reply + "\n")
    until(a, lambda s: s["phase"] == "approval" and s["peer"] == "Bob", "approval after reply")
    run(a, "--yes", "approve")
    until(a, lambda s: s["phase"] == "online", "A online by reply code")
    until(b, lambda s: s["phase"] == "online" and "reply" not in s, "B online by reply code")
    run(a, "close")
    until(a, lambda s: s["phase"] == "idle", "closed")

    def group_wait(command, predicate, *args):
        deadline = time.monotonic()+15
        while time.monotonic()<deadline:
            row=run(a, command, *args)["result"]
            if predicate(row):
                return row
            time.sleep(.05)
        raise AssertionError(command+" timeout")

    until(b,lambda s:s["phase"]=="idle","peer closed")
    ids=[]
    for recipient, name in [(b,"Bob"),(c,"Charlie")]:
        sid=run(a,"group-host","--name","Alice")["result"]["session"]
        ids.append(sid)
        def phase(value):
            return group_wait("group-list",lambda s:any(
                r["session"]==sid and r["phase"]==value for r in s["sessions"]))
        code=next(r["code"] for r in phase("waiting")["sessions"] if r["session"]==sid)
        run(recipient,"join","--name",name,stdin=code+"\n")
        phase("approval")
        run(a,"--no-input","group-approve",sid,expect=3)
        run(a,"--yes","group-approve",sid)
        phase("online")
    delivery=run(a,"group-offer",",".join(ids),str(src))["result"]["delivery"]
    for peer,choice in [(b,"accept"),(c,"decline")]:
        incoming=until(peer,lambda s:s["incoming"] and s["incoming"]["pending"] and s["incoming"]["id"],"group offer")
        run(peer,"--yes",choice,incoming["incoming"]["id"])
    outcomes=group_wait("group-status",lambda s:s["finished"],delivery)["recipients"]
    assert {r["peer"]:r["state"] for r in outcomes}=={"Bob":"completed","Charlie":"declined"},outcomes
    for sid in ids:
        run(a,"group-close",sid)

    # Logs never carry the join code.
    for pr in procs:
        pr.terminate()
    for pr in procs:
        err = pr.communicate(timeout=20)[1]
        assert code not in err, "join code leaked into engine logs"
        assert reply not in err, "reply code leaked into engine logs"
    procs = []
    print("cranectl end to end OK")
finally:
    for pr in procs:
        pr.kill()
