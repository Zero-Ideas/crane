#include "reader.hpp"
#include <algorithm>

namespace crane::release {
namespace fs = std::filesystem;
using tuf::Err;
using tuf::Error;

namespace {
constexpr int64_t MaxManifestBytes = 256 * 1024;
std::string directoryOf(const std::string& path) {
    auto slash = path.rfind('/');
    return slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
}
}

std::unique_ptr<tuf::Repository> openRepository(const Trust& trust, tuf::Source& source, tuf::Policy policy) {
    auto id = tuf::identityOf(trust.anchor);
    if (trust.domain == Domain::Production &&
        std::find(trust.pinnedProduction.begin(), trust.pinnedProduction.end(), id) == trust.pinnedProduction.end())
        throw Error(Err::Unsupported, "this repository is not a pinned production identity");
    auto dir = trust.root / (trust.domain == Domain::Production ? "production" : "test") / id.substr(0, 16);
    return std::make_unique<tuf::Repository>(trust.anchor, dir, source, std::move(policy));
}

void requireUpgrade(const std::string& installed, const std::string& candidate) {
    if (installed.empty()) return;
    if (compareVersions(candidate, installed) <= 0)
        throw Error(Err::BadVersion, "version " + candidate + " is not newer than the installed " + installed + ". A downgrade needs a newer signed pointer and local approval");
}

Resolved ReleaseReader::resolve(const tuf::Session& session, const std::string& manifestPath) {
    auto manifest = repo.lookup(session, manifestPath);
    if (!manifest.found) throw Error(Err::Repository, "no authorized manifest at " + manifestPath);
    if (manifest.descriptor.length > MaxManifestBytes) throw Error(Err::Budget, "manifest is too large");
    auto bytes = source.readRange(manifestPath, 0, (uint64_t)manifest.descriptor.length);
    tuf::Repository::verifyBytes(manifest.descriptor, bytes);              // verified before it is parsed
    auto doc = tuf::parse(bytes);
    if (doc.kind != tuf::Value::Obj) throw Error(Err::Malformed, "manifest must be an object");
    auto text = [&](const char* key) {
        auto* v = doc.get(key);
        if (!v || v->kind != tuf::Value::Str || v->s.empty() || v->s.size() > 256) throw Error(Err::Malformed, std::string("manifest needs ") + key);
        return v->s;
    };
    Resolved r;
    r.package = text("package");
    r.version = text("version");
    (void)compareVersions(r.version, "0");                                  // rejects a version that is not dotted numbers
    auto* list = doc.get("artifacts");
    if (!list || list->kind != tuf::Value::Arr) throw Error(Err::Malformed, "manifest needs artifacts");
    auto artifacts = parseArtifacts(tuf::canonical(*list));
    auto pick = selectTarget(host, artifacts);
    r.artifact = artifacts[pick.index];
    r.why = pick.why;
    r.manifest = manifest.descriptor;

    // The build file is authorized by the same trusted generation. A name in the manifest is not authority on its own.
    auto dir = directoryOf(manifestPath);
    auto buildPath = dir + r.artifact.file;
    if (!tuf::validLogicalPath(r.artifact.file) || !tuf::validLogicalPath(buildPath)) throw Error(Err::Malformed, "unsafe artifact path");
    auto build = repo.lookup(session, buildPath);
    if (!build.found) throw Error(Err::Repository, "the manifest names a build the repository does not authorize");
    r.build = build.descriptor;

    // A signed revocation list beside the manifest can withdraw any build by digest.
    auto revoked = repo.lookup(session, dir + "revoked.json");
    if (revoked.found) {
        if (revoked.descriptor.length > MaxManifestBytes) throw Error(Err::Budget, "revocation list is too large");
        auto rbytes = source.readRange(dir + "revoked.json", 0, (uint64_t)revoked.descriptor.length);
        tuf::Repository::verifyBytes(revoked.descriptor, rbytes);
        auto rdoc = tuf::parse(rbytes);
        auto* digests = rdoc.get("sha256");
        if (!digests || digests->kind != tuf::Value::Arr) throw Error(Err::Malformed, "revocation list needs sha256");
        for (auto& d : digests->a)
            if (d.kind == tuf::Value::Str && d.s == r.build.sha256) throw Error(Err::Revoked, "this build was revoked by its publisher");
    }
    return r;
}
}
