#include "download.hpp"
#include "progress.hpp"
#include <algorithm>
#include <fstream>
#include <set>
#include <sodium.h>

namespace crane::release {
namespace fs = std::filesystem;
using tuf::Err;
using tuf::Error;

namespace {
constexpr uint64_t MinChunk = 1, MaxChunk = 64ull << 20;
constexpr size_t MaxChunks = 1u << 20;

std::string hashOf(std::string_view data) { return tuf::sha256Hex(data); }

}

ChunkMap chunkMapOf(const Descriptor& d) {
    ChunkMap map;
    if (d.custom.empty()) return map;
    auto custom = tuf::parse(d.custom);
    auto* chunks = custom.get("chunks");
    if (!chunks) return map;
    if (chunks->kind != tuf::Value::Obj) throw Error(Err::Malformed, "chunks must be an object");
    auto* size = chunks->get("size");
    auto* sums = chunks->get("sha256");
    if (!size || size->kind != tuf::Value::Int || !sums || sums->kind != tuf::Value::Arr) throw Error(Err::Malformed, "chunks needs size and sha256");
    if (size->i < (int64_t)MinChunk || size->i > (int64_t)MaxChunk) throw Error(Err::Malformed, "unusable chunk size");
    map.chunkSize = (uint64_t)size->i;
    if (sums->a.size() > MaxChunks) throw Error(Err::Budget, "too many chunks");
    uint64_t expected = d.length == 0 ? 0 : ((uint64_t)d.length + map.chunkSize - 1) / map.chunkSize;
    if (sums->a.size() != expected) throw Error(Err::Malformed, "chunk map does not cover the target exactly");
    for (auto& h : sums->a) {
        unsigned char tmp[32];
        if (h.kind != tuf::Value::Str || !tuf::fromHex(h.s, tmp, 32)) throw Error(Err::Malformed, "bad chunk hash");
        std::string lower = h.s;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        map.sha256.push_back(std::move(lower));
    }
    return map;
}

uint64_t missingBytes(const Descriptor& d, const fs::path& older) {
    auto map = chunkMapOf(d);
    uint64_t length = (uint64_t)d.length, missing = 0;
    std::ifstream in(older, std::ios::binary);
    if (!in || map.sha256.empty()) return length;
    std::string buf;
    for (size_t i = 0; i < map.sha256.size(); ++i) {
        buf.resize((size_t)std::min<uint64_t>(map.chunkSize, length - i * map.chunkSize));
        if (!in.read(buf.data(), (std::streamsize)buf.size())) return missing + (length - i * map.chunkSize);
        if (hashOf(buf) != map.sha256[i]) missing += buf.size();
    }
    return missing;
}
void Stager::seed(const Descriptor& d, const fs::path& older) {
    std::error_code ec;
    auto part = dir / (d.sha256 + ".part");
    if (fs::exists(part, ec) || fs::exists(dir / (d.sha256 + ".staged"), ec)) return;   // an interrupted download is further along
    fs::create_directories(dir, ec);
    if (!fs::copy_file(older, part, ec) || ec) { fs::remove(part, ec); return; }
    if (fs::file_size(part, ec) > (uint64_t)d.length) fs::resize_file(part, (uintmax_t)d.length, ec);
    if (ec) fs::remove(part, ec);
}

void Stager::discard(const Descriptor& d) {
    std::error_code ec;
    fs::remove(dir / (d.sha256 + ".part"), ec);
    fs::remove(dir / (d.sha256 + ".staged"), ec);
}

StageResult Stager::stage(const Descriptor& d, const std::atomic<bool>* cancel) try {
    source.commitCheck();
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) throw Error(Err::Storage, "cannot create the staging folder");
    auto part = dir / (d.sha256 + ".part"), done = dir / (d.sha256 + ".staged");
    StageResult result;
    result.file = done;
    repo.revalidate(d);                                              // nothing is fetched for a plan that is already void
    if (fs::exists(done, ec)) {                                      // a finished earlier attempt is trusted only after verifying again
        try { repo.verify(d, done); repo.revalidate(d); source.commitCheck(); reportDownloaded((uint64_t)d.length); return result; } catch (const Error& e) {
            if(e.code!=Err::LengthOrHash) throw;
            fs::remove(done, ec);
            if(ec)throw Error(Err::Storage,"Cannot discard invalid staged file");
        }
    }
    auto map = chunkMapOf(d);
    uint64_t chunkSize = map.chunkSize ? map.chunkSize : (uint64_t)std::max<int64_t>(d.length, 1);
    size_t chunks = map.sha256.empty() ? (d.length == 0 ? 0 : 1) : map.sha256.size();
    if (d.length > 0 && chunkSize > MaxChunk && !map.chunkSize) {
        // an unchunked target is read as one range, so it must be small enough to hold and hash in one piece
        throw Error(Err::Budget, "target is too large to fetch without a signed chunk map");
    }

    // Content decides what is already done: any bytes in the part file that match their signed hash are reused.
    std::vector<char> have(chunks, 0);
    std::string existing;
    if (fs::exists(part, ec) && (uint64_t)fs::file_size(part, ec) <= (uint64_t)d.length) {
        std::ifstream in(part, std::ios::binary);
        for (size_t i = 0; i < chunks; ++i) {
            uint64_t off = i * chunkSize, len = std::min<uint64_t>(chunkSize, (uint64_t)d.length - off);
            std::string buf(len, '\0');
            in.clear(); in.seekg((std::streamoff)off);
            in.read(buf.data(), (std::streamsize)len);
            if ((uint64_t)in.gcount() != len) continue;
            auto want = map.sha256.empty() ? d.sha256 : map.sha256[i];
            if (hashOf(buf) == want) { have[i] = 1; result.reusedBytes += len; reportDownloaded(len); }
        }
    }
    if (auto space = fs::space(dir, ec); !ec && (!fs::exists(part, ec) || fs::file_size(part, ec) < (uint64_t)d.length) &&
        space.available < (uint64_t)d.length + (64ull << 20)) throw Error(Err::Storage, "there is not enough free space to download this");
    {   // make the part file the right size without disturbing verified bytes
        std::fstream f(part, std::ios::binary | std::ios::in | std::ios::out);
        if (!f) { std::ofstream create(part, std::ios::binary); }
    }
    fs::resize_file(part, (uintmax_t)d.length, ec);
    if (ec) throw Error(Err::Storage, "cannot size the staging file");

