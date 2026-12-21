// Journal tests: migrations, idempotency, revisions, injected interruption, bad profiles.
#include "journal.hpp"
#include <fstream>
#include <iostream>
#include <sqlite3.h>
using namespace crane;

static fs::path base;
static int n = 0;
static fs::path fresh() { return base / ("p" + std::to_string(++n)) / "journal.db"; }
static JobRecord seed(const char* title = "a.txt") {
    JobRecord j; j.session = "ses-x"; j.direction = "out"; j.title = title; j.entries = 1; j.total = 10; return j;
}
template<class F> static void throws(F f, const char* contains, const char* what) {
    try { f(); } catch (const std::exception& e) {
        require(std::string(e.what()).find(contains) != std::string::npos, (std::string(what) + ": wrong error: " + e.what()).c_str());
        return;
    }
    throw std::runtime_error(std::string(what) + ": expected an error");
}

int main() {
    if (sodium_init() < 0) return 1;
    try {
        base = fs::canonical(fs::temp_directory_path()) / ("CraneJournal-" + std::to_string(randombytes_random()));
        fs::create_directory(base);

        { // Idempotency and revisions
            auto f = fresh(); Journal j(f);
            auto a = j.begin("k1", "d1", seed());
            require(!a.duplicate, "first begin");
            auto b = j.begin("k1", "d1", seed());
            require(b.duplicate && b.id == a.id && j.jobs().size() == 1, "duplicate submission made a second job");
            throws([&] { j.begin("k1", "other", seed()); }, "KEY_REUSED", "key reuse");
            require(!j.transition(a.id, 7, "active"), "stale revision accepted");
            require(j.transition(a.id, 1, "active"), "valid transition");
            require(!j.transition(a.id, 1, "completed"), "second writer with old revision accepted");
            require(j.transition(a.id, 2, "completed", "verified"), "complete");
            require(!j.transition(a.id, 3, "active"), "terminal job reopened");
            j.recipient(a.id, "r1", "Bob", "delivered", "a.txt");
            j.recipient(a.id, "r1", "Bob", "delivered", "a.txt");
            require(j.recipients(a.id).size() == 1, "one outcome per recipient");
            j.resumeRef(a.id, "ref1"); j.resumeRef(a.id, "ref1");
            require(j.resumeRefs(a.id).size() == 1, "resume reference");
            auto ev = j.events(0);
            require(ev.size() == 3 && ev[0].seq < ev[1].seq && ev[2].state == "completed", "ordered events");
            require(j.events(ev[1].seq).size() == 1, "event cursor");
            std::cout << "Idempotency, revisions, recipients, events OK\n";
        }
        { // Interruption before and after each durable write, then reopen
            for (const char* point : {"before-commit", "after-commit"}) {
                auto f = fresh();
                std::string id;
                { Journal j(f); id = j.begin("k", "d", seed()).id; }
                Journal::failpoint = [&](const char* p) { if (std::string(p) == point) throw std::runtime_error("crash"); };
                { Journal j(f);
                  try { j.transition(id, 1, "active"); } catch (const std::exception&) {}
                  Journal::failpoint = nullptr; }
                Journal j(f);
                auto rec = j.job(id);
                bool applied = std::string(point) == "after-commit";
                require(rec && rec->state == (applied ? "active" : "offered") && rec->revision == (applied ? 2u : 1u), "partial write visible");
                require(j.events(0).size() == (applied ? 2u : 1u), "event without matching state");
                // Retrying the same submission after the crash yields the same job.
                require(j.begin("k", "d", seed()).id == id, "duplicate after restart");
                require(j.jobs().size() == 1, "second job after restart");
            }
            std::cout << "Interruption before and after commit OK\n";
        }
        { // Restart reconciliation
            auto f = fresh(); std::string live, done, gone;
            fs::create_directories(base / "deliv");
            { Journal j(f);
              live = j.begin("a", "1", seed("live")).id; j.transition(live, 1, "active");
              auto s = seed("done"); s.direction = "in";
              done = j.begin("b", "2", s).id; j.transition(done, 1, "completed", "verified", utf8(base / "deliv"));
              s.title = "gone"; gone = j.begin("c", "3", s).id; j.transition(gone, 1, "completed", "verified", utf8(base / "nope")); }
            Journal j(f);
            require(j.reconcile() == 2, "reconcile count");
            require(j.job(live)->state == "interrupted" && j.job(done)->state == "completed" && j.job(gone)->state == "missing", "reconcile states");
            require(j.reconcile() == 0, "reconcile is idempotent");
            require(j.transition(live, j.job(live)->revision, "active", "resumed"), "interrupted job resumes");
            j.resumeRef(live, "r-live");
            require(j.transition(live, j.job(live)->revision, "interrupted", "tunnel closed"), "pause");
            require(j.interruptedByRef("r-live") && j.interruptedByRef("r-live")->id == live && !j.interruptedByRef("other"), "lookup by reference");
            std::cout << "Reconcile OK\n";
        }
        { // Newer schema is refused, data untouched
            auto f = fresh();
            { Journal j(f); j.begin("k", "d", seed()); }
            { sqlite3* db; sqlite3_open(utf8(f).c_str(), &db); sqlite3_exec(db, "PRAGMA user_version=99", 0, 0, 0); sqlite3_close(db); }
            throws([&] { Journal j(f); }, "downgrade", "newer schema");
            { sqlite3* db; sqlite3_open(utf8(f).c_str(), &db);   // pretend this is an older v1 database
              sqlite3_exec(db, "DROP TABLE commands;PRAGMA user_version=1", 0, 0, 0); sqlite3_close(db); }
            Journal j(f);
            require(j.jobs().size() == 1, "data lost after refused downgrade or migration");
            auto backup = f; backup += ".bak-v1";
            require(fs::exists(backup), "no backup before migrating an existing database");
            j.saveCommand("c1", "d", "{}");
            require(j.command("c1") && j.command("c1")->digest == "d", "migrated table usable");
            std::cout << "Downgrade refusal OK\n";
        }
        { // Failed migration leaves a database that opens cleanly afterwards
            auto f = fresh();
            Journal::failpoint = [](const char* p) { if (std::string(p) == "migration") throw std::runtime_error("boom"); };
            throws([&] { Journal j(f); }, "boom", "failed migration");
            Journal::failpoint = nullptr;
            Journal j(f);
            require(j.begin("k", "d", seed()).id.size() > 4, "journal unusable after failed migration");
            std::cout << "Failed migration OK\n";
        }
        { // Read-only profile fails at open, not mid-transfer
            auto f = fresh();
            { Journal j(f); j.begin("k", "d", seed()); }
            for (auto ext : {"", "-wal", "-shm"}) {
                auto p = f; p += ext;
                std::error_code ec;
                if (fs::exists(p, ec)) fs::permissions(p, fs::perms::owner_read, ec);
            }
            bool readable = true;
            try { Journal j(f); readable = false; } catch (const std::exception&) {}
            for (auto ext : {"", "-wal", "-shm"}) {
                auto p = f; p += ext; std::error_code ec;
                if (fs::exists(p, ec)) fs::permissions(p, fs::perms::owner_all, ec);
            }
            require(readable, "read-only profile opened for writing");
            Journal j(f);   // writable again
            require(j.jobs().size() == 1, "data after read-only attempt");
            std::cout << "Read-only profile OK\n";
        }
        std::error_code ec; fs::remove_all(base, ec);
    } catch (const std::exception& e) {
        std::cerr << "FAILED: " << e.what() << "\n"; return 1;
    }
    return 0;
}
