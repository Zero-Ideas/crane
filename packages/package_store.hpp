#pragma once
// Installed applications (PR 08): per-slot receipts, immutable version folders, process leases, repair,
// uninstall that keeps user data, verified relocation and scoped cache cleanup. Third-party packages live here and
// only here. This store never touches Core, the launcher or another package's folders.
//
//   <root>/<publisher>/<package>/<slot>/versions/<version>/   extracted, verified, never edited in place
//   <root>/<publisher>/<package>/<slot>/receipt.json          the active receipt. Replaced atomically
//   <root>/<publisher>/<package>/<slot>/pending.json         a verified update waiting for the app to exit
//   <root>/<publisher>/<package>/<slot>/data/                 user data. Outside every version folder
//   <root>/<publisher>/<package>/<slot>/location.json      only when the person installing chose a folder. Then the version
//                                                          folders are in <folder>/versions, beside a .crane-app.json marker
//   <root>/leases/<publisher>~<package>~<slot>/               one file per running process
#include "archive.hpp"
#include "manifest.hpp"
#include <functional>
#include <map>
#include <optional>
#include <stdexcept>

namespace crane::packages {
namespace fs = std::filesystem;

struct PackageId {
    std::string publisher, package, slot;     // slot is the branch: independently tracked branches never share files
    std::string key() const { return publisher + "~" + package + "~" + slot; }
};
struct SignedFile { std::string path; uint64_t size = 0; std::string sha256; };
struct Payload {
    fs::path file;                            // verified bytes from the release stage
    std::string fileName;                     // decides the archive format
    std::string digest;                       // sha256 of the payload, from the signed descriptor
    std::string entry;                        // the file that starts the app, relative to the version folder. Empty for content
    std::vector<SignedFile> inventory;        // the signed list of what the payload may contain
    ExtractLimits limits;
};
struct Receipt {
    PackageId id;
    std::string version, digest, kind, entry;
    std::map<std::string, std::pair<uint64_t, std::string>> files;   // relative path -> size, sha256
    std::vector<std::string> preserve;
    std::vector<std::string> permissions;   // what the package asks for. A change needs a new review before launch
    std::string launch;                     // canonical JSON of the launch profiles from the signed release. The only source of arguments
    int64_t generation = 0;
};
enum class Activation { Active, Deferred };

class Lease {
    fs::path file_;
public:
    Lease() = default;
    explicit Lease(fs::path f) : file_(std::move(f)) {}
    Lease(Lease&& o) noexcept : file_(std::move(o.file_)) { o.file_.clear(); }
    Lease& operator=(Lease&& o) noexcept { release(); file_ = std::move(o.file_); o.file_.clear(); return *this; }
    ~Lease() { release(); }
    // A launched application can outlive the CLI. liveLeases reclaims its record after exit.
    void detach() { file_.clear(); }
    void release();
    explicit operator bool() const { return !file_.empty(); }
};

// The reviewable permissions of a package: shortcuts, preserved data folders and every launch argument set.
std::vector<std::string> permissionsOf(const Package& pkg);
std::string launchJsonOf(const Package& pkg);

struct RepairReport { std::vector<std::string> restored, keptModified, setAside; };
// How an installed version differs from what was signed. Programs often keep settings, logs and caches next to themselves,
// so only files that run are held to the signature: `programs` lists those that changed, are gone or don't belong.
struct Differences { std::vector<std::string> programs, changed, missing, added; bool none() const { return programs.empty() && changed.empty() && missing.empty() && added.empty(); } };
bool runsCode(const std::string& path, bool added = false);   // by name. For files that weren't signed: could the system or a program load it?
struct CacheReport { std::vector<std::string> removed, skipped; uint64_t bytes = 0; };
struct MoveReport { std::vector<std::string> moved, refused; };
// Why a journaled move could not be reconciled. The journal is kept and nothing is deleted.
struct MoveIssue { bool driveOffline = false; std::string message; };
// A move refused before anything was deleted. DriveOffline: the destination volume is absent, or a different
// volume is presented at the recorded destination path. Mismatch: the destination does not hold what the journal recorded.
struct MoveError : std::runtime_error {
    enum Code { DriveOffline, Mismatch };
    Code code;
    MoveError(Code c, const std::string& m) : std::runtime_error(m), code(c) {}
};

// Held while a slot's active version is being decided or used to start something. One holder at a time, across threads and
// processes, so a launch and an update commit are never interleaved.
using SlotGuard = std::shared_ptr<void>;

class PackageStore {
    fs::path root_;
    fs::path slotDir(const PackageId&) const;
    fs::path leaseDir(const PackageId&) const;
    fs::path versionsDir(const PackageId&) const;
    bool ownsFolder(const PackageId&, const fs::path& folder) const;
    void claimFolder(const PackageId&, const fs::path& folder);
    void releaseFolder(const PackageId&);
    void writeAtomic(const fs::path& file, const std::string& bytes);
    Receipt build(const PackageId&, const Package&, const std::string& version, const std::string& digest, const fs::path& dir) const;
    Activation publish(const PackageId&, const Receipt&, const std::function<void()>& authorize);
    // Reconciles every move journal found at `srcRoot`: discards staging of moves interrupted before their commit,
    // finishes the deletion of verified originals for moves interrupted after it. Fills moveIssues_, never throws.
    MoveReport reconcileMovesAt(const fs::path& srcRoot);
    std::vector<MoveIssue> moveIssues_;
public:
    // Test hook. Throwing simulates power loss at the named step.
    static inline std::function<void(const char*)> failpoint;
    // Free space that must remain after a reservation.
    static inline uint64_t reserveMargin = 1 << 20;

