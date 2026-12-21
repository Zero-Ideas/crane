// PR 13 tests: GitHub and peer sources together, switching, restrictions at reservation and commit, seeding consent.
#include "tuf_fixture.hpp"
#include "swarm.hpp"
using namespace crane;
using namespace crane::distribution;
using crane::tuf::Err;
using namespace std::chrono_literals;

static const size_t CHUNK = 1024, CHUNKS = 8;

struct Blob : release::TargetSource {
    std::string data;
    std::set<size_t> corrupt;                 // chunk indexes this source corrupts
    bool offline = false;
    int served = 0, failAfter = -1;
    std::function<void()> onRead;
    std::string readRange(const std::string&, uint64_t off, uint64_t len) override {
        if (onRead) onRead();
        if (offline || (failAfter >= 0 && served >= failAfter)) throw tuf::Error(Err::Transport, "unreachable");
        ++served;
        auto out = data.substr(off, len);
        if (corrupt.count(off / CHUNK) && !out.empty()) out[0] ^= 1;
        return out;
    }
};

static std::string bytes() { std::string s(CHUNK * CHUNKS, '\0'); for (size_t i = 0; i < s.size(); ++i) s[i] = char(i * 131 + (i >> 8)); return s; }

struct Fixture {
    Repo repo;
    std::string payload = bytes();
    std::unique_ptr<tuf::Repository> client;
    tuf::Descriptor d;
    static fs::path base() { static auto b = fs::canonical(fs::temp_directory_path()) / ("CraneDist-" + std::to_string(randombytes_random())); fs::create_directories(b); return b; }
    Fixture() {
        json sums = json::array();
        for (size_t i = 0; i < payload.size(); i += CHUNK) sums.push_back(sha256Hex(payload.substr(i, CHUNK)));
        json e = entryFor(payload);
        e["custom"] = {{"chunks", {{"size", CHUNK}, {"sha256", sums}}}};
        repo.studio().paths = json::array({"apps/*/*"});
        repo.studio().withAtlas = false;
        repo.studio().extra = {{"apps/pkg/app.bin", e}};
        repo.publish();
        static int n = 0;
        tuf::Policy policy; policy.clock = [] { return NOW; };
        client = std::make_unique<tuf::Repository>(tuf::Anchor{repo.anchor}, base() / ("trust" + std::to_string(++n)), repo.files, policy);
        d = client->lookup(client->refresh(), "apps/pkg/app.bin").descriptor;
    }
    std::pair<fs::path, release::StageResult> stage(release::TargetSource& source, const std::string& name) {
        release::Stager stager(*client, source, base() / name);
        auto r = stager.stage(d);
        return {r.file, r};
    }
    fs::path dir(const std::string& name) { return base() / name; }
};
static Job publicJob(Fixture& f) { Job j; j.descriptor = f.d; j.audience = "public"; return j; }

