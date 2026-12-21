#pragma once
// Per-user installation layout, versioned slots and crash-safe activation (PR 05).
//
//   <root>/bootstrap/       small, stable recovery stub. Replaced only by an explicit, separate operation
//   <root>/slots/<kind>/<version>/   immutable once written: files plus slot.json with their hashes
//   <root>/active.json      the only mutable pointer. Changing it is the single commit point
//   <root>/profile/         user data, Received, Resume and trust state. Never inside a version folder
//
// "current" in active.json changes only at commit. A crash anywhere before it leaves the last working
// version active. A crash after it leaves the new, fully verified version active.
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace crane::launcher {
namespace fs = std::filesystem;

enum class Code {
    ExternalOwner,     // an OS package manager owns this installation. Crane does not change it
    BadSlot,           // a slot is missing, incomplete or its files no longer match their recorded hashes
    InvalidInput,
    TrialFailed,       // the candidate did not become healthy. The previous version is still active
    RollbackBlocked,   // the older version cannot read what newer versions wrote
    Storage,
    NothingToRollBack,
};
const char* name(Code c);
struct Error : std::runtime_error {
    Code code;
    Error(Code c, const std::string& m) : std::runtime_error(m), code(c) {}
};

enum class Owner { User, System };

struct SlotInfo {
    std::string version;
    int64_t schemaMin = 1, schemaMax = 1;   // profile database schema versions this build can read and write
};
struct Trial { std::string id, kind, candidate, previous; };
struct Active {
    int64_t generation = 0;
    std::map<std::string, std::string> current, previous;   // kind -> version
    std::optional<Trial> trial;
};

// Starts a candidate and reports whether it became healthy within the allowed time.
class HealthProbe {
public:
    virtual ~HealthProbe() = default;
    virtual bool run(const fs::path& slot, const std::string& kind, const std::string& trialId) = 0;
};
// Runs `<slot>/<entry> <args...>` with CRANE_TRIAL_ID set. Healthy means exit code 0 within the timeout.
class ProcessProbe : public HealthProbe {
    std::string entry;
    std::vector<std::string> args;
    std::chrono::milliseconds timeout;
public:
    ProcessProbe(std::string e, std::vector<std::string> a, std::chrono::milliseconds t) : entry(std::move(e)), args(std::move(a)), timeout(t) {}
    bool run(const fs::path& slot, const std::string& kind, const std::string& trialId) override;
};

class Installation {
    fs::path root_;
    Owner owner_;
    int64_t schema_;
    void requireUserOwned() const;
    void write(const fs::path& file, const std::string& bytes);
    void save(const Active& a);
    fs::path slotDir(const std::string& kind, const std::string& version) const { return root_ / "slots" / kind / version; }
public:
    // Test hook. Throwing simulates power loss at the named step.
    static inline std::function<void(const char*)> failpoint;

    // schema is the profile database schema version currently on disk.
    Installation(fs::path root, Owner owner = Owner::User, int64_t schema = 1);
    const fs::path& root() const { return root_; }
    fs::path profile() const { return root_ / "profile"; }

    // Copies a verified folder into a new slot on the destination volume, then publishes it with one rename.
    // The source is never modified. Verifies every hash after copying and before publishing.
    void install(const std::string& kind, const SlotInfo& info, const fs::path& sourceDir);
    // Records an existing portable executable as the first Core slot. The original file stays where it is.
    void adopt(const fs::path& portableExecutable, const SlotInfo& info, const std::string& entryName);

    // Runs a trial of `version`. Commits only when the probe reports healthy. Throws TrialFailed otherwise.
    void activate(const std::string& kind, const std::string& version, HealthProbe& probe);
    // Returns the previous version to current. Refused when it cannot read the profile database as it is now.
    void rollback(const std::string& kind);
    // Finishes or abandons anything a crash left behind. Safe to call at every start.
    void recover();

    // True when this version's slot exists and every file still matches its record.
    bool hasSlot(const std::string& kind, const std::string& version) const;
    Active active() const;
    // The folder of the current version of `kind`, after rechecking its files. Needs no network.
    fs::path resolve(const std::string& kind) const;
    // Keeps current and previous for each kind and removes the rest.
    void prune();

    // Replacing the bootstrap is separate from updating the launcher. The old one is kept as bootstrap.prev.
    void replaceBootstrap(const std::string& bytes, const std::string& expectedSha256);
    fs::path bootstrap() const { return root_ / "bootstrap" / "bootstrap.bin"; }
};
}
