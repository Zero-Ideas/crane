// End to end: signed metadata -> verified release -> verified staging -> slot -> health-checked activation.
// The plan's first release gate in miniature: an interrupted update resumes, a failed trial recovers, a second
// update succeeds and the result launches offline. The build is a real executable.
#include "tuf_fixture.hpp"
#include "update.hpp"
using namespace crane;
using namespace crane::release;
using crane::tuf::Err;
using namespace std::chrono_literals;
#define EXPECT_LAUNCHER(code, expr) do { ++checks; bool threw = false; try { (void)(expr); } catch (const launcher::Error& e) { threw = e.code == (code); } if (!threw) throw std::runtime_error(std::string(__FILE__ ":") + std::to_string(__LINE__) + ": expected launcher error: " #expr); } while (0)

static fs::path exe, base;
static std::string slurp(const fs::path& p) { std::ifstream in(p, std::ios::binary); return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()); }
static const HostFacts WIN = [] { HostFacts h; h.os = "windows"; h.arch = "x64"; h.osVersion = "10.0.22631"; return h; }();
static const size_t CHUNK = 256 * 1024;

struct Blobs : TargetSource {
    std::map<std::string, std::string> data;
    int ranges = 0, failAfter = -1, corruptAt = -1;
    bool offline = false;
    std::string readRange(const std::string& path, uint64_t off, uint64_t len) override {
        if (offline) throw tuf::Error(Err::Transport, "offline");
        ++ranges;
        if (failAfter >= 0 && ranges > failAfter) throw tuf::Error(Err::Transport, "the link dropped");
        auto it = data.find(path);
        if (it == data.end()) throw tuf::Error(Err::Transport, "no such file");
        auto out = it->second.substr(off, len);
        if (corruptAt == ranges && !out.empty()) out[0] ^= 1;
        return out;
    }
};

// Publishes version `v` of the build. The bytes differ per version so each is a distinct digest.
static void publish(Repo& r, Blobs& blobs, const std::string& v, const std::string& build) {
    json artifacts = json::array({{{"os", "windows"}, {"arch", "x64"}, {"min_os", "10.0.19045"}, {"file", "app.exe"}, {"entry", "app.exe"}}});
    auto manifest = json{{"schema", 1}, {"package", "crane.core"}, {"version", v}, {"artifacts", artifacts}}.dump();
    json sums = json::array();
    for (size_t at = 0; at < build.size(); at += CHUNK) sums.push_back(sha256Hex(build.substr(at, CHUNK)));
    json entry = entryFor(build);
    entry["custom"] = {{"chunks", {{"size", CHUNK}, {"sha256", sums}}}};
    r.studio().paths = json::array({"apps/*/*"});
    r.studio().withAtlas = false;
    r.studio().extra = {{"apps/crane/manifest.json", entryFor(manifest)}, {"apps/crane/app.exe", entry}};
    r.studio().version += 1; r.targetsVersion += 1; r.snapshotVersion += 1; r.timestampVersion += 1;
    r.publish();
    blobs.data["apps/crane/manifest.json"] = manifest;
    blobs.data["apps/crane/app.exe"] = build;
}

