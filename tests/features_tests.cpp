// PR 06 tests: requested versus required, reviewed plans bound to exact inputs, draining, rollback, inert sample module.
#include "planner.hpp"
#include <fstream>
#include <iostream>
#include <sodium.h>
using namespace crane::features;

static int checks = 0;
#define CHECK(cond) do { ++checks; if (!(cond)) throw std::runtime_error(std::string(__FILE__ ":") + std::to_string(__LINE__) + ": " #cond); } while (0)
#define EXPECT(c, expr) do { ++checks; bool ok = false; try { (void)(expr); } catch (const Error& e) { ok = e.code == (c); } if (!ok) throw std::runtime_error(std::string(__FILE__ ":") + std::to_string(__LINE__) + ": expected " + name(c) + ": " #expr); } while (0)

static Component comp(const std::string& id, const std::string& v, std::vector<std::string> req = {}, std::vector<std::string> perms = {}) {
    Component c; c.id = id; c.version = v; c.digest = "sha256:" + id + v; c.requires_ = std::move(req); c.permissions = std::move(perms); return c;
}
static ReleaseSet release(const std::string& packagesVersion = "1.0.0") {
    ReleaseSet s; s.platform = "windows-x64"; s.coreApi = 1;
    for (auto c : {comp("packages", packagesVersion, {}, {"network.https"}), comp("networks", "1.0.0", {}, {"network.p2p"}),
                   comp("peers", "1.0.0", {"packages"}, {"storage.seed"}), comp("studio", "1.0.0", {"packages"}), comp("admin", "1.0.0", {"networks"})})
        s.components[c.id] = c;
    return s;
}

// The inert sample module: it only records what it was asked to do.
struct Inert : ModuleOps {
    std::vector<std::string> log;
    std::string failOn;                       // e.g. "activate:peers"
    void maybeFail(const std::string& what) { if (what == failOn) throw std::runtime_error("injected failure in " + what); }
    void install(const Step& s) override { maybeFail("install:" + s.id); log.push_back("install:" + s.id + "@" + s.version); }
    void activate(const Step& s) override { maybeFail("activate:" + s.id); log.push_back("activate:" + s.id); }
    void deactivate(const std::string& id) override { maybeFail("deactivate:" + id); log.push_back("deactivate:" + id); }
    void remove(const std::string& id, bool data) override { maybeFail("remove:" + id); log.push_back(std::string("remove:") + id + (data ? "+data" : "")); }
    void undo(const Step& s) override { log.push_back("undo:" + s.id); }
};
static std::vector<std::string> ids(const Plan& p) { std::vector<std::string> v; for (auto& s : p.steps) v.push_back(s.id); return v; }

