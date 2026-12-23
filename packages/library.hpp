#pragma once
// The Packages library and Launch (PR 09). The data model keeps four things apart on purpose:
//   draft (Studio only, never here) | viewed release (read through verified metadata, not saved) |
//   subscription (a saved choice of publisher, package and branch) | installed receipt (what is on disk).
#include "package_store.hpp"
#include "reader.hpp"

namespace crane::packages {

struct Subscription {
    std::string publisher, package, branch;
    std::string policy = "notify";           // notify, auto or pin
    std::string pinned;                      // the only version a pinned subscription accepts
    int64_t lastRevision = 0;                // highest branch revision ever seen. A lower one is a rollback
};
struct BranchPointer { int64_t revision = 0; std::string version, release, previous, withdrawn; };

struct Update {
    Subscription subscription;
    std::string installed, available, release;
    bool blockedByPin = false;
};

void downloadUpdate(const Update&,tuf::Repository&,const tuf::Session&,release::ReleaseReader&,release::TargetSource&,const fs::path&);
class Library {
    fs::path file_;
    std::vector<Subscription> subs_;
    void save() const;
public:
    explicit Library(fs::path file);
    const std::vector<Subscription>& list() const { return subs_; }
    void subscribe(Subscription s);                              // replaces an existing subscription to the same package and branch
    void unsubscribe(const std::string& publisher, const std::string& package, const std::string& branch);
    void pin(const std::string& package, const std::string& branch, const std::string& version);
    void unpin(const std::string& package, const std::string& branch);

    // Reads each subscribed branch through verified metadata. A branch pointer that goes backwards is refused. A withdrawn
    // release is never offered. Pinned subscriptions only ever offer their pinned version.
    // With `package`, only that one's branch is read: another package of the same publisher may come from somewhere else.
    std::vector<Update> updates(tuf::Repository& repo, const tuf::Session& session, release::TargetSource& source, const PackageStore& store,
                                const std::string& package = {}, const std::string& branch = {});
};
BranchPointer readPointer(tuf::Repository& repo, const tuf::Session& session, release::TargetSource& source, const std::string& package, const std::string& branch);

// What a person sees before agreeing: the release as signed, and what it asks for. Nothing is installed or saved.
struct Review { std::string package, version, publisher, kind; std::vector<std::string> permissions; std::string artifact, digest; };   // digest binds an approval to exactly this review
Review reviewRelease(tuf::Repository& repo, const tuf::Session& session, release::ReleaseReader& reader, release::TargetSource& source, const std::string& package, const std::string& version);

// Resolves, verifies, stages and installs one release into a slot named after its branch.
Activation installRelease(PackageStore& store, tuf::Repository& repo, const tuf::Session& session, release::ReleaseReader& reader,
                          release::TargetSource& source, const std::string& package, const std::string& branch, const std::string& version, const fs::path& staging, bool allowDowngrade = false,
                          const std::string& approvedReview = {},
                          const fs::path& folder = {},    // when given, the install proceeds only if the release still matches what was reviewed
                          const fs::path& keep = {});     // when given, the verified download is kept below this folder, under its signed path

// Fixes an installation from a clean copy of the version that is installed. See PackageStore::repair.
RepairReport repairRelease(PackageStore& store, tuf::Repository& repo, const tuf::Session& session, release::ReleaseReader& reader, release::TargetSource& source,
                           const PackageId& id, const fs::path& staging, bool replaceEdits);

enum class Origin { Local, DeepLink, Draft };
struct LaunchRequest { PackageId id; std::string profile; Origin origin = Origin::Local; };
struct LaunchError : std::runtime_error {
    enum Code { Blocked, ReviewRequired, NotInstalled, UnknownProfile, Changed, StartFailed } code;
    LaunchError(Code c, const std::string& m) : std::runtime_error(m), code(c) {}
};
struct Running { long pid = 0; Lease lease; };

class Launcher {
    PackageStore& store_;
public:
    explicit Launcher(PackageStore& s) : store_(s) {}
    // The user's agreement to the permissions in the active receipt. Launch refuses until this matches the receipt.
    void acknowledge(const PackageId& id, const std::string& version = {}, const std::vector<std::string>& permissions = {});
    // Arguments come only from the installed receipt. Navigation never launches: only a local request does.
    Running start(const LaunchRequest& request);
    // Asks the application's windows to close, then waits. `force` ends the process if it is still running afterwards.
    bool stop(const PackageId& id, long pid, std::chrono::milliseconds wait, bool force);
};
}
