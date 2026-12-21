#include "journal.hpp"
#include <sqlite3.h>

namespace crane {
namespace {
const char* const migrations[] = {
    // v1
    "CREATE TABLE sessions(id TEXT PRIMARY KEY, peer TEXT NOT NULL, started INTEGER NOT NULL, ended INTEGER);"
    "CREATE TABLE jobs(id TEXT PRIMARY KEY, session_id TEXT NOT NULL, delivery_id TEXT NOT NULL,"
    " direction TEXT NOT NULL, title TEXT NOT NULL, entries INTEGER NOT NULL, total INTEGER NOT NULL,"
    " state TEXT NOT NULL, revision INTEGER NOT NULL, location TEXT NOT NULL DEFAULT '',"
    " created INTEGER NOT NULL, updated INTEGER NOT NULL);"
    "CREATE TABLE recipients(job_id TEXT NOT NULL, recipient_id TEXT NOT NULL, name TEXT NOT NULL,"
    " outcome TEXT NOT NULL, receipt TEXT NOT NULL DEFAULT '', updated INTEGER NOT NULL,"
    " PRIMARY KEY(job_id, recipient_id));"
    "CREATE TABLE events(seq INTEGER PRIMARY KEY AUTOINCREMENT, job_id TEXT NOT NULL, state TEXT NOT NULL,"
    " reason TEXT NOT NULL DEFAULT '', ts INTEGER NOT NULL);"
    "CREATE TABLE idempotency(key TEXT PRIMARY KEY, digest TEXT NOT NULL, job_id TEXT NOT NULL, created INTEGER NOT NULL);"
    "CREATE TABLE resume_refs(job_id TEXT NOT NULL, ref TEXT NOT NULL, PRIMARY KEY(job_id, ref));"
    "CREATE INDEX jobs_state ON jobs(state);",
    // v2: results of mutating commands, keyed by idempotency key
    "CREATE TABLE commands(key TEXT PRIMARY KEY, digest TEXT NOT NULL, result TEXT NOT NULL, created INTEGER NOT NULL);",
};
constexpr int latest = sizeof migrations / sizeof *migrations;

int64_t now() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
std::string newId(const char* prefix) {
    unsigned char b[12]; char hex[25];
    randombytes_buf(b, sizeof b); sodium_bin2hex(hex, sizeof hex, b, sizeof b);
    return std::string(prefix) + "-" + hex;
}
struct Stmt {
    sqlite3_stmt* s = nullptr;
    Stmt(sqlite3* db, const char* sql) {
        require(sqlite3_prepare_v2(db, sql, -1, &s, nullptr) == SQLITE_OK, sqlite3_errmsg(db));
    }
    ~Stmt() { sqlite3_finalize(s); }
    Stmt& text(int i, const std::string& v) { sqlite3_bind_text(s, i, v.data(), (int)v.size(), SQLITE_TRANSIENT); return *this; }
    Stmt& num(int i, int64_t v) { sqlite3_bind_int64(s, i, v); return *this; }
    bool row() {
        int rc = sqlite3_step(s);
        require(rc == SQLITE_ROW || rc == SQLITE_DONE, sqlite3_errmsg(sqlite3_db_handle(s)));
        return rc == SQLITE_ROW;
    }
    void run() { row(); }
    std::string str(int i) const { auto p = sqlite3_column_text(s, i); return p ? (const char*)p : ""; }
    int64_t i64(int i) const { return sqlite3_column_int64(s, i); }
};
JobRecord read(const Stmt& q) {
    JobRecord j;
    j.id = q.str(0); j.session = q.str(1); j.delivery = q.str(2); j.direction = q.str(3); j.title = q.str(4);
    j.entries = (uint64_t)q.i64(5); j.total = (uint64_t)q.i64(6); j.state = q.str(7);
    j.revision = (uint64_t)q.i64(8); j.location = q.str(9); j.created = q.i64(10); j.updated = q.i64(11);
    return j;
}
const char* const jobColumns = "id,session_id,delivery_id,direction,title,entries,total,state,revision,location,created,updated";
}

int Journal::latestSchema() { return latest; }

void Journal::exec(const char* sql) {
    char* err = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        std::string m = err ? err : "database error"; sqlite3_free(err);
        throw std::runtime_error(m);
    }
}

