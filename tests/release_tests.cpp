// PR 04 tests: platform selection (Atlas cases), the release reader, resumable verified staging and exit scenarios.
#include "tuf_fixture.hpp"
#include "reader.hpp"
#include <algorithm>
using namespace crane::release;
using crane::tuf::Err;

// The Atlas artifact list from docs/distribution/atlas.toml.
static std::vector<Artifact> atlas() {
    return {
        {"windows", "x64", "10.0.19045", "", "", "dist/Atlas-Windows-x64.zip", "Atlas.exe", ""},
        {"windows", "arm64", "10.0.22621", "", "", "dist/Atlas-Windows-arm64.zip", "Atlas.exe", ""},
        {"macos", "universal", "13.0", "", "", "dist/Atlas-macOS-universal.tar.gz", "Atlas.app", ""},
        {"linux", "x64", "", "glibc", "2.35", "dist/Atlas-Linux-x64.tar.gz", "", ""},
        {"linux", "arm64", "", "glibc", "2.35", "dist/Atlas-Linux-arm64.tar.gz", "", ""},
    };
}
static HostFacts host(const char* os, const char* arch, const char* version, const char* libc = "", const char* libcVersion = "") {
    HostFacts h; h.os = os; h.arch = arch; h.osVersion = version; h.libc = libc; h.libcVersion = libcVersion; return h;
}
static std::string chosen(const HostFacts& h, std::vector<Artifact> list = atlas()) { return list[selectTarget(h, list).index].file; }
static SelectError refused(const HostFacts& h, const std::vector<Artifact>& list = atlas()) {
    try { selectTarget(h, list); } catch (const SelectException& e) { return e.code; }
    throw std::runtime_error("expected a refusal");
}

