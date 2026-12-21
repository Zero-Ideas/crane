// PR 05 tests: slots, trial activation, rollback and recovery from a crash at every step.
// The candidate's "health" is the exit code of a real process (cranectl), so this exercises real process control.
#include "slots.hpp"
#include <fstream>
#include <iostream>
#include <map>
#include <sodium.h>
using namespace crane::launcher;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

static int checks = 0;
#define CHECK(cond) do { ++checks; if (!(cond)) throw std::runtime_error(std::string(__FILE__ ":") + std::to_string(__LINE__) + ": " #cond); } while (0)
template<class F> static std::optional<Code> failure(F f) {
    try { f(); } catch (const Error& e) { return e.code; }
    return std::nullopt;
}
#define EXPECT(code, expr) do { ++checks; auto got = failure([&] { (void)(expr); }); if (got != std::optional<Code>(code)) throw std::runtime_error(std::string(__FILE__ ":") + std::to_string(__LINE__) + ": expected " + name(code) + " got " + (got ? name(*got) : "no error") + ": " #expr); } while (0)
struct SimulatedCrash : std::exception {};

static fs::path exe;     // a real executable used as the application payload
static fs::path base;
static int counter = 0;

static std::string slurp(const fs::path& p) { std::ifstream in(p, std::ios::binary); return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()); }
static void put(const fs::path& p, const std::string& s) { fs::create_directories(p.parent_path()); std::ofstream(p, std::ios::binary) << s; }
static std::string sha(const std::string& s) {
    unsigned char d[32]; crypto_hash_sha256(d, (const unsigned char*)s.data(), s.size());
    static const char h[] = "0123456789abcdef"; std::string o; for (auto b : d) { o += h[b >> 4]; o += h[b & 15]; } return o;
}
// A version folder: the real executable plus a data file that differs per version.
static fs::path payload(const std::string& version) {
    auto dir = base / ("src-" + version + "-" + std::to_string(++counter));
    fs::create_directories(dir);
    fs::copy_file(exe, dir / "app.exe");
    put(dir / "data" / "version.txt", version);
    return dir;
}
static ProcessProbe healthy() { return ProcessProbe("app.exe", {"--help"}, 15s); }
static ProcessProbe crashes() { return ProcessProbe("app.exe", {"bogus-command"}, 15s); }   // exits 2
static ProcessProbe hangs() { return ProcessProbe("app.exe", {"serve"}, 700ms); }            // never exits on its own

// The data that must survive everything: received files, resume records, trust state.
struct Sentinels {
    fs::path dir; std::map<std::string, std::string> hashes;
    explicit Sentinels(const fs::path& profile) : dir(profile) {
        put(dir / "Received" / "batch-1" / "hello.txt", "received file");
        put(dir / "Resume" / "out-ticket.json", "{\"resume\":true}");
        put(dir / "trust" / "root.json", "{\"root\":1}");
        for (auto& e : fs::recursive_directory_iterator(dir)) if (e.is_regular_file()) hashes[fs::relative(e.path(), dir).string()] = sha(slurp(e.path()));
    }
    bool intact() const {
        std::map<std::string, std::string> now;
        for (auto& e : fs::recursive_directory_iterator(dir)) if (e.is_regular_file()) now[fs::relative(e.path(), dir).string()] = sha(slurp(e.path()));
        return now == hashes;
    }
};

// A ready installation: core 1.0.0 current, 1.1.0 installed and verified but not active.
struct World {
    fs::path root;
    std::unique_ptr<Installation> inst;
    std::unique_ptr<Sentinels> keep;
    World(int64_t schema = 1) {
        root = base / ("w" + std::to_string(++counter));
        inst = std::make_unique<Installation>(root, Owner::User, schema);
        keep = std::make_unique<Sentinels>(inst->profile());
        inst->install("core", {"1.0.0", 1, 1}, payload("1.0.0"));
        auto probe = healthy();
        inst->activate("core", "1.0.0", probe);
        inst->install("core", {"1.1.0", 1, 1}, payload("1.1.0"));
    }
    void restart(int64_t schema = 1) { inst = std::make_unique<Installation>(root, Owner::User, schema); inst->recover(); }
    std::string current(const char* kind = "core") { auto a = inst->active(); return a.current.count(kind) ? a.current.at(kind) : ""; }
};
static void crashAt(const char* point) { Installation::failpoint = [point](const char* p) { if (std::string(p) == point) throw SimulatedCrash(); }; }
static void powerBack() { Installation::failpoint = nullptr; }

