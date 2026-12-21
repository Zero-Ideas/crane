// Native TUF verifier tests. Reviews A to D of docs/distribution/TUF_IMPLEMENTATION.md.
// Repositories are built and signed in-process with throwaway keys.
#include "tuf_fixture.hpp"

static void reviewA(const fs::path& root) {
    std::ifstream in(root / "tests/tuf/canonical-vectors.json", std::ios::binary);
    CHECK(in.good());
    auto vectors = json::parse(in)["vectors"];
    for (auto& v : vectors) CHECK(canonical(parse(v["input"].get<std::string>())) == v["canonical"].get<std::string>());   // independent encoder

    for (const char* bad : {"{\"a\":1,\"a\":2}", "{\"a\":1} x", "{\"a\":1.5}", "{\"a\":1e3}", "{\"a\":01}", "{\"a\":9223372036854775808}",
                            "{\"a\":\"\\ud800\"}", "{\"a\":\"\\udc00x\"}", "\xEF\xBB\xBF{}", "{\"a\":\"\xC0\xAF\"}", "{\"a\":\"\xED\xA0\x80\"}", "{\"a\":\"\xF4\x90\x80\x80\"}",
                            "{\"a\":\"tab\there\"}", "{\"a\":", "{\"a\" 1}", "[1,]", "{'a':1}", "nul"})
        EXPECT(Err::Malformed, parse(bad));
    std::string deep(40, '['); deep += std::string(40, ']');
    EXPECT(Err::Malformed, parse(deep));
    CHECK(parse(std::string(32, '[') + std::string(32, ']')).kind == Value::Arr);
    std::string wide = "[";
    for (int i = 0; i < 1000; ++i) wide += i ? ",0" : "0";
    wide += "]";
    EXPECT(Err::Malformed, parse(wide, 32, 500));
    EXPECT(Err::Malformed, parseTime("2026-02-30T00:00:00Z"));
    EXPECT(Err::Malformed, parseTime("2026-01-01 00:00:00"));
    CHECK(parseTime("1970-01-02T00:00:00Z") == 86400);

    // Thresholds: 2 of 3 accepts two distinct keys and rejects one key repeated.
    Kp a, b, c, outsider;
    json s = {{"_type", "x"}, {"v", 1}};
    KeySet keys;
    for (auto* k : {&a, &b, &c}) { Key key; memcpy(key.pub, k->pk, 32); keys.keys[k->id] = key; }
    RoleSpec spec{{a.id, b.id, c.id}, 2};
    CHECK(countValid(parseEnvelope(sign(s, {&a, &b})), keys, spec) == 2);
    CHECK(countValid(parseEnvelope(sign(s, {&a})), keys, spec) == 1);
    CHECK(countValid(parseEnvelope(sign(s, {&outsider, &a})), keys, spec) == 1);
    auto twice = json::parse(sign(s, {&a}));
    twice["signatures"].push_back(twice["signatures"][0]);
    EXPECT(Err::Malformed, parseEnvelope(twice.dump()));                          // one key repeated is malformed, never double-counted
    auto wrongBody = json::parse(sign(s, {&a, &b}));
    wrongBody["signed"]["v"] = 2;
    CHECK(countValid(parseEnvelope(wrongBody.dump()), keys, spec) == 0);           // signatures bind the signed bytes
    auto badSig = json::parse(sign(s, {&a, &b}));
    badSig["signatures"][0]["sig"] = "zz";
    badSig["signatures"][1]["sig"] = std::string(100, 'a');
    CHECK(countValid(parseEnvelope(badSig.dump()), keys, spec) == 0);              // bad encodings fail quietly
    Repo r(false);                                                                  // unsupported key schemes can never satisfy a threshold
    auto rootJson = json::parse(r.anchor);
    rootJson["signed"]["keys"][r.root.id]["scheme"] = "rsassa-pss-sha256";
    EXPECT(Err::Unsupported, parseRoot(parseEnvelope(rootJson.dump())));
    std::cout << "Review A: codec, canonical vectors, thresholds OK\n";
}

