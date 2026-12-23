#pragma once
// Repository authoring and local sources (PR 09, and the local-fixture source PR 04 asked for).
// The author signs TUF metadata for one publisher. Private keys live in key files outside every project folder.
#include "download.hpp"
#include "updater.hpp"

namespace crane::release {
namespace fs = std::filesystem;

std::string sha256OfFile(const std::filesystem::path& file);
struct KeyPair {
    unsigned char pk[32] = {}, sk[64] = {};
    static KeyPair generate();
    static KeyPair load(const fs::path& file);          // throws Storage on a missing or malformed key
    void save(const fs::path& file) const;              // owner-only where the platform allows
    std::string id() const;                             // sha256 of the canonical public key object, as TUF defines it
};
struct AuthorKeys { KeyPair root, timestamp, snapshot, targets, publisher; };
// Key folder layout: root.key timestamp.key snapshot.key targets.key publisher.key
AuthorKeys loadKeys(const fs::path& dir);
void generateKeys(const fs::path& dir);
void createPrivate(const fs::path& file, const std::string& bytes);
// Refuses a key folder that sits inside the project, so signing material can never be committed or published with it.
void requireOutside(const fs::path& keyDir, const fs::path& project);

struct TargetFileEntry { int64_t length = 0; std::string sha256, custom; };   // custom is canonical JSON or empty

class Author {
    fs::path repo_;
    AuthorKeys keys_;
    int64_t now_, lifetime_, timestampLifetime_ = 0;
    bool timeVersions_ = false;
    struct State;
    std::unique_ptr<State> s_;
public:
    // Creates metadata/1.root.json and an empty publisher role. Fails if the repository already exists.
    static void init(const fs::path& repo, const AuthorKeys& keys, int64_t now, int64_t lifetimeSeconds = 7 * 24 * 3600);
    Author(const fs::path& repo, AuthorKeys keys, int64_t now, int64_t lifetimeSeconds = 7 * 24 * 3600);
    ~Author();
    std::optional<TargetFileEntry> get(const std::string& path) const;
    // Adds or replaces a target and stores its bytes. Replacing is the caller's decision, so check get() first.
    // The same for a file of any size, never held in memory. `take` moves it instead of copying it. Throws LengthOrHash when it isn't `sha256`.
    void putFile(const std::string& path, const fs::path& file, const std::string& sha256, const std::string& customJson, bool take);
    void put(const std::string& path, const std::string& bytes, const std::string& customJson = {});
    void remove(const std::string& path);
    std::vector<std::string> paths() const;            // every target path, sorted
    // Signs and writes a new generation: publisher role, snapshot, timestamp. Versions only ever go up.
    void commit();
    // The timestamp gets its own, shorter lifetime and a version of at least the current time, so a timestamp
    // re-signed elsewhere in between (refreshTimestamp) never has a higher version than the next commit.
    void timestampPolicy(int64_t lifetimeSeconds, bool timeVersions) { timestampLifetime_ = lifetimeSeconds; timeVersions_ = timeVersions; }
    fs::path metadata() const { return repo_ / "metadata"; }
    fs::path targets() const { return repo_ / "targets"; }
    std::string anchor() const;                         // the initial root, to be provisioned out of band
};

// Re-signs metadata/timestamp.json for the same snapshot with only the timestamp key: a new version of at least
// `now`, valid for `lifetimeSeconds`. Returns the new file's bytes. Lets a timestamp stay fresh between releases.
std::string refreshTimestamp(const std::string& current, const KeyPair& timestampKey, int64_t now, int64_t lifetimeSeconds);

// Read-only sources over a repository folder. They fit the same interfaces a network source would.
class DirSource : public tuf::Source {
    fs::path dir_;
public:
    explicit DirSource(fs::path metadataDir) : dir_(std::move(metadataDir)) {}
    tuf::Fetch fetch(const std::string& name, size_t maxBytes) override;
};
class DirTargets : public TargetSource {
    fs::path dir_;
public:
    explicit DirTargets(fs::path targetsDir) : dir_(std::move(targetsDir)) {}
    std::string readRange(const std::string& logicalPath, uint64_t offset, uint64_t length) override;
};
}
