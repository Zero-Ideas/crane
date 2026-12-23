"""Networks that stay current by themselves, friend requests, messages and files between friends, end to end.

Each person is a separate profile. "network-live" stands in for an open Crane window; killing it is closing Crane.
"""
import json, os, subprocess, sys, tempfile, time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mailbox_server  # noqa: E402

exe = Path(sys.argv[1]).resolve()
if len(sys.argv) > 2:                       # a real meeting point
    server, url = None, sys.argv[2]
else:
    server, url = mailbox_server.start()
env = dict(os.environ, CRANE_RENDEZVOUS=url, CRANE_LOOPBACK_ONLY="1", CRANE_UPDATE_SOURCE="off")
live = {}
try:
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
        base = Path(tmp)
        said = []

        def run(user, *args, fail=False):
            p = subprocess.run([exe, "--profile", base/user, *map(str, args)], text=True, encoding="utf8",
                               capture_output=True, timeout=90, env=env)
            said.append(p.stderr)
            if (p.returncode != 0) != fail:
                raise AssertionError((args, user, p.returncode, p.stderr, p.stdout))
            return p.stderr + p.stdout if fail else json.JSONDecoder().raw_decode(p.stdout.strip())[0]

        def opens(*users):
            for u in users:
                live[u] = subprocess.Popen([exe, "--profile", base/u, "network-live", "200"], env=env,
                                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

        def closes(*users):
            for u in users:
                p = live.pop(u)
                assert p.poll() is None, (u, "stopped by itself", p.returncode)
                p.kill()
                p.wait()

        def until(what, f, seconds=25):
            start = time.time()
            while True:
                got = f()
                if got:
                    print(f"{what}: {time.time() - start:.1f} s", flush=True)
                    return got
                assert time.time() - start < seconds, what
                time.sleep(0.1)

        def people(u): return run(u, "network-people")
        def names(u): return sorted(f["name"] for f in people(u)["friends"])
        def last(u, who): return (run(u, "network-messages", ids[who]) or [{}])[-1]

        users = {"alice": ["admin", "studio", "packages"], "bob": ["networks", "packages"], "carol": ["networks"]}
        for u, features in users.items():
            run(u, "apply", run(u, "plan", *features)["approval"], *features)
            run(u, "network-set-name", u.capitalize())
        ids = {u: people(u)["id"] for u in users}
        net = run("alice", "network-create", "Family")["network"]
        for u in ("bob", "carol"):
            share = run("alice", "network-share", net)
            joining = run(u, "network-redeem", share["code"])
            assert run("alice", "network-check", share["invite"], 10)["stage"] == "approve"
            run("alice", "network-let-in", share["invite"], "yes")
            assert run(u, "network-check", joining["invite"], 10)["stage"] == "joined"

        # ---- a network keeps itself current ----
        opens("alice", "bob")
        run("alice", "network-post", net, "announcements", "Dinner on Friday")
        until("announcement reaches an open member", lambda: "Dinner on Friday" in str(run("bob", "network-show", net)))
        run("alice", "network-bind", net, "alice", "alice.album", "stable", "Photos")
        until("package reaches an open member",
              lambda: [p for p in run("bob", "network-packages", net) if p["package"] == "alice.album"])
        closes("alice", "bob")
        assert "Dinner" not in str(run("carol", "network-show", net))
        opens("carol")                      # nobody else is there any more
        until("news waits for a member who was away", lambda: "Dinner on Friday" in str(run("carol", "network-show", net)))
        assert [p for p in run("carol", "network-packages", net) if p["package"] == "alice.album"]
        closes("carol")

        # Hidden unless you choose otherwise.
        opens("alice")
        run("alice", "network-visibility", net, "on")
        seen = run("bob", "network-live", 3)["online"][net]
        assert [(p["name"], p["you"]) for p in seen] == [("Alice", False)], seen
        run("alice", "network-visibility", net, "off")
        assert run("bob", "network-live", 3)["online"][net] == []
        closes("alice")

        # ---- friends by code ----
        code = people("carol")["code"]
        assert code.startswith("friend-") and len(code.replace("-", "")) == 62, code
        wrong = code[:-1] + ("a" if code[-1] != "a" else "b")
        assert "Check the friend code" in run("bob", "network-friend-add", wrong, fail=True)
        assert "your own code" in run("carol", "network-friend-add", code, fail=True)
        assert run("bob", "network-friend-add", code)["waiting"]
        assert names("bob") == [] and len(people("bob")["out"]) == 1
        run("bob", "network-message", ids["carol"], "hi", fail=True)     # not before the answer
        opens("bob", "carol")
        ask = until("friend request arrives", lambda: people("carol")["in"])[0]
        assert ask["name"] == "Bob" and ask["id"] == ids["bob"], ask
        run("carol", "network-friend-answer", ask["rid"], "yes")
        until("the answer arrives", lambda: names("bob") == ["Carol"])
        assert names("carol") == ["Bob"] and people("bob")["out"] == [] and people("carol")["in"] == []

        # ---- friends from the member list ----
        device = run("bob", "network-show", net)["you"]
        run("alice", "network-friend-add", net, device, "Bob")
        opens("alice")
        ask = until("request through the network", lambda: people("bob")["in"])[0]
        assert (ask["name"], ask["net"], ask["id"]) == ("Alice", net, ids["alice"]), ask
        run("bob", "network-friend-answer", ask["rid"], "no")
        assert people("bob")["in"] == [] and names("bob") == ["Carol"]
        run("bob", "network-friend-add", net, run("alice", "network-show", net)["admin"], "Alice")   # changed their mind
        until("both asked: friends", lambda: names("alice") == ["Bob"] and names("bob") == ["Alice", "Carol"])
        assert people("alice")["friends"][0]["devices"] == {net: device}

        # ---- messages ----
        run("bob", "network-message", ids["carol"], "Hello Carol \u2603\nsecond line")
        until("message arrives", lambda: last("carol", "bob").get("text") == "Hello Carol \u2603\nsecond line")
        until("marked delivered", lambda: last("bob", "carol").get("got"))
        assert people("carol")["friends"][0]["unread"] == 1
        closes("carol")
        for i in range(5):
            run("bob", "network-message", ids["carol"], f"while away {i}")
        assert last("bob", "carol")["sent"] and not last("bob", "carol").get("got")
        closes("bob")
        opens("carol")
        until("messages wait for somebody away",
              lambda: [m["text"] for m in run("carol", "network-messages", ids["bob"])][-5:] == [f"while away {i}" for i in range(5)])
        assert len(run("carol", "network-messages", ids["bob"])) == 6, "each once"

        # ---- files ----
        trip = base/"trip"
        (trip/"day one"/"raw").mkdir(parents=True)
        (trip/"empty").mkdir()
        (trip/"none.txt").write_bytes(b"")
        (trip/"day one"/"raw"/"big.bin").write_bytes(os.urandom(48 << 20))
        for i in range(30):
            (trip/"day one"/f"{i}.txt").write_text(f"note {i}")
        (base/"list.txt").write_text("milk")
        run("bob", "network-send-files", ids["carol"], trip, base/"list.txt")
        offer = until("file offer arrives", lambda: (m := last("carol", "bob")).get("files") and m)
        assert offer["files"]["count"] == 33 and [i["name"] for i in offer["files"]["items"]] == ["trip", "list.txt"], offer
        run("carol", "network-take-files", ids["bob"], offer["id"])      # Bob is closed: it starts once he is back
        time.sleep(2)
        opens("bob")
        big = base/"carol"/"people"/"incoming"/offer["id"]/"trip"/"day one"/"raw"/"big.bin"
        until("download starts when they're back", lambda: big.exists() and big.stat().st_size > 1 << 20, 40)
        closes("carol")                     # in the middle
        part = big.stat().st_size if big.exists() else None
        print("stopped at", part)
        opens("carol")
        got = until("download finishes after closing Crane", lambda: (m := last("carol", "bob"))["files"].get("state") == "done" and m, 60)
        to = Path(got["files"]["folder"])
        def tree(d): return {p.relative_to(d).as_posix(): p.read_bytes() if p.is_file() else None for p in d.rglob("*")}
        assert tree(to/"trip") == tree(trip) and (to/"list.txt").read_text() == "milk"
        until("the sender is told", lambda: last("bob", "carol")["files"].get("state") == "taken")
        assert not list((base/"bob"/"people"/"shares").glob("*"))

        # Declined, taken back, and changed after sending.
        run("bob", "network-send-files", ids["carol"], base/"list.txt")
        offer = until("second offer", lambda: (m := last("carol", "bob"))["id"] != offer["id"] and m)
        run("carol", "network-stop-files", ids["bob"], offer["id"])
        until("declined", lambda: last("bob", "carol")["files"].get("state") == "declined")
        run("bob", "network-send-files", ids["carol"], base/"list.txt")
        offer = until("third offer", lambda: (m := last("carol", "bob"))["id"] != offer["id"] and m)
        run("bob", "network-stop-files", ids["carol"], offer["id"])
        until("taken back", lambda: last("carol", "bob")["files"].get("state") == "withdrawn")
        assert "already answered" in run("carol", "network-take-files", ids["bob"], offer["id"], fail=True)
        run("bob", "network-send-files", ids["carol"], base/"list.txt")
        offer = until("fourth offer", lambda: (m := last("carol", "bob"))["id"] != offer["id"] and m)
        (base/"list.txt").write_text("bread and butter")
        run("carol", "network-take-files", ids["bob"], offer["id"])
        until("changed files are refused", lambda: last("carol", "bob")["files"].get("state") == "changed", 40)

        # ---- no longer friends ----
        run("carol", "network-friend-remove", ids["bob"])
        until("both sides forget", lambda: names("bob") == ["Alice"])
        assert names("carol") == []
        assert "only write to friends" in run("bob", "network-message", ids["carol"], "hello?", fail=True)
        closes("alice", "bob", "carol")

        # Codes and keys stay out of everything that is logged.
        secrets = [offer["files"]["code"]]
        logs = [p for u in users for p in (base/u).rglob("*.log")]
        text = "".join(said) + "".join(p.read_text(errors="replace") for p in logs)
        assert not [s for s in secrets if s in text] and "Hello Carol" not in text
        print("people: ok")
finally:
    for p in live.values():
        p.kill()
        p.wait()
    if server:
        server.shutdown()
