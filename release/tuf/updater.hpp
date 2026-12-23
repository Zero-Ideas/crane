#pragma once
// Native TUF client for Crane (PR 04). Answers one question: does a currently trusted repository
// authorize these exact bytes at this logical path? Transport, policy and installation live elsewhere.
#include "roles.hpp"
#include "store.hpp"
#include <atomic>
#include <chrono>

namespace crane::tuf {

struct Fetch {
    enum Status { Ok, Missing, Denied, Offline, Transient } status = Ok;
    std::string bytes;
};
// Bounded metadata reads. Implementations stop reading at maxBytes. GitHub, peers and fixtures all fit here.
class Source {
public:
    virtual ~Source() = default;
    virtual Fetch fetch(const std::string& name, size_t maxBytes) = 0;
};

struct Policy {
    size_t rootMax = 512000, timestampMax = 16384, snapshotMax = 2000000, targetsMax = 64u << 20;   // a signed list of every file in every package a publisher has
    int maxRootRotations = 256, maxDelegations = 32;
    size_t aggregateBytes = 192u << 20;
    std::chrono::milliseconds budget{180000};
    const std::atomic<bool>* cancel = nullptr;
    std::function<int64_t()> clock;   // seconds since the epoch. Tests inject one. Defaults to the system clock
};

struct Anchor { std::string rootBytes; };   // provisioned out of band. Never fetched
// The pinned identity of a repository: the hash of its initial root's signed bytes. Rotation never changes it.
std::string identityOf(const Anchor& anchor);

struct Session {
    std::string identity;
    int64_t generation = 0, reference = 0;
};
struct Descriptor {
    std::string identity, path;
    std::vector<std::string> chain;       // roles from top-level targets to the one that authorized the path
    int64_t generation = 0, length = 0;
    std::string sha256, custom, sha512;
};
struct Lookup { bool found = false; Descriptor descriptor; };

class Repository {
    struct Impl;
    std::unique_ptr<Impl> p;
public:
    Repository(Anchor anchor, std::filesystem::path storeDir, Source& source, Policy policy = {});
    ~Repository();
    Repository(const Repository&) = delete;
    Repository& operator=(const Repository&) = delete;

    // Runs the client workflow. Persists each authorized transition and returns a read-only session.
    Session refresh();
    // Verified descriptor, verified absence (found == false) or an Error. Never partial.
    Lookup lookup(const Session& session, const std::string& path);
    // Streams the staged file and checks length and SHA-256 against the descriptor.
    void verify(const Descriptor& d, const std::filesystem::path& file) const;
    // Same check for bytes already in memory, such as a small manifest.
    static void verifyBytes(const Descriptor& d, std::string_view bytes);
    // Before activation: the trust generation is unchanged and top-level metadata is still fresh.
    void revalidate(const Descriptor& d);
    std::string identity() const;
    // Persisted role versions (root, timestamp, snapshot, targets and delegated roles)
    std::map<std::string, int64_t> storedVersions();
    std::vector<std::string> requests() const;   // names fetched so far, for diagnostics
};
}
