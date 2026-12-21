#pragma once
// Settings -> Features (PR 06): what the user asked for versus what that requires, a reviewable plan bound to
// exact inputs, and an apply step that either completes or leaves the profile untouched.
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace crane::features {
namespace fs = std::filesystem;

enum class Code {
    StalePlan,        // inputs changed since the plan was reviewed. Review again
    NotApproved,      // the approved digest is not this plan's digest
    Blocked,          // the plan has blockers and cannot be applied
    JobsActive,       // work holding a capability is still running
    ApplyFailed,      // a step failed. Everything done so far was undone
    Storage,
    InvalidInput,
};
const char* name(Code c);
struct Error : std::runtime_error {
    Code code;
    std::vector<std::string> details;
    Error(Code c, const std::string& m, std::vector<std::string> d = {}) : std::runtime_error(m), code(c), details(std::move(d)) {}
};

// One component of a compatible release set: exactly one version and digest per component.
struct Component {
    std::string id, version, digest;
    std::vector<std::string> requires_, conflicts, permissions;
    int coreApiMin = 1, coreApiMax = 1;
};
struct ReleaseSet {
    std::string platform;                       // e.g. windows-x64
    int coreApi = 1;
    std::map<std::string, Component> components;
    std::string digest() const;                 // identifies this exact set
};

struct Profile {
    int64_t revision = 0;
    std::set<std::string> requested;            // what the user asked for
    std::map<std::string, std::string> installed;   // id -> version
    std::set<std::string> disabled;             // installed but switched off. Their data is kept
    std::set<std::string> granted;              // permissions the user has approved
};

enum class Action { Install, Upgrade, Remove, Disable, Enable };
struct Step { Action action; std::string id, version, digest; };
struct Change {
    std::set<std::string> add, remove, disable, enable;
    bool removeData = false;                    // removing a feature never deletes its data unless this is set
};
struct Plan {
    int64_t profileRevision = 0;
    std::string platform, releaseSetDigest;
    std::vector<Step> steps;                    // in the order they are applied
    std::vector<std::string> required;          // features needed only because something else needs them
    std::vector<std::string> permissionsAdded;  // not granted before. The review shows these
    std::vector<std::string> blockers;          // plain sentences. Non-empty means it cannot be applied
    std::vector<std::string> drain;             // capabilities with running work that must finish first
    bool removeData = false;
    std::string digest;                         // what the user approves
};

// Capabilities that currently hold a lease (a running transfer, a running module).
using Leases = std::set<std::string>;

Plan plan(const Profile& profile, const ReleaseSet& set, const Change& change, const Leases& leases = {});

// Module operations. The sample module in the tests is inert. Real ones install and start signed modules.
class ModuleOps {
public:
    virtual ~ModuleOps() = default;
    virtual void install(const Step& step) = 0;            // stage and verify the module. No effect on running work yet
    virtual void activate(const Step& step) = 0;           // start it and wait for health. Throws when unhealthy
    virtual void deactivate(const std::string& id) = 0;    // stop accepting calls and release leases
    virtual void remove(const std::string& id, bool data) = 0;
    virtual void undo(const Step& step) = 0;               // reverse one completed step
};

enum class Applied { Done, Deferred };

class Store {
    fs::path file_;
public:
    explicit Store(fs::path file) : file_(std::move(file)) {}
    Profile load() const;                       // missing file means a fresh profile at revision 0
    void save(const Profile& p) const;          // atomic replace
};

// Applies a reviewed plan. `approved` must be the digest the user saw. The plan is recomputed from the current
// profile, release set and leases and must still match. When `whenIdle` is false, running work is an error.
// On any failure every completed step is undone and the stored profile is unchanged.
Applied apply(const Plan& reviewed, const std::string& approved, const Change& change, Store& store, const ReleaseSet& set,
              const Leases& leases, ModuleOps& ops, bool whenIdle = false);
}
