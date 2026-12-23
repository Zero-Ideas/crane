// PR 09 end to end: author -> sign and publish -> subscribe -> review -> install -> launch, with a real executable.
#include "library.hpp"
#include "studio.hpp"
#include "project.hpp"
#include "archive.hpp"
#include <cstring>
#include <fstream>
#include <iostream>
#include <sodium.h>
#include <zlib.h>
using namespace crane;
using namespace crane::studio;
using crane::tuf::Err;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

static int checks = 0;
#define CHECK(cond) do { ++checks; if (!(cond)) throw std::runtime_error(std::string(__FILE__ ":") + std::to_string(__LINE__) + ": " #cond); } while (0)
#define EXPECT_TUF(code, expr) do { ++checks; std::optional<Err> got; try { (void)(expr); } catch (const tuf::Error& e) { got = e.code; } \
    if (got != std::optional<Err>(code)) throw std::runtime_error(std::string(__FILE__ ":") + std::to_string(__LINE__) + ": expected " + tuf::name(code) + ": " #expr); } while (0)
#define EXPECT_PUBLISH(c, expr) do { ++checks; std::string got; try { (void)(expr); } catch (const PublishFailure& e) { got = e.code; } \
    if (got != (c)) throw std::runtime_error(std::string(__FILE__ ":") + std::to_string(__LINE__) + ": expected publish failure " c ": " #expr); } while (0)

static fs::path base, exePath;
static std::string slurp(const fs::path& p) { std::ifstream in(p, std::ios::binary); return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()); }
static void put(const fs::path& p, const std::string& s) { fs::create_directories(p.parent_path()); std::ofstream(p, std::ios::binary) << s; }

static void w16(std::string& s, uint16_t v) { s += (char)(v & 255); s += (char)(v >> 8); }
static void w32(std::string& s, uint32_t v) { for (int i = 0; i < 4; ++i) s += (char)((v >> (8 * i)) & 255); }
static void makeZip(const fs::path& path, const std::vector<std::pair<std::string, std::string>>& items) {
    std::string out, cd;
    for (auto& [name, data] : items) {
        uint32_t crc = (uint32_t)crc32(crc32(0, nullptr, 0), (const Bytef*)data.data(), (uInt)data.size()), offset = (uint32_t)out.size();
        out += std::string("PK\x03\x04", 4); w16(out, 20); w16(out, 0); w16(out, 0); w16(out, 0); w16(out, 0x21);
        w32(out, crc); w32(out, (uint32_t)data.size()); w32(out, (uint32_t)data.size()); w16(out, (uint16_t)name.size()); w16(out, 0); out += name; out += data;
        cd += std::string("PK\x01\x02", 4); w16(cd, 20); w16(cd, 20); w16(cd, 0); w16(cd, 0); w16(cd, 0); w16(cd, 0x21);
        w32(cd, crc); w32(cd, (uint32_t)data.size()); w32(cd, (uint32_t)data.size()); w16(cd, (uint16_t)name.size()); w16(cd, 0); w16(cd, 0);
        w16(cd, 0); w16(cd, 0); w32(cd, 0); w32(cd, offset); cd += name;
    }
    uint32_t cdOffset = (uint32_t)out.size();
    out += cd; out += std::string("PK\x05\x06", 4); w16(out, 0); w16(out, 0); w16(out, (uint16_t)items.size()); w16(out, (uint16_t)items.size());
    w32(out, (uint32_t)cd.size()); w32(out, cdOffset); w16(out, 0);
    put(path, out);
}
static void makeTarGz(const fs::path& path, const std::string& name, const std::string& data) {
    std::string h(512, '\0');
    std::memcpy(h.data(), name.data(), name.size());
    std::snprintf(h.data() + 100, 8, "%07o", 0644); std::snprintf(h.data() + 124, 12, "%011o", (unsigned)data.size());
    std::memset(h.data() + 148, ' ', 8); h[156] = '0'; std::memcpy(h.data() + 257, "ustar", 5); h[263] = '0'; h[264] = '0';
    unsigned sum = 0; for (unsigned char c : h) sum += c;
    std::snprintf(h.data() + 148, 8, "%06o", sum); h[154] = '\0'; h[155] = ' ';
    std::string tar = h + data + std::string((512 - data.size() % 512) % 512, '\0') + std::string(1024, '\0');
    gzFile f = gzopen(path.string().c_str(), "wb"); gzwrite(f, tar.data(), (unsigned)tar.size()); gzclose(f);
}

static std::string manifest(const std::string& version, const std::string& args, const std::string& shortcuts) {
    return "schema = 1\n[package]\nid = \"studio.atlas\"\nname = \"Atlas\"\nversion = \"" + version + "\"\npublisher = \"studio\"\nlicense = \"MIT\"\nminimum_client = \"1.0.0\"\n"
           "[release]\nbranch = \"beta\"\nnotes = \"Preview.\"\nvisibility = \"public\"\nsources = [\"github\"]\nallow_redistribution = true\n"
           "[github]\nrepository = \"example/atlas\"\ntag = \"v" + version + "\"\n"
           "[install]\nkind = \"portable\"\nentry = \"Atlas\"\nshortcuts = " + shortcuts + "\npreserve = [\"user-data\"]\n"
           "[[artifact]]\nos = \"windows\"\narch = \"x64\"\nmin_os = \"10.0.19045\"\nfile = \"dist/Atlas-Windows-x64.zip\"\nentry = \"Atlas.exe\"\n"
           "[[artifact]]\nos = \"linux\"\narch = \"x64\"\nlibc = \"glibc\"\nmin_libc = \"2.35\"\nfile = \"dist/Atlas-Linux-x64.tar.gz\"\n"
           "[page]\nsummary = \"Draw maps.\"\nhighlights = [\"Offline maps\"]\ndocumentation = \"https://example.org/atlas/docs\"\n"
           "[launch]\nkind = \"application\"\ntarget = \"installed-entry\"\ndefault_profile = \"standard\"\n"
           "[[launch.profile]]\nid = \"standard\"\nlabel = \"Standard\"\nargs = [\"--help\"]\n"
           "[[launch.profile]]\nid = \"serve\"\nlabel = \"Serve\"\nargs = " + args + "\n";
}
static void buildDist(const fs::path& dist, const std::string& version) {
    makeZip(dist / "Atlas-Windows-x64.zip", {{"Atlas.exe", slurp(exePath) + std::string("\0", 1) + version}, {"readme.txt", "atlas " + version}});
    makeTarGz(dist / "Atlas-Linux-x64.tar.gz", "Atlas", "linux build " + version);
}
static int64_t NOW = 1800000000;

// Large packages use zip64. Lowering where it starts makes the same records with small files.
static void largeZips() {
    auto src = base / "large";
    std::string noise(3 << 20, '\0'); randombytes_buf(noise.data(), noise.size());
    put(src / "a.txt", "first"); put(src / "deep/video.bin", noise); put(src / "deep/zeros.bin", std::string(3 << 20, '\0')); put(src / "empty", ""); put(src / "z.txt", "last");
    for (uint64_t big : {uint64_t(1), uint64_t(1000), uint64_t(1) << 20, uint64_t(0xF0000000u)}) {
        auto zip = base / ("large" + std::to_string(big) + ".zip"), to = base / ("large" + std::to_string(big));
        packZip(src, zip, big);
        CHECK(fs::file_size(zip) > noise.size() && fs::file_size(zip) < noise.size() + 20000);      // noise as it is, zeros packed
        auto files = packages::extract(zip, packages::Format::Zip, to);
        CHECK(files.size() == 5);
        for (auto& f : files) CHECK(slurp(to / f.path) == slurp(src / f.path) && f.sha256 == tuf::sha256Hex(slurp(src / f.path)));
        packages::ExtractLimits look; look.write = false;
        auto listed = packages::extract(zip, packages::Format::Zip, base / "never", look);
        CHECK(listed.size() == 5 && listed[1].sha256 == files[1].sha256 && !fs::exists(base / "never"));
        // Damaged large records are refused, never followed.
        auto bytes = slurp(zip);
        if (big == 1) for (size_t at : {bytes.size() - 22 - 20 + 8, bytes.size() - 22 - 20 - 56 + 48, bytes.size() - 22 - 20 - 56 + 40, bytes.size() - 22 - 20 - 56 + 32}) {
            auto broken = bytes; for (int k = 0; k < 7; ++k) broken[at + k] = '\xff';
            put(base / "broken.zip", broken);
            bool refused = false; try { packages::extract(base / "broken.zip", packages::Format::Zip, base / "never", look); } catch (const tuf::Error&) { refused = true; }
            CHECK(refused);
        }
    }
}

int main(int argc, char** argv) {
    if (argc < 2) { std::cerr << "usage: studio_tests <real executable>\n"; return 2; }
    if (sodium_init() < 0) return 1;
    try {
        exePath = fs::absolute(argv[1]);
        base = fs::canonical(fs::temp_directory_path()) / ("CraneStudio-" + std::to_string(randombytes_random()));
        auto project = base / "project", dist = project / "dist", keyDir = base / "keys", repoDir = base / "repo", appProfile = base / "app-profile";
        fs::create_directories(dist); fs::create_directories(appProfile);
        auto serveArgs = "[\"--profile\", \"" + appProfile.generic_string() + "\", \"serve\"]";
        auto toml1 = manifest("2.4.0", serveArgs, "[\"applications\"]");

        largeZips();
        std::cout << "Large packages OK\n";

        // 1. validate, preview and diagnostics that say what to do
        CHECK(validateProject(toml1).empty());
        auto bad = validateProject(manifest("2.4.0", serveArgs, "[\"applications\"]") + "[unknown]\n");
        CHECK(bad.size() == 1 && bad[0].code == "SCHEMA" && !bad[0].action.empty());
        auto twin = toml1;
        auto at = twin.find("os = \"linux\"\narch = \"x64\"\nlibc = \"glibc\"\nmin_libc = \"2.35\"\n");
        twin.replace(at, std::string("os = \"linux\"\narch = \"x64\"\nlibc = \"glibc\"\nmin_libc = \"2.35\"\n").size(), "os = \"windows\"\narch = \"x64\"\nentry = \"Other.exe\"\n");
        auto arm = validateProject(twin);
        CHECK(arm.size() == 1 && arm[0].code == "DUPLICATE_TARGET" && !arm[0].action.empty());
        auto page = previewPage(toml1);
        CHECK(page["title"] == "Atlas" && page["summary"] == "Draw maps." && page["requirements"].size() == 2);
        std::cout << "Validate and preview OK\n";

        // 2. build: missing builds are named, the lock is content-addressed
        try { buildRelease(toml1, dist); CHECK(false); } catch (const BuildFailure& e) { CHECK(e.diagnostics.size() == 2 && e.diagnostics[0].code == "MISSING_BUILD"); }
        buildDist(dist, "2.4.0");
        auto lock1 = buildRelease(toml1, dist);
        auto lockJson = json::parse(lock1);
        CHECK(lockIsIntact(lockJson) && lockJson["artifacts"].size() == 2 && lockJson["artifacts"][0]["inventory"].size() == 2);
        auto tampered = lockJson; tampered["package"]["version"] = "9.9.9";
        CHECK(!lockIsIntact(tampered));
        CHECK(lock1 == buildRelease(toml1, dist));                                           // the same inputs give the same release

        release::HostFacts win; win.os = "windows"; win.arch = "x64"; win.osVersion = "10.0.22631";
        auto report = testRelease(lock1, dist, win, base / "scratch");
        CHECK(report.ok && report.steps.size() >= 5);
        release::HostFacts bsd; bsd.os = "freebsd"; bsd.arch = "x64"; bsd.osVersion = "14";
        CHECK(!testRelease(lock1, dist, bsd, base / "scratch2").ok);
        CHECK(!testRelease(tampered.dump(), dist, win, base / "scratch3").ok);
        std::cout << "Build, lock and disposable-profile test OK\n";

        // 3. signing keys stay outside the project
        release::generateKeys(keyDir);
        release::requireOutside(keyDir, project);
        EXPECT_TUF(Err::Unsupported, release::requireOutside(project / "keys", project));
        EXPECT_TUF(Err::Storage, release::generateKeys(keyDir));                               // never overwrites a key

        // 4. publish: immutable releases, compare-and-set branches, one signed generation
        auto keys = release::loadKeys(keyDir);
        release::Author::init(repoDir, keys, NOW);
        release::Author author(repoDir, release::loadKeys(keyDir), NOW);
        auto before = author.paths().size();
        auto r1 = publish(author, lock1, dist, 0);
        CHECK(r1.branchRevision == 1);
        EXPECT_PUBLISH("STALE_BRANCH", publish(author, lock1, dist, 0));                      // someone else moved it: nothing is written
        EXPECT_PUBLISH("STALE_BRANCH", promote(author, "studio.atlas", "beta", "2.4.0", 5));
        CHECK(author.paths().size() > before);
        auto changedDist = base / "dist2"; buildDist(changedDist, "2.4.0-other");
        auto conflicting = buildRelease(toml1, changedDist);
        EXPECT_PUBLISH("VERSION_EXISTS", publish(author, conflicting, changedDist, 1));       // a version is one digest forever
        { std::ofstream(dist / "Atlas-Windows-x64.zip", std::ios::binary | std::ios::app) << "x"; }
        EXPECT_PUBLISH("BUILD_CHANGED", publish(author, lock1, dist, 1));                     // the build changed after it was locked
        buildDist(dist, "2.4.0");
        std::cout << "Publish, immutability and branch races OK\n";

        // 5. the client side, over verified metadata only
        auto openClient = [&](int64_t now) {
            tuf::Policy policy; policy.clock = [now] { return now; };
            struct Client { std::unique_ptr<tuf::Repository> repo; release::DirTargets targets; std::unique_ptr<release::DirSource> source; };
            auto source = std::make_unique<release::DirSource>(author.metadata());
            release::Trust trust{release::Domain::Test, base / "trust", {author.anchor()}, {}};
            auto repo = release::openRepository(trust, *source, policy);
            static std::vector<std::unique_ptr<release::DirSource>> keep;      // sources must outlive their repositories
            keep.push_back(std::move(source));
            return std::make_pair(std::move(repo), release::DirTargets(author.targets()));
        };
        // Simulate a newer publisher. The client must reject unfamiliar mandatory
        // semantics even when the new lock and the repository are correctly signed.
        {
            auto future = lockJson;
            future["extensions"]["future.example"] = {{"major",2},{"required",true}};
            future.erase("digest");
            future["digest"] = tuf::sha256Hex(tuf::canonical(tuf::parse(future.dump())));
            auto path = releasePath("studio.atlas","2.4.0","lock.json");
            author.put(path, future.dump());
            author.commit();
            auto [client, files] = openClient(NOW);
            auto generation = client->refresh();
            release::ReleaseReader oldReader(*client, files, win);
            packages::PackageStore empty(base / "old-client");
            EXPECT_TUF(Err::Unsupported, packages::installRelease(empty,*client,generation,oldReader,files,
                "studio.atlas","beta","2.4.0",base/"never-staged"));
            CHECK(!fs::exists(base/"never-staged") && empty.installed().empty());
            author.put(path,lock1);
            author.commit();
        }
        auto [repo, targets] = openClient(NOW);
        auto session = repo->refresh();
        release::ReleaseReader reader(*repo, targets, win);
        packages::PackageStore store(base / "apps");
        packages::Library library(base / "library.json");
        library.subscribe({"studio", "studio.atlas", "beta", "notify", "", 0});
        auto updates = library.updates(*repo, session, targets, store);
        CHECK(updates.size() == 1 && updates[0].installed.empty() && updates[0].available == "2.4.0");
        auto review = packages::reviewRelease(*repo, session, reader, targets, "studio.atlas", "2.4.0");
        CHECK(review.kind == "portable" && review.artifact == "Atlas-Windows-x64.zip");
        CHECK(std::find(review.permissions.begin(), review.permissions.end(), "shortcut:applications") != review.permissions.end());
        CHECK(!store.receipt({"studio", "studio.atlas", "beta"}));                                // reviewing installs nothing
        CHECK(packages::installRelease(store, *repo, session, reader, targets, "studio.atlas", "beta", "2.4.0", base / "staging") == packages::Activation::Active);
        packages::PackageId id{"studio", "studio.atlas", "beta"};
        CHECK(store.receipt(id)->version == "2.4.0" && library.updates(*repo, session, targets, store).empty());
        EXPECT_TUF(Err::BadVersion, packages::installRelease(store, *repo, session, reader, targets, "studio.atlas", "beta", "2.4.0", base / "staging"));   // not an upgrade
        std::cout << "Subscribe, review, install OK\n";

        // 6. launch: reviewed, from the receipt only, never from a link or a draft
        packages::Launcher launcher(store);
        auto expectLaunch = [&](packages::LaunchRequest req, packages::LaunchError::Code code) {
            try { launcher.start(req); } catch (const packages::LaunchError& e) { CHECK(e.code == code); return; }
            throw std::runtime_error("launch was not refused");
        };
        expectLaunch({id, "", packages::Origin::Local}, packages::LaunchError::ReviewRequired);
        launcher.acknowledge(id);
        expectLaunch({id, "", packages::Origin::DeepLink}, packages::LaunchError::Blocked);
        expectLaunch({id, "", packages::Origin::Draft}, packages::LaunchError::Blocked);
        expectLaunch({id, "no-such-profile", packages::Origin::Local}, packages::LaunchError::UnknownProfile);
        { auto quick = launcher.start({id, "standard", packages::Origin::Local}); CHECK(quick.pid > 0); }
        // editing the project afterwards cannot change what an installed copy runs
        auto edited = buildRelease(manifest("2.4.0", "[\"--evil\"]", "[\"applications\"]"), dist);
        CHECK(store.receipt(id)->launch.find("--evil") == std::string::npos && store.receipt(id)->launch.find("serve") != std::string::npos);
        // a changed binary never starts
        auto exeFile = store.entryPath(id);
        { std::fstream f(exeFile, std::ios::binary | std::ios::in | std::ios::out); f.seekp(100); f.put('\x7f'); }
        expectLaunch({id, "standard", packages::Origin::Local}, packages::LaunchError::Changed);
        packages::PackageId same = id;
        store.repair(same, packages::Package{"studio.atlas", "Atlas", "2.4.0", "studio", "portable", "Atlas", "beta", {"user-data"}, {"applications"}, {}, {}, {}, "", false},
                     [&] { packages::Payload p; p.file = dist / "Atlas-Windows-x64.zip"; p.fileName = "Atlas-Windows-x64.zip"; p.digest = lockJson["artifacts"][0]["sha256"]; p.entry = "Atlas.exe";
                           for (auto& i : lockJson["artifacts"][0]["inventory"]) p.inventory.push_back({i["path"], i["size"], i["sha256"]}); return p; }());
        launcher.start({id, "standard", packages::Origin::Local});
        // with no repository at all, the installed application still starts
        std::cout << "Launch rules OK\n";

        // 7. an update that changes permissions waits for the running app, then needs a fresh review
        auto running = launcher.start({id, "serve", packages::Origin::Local});
        CHECK(store.liveLeases(id) == 1);
        auto toml2 = manifest("2.5.0", serveArgs, "[\"applications\", \"desktop\"]");
        buildDist(dist, "2.5.0");
        auto lock2 = buildRelease(toml2, dist);
        CHECK(publish(author, lock2, dist, 1).branchRevision == 2);
        repo.reset();
        auto [repo2, targets2] = openClient(NOW + 60);
        auto session2 = repo2->refresh();
        release::ReleaseReader reader2(*repo2, targets2, win);
        auto next = library.updates(*repo2, session2, targets2, store);
        CHECK(next.size() == 1 && next[0].installed == "2.4.0" && next[0].available == "2.5.0");
        auto review2 = packages::reviewRelease(*repo2, session2, reader2, targets2, "studio.atlas", "2.5.0");
        CHECK(review2.permissions.size() == review.permissions.size() + 1);                  // the new shortcut is called out
        EXPECT_TUF(Err::Stale, packages::installRelease(store, *repo2, session2, reader2, targets2, "studio.atlas", "beta", "2.5.0", base / "staging", false, review.digest));   // approval of 2.4.0 does not cover 2.5.0
        CHECK(review2.digest != review.digest && !review2.digest.empty());
        CHECK(packages::installRelease(store, *repo2, session2, reader2, targets2, "studio.atlas", "beta", "2.5.0", base / "staging", false, review2.digest) == packages::Activation::Deferred);
        CHECK(store.receipt(id)->version == "2.4.0");                                         // the running copy is untouched
        CHECK(!launcher.stop(id, running.pid, 200ms, false));                                 // a console program has no window to ask
        CHECK(launcher.stop(id, running.pid, 200ms, true));
        running.lease.release();
        CHECK(store.activatePending(id) == packages::Activation::Active && store.receipt(id)->version == "2.5.0");
        expectLaunch({id, "standard", packages::Origin::Local}, packages::LaunchError::ReviewRequired);   // new permissions, new review
        launcher.acknowledge(id);
        launcher.start({id, "standard", packages::Origin::Local});
        std::cout << "Update beside a running app, review of changed permissions OK\n";

        // 8. promote, pin, withdraw and a rolled-back pointer
        CHECK(promote(author, "studio.atlas", "beta", "2.4.0", 2).branchRevision == 3);       // a deliberate step back is a new, higher revision
        repo2.reset();
        auto [repo3, targets3] = openClient(NOW + 120);
        auto session3 = repo3->refresh();
        release::ReleaseReader reader3(*repo3, targets3, win);
        auto back = library.updates(*repo3, session3, targets3, store);
        CHECK(back.size() == 1 && back[0].available == "2.4.0" && back[0].installed == "2.5.0");
        EXPECT_TUF(Err::BadVersion, packages::installRelease(store, *repo3, session3, reader3, targets3, "studio.atlas", "beta", "2.4.0", base / "staging"));
        library.pin("studio.atlas", "beta", "2.5.0");
        auto pinned = library.updates(*repo3, session3, targets3, store);
        CHECK(pinned.empty());                                                                // pinned to what is installed
        library.unpin("studio.atlas", "beta");
        withdraw(author, "studio.atlas", "2.5.0");
        repo3.reset();
        auto [repo4, targets4] = openClient(NOW + 180);
        auto session4 = repo4->refresh();
        release::ReleaseReader reader4(*repo4, targets4, win);
        EXPECT_TUF(Err::Revoked, packages::installRelease(store, *repo4, session4, reader4, targets4, "studio.atlas", "beta", "2.5.0", base / "staging2", true));
        EXPECT_PUBLISH("REVOKED", promote(author, "studio.atlas", "beta", "2.5.0", 3));
        CHECK(packages::readPointer(*repo4, session4, targets4, "studio.atlas", "beta").revision == 3);   // withdrawing a release no branch used moves nothing
        withdraw(author, "studio.atlas", "2.4.0");                                              // the branch points here, so it is withdrawn too
        repo4.reset();
        auto [repo5, targets5] = openClient(NOW + 240);
        auto session5 = repo5->refresh();
        auto pointer = packages::readPointer(*repo5, session5, targets5, "studio.atlas", "beta");
        CHECK(pointer.revision == 4 && pointer.version.empty() && pointer.withdrawn == "2.4.0");
        CHECK(library.updates(*repo5, session5, targets5, store).empty());                       // nothing is offered from a withdrawn branch
        auto inflated = library.list()[0];
        packages::Library liar(base / "liar.json");
        inflated.lastRevision = 99;
        liar.subscribe(inflated);
        EXPECT_TUF(Err::BadVersion, liar.updates(*repo5, session5, targets5, store));            // a pointer older than one already seen is a rollback
        std::cout << "Promote, pin, withdraw and pointer rollback OK\n";

        std::error_code ec; fs::remove_all(base, ec);
        std::cout << checks << " checks passed\n";
    } catch (const std::exception& e) { std::cerr << "FAILED: " << e.what() << "\n"; return 1; }
    return 0;
}