int main() {
    if (sodium_init() < 0) return 1;
    try {
        auto dir = std::filesystem::temp_directory_path() / ("CraneFeatures-" + std::to_string(randombytes_random()));
        std::filesystem::create_directories(dir);
        auto set = release();

        {   // portable startup: a profile that has never seen features needs nothing, and an empty plan is empty
            Store store(dir / "none" / "features.json");
            auto p = store.load();
            CHECK(p.revision == 0 && p.installed.empty());
            auto empty = plan(p, set, {});
            CHECK(empty.steps.empty() && empty.blockers.empty() && empty.permissionsAdded.empty());
        }
        Store store(dir / "features.json");
        Inert ops;
        Change addPeers; addPeers.add = {"peers"};

        {   // asking for peers also requires packages. The plan says so and lists new permissions once
            auto p = plan(store.load(), set, addPeers);
            CHECK(ids(p) == std::vector<std::string>({"packages", "peers"}));          // dependencies first
            CHECK(p.required == std::vector<std::string>({"packages"}));
            CHECK(p.permissionsAdded == std::vector<std::string>({"network.https", "storage.seed"}));
            CHECK(p.digest == plan(store.load(), set, addPeers).digest);                // deterministic
            EXPECT(Code::NotApproved, apply(p, "not the digest", addPeers, store, set, {}, ops));
            CHECK(ops.log.empty() && store.load().revision == 0);                       // nothing happened
            CHECK(apply(p, p.digest, addPeers, store, set, {}, ops) == Applied::Done);
            auto after = store.load();
            CHECK(after.revision == 1 && after.requested == std::set<std::string>({"peers"}) && after.installed.size() == 2);
            CHECK(after.granted.count("storage.seed") && after.granted.count("network.https"));
            CHECK(ops.log == std::vector<std::string>({"install:packages@1.0.0", "activate:packages", "install:peers@1.0.0", "activate:peers"}));
            CHECK(plan(after, set, addPeers).steps.empty());                            // applying again changes nothing
        }
        {   // a feature that is still needed cannot be removed on its own
            Change rm; rm.remove = {"packages"};
            auto p = plan(store.load(), set, rm);
            CHECK(!p.blockers.empty());
            EXPECT(Code::Blocked, apply(p, p.digest, rm, store, set, {}, ops));
            CHECK(store.load().installed.size() == 2);
            Change off; off.disable = {"packages"};
            CHECK(!plan(store.load(), set, off).blockers.empty());                      // nor switched off beneath its dependent
        }
        {   // disabling keeps the module and its data. Enabling brings it back
            Change off; off.disable = {"peers"};
            ops.log.clear();
            auto p = plan(store.load(), set, off);
            apply(p, p.digest, off, store, set, {}, ops);
            CHECK(ops.log == std::vector<std::string>({"deactivate:peers"}) && store.load().disabled.count("peers") && store.load().installed.count("peers"));
            Change on; on.enable = {"peers"};
            ops.log.clear();
            auto q = plan(store.load(), set, on);
            apply(q, q.digest, on, store, set, {}, ops);
            CHECK(ops.log == std::vector<std::string>({"activate:peers"}) && !store.load().disabled.count("peers"));
        }
        {   // a stale plan is refused: another change landed, or the release set moved
            Change studio; studio.add = {"studio"};
            auto reviewed = plan(store.load(), set, studio);
            Change nets; nets.add = {"networks"};
            auto other = plan(store.load(), set, nets);
            apply(other, other.digest, nets, store, set, {}, ops);
            EXPECT(Code::StalePlan, apply(reviewed, reviewed.digest, studio, store, set, {}, ops));
            auto fresh = plan(store.load(), set, studio);
            auto newer = release("1.1.0");
            EXPECT(Code::StalePlan, apply(fresh, fresh.digest, studio, store, newer, {}, ops));   // different digests for the same component
            CHECK(!store.load().installed.count("studio"));
            apply(fresh, fresh.digest, studio, store, set, {}, ops);
            CHECK(store.load().installed.count("studio"));
        }
        {   // running work holds a lease: never closed silently
            Change rm; rm.remove = {"peers"};
            auto p = plan(store.load(), set, rm, {"peers"});
            CHECK(p.drain == std::vector<std::string>({"peers"}));
            auto before = store.load().revision;
            ops.log.clear();
            EXPECT(Code::JobsActive, apply(p, p.digest, rm, store, set, {"peers"}, ops));
            CHECK(apply(p, p.digest, rm, store, set, {"peers"}, ops, true) == Applied::Deferred);
            CHECK(ops.log.empty() && store.load().revision == before);                  // untouched while the transfer runs
            auto idle = plan(store.load(), set, rm, {});
            CHECK(idle.drain.empty());
            apply(idle, idle.digest, rm, store, set, {}, ops);
            CHECK(!store.load().installed.count("peers") && store.load().installed.count("packages"));   // packages stays: studio needs it
            CHECK(ops.log.front() == "deactivate:peers");
        }
        {   // a failing module rolls everything back and leaves the profile as it was
            Change admin; admin.add = {"admin"};
            auto before = store.load();
            auto p = plan(before, set, admin);
            Inert failing; failing.failOn = "activate:admin";
            EXPECT(Code::ApplyFailed, apply(p, p.digest, admin, store, set, {}, failing));
            CHECK(failing.log.back() == "undo:admin");
            auto after = store.load();
            CHECK(after.revision == before.revision && after.installed == before.installed && after.requested == before.requested);
            Change both; both.add = {"peers"};
            auto q = plan(store.load(), set, both);                                     // peers needs nothing new but is not installed
            Inert second; second.failOn = "activate:peers";
            EXPECT(Code::ApplyFailed, apply(q, q.digest, both, store, set, {}, second));
            CHECK(!store.load().installed.count("peers"));
        }
        {   // data is removed only when asked. Unavailable or incompatible features are explained
            Change rm; rm.remove = {"admin", "networks"};
            Inert o;
            auto p = plan(store.load(), set, rm);
            apply(p, p.digest, rm, store, set, {}, o);
            CHECK(std::count(o.log.begin(), o.log.end(), std::string("remove:networks")) == 1 && o.log.back() != "remove:networks+data");
            Change gone; gone.add = {"unknown"};
            auto bad = plan(store.load(), set, gone);
            CHECK(bad.blockers.size() == 1 && bad.blockers[0].find("newer Crane release") != std::string::npos);
            auto oldCore = release(); oldCore.components["studio"].coreApiMin = 2; oldCore.components["studio"].coreApiMax = 2;
            Change studio; studio.add = {"studio"};
            CHECK(!plan(Profile{}, oldCore, studio).blockers.empty());
            auto clash = release(); clash.components["studio"].conflicts = {"peers"};
            Change both; both.add = {"studio", "peers"};
            CHECK(!plan(Profile{}, clash, both).blockers.empty());
            Change wipe; wipe.remove = {"studio"}; wipe.removeData = true;
            Inert d; auto w = plan(store.load(), set, wipe);
            apply(w, w.digest, wipe, store, set, {}, d);
            CHECK(std::find(d.log.begin(), d.log.end(), "remove:studio+data") != d.log.end());
        }
        {   // the profile cannot be saved: every step is undone
            { std::ofstream(dir / "afile") << "x"; }                                   // a file where the profile folder should be: load works, save cannot
            Store bad(dir / "afile" / "features.json");
            Inert o;
            auto p = plan(Profile{}, set, addPeers);
            EXPECT(Code::ApplyFailed, apply(p, p.digest, addPeers, bad, set, {}, o));
            CHECK(std::count_if(o.log.begin(), o.log.end(), [](auto& l) { return l.rfind("undo:", 0) == 0; }) == 2);
            { std::ofstream(dir / "corrupt.json") << "{ not json"; }
            EXPECT(Code::Storage, Store(dir / "corrupt.json").load());
        }
        std::cout << checks << " checks passed\n";
        std::error_code ec; std::filesystem::remove_all(dir, ec);
    } catch (const std::exception& e) { std::cerr << "FAILED: " << e.what() << "\n"; return 1; }
    return 0;
}
