#pragma once
// One verified release, from signed metadata to a committed slot. Nothing here decides trust: the TUF client
// and the release reader do. This only connects their output to the installation and keeps the order safe.
#include "reader.hpp"
#include "slots.hpp"

namespace crane::launcher {

struct UpdateOptions {
    std::string kind = "core";                  // launcher or core
    std::string manifestPath;                   // logical path of the signed manifest
    int64_t schemaMin = 1, schemaMax = 1;       // profile database versions the new build reads and writes
    std::filesystem::path stagingDir;
    const std::atomic<bool>* cancel = nullptr;
};
struct UpdateResult {
    std::string version;
    uint64_t fetchedBytes = 0, reusedBytes = 0;
};

// Order: resolve (verified manifest, platform, revocation) -> upgrade check -> verified staging -> new immutable
// slot -> health-checked trial -> commit. A failure at any step leaves the installed version exactly as it was.
// Single-file builds install their verified file directly. Archive builds are extracted and installed only when
// every extracted file matches the signed inventory the manifest carries.
UpdateResult updateFromRelease(Installation& installation, tuf::Repository& repo, const tuf::Session& session,
                               release::ReleaseReader& reader, release::TargetSource& source, HealthProbe& probe, const UpdateOptions& options);
}
