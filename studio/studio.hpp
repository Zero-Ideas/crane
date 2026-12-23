#pragma once
// Crane Studio core (PR 09): validate, preview, build, test, publish, promote and withdraw. Build once, promote by digest.
// Everything here is driven by the same functions the publisher CLI calls. No signing key is ever read from a project folder.
#include "author.hpp"
#include "manifest.hpp"
#include "package_store.hpp"
#include "target.hpp"
#include "json.hpp"

namespace crane::studio {
namespace fs = std::filesystem;
using json = nlohmann::json;

// One diagnostic shape for CLI, Studio screens and CI. The code is stable and the action says what to do next.
struct Diagnostic { std::string code, field, message, action; bool retryable = false; };
json toJson(const Diagnostic& d);

std::vector<Diagnostic> validateProject(const std::string& tomlText);   // empty means valid
// The package page as bounded components. Nothing here can run code or fetch anything.
json previewPage(const std::string& tomlText);

// Builds the immutable release lock from the manifest and the built files in distDir. The digest covers everything else in it.
struct BuildFailure : std::runtime_error { std::vector<Diagnostic> diagnostics; explicit BuildFailure(std::vector<Diagnostic> d) : std::runtime_error(d.empty() ? "build failed" : d[0].code + ": " + d[0].message), diagnostics(std::move(d)) {} };
constexpr size_t MaxLock = 60u << 20;   // the signed list of one release: around 300,000 files
std::string buildRelease(const std::string& tomlText, const fs::path& distDir, size_t chunkSize = 256 * 1024);
bool lockIsIntact(const json& lock);   // recomputes the digest

// Installs, repairs and removes the release in a disposable profile for one host. No real credentials, no publication.
struct TestReport { bool ok = false; std::vector<std::string> steps; std::vector<Diagnostic> problems; };
TestReport testRelease(const std::string& lockJson, const fs::path& distDir, const release::HostFacts& host, const fs::path& scratch);

struct PublishResult { int64_t branchRevision = 0; std::string releaseDigest; };
struct PublishFailure : std::runtime_error { std::string code; PublishFailure(std::string c, const std::string& m) : std::runtime_error(c + ": " + m), code(std::move(c)) {} };
// Stores an immutable release and then points the branch at it, in one signed generation. `expectedRevision` must equal the
// branch's current revision (0 for a new branch) or nothing is written.
PublishResult publish(release::Author& author, const std::string& lockJson, const fs::path& distDir, int64_t expectedRevision, bool take = false);   // take: move the builds out of distDir
// Moves a branch to an existing release (forward or back). Always a new, higher revision.
PublishResult promote(release::Author& author, const std::string& package, const std::string& branch, const std::string& version, int64_t expectedRevision);
// Revokes every build of a release and withdraws any branch pointing at it.
void withdraw(release::Author& author, const std::string& package, const std::string& version);

// The branch's current revision. 0 when it has never been published.
int64_t branchRevision(release::Author& author, const std::string& package, const std::string& branch);

// Repository layout shared with the client.
std::string releasePath(const std::string& package, const std::string& version, const std::string& file);
std::string branchPath(const std::string& package, const std::string& branch);
}