int main() {
    if (sodium_init() < 0) return 1;
    try {
        {   // both sources contribute, and losing either one in turn still finishes
            Fixture f;
            Blob github, peer; github.data = peer.data = f.payload;
            Swarm both(publicJob(f), {{"github", "github", Scope::Public, "", &github}, {"peer-1", "peer", Scope::Public, "", &peer}});
            auto r = f.stage(both, "s1");
            CHECK(r.second.fetchedBytes == f.payload.size());
            CHECK(both.stats().at("github").chunks > 0 && both.stats().at("peer-1").chunks > 0 && both.stats().at("github").chunks + both.stats().at("peer-1").chunks == CHUNKS);

            Fixture g;
            Blob a, b; a.data = b.data = g.payload; a.failAfter = 2;                // github vanishes after two chunks
            Swarm loseGithub(publicJob(g), {{"github", "github", Scope::Public, "", &a}, {"peer-1", "peer", Scope::Public, "", &b}});
            g.stage(loseGithub, "s2");
            CHECK(loseGithub.stats().at("peer-1").chunks >= CHUNKS - 2 && loseGithub.stats().at("github").failures > 0);

            Fixture h;
            Blob c, e; c.data = e.data = h.payload; e.failAfter = 1;                 // and the other way round
            Swarm losePeer(publicJob(h), {{"github", "github", Scope::Public, "", &c}, {"peer-1", "peer", Scope::Public, "", &e}});
            h.stage(losePeer, "s3");
            CHECK(losePeer.stats().at("github").chunks >= CHUNKS - 1);
            std::cout << "Receive from both sources, lose each in turn OK\n";
        }
        {   // a corrupt chunk is never written, the other source covers it, and a repeat offender is banned
            Fixture f;
            Blob github, peer; github.data = peer.data = f.payload; peer.corrupt = {0, 1, 2, 3, 4, 5, 6, 7};
            Swarm swarm(publicJob(f), {{"peer-1", "peer", Scope::Public, "", &peer}, {"github", "github", Scope::Public, "", &github}});
            auto r = f.stage(swarm, "c1");
            std::ifstream in(r.first, std::ios::binary);
            CHECK(std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()) == f.payload);
            CHECK(swarm.stats().at("peer-1").corrupt >= Swarm::BanAfterCorrupt && swarm.stats().at("peer-1").banned && swarm.stats().at("peer-1").chunks == 0);
            // nothing else can supply a corrupt-only chunk
            Fixture g;
            Blob only; only.data = g.payload; only.corrupt = {3};
            Swarm lone(publicJob(g), {{"peer-1", "peer", Scope::Public, "", &only}});
            EXPECT(Err::Transport, g.stage(lone, "c2"));
            std::cout << "Corrupt chunks refused, repeat offenders banned OK\n";
        }
        {   // no providers: wait, keep what is verified, finish when one returns
            Fixture f;
            Blob peer; peer.data = f.payload; peer.failAfter = 3;
            Swarm swarm(publicJob(f), {{"peer-1", "peer", Scope::Public, "", &peer}});
            EXPECT(Err::Transport, f.stage(swarm, "z1"));
            peer.failAfter = -1; peer.served = 0;
            Swarm again(publicJob(f), {{"peer-1", "peer", Scope::Public, "", &peer}});
            auto r = f.stage(again, "z1");                                            // same staging folder: verified chunks are reused
            CHECK(r.second.reusedBytes == 3 * CHUNK && r.second.fetchedBytes == (CHUNKS - 3) * CHUNK && peer.served == (int)CHUNKS - 3);
            std::cout << "Pause with no source, resume with only what is missing OK\n";
        }
        {   // a private release: only its own network's peers, never a public host, and membership is live
            Fixture f;
            Blob github, peer; github.data = peer.data = f.payload;
            bool member = true;
            Job job = publicJob(f); job.audience = "private"; job.network = "workshop"; job.member = [&](const std::string& n) { return member && n == "workshop"; };
            Swarm swarm(job, {{"github", "github", Scope::Public, "", &github}, {"peer-1", "peer", Scope::Network, "workshop", &peer}, {"peer-x", "peer", Scope::Network, "other", &peer}});
            auto r = f.stage(swarm, "p1");
            CHECK(github.served == 0 && swarm.stats().at("peer-1").chunks == CHUNKS && swarm.stats().at("peer-x").chunks == 0);   // the public mirror never helped
            // leaving the network mid-download stops private work and publishes nothing
            Fixture g;
            Blob p2; p2.data = g.payload;
            bool still = true;
            Job job2 = publicJob(g); job2.audience = "private"; job2.network = "workshop"; job2.member = [&](const std::string&) { return still; };
            p2.onRead = [&] { if (p2.served == 3) still = false; };
            Swarm leaving(job2, {{"peer-1", "peer", Scope::Network, "workshop", &p2}});
            EXPECT(Err::Denied, g.stage(leaving, "p2"));
            CHECK(p2.served==4 && leaving.stats().at("peer-1").chunks==3);
            CHECK(!fs::exists(g.dir("p2")/("private-"+sha256Hex("workshop"))));
            CHECK(fs::directory_iterator(g.dir("p2"))->path().filename().string().starts_with("quarantine-"));
            CHECK(!fs::exists(g.dir("p2") / (g.d.sha256 + ".staged")));
            // a private release with only a public host is simply unavailable
            Fixture h;
            Blob gh; gh.data = h.payload;
            Job job3 = publicJob(h); job3.audience = "private"; job3.network = "workshop"; job3.member = [](const std::string&) { return true; };
            Swarm onlyPublic(job3, {{"github", "github", Scope::Public, "", &gh}});
            EXPECT(Err::Denied, h.stage(onlyPublic, "p3"));
            CHECK(gh.served == 0);
            // a public release keeps going through a public host when network membership ends
            Fixture k;
            Blob kg, kp; kg.data = kp.data = k.payload;
            bool kin = true;
            Job pub = publicJob(k); pub.member = [&](const std::string&) { return kin; };
            kp.onRead = [&] { if (kp.served == 2) kin = false; };
            Swarm publicRelease(pub, {{"peer-1", "peer", Scope::Network, "workshop", &kp}, {"github", "github", Scope::Public, "", &kg}});
            k.stage(publicRelease, "p4");
            CHECK(publicRelease.droppedRoutes().count("peer-1")==1);
            CHECK(kg.served > 0 && publicRelease.stats().at("peer-1").chunks < CHUNKS);
            std::cout << "Private releases stay private, public ones survive leaving a network OK\n";
        }
        {   // consent, device conditions and revocation take effect on the next chunk
            Fixture f;
            Blob github, peer; github.data = peer.data = f.payload;
            UserPolicy user;
            Job job = publicJob(f); job.user = [&] { return user; };
            auto withdraw = [&] { if (github.served + peer.served == 2) user.allowPeers = false; };   // consent withdrawn on the third read
            github.onRead = withdraw; peer.onRead = withdraw;
            Swarm swarm(job, {{"peer-1", "peer", Scope::Public, "", &peer}, {"github", "github", Scope::Public, "", &github}});
            f.stage(swarm, "u1");
            CHECK(swarm.stats().at("github").chunks >= CHUNKS - 3 && swarm.stats().at("peer-1").chunks <= 3);   // after consent was withdrawn, only the other source served
            Fixture g;
            Blob p; p.data = g.payload;
            DevicePolicy device; device.metered = true;
            Job job2 = publicJob(g); job2.device = [&] { return device; };
            Swarm metered(job2, {{"peer-1", "peer", Scope::Public, "", &p}});
            EXPECT(Err::Denied, g.stage(metered, "u2"));
            CHECK(p.served == 0);
            Fixture h;
            Blob q; q.data = h.payload;
            bool revoked = false;
            q.onRead = [&] { if (q.served == 2) revoked = true; };
            Job job3 = publicJob(h); job3.revoked = [&] { return revoked; };
            Swarm swarm3(job3, {{"github", "github", Scope::Public, "", &q}});
            EXPECT(Err::Revoked, h.stage(swarm3, "u3"));
            CHECK(!fs::exists(h.dir("u3") / (h.d.sha256 + ".staged")));
            // the commit check repeats the restrictions that mattered for the audience
            bool in = true;
            Fixture k;
            Job priv = publicJob(k); priv.audience = "private"; priv.network = "workshop"; priv.member = [&](const std::string&) { return in; };
            Blob kp; kp.data = k.payload;
            Swarm done(priv, {{"peer-1", "peer", Scope::Network, "workshop", &kp}});
            k.stage(done, "u4");
            done.commitCheck();
            in = false;
            EXPECT(Err::Denied, done.commitCheck());
            std::cout << "Consent, device state, revocation and commit rechecks OK\n";
        }
        {   // seeding is off by default and only ever does what was agreed
            Seeder seeder({}, [](const std::string& net, const std::string& dev) { return net == "workshop" && dev == "member-device"; });
            SeedRequest pub; pub.requester = "anyone"; pub.bytes = 1000;
            CHECK(!seeder.allow(pub, 100, {}, false).empty());                          // default: off
            seeder.setConsent({true, Scope::Public, 4000, 0});
            CHECK(seeder.allow(pub, 100, {}, false).empty());
            SeedRequest priv; priv.requester = "member-device"; priv.audience = "private"; priv.network = "workshop"; priv.bytes = 1000;
            CHECK(!seeder.allow(priv, 100, {}, false).empty());                         // public consent does not cover private releases
            seeder.setConsent({true, Scope::Network, 4000, 0});
            CHECK(seeder.allow(priv, 101, {}, false).empty());
            priv.requester = "stranger";
            CHECK(!seeder.allow(priv, 101, {}, false).empty());                         // restricted scope checks membership
            CHECK(!seeder.allow(pub, 102, {true, false}, false).empty() && !seeder.allow(pub, 102, {false, true}, false).empty());   // metered, battery saver
            CHECK(!seeder.allow(pub, 102, {}, true).empty());                           // a withdrawn release is not served
            for (int i = 0; i < 4; ++i) CHECK(seeder.allow(pub, 200, {}, false).empty());
            CHECK(!seeder.allow(pub, 200, {}, false).empty());                          // the cap holds within a second
            CHECK(seeder.allow(pub, 201, {}, false).empty());
            seeder.setConsent({true, Scope::Public, 4000, 300});
            CHECK(seeder.allow(pub, 299, {}, false).empty() && !seeder.allow(pub, 300, {}, false).empty());   // consent expires
            seeder.setConsent({});
            CHECK(!seeder.allow(pub, 301, {}, false).empty());                          // withdrawing consent stops the very next chunk
            std::cout << "Seeding consent, scope, caps and withdrawal OK\n";
        }
        std::cout << checks << " checks passed\n";
    } catch (const std::exception& e) { std::cerr << "FAILED: " << e.what() << "\n"; return 1; }
    return 0;
}