static void reviewB(Env& env) {
    {   // single-signer rotation is rejected, a correct one succeeds and keeps the pinned identity
        Repo r; Kp next;
        auto both = r.rootBody(2, next, r.expires);
        r.files.files["2.root.json"] = sign(both, {&r.root, &next});
        Repository ok(Anchor{r.anchor}, env.store(), r.files, at(NOW));
        auto s = ok.refresh();
        CHECK(ok.storedVersions().at("root") == 2 && s.identity == ok.identity());
        r.files.files["2.root.json"] = sign(both, {&r.root});
        EXPECT(Err::Unsigned, Repository(Anchor{r.anchor}, env.store(), r.files, at(NOW)).refresh());
        r.files.files["2.root.json"] = sign(both, {&next});
        EXPECT(Err::Unsigned, Repository(Anchor{r.anchor}, env.store(), r.files, at(NOW)).refresh());
    }
    {   // skipped version
        Repo r; Kp next;
        r.files.files["2.root.json"] = sign(r.rootBody(3, next, r.expires), {&r.root, &next});
        EXPECT(Err::BadVersion, Repository(Anchor{r.anchor}, env.store(), r.files, at(NOW)).refresh());
    }
    {   // an expired intermediate root may authorize its successor. The final root must be current
        Repo r; Kp k2, k3;
        r.files.files["2.root.json"] = sign(r.rootBody(2, k2, NOW - DAY), {&r.root, &k2});
        r.files.files["3.root.json"] = sign(r.rootBody(3, k3, NOW + 7 * DAY), {&k2, &k3});
        Repository ok(Anchor{r.anchor}, env.store(), r.files, at(NOW));
        ok.refresh();
        CHECK(ok.storedVersions().at("root") == 3);
        Repo e; Kp x;
        e.files.files["2.root.json"] = sign(e.rootBody(2, x, NOW - DAY), {&e.root, &x});
        EXPECT(Err::Expired, Repository(Anchor{e.anchor}, env.store(), e.files, at(NOW)).refresh());
    }
    {   // a refused read is never the end of the chain. Neither is a transport failure or an exhausted budget
        Repo r;
        r.files.denied.insert("2.root.json");
        EXPECT(Err::Denied, Repository(Anchor{r.anchor}, env.store(), r.files, at(NOW)).refresh());
        r.files.denied.clear(); r.files.offline.insert("2.root.json");
        EXPECT(Err::Transport, Repository(Anchor{r.anchor}, env.store(), r.files, at(NOW)).refresh());
        r.files.offline.clear();
        Kp k2, k3, k4;
        r.files.files["2.root.json"] = sign(r.rootBody(2, k2, r.expires), {&r.root, &k2});
        r.files.files["3.root.json"] = sign(r.rootBody(3, k3, r.expires), {&k2, &k3});
        r.files.files["4.root.json"] = sign(r.rootBody(4, k4, r.expires), {&k3, &k4});
        auto p = at(NOW);
        p.maxRootRotations = 3;
        EXPECT(Err::Budget, Repository(Anchor{r.anchor}, env.store(), r.files, p).refresh());
        p.maxRootRotations = 4;
        Repository fine(Anchor{r.anchor}, env.store(), r.files, p);
        fine.refresh();
        CHECK(fine.storedVersions().at("root") == 4);
    }
    {   // isolation and recovery: another repository's store, a corrupt root, a missing root in an initialized store
        Repo r, other;
        auto dir = env.store();
        Repository(Anchor{r.anchor}, dir, r.files, at(NOW)).refresh();
        EXPECT(Err::Storage, Repository(Anchor{other.anchor}, dir, other.files, at(NOW)).refresh());
        { std::ofstream(dir / "root.json", std::ios::binary | std::ios::trunc) << "garbage"; }
        EXPECT(Err::Storage, Repository(Anchor{r.anchor}, dir, r.files, at(NOW)).refresh());
        fs::remove(dir / "root.json");
        EXPECT(Err::Storage, Repository(Anchor{r.anchor}, dir, r.files, at(NOW)).refresh());   // never silently resets to the built-in root
        auto locked = env.store();
        Repository a(Anchor{r.anchor}, locked, r.files, at(NOW));
        r.files.onFetch = [&] {                                      // a second refresh while the first is running
            r.files.onFetch = nullptr;
            EXPECT(Err::Storage, Repository(Anchor{r.anchor}, locked, r.files, at(NOW)).refresh());
        };
        a.refresh();
        r.files.onFetch = nullptr;
        Repository(Anchor{r.anchor}, locked, r.files, at(NOW)).refresh();   // and a later one is fine: the lock is not held between operations
    }
    {   // crash at each point of a rotation that replaces the timestamp key. The cached timestamp must not survive it
        for (const char* point : {"root-written", "invalidation-pending", "invalidation-done"}) {
            Repo r; Kp k2;
            auto dir = env.store();
            { Repository first(Anchor{r.anchor}, dir, r.files, at(NOW)); first.refresh(); }
            CHECK(fs::exists(dir / "timestamp.json"));
            Kp newTimestamp;
            auto body = r.rootBody(2, k2, r.expires);
            body["keys"][newTimestamp.id] = newTimestamp.entry();
            body["roles"]["timestamp"] = role({&newTimestamp}, 1);
            r.files.files["2.root.json"] = sign(body, {&r.root, &k2});
            r.timestamp = newTimestamp; r.timestampVersion = 5; r.publish();
            Store::failpoint = [&](const char* p) { if (std::string(p) == point) throw Error(Err::Storage, "simulated crash"); };
            EXPECT(Err::Storage, Repository(Anchor{r.anchor}, dir, r.files, at(NOW)).refresh());
            Store::failpoint = nullptr;
            Repository again(Anchor{r.anchor}, dir, r.files, at(NOW));
            again.refresh();                                         // recovery completes first, then the refresh succeeds
            auto v = again.storedVersions();
            CHECK(v.at("root") == 2 && v.at("timestamp") == 5);
            CHECK(!fs::exists(dir / "pending"));
        }
        Repo r; auto dir = env.store();                              // a pending record whose root never landed deletes nothing
        Repository(Anchor{r.anchor}, dir, r.files, at(NOW)).refresh();
        { std::ofstream(dir / "pending", std::ios::binary) << "2\ntimestamp.json"; }
        Repository(Anchor{r.anchor}, dir, r.files, at(NOW)).refresh();
        CHECK(fs::exists(dir / "timestamp.json"));
    }
    std::cout << "Review B: root chain, rotation, recovery and isolation OK\n";
}