static void targets() {
    CHECK(compareVersions("10.0.22621", "10.0.19045") > 0 && compareVersions("2.35", "2.9") > 0 && compareVersions("13", "13.0") == 0 && compareVersions("1.2", "1.10") < 0);
    CHECK(chosen(host("windows", "x64", "10.0.22631")) == "dist/Atlas-Windows-x64.zip");
    CHECK(chosen(host("windows", "x64", "10.0.19045")) == "dist/Atlas-Windows-x64.zip");          // exactly the minimum
    CHECK(refused(host("windows", "x64", "10.0.19044")) == SelectError::NoCompatibleTarget);
    CHECK(chosen(host("windows", "arm64", "10.0.22631")) == "dist/Atlas-Windows-arm64.zip");     // native build, not the x64 one
    CHECK(refused(host("windows", "arm64", "10.0.22000")) == SelectError::NoCompatibleTarget);
    CHECK(chosen(host("macos", "arm64", "14.2")) == "dist/Atlas-macOS-universal.tar.gz");
    CHECK(chosen(host("macos", "x64", "13.0")) == "dist/Atlas-macOS-universal.tar.gz");
    CHECK(refused(host("macos", "x64", "12.7")) == SelectError::NoCompatibleTarget);
    CHECK(chosen(host("linux", "x64", "6.1", "glibc", "2.35")) == "dist/Atlas-Linux-x64.tar.gz");
    CHECK(chosen(host("linux", "arm64", "6.1", "glibc", "2.39")) == "dist/Atlas-Linux-arm64.tar.gz");
    CHECK(refused(host("linux", "x64", "6.1", "glibc", "2.34")) == SelectError::NoCompatibleTarget);
    CHECK(refused(host("linux", "x64", "6.1", "musl", "1.2")) == SelectError::NoCompatibleTarget);
    // unsupported hosts, and an x64-only release on an arm64 host (emulation is never silent)
    CHECK(refused(host("freebsd", "x64", "14.0")) == SelectError::UnsupportedHost);
    CHECK(refused(host("linux", "riscv64", "6.1", "glibc", "2.39")) == SelectError::UnsupportedHost);
    CHECK(refused(host("windows", "x86", "10.0.22631")) == SelectError::UnsupportedHost);
    std::vector<Artifact> onlyX64 = {atlas()[0]};
    CHECK(refused(host("windows", "arm64", "10.0.22631"), onlyX64) == SelectError::NoCompatibleTarget);
    // a missing OS version cannot satisfy a minimum
    CHECK(refused(host("windows", "x64", "")) == SelectError::NoCompatibleTarget);
    // ambiguity and ordering
    auto dup = atlas(); dup.push_back(dup[3]); dup.back().file = "dist/other.tar.gz";
    CHECK(refused(host("linux", "x64", "6.1", "glibc", "2.35"), dup) == SelectError::AmbiguousTarget);
    auto reversed = atlas(); std::reverse(reversed.begin(), reversed.end());
    for (auto h : {host("windows", "x64", "10.0.22631"), host("macos", "arm64", "14.0"), host("linux", "x64", "6.1", "glibc", "2.36")})
        CHECK(chosen(h) == chosen(h, reversed));
    // malformed artifact entries
    auto universalLinux = atlas(); universalLinux[3].arch = "universal";
    CHECK(refused(host("linux", "x64", "6.1", "glibc", "2.35"), universalLinux) == SelectError::InvalidArtifact);
    auto libcOnWindows = atlas(); libcOnWindows[0].libc = "glibc"; libcOnWindows[0].minLibc = "2.35";
    CHECK(refused(host("windows", "x64", "10.0.22631"), libcOnWindows) == SelectError::InvalidArtifact);
    auto noMin = atlas(); noMin[3].minLibc.clear();
    CHECK(refused(host("linux", "x64", "6.1", "glibc", "2.35"), noMin) == SelectError::InvalidArtifact);
    auto weird = atlas(); weird[0].minOs = "ten";
    CHECK(refused(host("windows", "x64", "10.0.22631"), weird) == SelectError::InvalidArtifact);
    // strict list parsing
    CHECK(parseArtifacts(R"([{"os":"windows","arch":"x64","file":"a.zip"}])").size() == 1);
    for (const char* bad : {"[]", "{}", R"([{"os":"windows","arch":"x64"}])", R"([{"os":"windows","arch":"x64","file":"a","extra":"x"}])",
                            R"([{"os":"windows","arch":"x64","file":"a","file":"b"}])", R"([{"os":1,"arch":"x64","file":"a"}])"}) {
        try { parseArtifacts(bad); throw std::runtime_error(std::string("accepted ") + bad); } catch (const SelectException&) {}
    }
    // an inventory rides in the artifact and must satisfy the same path rules extraction enforces
    auto hex64 = [](char c) { return std::string(64, c); };
    auto withInventory = [&](const json& inv, const char* entry = "Crane.exe") {
        return json::array({{{"os", "windows"}, {"arch", "x64"}, {"file", "a.zip"}, {"entry", entry}, {"inventory", inv}}}).dump();
    };
    auto good = parseArtifacts(withInventory(json::array({
        {{"path", "Crane.exe"}, {"sha256", hex64('a')}, {"length", 3}},
        {{"path", "docs/readme.txt"}, {"sha256", hex64('b')}, {"length", 0}}}), "Crane.exe"));
    CHECK(good.size() == 1 && good[0].inventory.size() == 2 && good[0].inventory[0].length == 3 && good[0].inventory[1].path == "docs/readme.txt");
    auto refusedInventory = [&](const json& inv, const char* entry = "Crane.exe") {
        try { (void)parseArtifacts(withInventory(inv, entry)); throw std::runtime_error("accepted a bad inventory"); } catch (const SelectException&) {}
    };
    refusedInventory(json::array({{{"path", "C:/Crane.exe"}, {"sha256", hex64('a')}, {"length", 3}}}));          // absolute path
    refusedInventory(json::array({{{"path", "/Crane.exe"}, {"sha256", hex64('a')}, {"length", 3}}}));            // rooted path
    refusedInventory(json::array({{{"path", "docs\\readme.txt"}, {"sha256", hex64('a')}, {"length", 3}}}));      // backslash
    refusedInventory(json::array({{{"path", "../Crane.exe"}, {"sha256", hex64('a')}, {"length", 3}}}));          // dot-dot
    refusedInventory(json::array({{{"path", "CON.exe"}, {"sha256", hex64('a')}, {"length", 3}}}));               // reserved device name
    refusedInventory(json::array({{{"path", "Crane.exe"}, {"sha256", hex64('a')}, {"length", 3}}, {{"path", "CRANE.exe"}, {"sha256", hex64('b')}, {"length", 1}}}));   // duplicate, case-insensitive
    refusedInventory(json::array({{{"path", "Crane.exe"}, {"sha256", std::string(64, 'A')}, {"length", 3}}}));   // upper-case hex
    refusedInventory(json::array({{{"path", "Crane.exe"}, {"sha256", hex64('a')}, {"length", -1}}}));            // negative length
    refusedInventory(json::array({{{"path", "Crane.exe"}, {"sha256", hex64('a')}}}));                            // missing length
    refusedInventory(json::array({{{"path", "Crane.exe"}, {"sha256", hex64('a')}, {"length", 3}, {"crc", 1}}})); // unknown field
    refusedInventory(json::array({{{"path", "Other.exe"}, {"sha256", hex64('a')}, {"length", 3}}}), "Crane.exe"); // entry is not an inventory path
    HostFacts mine = detectHost();
    CHECK(!mine.os.empty() && !mine.arch.empty());
    std::cout << "Target selection OK (host: " << mine.os << " " << mine.arch << " " << mine.osVersion << ")\n";
}