Journal::Journal(fs::path f) : file(std::move(f)) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    require(sqlite3_open_v2(utf8(file).c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK,
            "Cannot open the job journal");
    try {
        sqlite3_busy_timeout(db, 5000);
        exec("PRAGMA journal_mode=WAL;PRAGMA synchronous=FULL;PRAGMA foreign_keys=ON;");
        int current = 0;
        { Stmt q(db, "PRAGMA user_version"); if (q.row()) current = (int)q.i64(0); }
        require(current <= latest, "The job journal was written by a newer Crane. Refusing to downgrade it");
        if (current < latest) {
            if (current > 0) {   // keep a compatible copy before changing an existing database
                exec("PRAGMA wal_checkpoint(TRUNCATE)");
                auto backup = file; backup += ".bak-v" + std::to_string(current);
                fs::copy_file(file, backup, fs::copy_options::overwrite_existing);
            }
            for (int v = current; v < latest; ++v) {   // one transaction per step; failure leaves the prior version
                exec("BEGIN IMMEDIATE");
                try {
                    exec(migrations[v]);
                    exec(("PRAGMA user_version=" + std::to_string(v + 1)).c_str());
                    if (failpoint) failpoint("migration");
                    exec("COMMIT");
                } catch (...) { sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr); throw; }
            }
        }
        // Probe write access now so a read-only profile fails at open, not mid-transfer.
        require(sqlite3_db_readonly(db, "main") == 0, "The profile folder is read-only. Job history is unavailable");
        exec("BEGIN IMMEDIATE");
        exec("ROLLBACK");
    } catch (...) { sqlite3_close(db); db = nullptr; throw; }
}

Journal::~Journal() { if (db) sqlite3_close(db); }

template<class F> auto Journal::write(const char*, F body) {
    std::lock_guard lock(mutex);
    exec("BEGIN IMMEDIATE");
    try {
        if constexpr (std::is_void_v<decltype(body())>) {
            body();
            if (failpoint) failpoint("before-commit");
            exec("COMMIT");
            if (failpoint) failpoint("after-commit");
        } else {
            auto r = body();
            if (failpoint) failpoint("before-commit");
            exec("COMMIT");
            if (failpoint) failpoint("after-commit");
            return r;
        }
    } catch (...) { sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr); throw; }
}

std::string Journal::beginSession(const std::string& peer) {
    auto id = newId("ses");
    write("session", [&] { Stmt(db, "INSERT INTO sessions(id,peer,started) VALUES(?,?,?)").text(1, id).text(2, peer).num(3, now()).run(); });
    return id;
}
void Journal::endSession(const std::string& id) {
    write("session", [&] { Stmt(db, "UPDATE sessions SET ended=? WHERE id=? AND ended IS NULL").num(1, now()).text(2, id).run(); });
}

Journal::Begin Journal::begin(const std::string& key, const std::string& digest, JobRecord seed) {
    return write("begin", [&]() -> Begin {
        Stmt find(db, "SELECT digest,job_id FROM idempotency WHERE key=?");
        find.text(1, key);
        if (find.row()) {
            require(find.str(0) == digest, "KEY_REUSED");
            return {find.str(1), true};
        }
        seed.id = newId("job");
        if (seed.delivery.empty()) seed.delivery = newId("dlv");
        if (seed.state.empty()) seed.state = "offered";
        auto t = now();
        Stmt(db, "INSERT INTO jobs(id,session_id,delivery_id,direction,title,entries,total,state,revision,location,created,updated)"
                 " VALUES(?,?,?,?,?,?,?,?,1,?,?,?)")
            .text(1, seed.id).text(2, seed.session).text(3, seed.delivery).text(4, seed.direction).text(5, seed.title)
            .num(6, (int64_t)seed.entries).num(7, (int64_t)seed.total).text(8, seed.state).text(9, seed.location)
            .num(10, t).num(11, t).run();
        Stmt(db, "INSERT INTO idempotency(key,digest,job_id,created) VALUES(?,?,?,?)")
            .text(1, key).text(2, digest).text(3, seed.id).num(4, t).run();
        Stmt(db, "INSERT INTO events(job_id,state,reason,ts) VALUES(?,?,?,?)").text(1, seed.id).text(2, seed.state).text(3, "created").num(4, t).run();
        return {seed.id, false};
    });
}

bool Journal::transition(const std::string& id, uint64_t expected, const std::string& state,
                         const std::string& reason, const std::string& location) {
    return write("transition", [&] {
        auto t = now();
        Stmt up(db, "UPDATE jobs SET state=?,revision=revision+1,updated=?,location=CASE WHEN ?<>'' THEN ? ELSE location END"
                    " WHERE id=? AND revision=? AND state NOT IN ('completed','cancelled','failed','missing')");
        up.text(1, state).num(2, t).text(3, location).text(4, location).text(5, id).num(6, (int64_t)expected).run();
        if (sqlite3_changes(db) != 1) return false;
        Stmt(db, "INSERT INTO events(job_id,state,reason,ts) VALUES(?,?,?,?)").text(1, id).text(2, state).text(3, reason).num(4, t).run();
        return true;
    });
}

void Journal::recipient(const std::string& job, const std::string& id, const std::string& name,
                        const std::string& outcome, const std::string& receipt) {
    write("recipient", [&] {
        Stmt(db, "INSERT INTO recipients(job_id,recipient_id,name,outcome,receipt,updated) VALUES(?,?,?,?,?,?)"
                 " ON CONFLICT(job_id,recipient_id) DO UPDATE SET outcome=excluded.outcome,receipt=excluded.receipt,updated=excluded.updated")
            .text(1, job).text(2, id).text(3, name).text(4, outcome).text(5, receipt).num(6, now()).run();
    });
}
void Journal::resumeRef(const std::string& job, const std::string& ref) {
    write("resume", [&] { Stmt(db, "INSERT OR IGNORE INTO resume_refs(job_id,ref) VALUES(?,?)").text(1, job).text(2, ref).run(); });
}