static void reviewC(Env& env) {
    {   // a repeated timestamp is benign. Replaying an older one after restart is a rollback
        Repo r;
        auto dir = env.store();
        { Repository a(Anchor{r.anchor}, dir, r.files, at(NOW)); a.refresh(); }
        { Repository b(Anchor{r.anchor}, dir, r.files, at(NOW)); b.refresh(); CHECK(b.storedVersions().at("timestamp") == 1); }
        auto old = r.files.files["timestamp.json"];
        r.timestampVersion = 2; r.publish();
        { Repository c(Anchor{r.anchor}, dir, r.files, at(NOW)); c.refresh(); CHECK(c.storedVersions().at("timestamp") == 2); }
        r.files.files["timestamp.json"] = old;
        EXPECT(Err::BadVersion, Repository(Anchor{r.anchor}, dir, r.files, at(NOW)).refresh());
    }
    {   // expired metadata cannot approve anything, fresh or cached
        Repo r;
        auto dir = env.store();
        Repository(Anchor{r.anchor}, dir, r.files, at(NOW)).refresh();
        EXPECT(Err::Expired, Repository(Anchor{r.anchor}, dir, r.files, at(NOW + 8 * DAY)).refresh());
        Repo fresh;
        EXPECT(Err::Expired, Repository(Anchor{fresh.anchor}, env.store(), fresh.files, at(NOW + 8 * DAY)).refresh());
    }
    {   // snapshot bytes changed in transit
        Repo r;
        r.files.files["1.snapshot.json"][r.files.files["1.snapshot.json"].size() / 2] ^= 1;
        EXPECT(Err::LengthOrHash, Repository(Anchor{r.anchor}, env.store(), r.files, at(NOW)).refresh());
    }
    {   // a newer snapshot that omits a role the client already knows
        Repo r;
        auto dir = env.store();
        Repository(Anchor{r.anchor}, dir, r.files, at(NOW)).refresh();
        r.snapshotVersion = 2; r.timestampVersion = 2; r.publish();
        auto sn = json::parse(r.files.files["2.snapshot.json"]);
        sn["signed"]["meta"].erase("studio.json");
        auto snapBytes = sign(sn["signed"], {&r.snapshot});
        r.files.files["2.snapshot.json"] = snapBytes;
        auto ts = json::parse(r.files.files["timestamp.json"]);
        ts["signed"]["meta"]["snapshot.json"] = {{"version", 2}, {"length", snapBytes.size()}, {"hashes", hashesOf(snapBytes)}};
        r.files.files["timestamp.json"] = sign(ts["signed"], {&r.timestamp});
        EXPECT(Err::Repository, Repository(Anchor{r.anchor}, dir, r.files, at(NOW)).refresh());
    }
    {   // a snapshot that lowers a role version
        Repo r; r.targetsVersion = 3; r.publish();
        auto dir = env.store();
        Repository(Anchor{r.anchor}, dir, r.files, at(NOW)).refresh();
        r.targetsVersion = 2; r.snapshotVersion = 2; r.timestampVersion = 2; r.publish();
        EXPECT(Err::BadVersion, Repository(Anchor{r.anchor}, dir, r.files, at(NOW)).refresh());
    }
    {   // a corrupted cache is only a candidate: it is rechecked and replaced from the repository
        Repo r; auto dir = env.store();
        Repository(Anchor{r.anchor}, dir, r.files, at(NOW)).refresh();
        { std::ofstream(dir / "targets.json", std::ios::binary | std::ios::trunc) << "{}"; }
        Repository again(Anchor{r.anchor}, dir, r.files, at(NOW));
        auto s = again.refresh();
        CHECK(again.lookup(s, "apps/atlas.bin").found);
    }
    {   // ordinary snapshots use unprefixed names, and a consistent repository never falls back to them
        Repo r; r.consistent = false; r.reanchor();
        Repository ok(Anchor{r.anchor}, env.store(), r.files, at(NOW));
        CHECK(ok.lookup(ok.refresh(), "apps/atlas.bin").found);
        Repo c; Files only;
        only.files = c.files.files;
        only.files["snapshot.json"] = only.files["1.snapshot.json"];
        only.files.erase("1.snapshot.json");
        EXPECT(Err::Missing, Repository(Anchor{c.anchor}, env.store(), only, at(NOW)).refresh());
    }
    std::cout << "Review C: timestamp, snapshot and targets transitions OK\n";
}