static std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
static std::string bytesOf(size_t n, int seed) {
    std::string s(n, '\0');
    for (size_t i = 0; i < n; ++i) s[i] = char((i * 131 + (size_t)seed * 7 + (i >> 8)) & 0xFF);
    return s;
}
static json chunked(const std::string& data, size_t size) {
    json sums = json::array();
    for (size_t at = 0; at < data.size(); at += size) sums.push_back(sha256Hex(data.substr(at, size)));
    json e = entryFor(data);
    e["custom"] = {{"chunks", {{"size", size}, {"sha256", sums}}}};
    return e;
}

struct Blobs : TargetSource {
    std::map<std::string, std::string> data;
    int ranges = 0, failAfter = -1, corruptAt = -1;
    std::function<void()> hook;
    std::string readRange(const std::string& path, uint64_t off, uint64_t len) override {
        if (hook) hook();
        ++ranges;
        if (failAfter >= 0 && ranges > failAfter) throw Error(Err::Transport, "the link dropped");
        auto it = data.find(path);
        if (it == data.end() || off > it->second.size()) throw Error(Err::Transport, "no such file");
        auto out = it->second.substr(off, len);
        if (corruptAt == ranges && !out.empty()) out[0] ^= 1;
        return out;
    }
};

struct Release {
    Repo repo;
    Blobs blobs;
    std::string build = bytesOf(300, 1), manifest;
    explicit Release(const std::string& version = "2.4.0", bool listBuild = true) {
        json artifacts = json::array({
            {{"os", "windows"}, {"arch", "x64"}, {"min_os", "10.0.19045"}, {"file", "Atlas-Windows-x64.zip"}, {"entry", "Atlas.exe"}},
            {{"os", "linux"}, {"arch", "x64"}, {"libc", "glibc"}, {"min_libc", "2.35"}, {"file", "Atlas-Linux-x64.tar.gz"}}});
        manifest = json{{"schema", 1}, {"package", "studio.atlas"}, {"version", version}, {"artifacts", artifacts}}.dump();
        repo.studio().paths = json::array({"apps/*/*"});   // TUF globs match one path segment per "*"
        repo.studio().withAtlas = false;
        repo.studio().extra["apps/atlas/manifest.json"] = entryFor(manifest);
        if (listBuild) repo.studio().extra["apps/atlas/Atlas-Windows-x64.zip"] = chunked(build, 100);
        repo.publish();
        blobs.data["apps/atlas/manifest.json"] = manifest;
        blobs.data["apps/atlas/Atlas-Windows-x64.zip"] = build;
    }
};
static const HostFacts WIN = host("windows", "x64", "10.0.22631");

