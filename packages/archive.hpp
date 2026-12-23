#pragma once
// Safe extraction of zip, tar and tar.gz into a fresh folder (PR 08). Nothing is ever linked, overwritten or left
// outside the destination. Output is bounded by what the archive declares and by a total budget.
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace crane::packages {

struct ExtractedEntry {
    std::string path;      // relative, forward slashes, validated
    uint64_t size = 0;
    bool directory = false;
    std::string sha256;    // of the bytes written. Empty for directories
};
struct ExtractLimits {
    size_t maxEntries = 1000000;
    uint64_t maxTotalBytes = 1ull << 50;   // no practical limit. Installing passes what the signed inventory adds up to
    uint64_t maxEntryBytes = 1ull << 50;
    bool write = true;                     // false: check and hash everything, but leave nothing on the disk
};
enum class Format { Zip, Tar, TarGz, Single };
Format formatOf(const std::string& fileName);   // by extension. Anything else is a single file

// `dest` must be empty or absent. On any failure the caller discards `dest`. Throws tuf::Error:
//   Malformed for unsafe or inconsistent archives, Budget for size limits, Unsupported for features not handled.
std::vector<ExtractedEntry> extract(const std::filesystem::path& archive, Format format, const std::filesystem::path& dest, const ExtractLimits& limits = {});
}
