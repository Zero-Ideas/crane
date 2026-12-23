#pragma once
// Stages one authorized target. Only authenticated bytes ever reach the staging folder, a retry fetches only
// the ranges that are not already verified, and the whole file is checked again before it is handed over.
#include "updater.hpp"
#include <functional>

namespace crane::release {
using tuf::Descriptor;

// Bounded reads of target bytes. GitHub, peers and local fixtures all fit here. The caller verifies everything.
class TargetSource {
public:
    virtual ~TargetSource() = default;
    virtual std::string accessScope() const {return {};}
    virtual void commitCheck() const {}
    // Returns up to `length` bytes starting at `offset`. Throws tuf::Error(Transport) when the source cannot answer.
    virtual std::string readRange(const std::string& logicalPath, uint64_t offset, uint64_t length) = 0;
    struct Range { uint64_t offset = 0, length = 0; };
    // Hands every range to `got`, in any order, in pieces of `piece` bytes counted from the range's start (the last may be
    // shorter). `got` runs on the calling thread and may throw to stop. A source that can fetch several at once overrides this.
    virtual void readRanges(const std::string& logicalPath, const std::vector<Range>& ranges, uint64_t piece,
                            const std::function<void(uint64_t offset, std::string bytes)>& got) {
        for (auto& r : ranges)
            for (uint64_t at = 0; at < r.length; at += piece) got(r.offset + at, readRange(logicalPath, r.offset + at, std::min(piece, r.length - at)));
    }
};

// A repository somewhere else: its metadata and its files.
class Remote : public tuf::Source, public TargetSource {};

struct ChunkMap {
    uint64_t chunkSize = 0;
    std::vector<std::string> sha256;   // one per chunk. Empty means the target is fetched as a single range
};
// Reads the signed "chunks" field of the target. A chunk map that is not part of the signed metadata is never used.
ChunkMap chunkMapOf(const Descriptor& d);
// How much of the target `older` doesn't already hold in the same place.
uint64_t missingBytes(const Descriptor& d, const std::filesystem::path& older);

struct StageResult {
    std::filesystem::path file;    // complete, hash-verified, ready for the installer
    uint64_t fetchedBytes = 0;     // bytes actually requested from the source this time
    uint64_t reusedBytes = 0;      // bytes already present and verified from an earlier attempt
};

class Stager {
    tuf::Repository& repo;
    TargetSource& source;
    std::filesystem::path dir;
public:
    Stager(tuf::Repository& r, TargetSource& s, std::filesystem::path stagingDir) : repo(r), source(s), dir(std::move(stagingDir)) {
        auto scope=s.accessScope();
        if(!scope.empty())dir/="private-"+tuf::sha256Hex(scope);
    }
    // Throws LengthOrHash when any range or the whole file fails verification. Corrupt ranges are never kept.
    // Rechecks authorization (generation and freshness) after the transfer and again before returning.
    StageResult stage(const Descriptor& d, const std::atomic<bool>* cancel = nullptr);
    // Starts from an older version of the file: its pieces that are still the same won't be fetched. Never trusted, only compared.
    void seed(const Descriptor& d, const std::filesystem::path& older);
    // Removes any partial or staged data for this digest.
    void discard(const Descriptor& d);
};

// Safety rules for an archive's file list, applied before anything is extracted.
struct InventoryEntry { std::string path; uint64_t size = 0; bool link = false; bool special = false; };
struct InventoryLimits { size_t maxEntries = 1000000; uint64_t maxTotalBytes = 1ull << 50; };
// Throws tuf::Error(Malformed) naming the first unsafe entry.
void validateInventory(const std::vector<InventoryEntry>& entries, InventoryLimits limits = {});
}