static void flows(Env& env) {
    const std::string installed = "2.3.0";   // stands in for the installed version. No failing flow below may change it
    std::string installedAfter = installed;
    {   // the happy path
        Release r;
        auto repo = openRepository({Domain::Test, env.base / "trust", {r.repo.anchor}, {}}, r.repo.files, at(NOW));
        auto s = repo->refresh();
        ReleaseReader reader(*repo, r.blobs, WIN);
        auto res = reader.resolve(s, "apps/atlas/manifest.json");
        CHECK(res.artifact.file == "Atlas-Windows-x64.zip" && res.package == "studio.atlas" && res.version == "2.4.0");
        CHECK(res.build.path == "apps/atlas/Atlas-Windows-x64.zip" && res.build.length == 300);
        requireUpgrade(installed, res.version);
        Stager stager(*repo, r.blobs, env.base / "stage1");
        r.blobs.ranges = 0;
        auto out = stager.stage(res.build);
        CHECK(out.fetchedBytes == 300 && out.reusedBytes == 0 && r.blobs.ranges == 3);
        CHECK(slurp(out.file) == r.build);
        auto again = stager.stage(res.build);                                      // a finished stage is reverified, not refetched
        CHECK(again.fetchedBytes == 0 && r.blobs.ranges == 3);
    }
    {   // unsigned build: the manifest lists a file the repository never authorized
        Release r("2.4.0", false);
        auto repo = openRepository({Domain::Test, env.base / "trust", {r.repo.anchor}, {}}, r.repo.files, at(NOW));
        ReleaseReader reader(*repo, r.blobs, WIN);
        EXPECT(Err::Repository, reader.resolve(repo->refresh(), "apps/atlas/manifest.json"));
    }
    {   // a manifest whose bytes differ from the signed digest is refused before it is parsed
        Release r;
        r.blobs.data["apps/atlas/manifest.json"][10] ^= 1;
        auto repo = openRepository({Domain::Test, env.base / "trust", {r.repo.anchor}, {}}, r.repo.files, at(NOW));
        ReleaseReader reader(*repo, r.blobs, WIN);
        EXPECT(Err::LengthOrHash, reader.resolve(repo->refresh(), "apps/atlas/manifest.json"));
    }
    {   // corrupt range: never written, and the retry fetches only what is missing
        Release r;
        auto repo = openRepository({Domain::Test, env.base / "trust", {r.repo.anchor}, {}}, r.repo.files, at(NOW));
        auto s = repo->refresh();
        auto d = ReleaseReader(*repo, r.blobs, WIN).resolve(s, "apps/atlas/manifest.json").build;
        auto dir = env.base / "stage2";
        Stager stager(*repo, r.blobs, dir);
        r.blobs.ranges = 0; r.blobs.corruptAt = 2;
        EXPECT(Err::LengthOrHash, stager.stage(d));
        {   // chunk 0 landed, chunk 1 (corrupt) did not
            auto got = slurp(dir / (d.sha256 + ".part"));
            CHECK(got.size() == 300 && got.substr(0, 100) == r.build.substr(0, 100) && got.substr(100, 100) == std::string(100, '\0'));
        }
        r.blobs.corruptAt = -1; r.blobs.ranges = 0;
        auto out = stager.stage(d);
        CHECK(out.reusedBytes == 100 && out.fetchedBytes == 200 && r.blobs.ranges == 2);
        CHECK(!fs::exists(dir / (d.sha256 + ".part")) && fs::exists(out.file));
    }
    {   // the link drops mid-transfer. The retry reuses verified bytes. A damaged part file is detected by content
        Release r;
        auto repo = openRepository({Domain::Test, env.base / "trust", {r.repo.anchor}, {}}, r.repo.files, at(NOW));
        auto s = repo->refresh();
        auto d = ReleaseReader(*repo, r.blobs, WIN).resolve(s, "apps/atlas/manifest.json").build;
        auto dir = env.base / "stage3";
        Stager stager(*repo, r.blobs, dir);
        r.blobs.ranges = 0; r.blobs.failAfter = 2;
        EXPECT(Err::Transport, stager.stage(d));
        r.blobs.failAfter = -1; r.blobs.ranges = 0;
        {   // flip a byte inside an already-written chunk: it must be fetched again
            std::fstream f(dir / (d.sha256 + ".part"), std::ios::binary | std::ios::in | std::ios::out);
            f.seekp(5); f.put('\x7f');
        }
        auto out = stager.stage(d);
        CHECK(out.reusedBytes == 100 && out.fetchedBytes == 200 && r.blobs.ranges == 2);
        CHECK(sha256Hex(slurp(out.file)) == d.sha256);
    }
    {   // same size, different bytes everywhere: the whole-file hash still decides
        Release r;
        auto repo = openRepository({Domain::Test, env.base / "trust", {r.repo.anchor}, {}}, r.repo.files, at(NOW));
        auto s = repo->refresh();
        auto d = ReleaseReader(*repo, r.blobs, WIN).resolve(s, "apps/atlas/manifest.json").build;
        r.blobs.data["apps/atlas/Atlas-Windows-x64.zip"] = bytesOf(300, 9);
        Stager stager(*repo, r.blobs, env.base / "stage4");
        EXPECT(Err::LengthOrHash, stager.stage(d));
        CHECK(!fs::exists(env.base / "stage4" / (d.sha256 + ".staged")));
    }
    {   // trust moves while a download runs: the plan is void and nothing is handed over
        Release r;
        auto repo = openRepository({Domain::Test, env.base / "trust", {r.repo.anchor}, {}}, r.repo.files, at(NOW));
        auto s = repo->refresh();
        auto d = ReleaseReader(*repo, r.blobs, WIN).resolve(s, "apps/atlas/manifest.json").build;
        Stager stager(*repo, r.blobs, env.base / "stage5");
        r.blobs.hook = [&] { r.blobs.hook = nullptr; repo->refresh(); };
        EXPECT(Err::Stale, stager.stage(d));
        CHECK(!fs::exists(env.base / "stage5" / (d.sha256 + ".staged")));
    }
    {   // expired metadata cannot approve a fresh release
        Release r;
        EXPECT(Err::Expired, openRepository({Domain::Test, env.base / "trust2", {r.repo.anchor}, {}}, r.repo.files, at(NOW + 8 * DAY))->refresh());
    }
    {   // stale branch: an older or equal version is not an upgrade
        EXPECT(Err::BadVersion, requireUpgrade("2.4.0", "2.3.0"));
        EXPECT(Err::BadVersion, requireUpgrade("2.4.0", "2.4.0"));
        requireUpgrade("2.4.0", "2.10.0");
        requireUpgrade("", "0.1");
    }
    {   // mismatched target: the host cannot run anything in this release
        Release r;
        auto repo = openRepository({Domain::Test, env.base / "trust", {r.repo.anchor}, {}}, r.repo.files, at(NOW));
        auto s = repo->refresh();
        ReleaseReader musl(*repo, r.blobs, host("linux", "x64", "6.1", "musl", "1.2"));
        try { musl.resolve(s, "apps/atlas/manifest.json"); throw std::runtime_error("accepted"); }
        catch (const SelectException& e) { CHECK(e.code == SelectError::NoCompatibleTarget && !e.reasons.empty()); }
        ReleaseReader bsd(*repo, r.blobs, host("freebsd", "x64", "14.0"));
        try { bsd.resolve(s, "apps/atlas/manifest.json"); throw std::runtime_error("accepted"); }
        catch (const SelectException& e) { CHECK(e.code == SelectError::UnsupportedHost); }
    }
    {   // a revoked release is refused even though it is correctly signed
        Release r;
        auto build = r.build;
        r.repo.studio().extra["apps/atlas/revoked.json"] = entryFor(json{{"sha256", json::array({sha256Hex(build)})}}.dump());
        r.repo.publish();
        r.blobs.data["apps/atlas/revoked.json"] = json{{"sha256", json::array({sha256Hex(build)})}}.dump();
        auto repo = openRepository({Domain::Test, env.base / "trust", {r.repo.anchor}, {}}, r.repo.files, at(NOW));
        ReleaseReader reader(*repo, r.blobs, WIN);
        EXPECT(Err::Revoked, reader.resolve(repo->refresh(), "apps/atlas/manifest.json"));
    }
    {   // chunk maps are only believed when they cover the signed length exactly
        Release r;
        auto bad = chunked(r.build, 100);
        bad["custom"]["chunks"]["sha256"].erase(2);
        r.repo.studio().extra["apps/atlas/Atlas-Windows-x64.zip"] = bad;
        r.repo.publish();
        auto repo = openRepository({Domain::Test, env.base / "trust", {r.repo.anchor}, {}}, r.repo.files, at(NOW));
        auto d = repo->lookup(repo->refresh(), "apps/atlas/Atlas-Windows-x64.zip").descriptor;
        EXPECT(Err::Malformed, chunkMapOf(d));
    }
    {   // trust domains: test roots never open in production, stores are separate
        Release r;
        auto id = identityOf(Anchor{r.repo.anchor});
        EXPECT(Err::Unsupported, openRepository({Domain::Production, env.base / "trust", {r.repo.anchor}, {}}, r.repo.files, at(NOW)));
        EXPECT(Err::Unsupported, openRepository({Domain::Production, env.base / "trust", {r.repo.anchor}, {"deadbeef"}}, r.repo.files, at(NOW)));
        auto prod = openRepository({Domain::Production, env.base / "trust", {r.repo.anchor}, {id}}, r.repo.files, at(NOW));
        prod->refresh();
        auto test = openRepository({Domain::Test, env.base / "trust", {r.repo.anchor}, {}}, r.repo.files, at(NOW));
        test->refresh();
        CHECK(fs::exists(env.base / "trust" / "production" / id.substr(0, 16) / "root.json"));
        CHECK(fs::exists(env.base / "trust" / "test" / id.substr(0, 16) / "root.json"));
    }
    CHECK(installedAfter == installed);
    std::cout << "Release reader, staging and exit scenarios OK\n";
}