std::optional<JobRecord> Journal::job(const std::string& id) {
    std::lock_guard lock(mutex);
    Stmt q(db, (std::string("SELECT ") + jobColumns + " FROM jobs WHERE id=?").c_str());
    q.text(1, id);
    if (!q.row()) return std::nullopt;
    return read(q);
}
std::optional<CommandRecord> Journal::command(const std::string& key) {
    std::lock_guard lock(mutex);
    Stmt q(db, "SELECT digest,result,created FROM commands WHERE key=?");
    q.text(1, key);
    if (!q.row()) return std::nullopt;
    return CommandRecord{q.str(0), q.str(1), q.i64(2)};
}
void Journal::saveCommand(const std::string& key, const std::string& digest, const std::string& result) {
    write("command", [&] {
        Stmt(db, "INSERT OR IGNORE INTO commands(key,digest,result,created) VALUES(?,?,?,?)")
            .text(1, key).text(2, digest).text(3, result).num(4, now()).run();
    });
}
std::optional<JobRecord> Journal::interruptedByRef(const std::string& ref) {
    std::lock_guard lock(mutex);
    Stmt q(db, (std::string("SELECT ") + "j.id,j.session_id,j.delivery_id,j.direction,j.title,j.entries,j.total,j.state,j.revision,j.location,j.created,j.updated"
                " FROM jobs j JOIN resume_refs r ON r.job_id=j.id WHERE r.ref=? AND j.state='interrupted' ORDER BY j.updated DESC LIMIT 1").c_str());
    q.text(1, ref);
    if (!q.row()) return std::nullopt;
    return read(q);
}
std::vector<JobRecord> Journal::jobs() {
    std::lock_guard lock(mutex);
    Stmt q(db, (std::string("SELECT ") + jobColumns + " FROM jobs ORDER BY created,id").c_str());
    std::vector<JobRecord> out;
    while (q.row()) out.push_back(read(q));
    return out;
}
std::vector<EventRecord> Journal::events(int64_t after, size_t limit) {
    std::lock_guard lock(mutex);
    Stmt q(db, "SELECT seq,job_id,state,reason,ts FROM events WHERE seq>? ORDER BY seq LIMIT ?");
    q.num(1, after).num(2, (int64_t)limit);
    std::vector<EventRecord> out;
    while (q.row()) out.push_back({q.i64(0), q.str(1), q.str(2), q.str(3), q.i64(4)});
    return out;
}
int64_t Journal::lastEvent() {
    std::lock_guard lock(mutex);
    Stmt q(db, "SELECT COALESCE(MAX(seq),0) FROM events");
    return q.row() ? q.i64(0) : 0;
}
std::vector<RecipientRecord> Journal::recipients(const std::string& job) {
    std::lock_guard lock(mutex);
    Stmt q(db, "SELECT job_id,recipient_id,name,outcome,receipt FROM recipients WHERE job_id=? ORDER BY recipient_id");
    q.text(1, job);
    std::vector<RecipientRecord> out;
    while (q.row()) out.push_back({q.str(0), q.str(1), q.str(2), q.str(3), q.str(4)});
    return out;
}
std::vector<std::string> Journal::resumeRefs(const std::string& job) {
    std::lock_guard lock(mutex);
    Stmt q(db, "SELECT ref FROM resume_refs WHERE job_id=? ORDER BY ref");
    q.text(1, job);
    std::vector<std::string> out;
    while (q.row()) out.push_back(q.str(0));
    return out;
}

int Journal::reconcile() {
    int changed = 0;
    for (auto& j : jobs()) {
        if (terminal(j.state) && j.state != "completed") continue;
        std::string next, reason;
        if (!terminal(j.state)) { next = "interrupted"; reason = "restart"; if (j.state == "interrupted") continue; }
        else if (j.direction == "in" && !j.location.empty()) {
            std::error_code ec;
            if (!fs::exists(path(j.location), ec)) { next = "missing"; reason = "delivery folder not found"; }
        }
        if (next.empty()) continue;
        // "interrupted" is not terminal; "missing" is. Completed jobs bypass the terminal guard deliberately.
        write("reconcile", [&] {
            auto t = now();
            Stmt(db, "UPDATE jobs SET state=?,revision=revision+1,updated=? WHERE id=?").text(1, next).num(2, t).text(3, j.id).run();
            Stmt(db, "INSERT INTO events(job_id,state,reason,ts) VALUES(?,?,?,?)").text(1, j.id).text(2, next).text(3, reason).num(4, t).run();
        });
        ++changed;
    }
    return changed;
}
}
