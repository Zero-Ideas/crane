#pragma once
// Chooses which published build can start on this host. Inputs come only from authenticated package
// information. A URL, file name or network recommendation never decides compatibility.
#include <stdexcept>
#include <string>
#include <vector>

namespace crane::release {

struct HostFacts {
    std::string os;            // windows, macos, linux
    std::string arch;          // x64, arm64. Anything else is unsupported
    std::string osVersion;     // dotted numeric, e.g. 10.0.22621 or 14.2
    std::string libc;          // linux only: glibc or musl
    std::string libcVersion;   // linux only, e.g. 2.35
    bool allowEmulation = false;   // never silently run an x64 build on an arm64 host
};
HostFacts detectHost();

struct Artifact {
    std::string os, arch, minOs, libc, minLibc, file, entry;
    std::string component;     // empty for the base artifact
};

enum class SelectError {
    NoCompatibleTarget,    // nothing in the release can start here
    AmbiguousTarget,       // two builds claim the same target. Refuse rather than guess
    UnsupportedHost,       // this host's OS or CPU is not one Crane supports
    InvalidArtifact,       // an artifact entry is malformed
};
const char* name(SelectError e);
struct SelectException : std::runtime_error {
    SelectError code;
    std::vector<std::string> reasons;   // one line per rejected artifact, for the diagnostics view
    SelectException(SelectError c, const std::string& msg, std::vector<std::string> r = {})
        : std::runtime_error(msg), code(c), reasons(std::move(r)) {}
};

// Numeric dotted comparison. Returns <0, 0, >0. Throws InvalidArtifact on a non-numeric part.
int compareVersions(const std::string& a, const std::string& b);

struct Selection { size_t index; std::string why; };
// Deterministic: the same inputs always give the same answer, in any input order.
Selection selectTarget(const HostFacts& host, const std::vector<Artifact>& artifacts);
// Strict parse of the artifact list a signed manifest carries (a JSON array of objects).
std::vector<Artifact> parseArtifacts(const std::string& json);
}