static void basics() {
    // portable adoption: the original stays exactly where and what it was
    auto portable = base / "portable" / "Crane.exe";
    fs::create_directories(portable.parent_path());
    fs::copy_file(exe, portable);
    auto before = sha(slurp(portable));
    Installation inst(base / "adopt", Owner::User, 1);
    Sentinels keep(inst.profile());
    inst.adopt(portable, {"1.0.0", 1, 1}, "app.exe");
    CHECK(fs::exists(portable) && sha(slurp(portable)) == before);
    CHECK(inst.active().current.at("core") == "1.0.0");
    CHECK(fs::exists(inst.resolve("core") / "app.exe"));                            // resolves with no network involved
    EXPECT(Code::BadSlot, inst.resolve("launcher"));

    // a healthy upgrade commits, a crashing or hanging one does not
    inst.install("core", {"1.1.0", 1, 1}, payload("1.1.0"));
    inst.install("core", {"1.2.0", 1, 1}, payload("1.2.0"));
    inst.install("core", {"1.3.0", 1, 1}, payload("1.3.0"));
    auto bad = crashes();
    EXPECT(Code::TrialFailed, inst.activate("core", "1.1.0", bad));
    CHECK(inst.active().current.at("core") == "1.0.0" && !inst.active().trial);
    auto hang = hangs();
    auto started = std::chrono::steady_clock::now();
    EXPECT(Code::TrialFailed, inst.activate("core", "1.2.0", hang));
    CHECK(std::chrono::steady_clock::now() - started < 10s && inst.active().current.at("core") == "1.0.0");
    auto good = healthy();
    auto gen = inst.active().generation;
    inst.activate("core", "1.3.0", good);
    auto a = inst.active();
    CHECK(a.current.at("core") == "1.3.0" && a.previous.at("core") == "1.0.0" && a.generation > gen && !a.trial);
    inst.activate("core", "1.3.0", good);                                           // already current: nothing happens
    CHECK(keep.intact());                                                           // Received, Resume and trust state were never touched
    std::cout << "Adoption, healthy, crashing and hanging trials OK\n";
}

static void crashEveryStep() {
    // Activation: before the commit rename the old version stays active, after it the new one does.
    for (auto [point, committed] : std::vector<std::pair<const char*, bool>>{{"trial-written", false}, {"probe-done", false}, {"before-commit", false}, {"after-commit", true}}) {
        World w;
        auto probe = healthy();
        crashAt(point);
        bool crashed = false;
        try { w.inst->activate("core", "1.1.0", probe); } catch (const SimulatedCrash&) { crashed = true; }
        powerBack();
        CHECK(crashed);
        w.restart();
        CHECK(w.current() == (committed ? "1.1.0" : "1.0.0"));
        CHECK(!w.inst->active().trial);
        auto dir = w.inst->resolve("core");                                         // the active version is complete and launchable
        CHECK(slurp(dir / "data" / "version.txt") == (committed ? "1.1.0" : "1.0.0"));
        CHECK(w.keep->intact());
        if (!committed) { w.inst->activate("core", "1.1.0", probe); CHECK(w.current() == "1.1.0"); }   // and the update can simply be retried
    }
    // Installation: an unpublished slot never appears, a published one is whole.
    for (auto [point, published] : std::vector<std::pair<const char*, bool>>{{"installed-copy", false}, {"before-publish", false}, {"after-publish", true}}) {
        World w;
        crashAt(point);
        bool crashed = false;
        try { w.inst->install("core", {"1.2.0", 1, 1}, payload("1.2.0")); } catch (const SimulatedCrash&) { crashed = true; }
        powerBack();
        CHECK(crashed);
        w.restart();
        auto slot = w.root / "slots" / "core" / "1.2.0";
        CHECK(fs::exists(slot) == published);
        for (auto& e : fs::directory_iterator(w.root / "slots" / "core")) CHECK(e.path().filename().string().rfind(".tmp-", 0) != 0);   // no leftovers
        if (!published) w.inst->install("core", {"1.2.0", 1, 1}, payload("1.2.0"));
        auto probe = healthy();
        w.inst->activate("core", "1.2.0", probe);
        CHECK(w.current() == "1.2.0" && w.keep->intact());
    }
    // Adoption of a portable build
    for (auto [point, committed] : std::vector<std::pair<const char*, bool>>{{"before-commit", false}, {"after-commit", true}}) {
        auto root = base / ("adoptcrash-" + std::string(point));
        auto portable = base / "portable" / "Crane.exe";
        { Installation i(root, Owner::User, 1); crashAt(point); try { i.adopt(portable, {"1.0.0", 1, 1}, "app.exe"); } catch (const SimulatedCrash&) {} powerBack(); }
        Installation again(root, Owner::User, 1);
        again.recover();
        CHECK(again.active().current.count("core") == (committed ? 1u : 0u));
        CHECK(fs::exists(portable));
        for (auto& e : fs::directory_iterator(root)) CHECK(e.path().filename().string().rfind("adopt-", 0) != 0);
    }
    // A half-written active.json can only exist as a temporary file, which recovery removes without reading it
    {
        World w;
        put(w.root / "active.json.tmp-deadbeef", "{ not json");
        auto before = slurp(w.root / "active.json");
        w.restart();
        CHECK(!fs::exists(w.root / "active.json.tmp-deadbeef") && w.current() == "1.0.0");
        (void)before;
    }
    std::cout << "Crash at every step of install, adopt and activate recovers OK\n";
}

