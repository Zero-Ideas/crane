#pragma once
// Per-profile durable journal of sessions, jobs, deliveries, recipients and events.
// One writer (internal mutex), versioned migrations, revisions and idempotency records.
// Holds public job data only. Credentials and resume tickets are never stored here:
// resume records are referenced by an opaque id and stay owned by the transfer layer.
#include "crane.hpp"
#include <mutex>
#include <optional>

struct sqlite3;
namespace crane {

struct JobRecord {
    std::string id, session, delivery, direction, title, state, location;
    uint64_t entries = 0, total = 0, revision = 0;
    int64_t created = 0, updated = 0;
};
struct EventRecord { int64_t seq = 0; std::string job, state, reason; int64_t ts = 0; };
struct CommandRecord { std::string digest, result; int64_t created = 0; };
struct RecipientRecord { std::string job, id, name, outcome, receipt; };

class Journal {
    sqlite3* db = nullptr;
    std::mutex mutex;
    fs::path file;
    void exec(const char* sql);
    template<class F> auto write(const char* point, F body);
public:
    struct Begin { std::string id; bool duplicate; };
    // Test hook, called with "before-commit" and "after-commit" around every write.
    static inline std::function<void(const char*)> failpoint;

    static int latestSchema();
    // Opens or creates the journal. Backs up before migrating. Throws on a newer schema,
    // a failed migration (database left at its previous version) or an unwritable profile.
    explicit Journal(fs::path file);
    ~Journal();
    Journal(const Journal&) = delete;
    Journal& operator=(const Journal&) = delete;

    std::string beginSession(const std::string& peer);
    void endSession(const std::string& id);
    // Same key and digest returns the existing job. Same key, different digest throws "KEY_REUSED".
    Begin begin(const std::string& key, const std::string& digest, JobRecord seed);
    // Compare-and-set on revision. Returns false when the expected revision is stale.
    bool transition(const std::string& id, uint64_t expectedRevision, const std::string& state,
                    const std::string& reason = {}, const std::string& location = {});
    void recipient(const std::string& job, const std::string& id, const std::string& name,
                   const std::string& outcome, const std::string& receipt = {});
    void resumeRef(const std::string& job, const std::string& ref);

    // Stored outcome of a mutating command, so a retry with the same key returns it unchanged.
    std::optional<CommandRecord> command(const std::string& key);
    void saveCommand(const std::string& key, const std::string& digest, const std::string& result);
    // The interrupted job that owns this resume reference, if any.
    std::optional<JobRecord> interruptedByRef(const std::string& ref);
    std::optional<JobRecord> job(const std::string& id);
    std::vector<JobRecord> jobs();
    std::vector<EventRecord> events(int64_t after, size_t limit = 256);
    int64_t lastEvent();   // highest event sequence, 0 when empty
    std::vector<RecipientRecord> recipients(const std::string& job);
    std::vector<std::string> resumeRefs(const std::string& job);
    // After restart: active jobs become interrupted, completed incoming jobs whose folder is
    // gone become missing. Returns the number of changed jobs.
    int reconcile();
    static bool terminal(const std::string& state) {
        return state == "completed" || state == "cancelled" || state == "failed" || state == "missing";
    }
};
}