    std::fstream out(part, std::ios::binary | std::ios::in | std::ios::out);
    if (!out) throw Error(Err::Storage, "cannot open the staging file");
    // Missing chunks beside each other are asked for together, up to a few MB, so little time goes into asking.
    constexpr uint64_t Together = 4u << 20;
    std::vector<TargetSource::Range> ranges;
    for (size_t i = 0; i < chunks; ++i) {
        if (have[i]) continue;
        uint64_t off = i * chunkSize, len = std::min<uint64_t>(chunkSize, (uint64_t)d.length - off);
        if (!ranges.empty() && ranges.back().offset + ranges.back().length == off && ranges.back().length + len <= Together) ranges.back().length += len;
        else ranges.push_back({off, len});
    }
    if (cancel && cancel->load()) throw Error(Err::Budget, "cancelled");
    source.readRanges(d.path, ranges, chunkSize, [&](uint64_t off, std::string bytes) {
        if (cancel && cancel->load()) throw Error(Err::Budget, "cancelled");
        size_t i = size_t(off / chunkSize);
        uint64_t len = std::min<uint64_t>(chunkSize, (uint64_t)d.length - off);
        if (bytes.size() != len) throw Error(Err::LengthOrHash, "a range came back with the wrong length");
        auto want = map.sha256.empty() ? d.sha256 : map.sha256[i];
        if (hashOf(bytes) != want) throw Error(Err::LengthOrHash, "a range failed verification and was discarded");   // never written
        out.seekp((std::streamoff)off);
        out.write(bytes.data(), (std::streamsize)len);
        out.flush();
        if (!out) throw Error(Err::Storage, "cannot write the staging file (disk full?)");
        result.fetchedBytes += len;
        reportDownloaded(len);
    });
    out.close();
    repo.verify(d, part);                                            // the whole file, not just its pieces
    repo.revalidate(d);                                              // trust may have moved during a long download
    source.commitCheck();
    fs::rename(part, done, ec);
    if (ec) throw Error(Err::Storage, "cannot publish the staged file: " + ec.message());
    return result;
} catch(const Error& e) {
    if(!source.accessScope().empty()&&(e.code==Err::Denied||e.code==Err::Revoked)&&fs::exists(dir)){
        unsigned char nonce[16];randombytes_buf(nonce,sizeof nonce);
        std::error_code ec;
        fs::rename(dir,dir.parent_path()/("quarantine-"+tuf::toHex(nonce,sizeof nonce)),ec);
        if(ec)throw Error(Err::Storage,"Cannot quarantine restricted staging files");
    }
    throw;
}

void validateInventory(const std::vector<InventoryEntry>& entries, InventoryLimits limits) {
    if (entries.size() > limits.maxEntries) throw Error(Err::Malformed, "too many entries in the archive");
    uint64_t total = 0;
    std::set<std::string> seen;
    static const char* const reserved[] = {"con", "prn", "aux", "nul", "com1", "com2", "com3", "com4", "com5", "com6", "com7", "com8", "com9",
                                           "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"};
    for (auto& e : entries) {
        auto bad = [&](const char* why) { throw Error(Err::Malformed, std::string("unsafe archive entry '") + e.path + "': " + why); };
        if (e.link) bad("links are not allowed");
        if (e.special) bad("special files are not allowed");
        if (e.path.empty() || e.path.size() > 1024) bad("unusable path");
        if (e.path[0] == '/' || e.path.find('\\') != std::string::npos || e.path.find(':') != std::string::npos || e.path.find('\0') != std::string::npos) bad("absolute or platform-specific path");
        if (std::any_of(e.path.begin(), e.path.end(), [](unsigned char c) { return c < 0x20; })) bad("control character");
        size_t start = 0;
        std::string lowered;
        for (;;) {
            auto end = e.path.find('/', start);
            auto seg = e.path.substr(start, end == std::string::npos ? std::string::npos : end - start);
            if (end == std::string::npos && seg.empty()) break;   // a trailing slash marks a directory
            if (seg.empty() || seg == "." || seg == "..") bad("empty or dot segment");
            if (seg.back() == '.' || seg.back() == ' ') bad("trailing dot or space");
            std::string stem = seg.substr(0, seg.find('.'));
            std::transform(stem.begin(), stem.end(), stem.begin(), [](unsigned char c) { return (char)std::tolower(c); });
            if (std::any_of(std::begin(reserved), std::end(reserved), [&](const char* r) { return stem == r; })) bad("reserved device name");
            if (end == std::string::npos) break;
            start = end + 1;
        }
        lowered = e.path;
        while (!lowered.empty() && lowered.back() == '/') lowered.pop_back();
        std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        if (!seen.insert(lowered).second) bad("duplicate path (case-insensitive)");
        if (e.size > limits.maxTotalBytes - std::min(total, limits.maxTotalBytes)) throw Error(Err::Budget, "archive exceeds the size budget");
        total += e.size;
    }
}
}