static void launcherAndBootstrap() {
    World w;
    auto probe = healthy();
    w.inst->install("launcher", {"1.0.0", 1, 1}, payload("L1"));
    w.inst->activate("launcher", "1.0.0", probe);
    w.inst->install("launcher", {"1.1.0", 1, 1}, payload("L2"));
    w.inst->activate("launcher", "1.1.0", probe);
    CHECK(w.current("launcher") == "1.1.0" && w.current("core") == "1.0.0");        // launcher self-update leaves Core alone
    auto bad = crashes();
    w.inst->install("launcher", {"1.2.0", 1, 1}, payload("L3"));
    EXPECT(Code::TrialFailed, w.inst->activate("launcher", "1.2.0", bad));
    CHECK(w.current("launcher") == "1.1.0");
    w.inst->rollback("launcher");
    CHECK(w.current("launcher") == "1.0.0");

    // bootstrap is replaced on its own track, with a backup, and only for matching bytes
    std::string v1 = "bootstrap one", v2 = "bootstrap two";
    w.inst->replaceBootstrap(v1, sha(v1));
    EXPECT(Code::InvalidInput, w.inst->replaceBootstrap(v2, sha("something else")));
    CHECK(slurp(w.inst->bootstrap()) == v1);
    crashAt("bootstrap-backup");
    try { w.inst->replaceBootstrap(v2, sha(v2)); } catch (const SimulatedCrash&) {}
    powerBack();
    CHECK(slurp(w.inst->bootstrap()) == v1);                                         // a crash mid-replacement keeps the old stub
    w.inst->replaceBootstrap(v2, sha(v2));
    CHECK(slurp(w.inst->bootstrap()) == v2 && slurp(w.root / "bootstrap" / "bootstrap.prev") == v1);
    CHECK(w.current("core") == "1.0.0");
    std::cout << "Launcher self-update and bootstrap replacement OK\n";
}