    explicit PackageStore(fs::path root);
    const fs::path& root() const { return root_; }

    // Installs or updates one slot from a verified payload. The version folder is built beside the running one, so an
    // update never touches files a running process may be using. Throws tuf::Error with Malformed for unsafe or
    // undeclared contents, Budget when the volume lacks space, Storage on I/O failure.
    // `folder` puts a new install in a folder the person chose. It must be new, empty, or left by this same install.
    // An update stays where the application is. Only <folder>/versions is ever written or deleted.
    Activation install(const PackageId& id, const Package& pkg, const Payload& payload, const std::function<void()>& authorize = {}, const fs::path& folder = {});
    // Applies a waiting update once nothing is running. Returns Deferred while a live process still holds a lease.
    Activation activatePending(const PackageId& id);

    std::optional<Receipt> receipt(const PackageId& id) const;
    std::optional<Receipt> pending(const PackageId& id) const;
    fs::path versionDir(const PackageId& id, const std::string& version) const;
    std::optional<fs::path> location(const PackageId& id) const;   // the chosen install folder, if there is one
    fs::path dataDir(const PackageId& id) const { return slotDir(id) / "data"; }
    fs::path slotPath(const PackageId& id) const { return slotDir(id); }
    fs::path entryPath(const PackageId& id) const;           // the active version's entry file, after checking every file that runs

    SlotGuard lockSlot(const PackageId& id);                 // waits up to five seconds, then throws Storage
    Lease acquire(const PackageId& id, long pid = 0);        // pid 0 means this process
    size_t liveLeases(const PackageId& id);                  // ignores and removes leases of dead processes

    void verify(const PackageId& id) const;                  // every file matches the receipt, nothing extra
    Differences inspect(const PackageId& id, bool programsOnly = false) const;
    // Puts back what was signed. Without `replaceEdits`, files the program changed or made stay, except programs: changed ones
    // are put back, and ones that don't belong move to <slot>/set-aside. With it, the folder becomes exactly what was signed.
    RepairReport repair(const PackageId& id, const Package& pkg, const Payload& clean, bool replaceEdits = true);
    // Removes the application. User data stays unless asked. Refused while the app is running.
    void uninstall(const PackageId& id, bool removeData = false);
    std::vector<PackageId> installed() const;

    // Copies every verifiable install from another root into this one. Anything that fails verification is refused and
    // listed. The source is never changed. This is both a safe move (delete the source afterwards) and a verified import.
    MoveReport importFrom(const fs::path& otherRoot);
    // The journaled move: reserve destination space, copy into staging, rehash, commit the receipts through a journal
    // at the source (prepared, copied, committed, cleaned), then delete only the verified owned originals. Refused
    // while a source application is running. A destination that vanishes, or comes back as a different volume, throws
    // MoveError::DriveOffline and the source keeps working. The source is never changed before the commit.
    MoveReport moveFrom(const fs::path& otherRoot);
    // Finishes or discards the interrupted moves journaled at this root. Runs when the store opens and before every
    // retry. Safe to repeat. Unresolved journals are reported in moveIssues() and never delete anything.
    MoveReport reconcileMoves() {
        try { return reconcileMovesAt(root_); }
        catch (const std::exception& e) { moveIssues_.push_back({false, e.what()}); return {}; }
    }
    const std::vector<MoveIssue>& moveIssues() const { return moveIssues_; }
    // Removes only what this store manages and no longer needs. Never follows links and never deletes unmanaged files.
    CacheReport cleanCache();
};
}