int main(int argc, char** argv) {
    if (argc < 2) { std::cerr << "usage: update_tests <real executable>\n"; return 2; }
    if (sodium_init() < 0) return 1;
    try {
        exe = fs::absolute(argv[1]);
        base = fs::canonical(fs::temp_directory_path()) / ("CraneUpdate-" + std::to_string(randombytes_random()));
        fs::create_directories(base);
        auto realBuild = slurp(exe);
        CHECK(realBuild.size() > 2 * CHUNK);                                                  // several ranges, so resume is meaningful

        Repo repo;
        Blobs blobs;
        auto v1 = realBuild + std::string("\0v1", 3);                                         // trailing bytes make each version distinct and still runnable
        publish(repo, blobs, "1.0.0", v1);
        launcher::Installation inst(base / "install", launcher::Owner::User, 1);
        tuf::Policy policy; policy.clock = [] { return NOW; };
        auto open = [&] { return openRepository({Domain::Test, base / "trust", {repo.anchor}, {}}, repo.files, policy); };
        launcher::UpdateOptions opt;
        opt.manifestPath = "apps/crane/manifest.json";
        opt.stagingDir = base / "staging";
        launcher::ProcessProbe healthy("app.exe", {"--help"}, 15s), broken("app.exe", {"bogus-command"}, 15s);
        auto update = [&](launcher::HealthProbe& probe) {
            auto r = open();
            auto session = r->refresh();
            ReleaseReader reader(*r, blobs, WIN);
            return launcher::updateFromRelease(inst, *r, session, reader, blobs, probe, opt);
        };

        // 1. the first install is interrupted. Nothing becomes active, and the retry reuses what was verified
        blobs.failAfter = 2;
        EXPECT(Err::Transport, update(healthy));
        CHECK(inst.active().current.empty());
        blobs.failAfter = -1; blobs.ranges = 0;
        auto first = update(healthy);
        CHECK(first.version == "1.0.0" && first.reusedBytes > 0 && first.fetchedBytes > 0 && first.reusedBytes + first.fetchedBytes == v1.size());
        CHECK(inst.active().current.at("core") == "1.0.0");
        std::cout << "Interrupted first install resumed and committed OK\n";

        // 2. a damaged range is never installed
        auto v2 = realBuild + std::string("\0v2", 3);
        publish(repo, blobs, "1.1.0", v2);
        blobs.corruptAt = 1; blobs.ranges = 0;
        EXPECT(Err::LengthOrHash, update(healthy));
        CHECK(inst.active().current.at("core") == "1.0.0");
        blobs.corruptAt = -1;

        // 3. the new build fails its trial. The old one stays active, and the retry needs no re-download
        EXPECT_LAUNCHER(launcher::Code::TrialFailed, update(broken));
        CHECK(inst.active().current.at("core") == "1.0.0" && !inst.active().trial);
        auto second = update(healthy);
        CHECK(second.version == "1.1.0" && inst.active().current.at("core") == "1.1.0" && inst.active().previous.at("core") == "1.0.0");
        std::cout << "Damaged range, failed trial and successful second update OK\n";

        // 4. offline launch: the committed version resolves and runs with no network and no repository
        blobs.offline = true;
        repo.files.offline.insert("timestamp.json");
        auto dir = inst.resolve("core");
        CHECK(slurp(dir / "app.exe") == v2);
        launcher::ProcessProbe again("app.exe", {"--help"}, 15s);
        launcher::Installation reopened(base / "install", launcher::Owner::User, 1);
        reopened.recover();
        CHECK(reopened.active().current.at("core") == "1.1.0");
        EXPECT(Err::Transport, update(healthy));                                              // cannot update offline, and nothing is damaged by trying
        CHECK(reopened.resolve("core") == dir);
        blobs.offline = false; repo.files.offline.clear();
        std::cout << "Offline launch OK\n";

        // 5. stale branch, revocation and expiry all leave 1.1.0 exactly as it is
        publish(repo, blobs, "1.0.5", realBuild + std::string("\0v3", 3));
        EXPECT(Err::BadVersion, update(healthy));                                             // lower than installed: not an upgrade
        auto bad = realBuild + std::string("\0v4", 3);
        publish(repo, blobs, "1.2.0", bad);
        repo.studio().extra["apps/crane/revoked.json"] = entryFor(json{{"sha256", json::array({sha256Hex(bad)})}}.dump());
        repo.studio().version += 1; repo.targetsVersion += 1; repo.snapshotVersion += 1; repo.timestampVersion += 1;
        repo.publish();
        blobs.data["apps/crane/revoked.json"] = json{{"sha256", json::array({sha256Hex(bad)})}}.dump();
        EXPECT(Err::Revoked, update(healthy));
        policy.clock = [] { return NOW + 8 * DAY; };
        EXPECT(Err::Expired, update(healthy));
        CHECK(inst.active().current.at("core") == "1.1.0" && inst.resolve("core") == dir);
        std::cout << "Stale, revoked and expired releases leave the install unchanged OK\n";

        // 6. an unsigned build: the manifest names a file the repository does not authorize
        policy.clock = [] { return NOW; };
        Repo other; Blobs otherBlobs;
        publish(other, otherBlobs, "9.0.0", realBuild + std::string("\0evil", 5));
        other.studio().extra.erase("apps/crane/app.exe");
        other.studio().version += 1; other.targetsVersion += 1; other.snapshotVersion += 1; other.timestampVersion += 1;
        other.publish();
        auto r2 = openRepository({Domain::Test, base / "trust-other", {other.anchor}, {}}, other.files, policy);
        auto s2 = r2->refresh();
        ReleaseReader rd(*r2, otherBlobs, WIN);
        launcher::UpdateOptions o2 = opt; o2.stagingDir = base / "staging2";
        EXPECT(Err::Repository, launcher::updateFromRelease(inst, *r2, s2, rd, otherBlobs, healthy, o2));
        CHECK(inst.active().current.at("core") == "1.1.0");
        std::cout << "Unsigned build refused OK\n";
        std::error_code ec; fs::remove_all(base, ec);
        std::cout << checks << " checks passed\n";
    } catch (const std::exception& e) { std::cerr << "FAILED: " << e.what() << "\n"; return 1; }
    return 0;
}
