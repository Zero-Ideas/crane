#include "update.hpp"
#include "archive.hpp"
#include <algorithm>
#include <fstream>
#include <map>
#include <sodium.h>

namespace crane::launcher {
namespace fs = std::filesystem;

namespace {
fs::path memberPath(const fs::path& base, const std::string& rel) {
    return base / fs::path(std::u8string(rel.begin(), rel.end()));     // archive and inventory paths are UTF-8
}
std::string sha256Of(const fs::path& p) {                              // streamed: slots hold multi-megabyte files
    std::ifstream in(p, std::ios::binary);
    if (!in) throw Error(Code::BadSlot, "cannot read " + p.string());
    crypto_hash_sha256_state st;
    crypto_hash_sha256_init(&st);
    std::vector<char> buf(1 << 20);
    while (in) {
        in.read(buf.data(), (std::streamsize)buf.size());
        if (in.gcount() > 0) crypto_hash_sha256_update(&st, (const unsigned char*)buf.data(), (unsigned long long)in.gcount());
    }
    unsigned char d[32];
    crypto_hash_sha256_final(&st, d);
    return tuf::toHex(d, 32);
}
// The signed inventory is the only statement of what an archive contains. Same set of files, same lengths,
// same hashes, or nothing is installed. `code` says whether the mismatch is in the release or in an existing slot.
void matchInventory(const release::Artifact& a, const fs::path& dir, Code code) {
    std::map<std::string, std::pair<uint64_t, std::string>> want;
    for (auto& f : a.inventory) want[f.path] = {f.length, f.sha256};
    std::map<std::string, std::pair<uint64_t, std::string>> have;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(dir, ec); it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) throw Error(Code::Storage, "cannot list " + dir.string() + ": " + ec.message());
        auto st = it->symlink_status();
        if (fs::is_symlink(st)) throw Error(code, "links are not allowed: " + it->path().string());
        if (fs::is_directory(st)) continue;
        if (!fs::is_regular_file(st)) throw Error(code, "special file in " + dir.string() + ": " + it->path().string());
        auto rel = fs::relative(it->path(), dir).generic_string();
        if (rel == "slot.json") continue;                  // the install record, not archive content
        have[rel] = {(uint64_t)fs::file_size(it->path(), ec), sha256Of(it->path())};
    }
    for (auto& [rel, meta] : have)
        if (!want.count(rel)) throw Error(code, "file is not in the signed inventory: " + rel);
    for (auto& [rel, meta] : want) {
        auto it = have.find(rel);
        if (it == have.end()) throw Error(code, "the inventory names a file the archive does not contain: " + rel);
        if (it->second != meta) throw Error(code, "file does not match its signed inventory entry: " + rel);
    }
}
}

UpdateResult updateFromRelease(Installation& inst, tuf::Repository& repo, const tuf::Session& session, release::ReleaseReader& reader,
                               release::TargetSource& source, HealthProbe& probe, const UpdateOptions& o) {
    auto resolved = reader.resolve(session, o.manifestPath);
    auto format = packages::formatOf(resolved.artifact.file);
    bool archive = format != packages::Format::Single;
    if (archive && resolved.artifact.inventory.empty())
        throw Error(Code::InvalidInput, "an archive build needs a signed inventory in the manifest");
    if (!archive && !resolved.artifact.inventory.empty())
        throw Error(Code::InvalidInput, "a single-file build cannot carry an inventory");
    auto entry = resolved.artifact.entry;
    if (!archive && (entry.empty() || entry.find_first_of("/\\") != std::string::npos || entry == "." || entry == ".."))
        throw Error(Code::InvalidInput, "the manifest needs a plain entry file name for a single-file build");
    if (archive && std::none_of(resolved.artifact.inventory.begin(), resolved.artifact.inventory.end(),
                                [&](const release::InventoryFile& f) { return f.path == entry; }))
        throw Error(Code::InvalidInput, "the manifest entry is not one of the inventory paths");

    auto active = inst.active();
    auto installed = active.current.count(o.kind) ? active.current.at(o.kind) : std::string();
    release::requireUpgrade(installed, resolved.version);            // never an implicit downgrade, nor a repeat

    release::Stager stager(repo, source, o.stagingDir);
    auto staged = stager.stage(resolved.build, o.cancel);            // verified bytes, trust rechecked

    // A slot is a folder, so lay the verified build out under its entry name in a private folder first:
    // a copied file, or the archive extracted and checked member by member against the signed inventory.
    auto folder = o.stagingDir / ("slot-" + resolved.build.sha256.substr(0, 16));
    std::error_code ec;
    fs::remove_all(folder, ec);
    fs::create_directories(folder, ec);
    struct Cleanup { fs::path p; ~Cleanup() { std::error_code e; fs::remove_all(p, e); } } cleanup{folder};
    if (archive) {
        packages::extract(staged.file, format, folder);              // refuses links, escapes and overruns
        matchInventory(resolved.artifact, folder, Code::InvalidInput);   // refuses before any slot exists
        if (!fs::is_regular_file(memberPath(folder, entry), ec))
            throw Error(Code::InvalidInput, "the manifest entry is not a regular file in the archive");
    } else {
        fs::copy_file(staged.file, folder / entry, fs::copy_options::none, ec);
        if (ec) throw Error(Code::Storage, "cannot lay out the verified build: " + ec.message());
    }
#ifndef _WIN32
    fs::permissions(memberPath(folder, entry), fs::perms::owner_exec, fs::perm_options::add);
#endif
    repo.revalidate(resolved.build);                                 // last look at trust before anything is published

    // The candidate binds back to signed bytes: the entry file itself, or every inventory member.
    auto slotDir = inst.root() / "slots" / o.kind / resolved.version;
    auto candidate = memberPath(slotDir, entry);
    auto verifyCandidate = [&] {
        if (archive) matchInventory(resolved.artifact, slotDir, Code::BadSlot);
        else repo.verify(resolved.build, candidate);
    };
    if (!inst.hasSlot(o.kind, resolved.version)) inst.install(o.kind, {resolved.version, o.schemaMin, o.schemaMax}, folder);   // a retry reuses a slot that already verifies
    verifyCandidate();                                               // a surviving trial slot may belong to an earlier publication
    struct VerifiedTrial final : HealthProbe {
        std::function<bool(const fs::path&, const std::string&, const std::string&)> test;
        bool run(const fs::path& dir, const std::string& kind, const std::string& id) override {
            return test(dir, kind, id);
        }
    } verified;
    verified.test = [&](const fs::path& dir, const std::string& kind, const std::string& id) {
        if (!probe.run(dir, kind, id)) return false;
        verifyCandidate();
        repo.revalidate(resolved.build);
        return true;
    };
    inst.activate(o.kind, resolved.version, verified);
    stager.discard(resolved.build);
    return {resolved.version, staged.fetchedBytes, staged.reusedBytes};
}
}
