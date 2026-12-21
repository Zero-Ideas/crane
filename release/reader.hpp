#pragma once
// The shared release reader: opens the right trust store, reads a package manifest only through verified
// metadata, picks the build that can start on this host and returns immutable descriptors.
#include "download.hpp"
#include "target.hpp"

namespace crane::release {

enum class Domain { Test, Production };
struct Trust {
    Domain domain = Domain::Test;
    std::filesystem::path root;                  // parent folder. Each domain and repository gets its own subfolder
    tuf::Anchor anchor;
    std::vector<std::string> pinnedProduction;   // identities a production client may open. Empty means none
};
// Test and production trust never share a store. A production client refuses any root that is not pinned,
// so a fixture root can never be accepted by mistake.
std::unique_ptr<tuf::Repository> openRepository(const Trust& trust, tuf::Source& source, tuf::Policy policy = {});

struct Resolved {
    Artifact artifact;
    std::string package, version, why;
    Descriptor manifest, build;                  // both authorized by the same trusted repository generation
};

class ReleaseReader {
    tuf::Repository& repo;
    TargetSource& source;
    HostFacts host;
public:
    ReleaseReader(tuf::Repository& r, TargetSource& s, HostFacts h) : repo(r), source(s), host(std::move(h)) {}
    // manifestPath is a logical path such as "apps/atlas/manifest.json". The manifest is verified before it is parsed.
    // Throws tuf::Error for trust problems (including Revoked) and SelectException when no build fits.
    Resolved resolve(const tuf::Session& session, const std::string& manifestPath);
};

// A release is only ever an upgrade unless the user approved a downgrade for a newer signed pointer.
void requireUpgrade(const std::string& installedVersion, const std::string& candidateVersion);
}
