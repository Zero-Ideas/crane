#include "update.hpp"
#include <algorithm>

namespace crane::launcher {
namespace fs = std::filesystem;

UpdateResult updateFromRelease(Installation& inst, tuf::Repository& repo, const tuf::Session& session, release::ReleaseReader& reader,
                               release::TargetSource& source, HealthProbe& probe, const UpdateOptions& o) {
    auto resolved = reader.resolve(session, o.manifestPath);
    auto& file = resolved.artifact.file;
    for (const char* ext : {".zip", ".tar", ".tar.gz", ".tgz", ".7z"})
        if (file.size() > strlen(ext) && file.compare(file.size() - strlen(ext), strlen(ext), ext) == 0)
            throw Error(Code::InvalidInput, "archive builds are not supported by the launcher yet");
    auto entry = resolved.artifact.entry;
    if (entry.empty() || entry.find_first_of("/\\") != std::string::npos || entry == "." || entry == "..")
        throw Error(Code::InvalidInput, "the manifest needs a plain entry file name for a single-file build");

    auto active = inst.active();
    auto installed = active.current.count(o.kind) ? active.current.at(o.kind) : std::string();
    release::requireUpgrade(installed, resolved.version);            // never an implicit downgrade, nor a repeat

    release::Stager stager(repo, source, o.stagingDir);
    auto staged = stager.stage(resolved.build, o.cancel);            // verified bytes, trust rechecked

    // A slot is a folder, so lay the verified file out under its entry name in a private folder first.
    auto folder = o.stagingDir / ("slot-" + resolved.build.sha256.substr(0, 16));
    std::error_code ec;
    fs::remove_all(folder, ec);
    fs::create_directories(folder, ec);
    struct Cleanup { fs::path p; ~Cleanup() { std::error_code e; fs::remove_all(p, e); } } cleanup{folder};
    fs::copy_file(staged.file, folder / entry, fs::copy_options::none, ec);
    if (ec) throw Error(Code::Storage, "cannot lay out the verified build: " + ec.message());
#ifndef _WIN32
    fs::permissions(folder / entry, fs::perms::owner_exec, fs::perm_options::add);
#endif
    repo.revalidate(resolved.build);                                 // last look at trust before anything is published

    if (!inst.hasSlot(o.kind, resolved.version)) inst.install(o.kind, {resolved.version, o.schemaMin, o.schemaMax}, folder);   // a retry reuses a slot that already verifies
    // A surviving trial slot may be internally intact but belong to an earlier publication.
    auto candidate = inst.root() / "slots" / o.kind / resolved.version / entry;
    repo.verify(resolved.build, candidate);
    struct VerifiedTrial final : HealthProbe {
        std::function<bool(const fs::path&, const std::string&, const std::string&)> test;
        bool run(const fs::path& dir, const std::string& kind, const std::string& id) override {
            return test(dir, kind, id);
        }
    } verified;
    verified.test = [&](const fs::path& dir, const std::string& kind, const std::string& id) {
        if (!probe.run(dir, kind, id)) return false;
        repo.verify(resolved.build, candidate);
        repo.revalidate(resolved.build);
        return true;
    };
    inst.activate(o.kind, resolved.version, verified);
    stager.discard(resolved.build);
    return {resolved.version, staged.fetchedBytes, staged.reusedBytes};
}
}