static void rollbackRules() {
    {   // rollback returns to the earlier version, and only while it can still read the profile database
        World w;
        auto probe = healthy();
        w.inst->activate("core", "1.1.0", probe);
        w.inst->rollback("core");
        CHECK(w.current() == "1.0.0" && w.inst->active().previous.at("core") == "1.1.0");
        w.inst->rollback("core");
        CHECK(w.current() == "1.1.0");                                               // and forward again
        EXPECT(Code::NothingToRollBack, Installation(base / "empty", Owner::User, 1).rollback("core"));
    }
    {   // the database moved to schema 2. 1.0.0 only reads schema 1, so it must not be restored over newer data
        World w;
        w.inst->install("core", {"2.0.0", 1, 2}, payload("2.0.0"));
        auto probe = healthy();
        w.inst->activate("core", "2.0.0", probe);
        w.restart(2);                                                                 // the profile database is now schema 2
        EXPECT(Code::RollbackBlocked, w.inst->rollback("core"));
        CHECK(w.current() == "2.0.0" && w.keep->intact());
        w.restart(3);
        EXPECT(Code::RollbackBlocked, w.inst->resolve("core"));
        CHECK(w.keep->intact());
        w.restart(2);
        // a build that cannot read the current schema is refused at the door
        w.inst->install("core", {"0.9.0", 1, 1}, payload("0.9.0"));
        EXPECT(Code::InvalidInput, w.inst->activate("core", "0.9.0", probe));
    }
    {   // a changed, deleted or added file makes a slot unusable. Nothing starts from it
        World w;
        auto probe = healthy();
        auto slot = w.root / "slots" / "core" / "1.1.0";
        { std::fstream f(slot / "data" / "version.txt", std::ios::binary | std::ios::in | std::ios::out); f.put('X'); }
        EXPECT(Code::BadSlot, w.inst->activate("core", "1.1.0", probe));
        CHECK(w.current() == "1.0.0");
        put(w.root / "slots" / "core" / "1.0.0" / "extra.dll", "undeclared");
        EXPECT(Code::BadSlot, w.inst->resolve("core"));
        fs::remove(w.root / "slots" / "core" / "1.0.0" / "extra.dll");
        fs::remove(w.root / "slots" / "core" / "1.0.0" / "data" / "version.txt");
        EXPECT(Code::BadSlot, w.inst->resolve("core"));
    }
    {   // an installation owned by the OS is never changed by Crane
        World w;
        Installation system(w.root, Owner::System, 1);
        auto probe = healthy();
        EXPECT(Code::ExternalOwner, system.install("core", {"9.9.9", 1, 1}, payload("9.9.9")));
        EXPECT(Code::ExternalOwner, system.activate("core", "1.1.0", probe));
        EXPECT(Code::ExternalOwner, system.rollback("core"));
        EXPECT(Code::ExternalOwner, system.prune());
        CHECK(system.resolve("core") == w.inst->resolve("core"));                    // reading is still fine
    }
    {   // pruning keeps what recovery needs and nothing else
        World w;
        auto probe = healthy();
        w.inst->activate("core", "1.1.0", probe);
        w.inst->install("core", {"1.2.0", 1, 1}, payload("1.2.0"));
        w.inst->prune();
        CHECK(fs::exists(w.root / "slots/core/1.0.0") && fs::exists(w.root / "slots/core/1.1.0") && !fs::exists(w.root / "slots/core/1.2.0"));
        CHECK(w.keep->intact());
    }
    {   // bad names cannot escape the slots folder
        World w;
        EXPECT(Code::InvalidInput, w.inst->install("core", {"../evil", 1, 1}, payload("x")));
        EXPECT(Code::InvalidInput, w.inst->install("tools", {"1.0.0", 1, 1}, payload("x")));
        EXPECT(Code::InvalidInput, w.inst->install("core", {"1.1.0", 1, 1}, payload("again")));   // slots are immutable
    }
    std::cout << "Rollback, integrity, ownership and pruning rules OK\n";
}

int main(int argc, char** argv) {
    if (argc < 2) { std::cerr << "usage: launcher_tests <path to a real executable that exits 0 for --help>\n"; return 2; }
    if (sodium_init() < 0) return 1;
    try {
        exe = fs::absolute(argv[1]);
        base = fs::canonical(fs::temp_directory_path()) / ("CraneLauncher-" + std::to_string(randombytes_random()));
        fs::create_directories(base);
        basics();
        crashEveryStep();
        launcherAndBootstrap();
        rollbackRules();
        std::error_code ec; fs::remove_all(base, ec);
        std::cout << checks << " checks passed\n";
    } catch (const std::exception& e) { std::cerr << "FAILED: " << e.what() << "\n"; return 1; }
    return 0;
}