static void reviewD(Env& env) {
    {   // delegated lookup, outside scope, escaping and unsafe paths
        Repo r;
        r.studio().extra = {{"private/outside.bin", entryFor("abc")}};
        r.publish();
        Repository repo(Anchor{r.anchor}, env.store(), r.files, at(NOW));
        auto s = repo.refresh();
        auto hit = repo.lookup(s, "apps/atlas.bin");
        CHECK(hit.found && hit.descriptor.chain == std::vector<std::string>({"targets", "studio"}) && hit.descriptor.length == (int64_t)r.payload.size());
        CHECK(!repo.lookup(s, "private/outside.bin").found);                       // signed by the delegate, but outside its paths
        CHECK(!repo.lookup(s, "apps/missing.bin").found);
        for (const char* bad : {"../apps/atlas.bin", "/apps/atlas.bin", "apps//atlas.bin", "apps\\atlas.bin", "apps/./atlas.bin", ""}) EXPECT(Err::Malformed, repo.lookup(s, bad));
        Repo e;                                                                     // an entry that tries to escape is rejected at parse time
        e.studio().extra = {{"apps/../../etc/x", entryFor("x")}};
        e.publish();
        Repository er(Anchor{e.anchor}, env.store(), e.files, at(NOW));
        EXPECT(Err::Malformed, er.lookup(er.refresh(), "apps/atlas.bin"));
    }
    {   // final bytes: same size, one byte changed. Length alone is not authorization
        Repo r;
        Repository repo(Anchor{r.anchor}, env.store(), r.files, at(NOW));
        auto s = repo.refresh();
        auto d = repo.lookup(s, "apps/atlas.bin").descriptor;
        auto good = env.base / "good.bin", bad = env.base / "bad.bin", shortFile = env.base / "short.bin";
        { std::ofstream(good, std::ios::binary) << r.payload; }
        { auto p = r.payload; p.back() ^= 1; std::ofstream(bad, std::ios::binary) << p; }
        { std::ofstream(shortFile, std::ios::binary) << "x"; }
        repo.verify(d, good);
        EXPECT(Err::LengthOrHash, repo.verify(d, bad));
        EXPECT(Err::LengthOrHash, repo.verify(d, shortFile));
        repo.revalidate(d);                                                         // nothing changed: still authorized
        auto s2 = repo.refresh();                                                   // trust moved on: the old plan is void
        EXPECT(Err::Stale, repo.revalidate(d));
        EXPECT(Err::Stale, repo.lookup(s, "apps/atlas.bin"));                       // a stale session cannot authorize anything
        auto d2 = repo.lookup(s2, "apps/atlas.bin").descriptor;
        int64_t clock = NOW;
        Policy p; p.clock = [&clock] { return clock; };
        Repository timed(Anchor{r.anchor}, env.store(), r.files, p);
        auto d3 = timed.lookup(timed.refresh(), "apps/atlas.bin").descriptor;
        timed.revalidate(d3);
        clock = NOW + 8 * DAY;
        EXPECT(Err::Expired, timed.revalidate(d3));                                 // expired: no fresh install may be approved
        Repo other;                                                                 // a descriptor never authorizes another repository
        Repository o(Anchor{other.anchor}, env.store(), other.files, at(NOW));
        o.refresh();
        EXPECT(Err::Stale, o.revalidate(d2));
    }
    {   // sibling order and terminating delegations
        Repo r(false);
        Delegated first; first.name = "first"; first.paths = json::array({"apps/*"}); first.withAtlas = true;
        Delegated second; second.name = "second"; second.paths = json::array({"apps/*"});
        second.extra = {{"apps/second.bin", entryFor("second only")}};
        r.delegated.push_back(std::move(first)); r.delegated.push_back(std::move(second));
        r.publish();
        {
            Repository repo(Anchor{r.anchor}, env.store(), r.files, at(NOW));
            auto s = repo.refresh();
            auto a = repo.lookup(s, "apps/atlas.bin");
            CHECK(a.found && a.descriptor.chain.back() == "first");                 // the first-declared role answers
            auto b = repo.lookup(s, "apps/second.bin");
            CHECK(b.found && b.descriptor.chain.back() == "second");                // a miss falls through to the next sibling
        }
        r.delegated[0].terminating = true;                                          // now the first role ends the search
        r.targetsVersion = 2; r.snapshotVersion = 2; r.timestampVersion = 2;
        r.publish();
        Repository t(Anchor{r.anchor}, env.store(), r.files, at(NOW));
        auto s = t.refresh();
        CHECK(t.lookup(s, "apps/atlas.bin").found);
        CHECK(!t.lookup(s, "apps/second.bin").found);
        auto reqs = t.requests();
        CHECK(std::find(reqs.begin(), reqs.end(), "1.second.json") == reqs.end());   // never even consulted
    }
    {   // a delegation cycle cannot loop and the traversal budget holds
        Repo r(false);
        Delegated a; a.name = "a"; a.paths = json::array({"x/*"});
        Delegated b; b.name = "b"; b.paths = json::array({"x/*"});
        r.delegated.push_back(std::move(a)); r.delegated.push_back(std::move(b));
        r.publish();
        Repository repo(Anchor{r.anchor}, env.store(), r.files, at(NOW));
        auto s = repo.refresh();
        CHECK(!repo.lookup(s, "x/anything").found);
    }
    {   // a role that cannot be loaded is an error, never an empty role
        Repo r; r.files.files.erase("1.studio.json");
        Repository repo(Anchor{r.anchor}, env.store(), r.files, at(NOW));
        auto s = repo.refresh();
        EXPECT(Err::Missing, repo.lookup(s, "apps/atlas.bin"));
        Repo t;                                                                     // a role whose bytes changed is caught by the snapshot hash
        t.files.files["1.studio.json"][5] ^= 1;
        Repository r2(Anchor{t.anchor}, env.store(), t.files, at(NOW));
        EXPECT(Err::LengthOrHash, r2.lookup(r2.refresh(), "apps/atlas.bin"));
        Repo u;                                                                     // a role signed by the wrong key fails its threshold
        Kp wrong;
        auto good = json::parse(u.files.files["1.studio.json"]);
        u.files.files["1.studio.json"] = sign(good["signed"], {&wrong});
        auto sn = json::parse(u.files.files["1.snapshot.json"]);
        sn["signed"]["meta"]["studio.json"] = {{"version", 1}, {"length", u.files.files["1.studio.json"].size()}, {"hashes", hashesOf(u.files.files["1.studio.json"])}};
        auto snapBytes = sign(sn["signed"], {&u.snapshot});
        u.files.files["1.snapshot.json"] = snapBytes;
        auto ts = json::parse(u.files.files["timestamp.json"]);
        ts["signed"]["meta"]["snapshot.json"] = {{"version", 1}, {"length", snapBytes.size()}, {"hashes", hashesOf(snapBytes)}};
        u.files.files["timestamp.json"] = sign(ts["signed"], {&u.timestamp});
        Repository r3(Anchor{u.anchor}, env.store(), u.files, at(NOW));
        EXPECT(Err::Unsigned, r3.lookup(r3.refresh(), "apps/atlas.bin"));
    }
    {   // unsupported profiles fail closed
        Repo r;
        r.extraDelegations.push_back({{"name", "x"}, {"keyids", json::array({r.studio().key.id})}, {"threshold", 1}, {"paths", json::array({"a/[b]"})}});
        r.publish();
        EXPECT(Err::Unsupported, Repository(Anchor{r.anchor}, env.store(), r.files, at(NOW)).refresh());
        Repo h;
        h.studio().extra = {{"apps/sha512.bin", {{"length", 1}, {"hashes", {{"sha512", std::string(128, 'a')}}}}}};
        h.publish();
        Repository hr(Anchor{h.anchor}, env.store(), h.files, at(NOW));
        EXPECT(Err::Unsupported, hr.lookup(hr.refresh(), "apps/atlas.bin"));
    }
    std::cout << "Review D: delegation and artifact verification OK\n";
}

int main(int argc, char** argv) {
    if (sodium_init() < 0) return 1;
    try {
        fs::path root = argc > 1 ? fs::path(argv[1]) : fs::current_path();
        Env env;
        reviewA(root);
        reviewB(env);
        reviewC(env);
        reviewD(env);
        std::cout << checks << " checks passed\n";
    } catch (const std::exception& e) { std::cerr << "FAILED: " << e.what() << "\n"; return 1; }
    return 0;
}