static void inventory() {
    auto ok = [](std::vector<InventoryEntry> v, InventoryLimits l = {}) { validateInventory(v, l); };
    ok({{"Atlas/", 0}, {"Atlas/Atlas.exe", 100}, {"Atlas/data/readme.txt", 10}});
    for (const char* bad : {"../x", "a/../x", "/abs", "a\\b", "C:/x", "a/./b", "a//b", "CON.txt", "dir/nul", "name.", "name ", "a/Aux.log", ""})
        EXPECT(Err::Malformed, ok({{bad, 1}}));
    EXPECT(Err::Malformed, ok({{"a/File", 1}, {"A/file", 1}}));                       // case-insensitive duplicate
    EXPECT(Err::Malformed, ok({{"link", 0, true}}));
    EXPECT(Err::Malformed, ok({{"pipe", 0, false, true}}));
    EXPECT(Err::Malformed, ok({{"a", 1}, {"b", 1}, {"c", 1}}, {2, 100}));
    EXPECT(Err::Budget, ok({{"a", 60}, {"b", 60}}, {10, 100}));
    std::cout << "Archive inventory rules OK\n";
}

int main() {
    if (sodium_init() < 0) return 1;
    try {
        Env env;
        targets();
        flows(env);
        inventory();
        std::cout << checks << " checks passed\n";
    } catch (const std::exception& e) { std::cerr << "FAILED: " << e.what() << "\n"; return 1; }
    return 0;
}
