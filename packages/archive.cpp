#include "archive.hpp"
#include "progress.hpp"
#include "codec.hpp"
#include "download.hpp"
#include <algorithm>
#include <cstring>
#include <fstream>
#include <set>
#include <sodium.h>
#include <zlib.h>

namespace crane::packages {
namespace fs = std::filesystem;
using tuf::Err;
using tuf::Error;

namespace {
[[noreturn]] void bad(const std::string& why) { throw Error(Err::Malformed, why); }
[[noreturn]] void unsupported(const std::string& why) { throw Error(Err::Unsupported, why); }

struct Collector {
    const ExtractLimits& limits;
    const fs::path& dest;
    std::vector<ExtractedEntry> entries;
    std::set<std::string> seen;
    uint64_t total = 0;

    // Checks the path with the same rules as an inventory, then claims the name.
    void admit(const std::string& rawPath, bool dir, uint64_t declared) {
        if (entries.size() >= limits.maxEntries) throw Error(Err::Budget, "too many entries in the archive");
        std::string path = rawPath;
        while (path.size() > 1 && path.back() == '/') path.pop_back();
        release::validateInventory({{rawPath, declared, false, false}}, {1, limits.maxTotalBytes});
        std::string lowered = path;
        std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        if (!seen.insert(lowered).second) bad("duplicate path in archive: " + path);
        if (declared > limits.maxEntryBytes) throw Error(Err::Budget, "an entry is larger than the entry limit");
        if (declared > limits.maxTotalBytes - std::min(total, limits.maxTotalBytes)) throw Error(Err::Budget, "archive exceeds the size budget");
    }
    fs::path target(const std::string& rel) const { return dest / fs::path(std::u8string((const char8_t*)rel.data(), rel.size())); }
};

// Writes one file with an exclusive create, hashing as it goes. Stops at `limit` bytes.
struct Sink {
    std::ofstream out;
    crypto_hash_sha256_state st;
    uint64_t written = 0, limit;
    uLong crc = crc32(0, nullptr, 0);
    bool write;
    Sink(const fs::path& p, uint64_t lim, bool w) : limit(lim), write(w) {
        crypto_hash_sha256_init(&st);
        if (!write) return;
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
        if (fs::exists(p, ec)) bad("refusing to overwrite " + p.string());
        out.open(p, std::ios::binary);
        if (!out) throw Error(Err::Storage, "cannot create " + p.string());
    }
    void put(const unsigned char* data, size_t n) {
        written += n;
        if (written > limit) bad("an entry is larger than it declared");
        if (write) {
            out.write((const char*)data, (std::streamsize)n);
            if (!out) throw Error(Err::Storage, "cannot write extracted data (disk full?)");
            release::reportInstalled(n);                   // unpacked bytes, against the inventory total
        }
        crypto_hash_sha256_update(&st, data, n);
        crc = crc32(crc, data, (uInt)n);
    }
    std::string finish() {
        if (write) out.flush();
        if (!out) throw Error(Err::Storage, "cannot write extracted data (disk full?)");
        unsigned char d[32];
        crypto_hash_sha256_final(&st, d);
        return tuf::toHex(d, 32);
    }
};

uint32_t le32(const unsigned char* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
uint64_t le64(const unsigned char* p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }
uint16_t le16(const unsigned char* p) { return (uint16_t)(p[0] | p[1] << 8); }

std::vector<ExtractedEntry> extractZip(const fs::path& archive, const fs::path& dest, const ExtractLimits& limits) {
    std::ifstream in(archive, std::ios::binary);
    if (!in) throw Error(Err::Storage, "cannot open the archive");
    in.seekg(0, std::ios::end);
    uint64_t size = (uint64_t)in.tellg();
    if (size < 22) bad("not a zip file");
    uint64_t tail = std::min<uint64_t>(size, 22 + 65535);
    std::vector<unsigned char> buf(tail);
    in.seekg((std::streamoff)(size - tail));
    in.read((char*)buf.data(), (std::streamsize)tail);
    int64_t eocd = -1;
    for (int64_t i = (int64_t)tail - 22; i >= 0; --i)
        if (le32(&buf[(size_t)i]) == 0x06054b50) { eocd = i; break; }
    if (eocd < 0) bad("zip end record not found");
    auto* e = &buf[(size_t)eocd];
    uint64_t count = le16(e + 10), cdSize = le32(e + 12), cdOffset = le32(e + 16);
    if (le16(e + 4) != 0 || le16(e + 6) != 0) unsupported("multi-disk zip archives");
    // zip64: values that don't fit above are in a larger record, found through a locator right before this one.
    if (uint64_t end = size - tail + (uint64_t)eocd; (count == 0xFFFF || cdSize == 0xFFFFFFFFu || cdOffset == 0xFFFFFFFFu) && end >= 20) {
        unsigned char at[20], big[56];
        in.seekg((std::streamoff)(end - 20)); in.read((char*)at, 20);
        if (in && le32(at) == 0x07064b50) {
            auto record = le64(at + 8);
            if (record > end - 20 || end - 20 - record < 56) bad("zip64 end record is out of range");
            in.seekg((std::streamoff)record); in.read((char*)big, 56);
            if (!in || le32(big) != 0x06064b50) bad("bad zip64 end record");
            count = le64(big + 32); cdSize = le64(big + 40); cdOffset = le64(big + 48);
        }
    }
    if (cdOffset > size || cdSize > size - cdOffset) bad("zip directory is out of range");
    if (cdSize > (1ull << 30)) throw Error(Err::Budget, "the zip directory is too large");
    if (count > limits.maxEntries) throw Error(Err::Budget, "too many entries in the archive");
    std::vector<unsigned char> cd((size_t)cdSize);
    in.clear(); in.seekg((std::streamoff)cdOffset);
    in.read((char*)cd.data(), (std::streamsize)cdSize);
    if (!in) bad("cannot read the zip directory");

    struct Item { std::string name; uint16_t method; uint32_t crc; uint64_t csize, usize, offset; bool dir; };
    std::vector<Item> items;
    size_t at = 0;
    for (uint64_t k = 0; k < count; ++k) {
        if (at + 46 > cd.size() || le32(&cd[at]) != 0x02014b50) bad("bad zip directory entry");
        auto* h = &cd[at];
        uint16_t flags = le16(h + 8), method = le16(h + 10), nl = le16(h + 28), xl = le16(h + 30), cl = le16(h + 32);
        uint32_t attrs = le32(h + 38);
        uint64_t csize = le32(h + 20), usize = le32(h + 24), offset = le32(h + 42);
        if (at + 46 + nl + xl + cl > cd.size()) bad("zip directory entry runs past the directory");
        if (flags & 1) unsupported("encrypted zip entries");
        if (csize == 0xFFFFFFFFu || usize == 0xFFFFFFFFu || offset == 0xFFFFFFFFu) {
            auto* x = h + 46 + nl; auto* stop = x + xl;
            while (stop - x >= 4 && le16(x) != 1) { if (stop - x < 4 + le16(x + 2)) bad("bad extra field in the zip directory"); x += 4 + le16(x + 2); }
            if (stop - x >= 4) {                                              // only the values that didn't fit, in this order
                auto* field = x + 4; auto* over = field + le16(x + 2);
                if (over > stop) bad("bad extra field in the zip directory");
                for (auto* v : {&usize, &csize, &offset}) if (*v == 0xFFFFFFFFu) {
                    if (over - field < 8) bad("bad zip64 sizes");
                    *v = le64(field); field += 8;
                }
            }
        }
        if (method != 0 && method != 8) unsupported("zip compression method " + std::to_string(method));
        std::string name((const char*)h + 46, nl);
        uint32_t mode = attrs >> 16;
        bool madeByUnix = (le16(h + 4) >> 8) == 3;
        if (madeByUnix && mode && ((mode & 0170000) == 0120000 || ((mode & 0170000) != 0100000 && (mode & 0170000) != 0040000 && (mode & 0170000) != 0)))
            bad("links and special files are not allowed: " + name);
        items.push_back({name, method, le32(h + 16), csize, usize, offset, !name.empty() && name.back() == '/'});
        at += 46u + nl + xl + cl;
    }
    Collector c{limits, dest, {}, {}, 0};
    for (auto& it : items) c.admit(it.name, it.dir, it.usize);                 // every name is vetted before anything is written
    std::vector<unsigned char> chunk(1 << 18), out(1 << 18);
    for (auto& it : items) {
        if (it.dir) {
            std::error_code ec;
            if (limits.write) fs::create_directories(c.target(it.name), ec);
            c.entries.push_back({it.name.substr(0, it.name.size() - 1), 0, true, ""});
            continue;
        }
        unsigned char lh[30];
        if (it.offset > size) bad("zip entry is out of range: " + it.name);
        in.clear(); in.seekg((std::streamoff)it.offset);
        in.read((char*)lh, 30);
        if (!in || le32(lh) != 0x04034b50) bad("bad zip local header for " + it.name);
        uint64_t dataAt = it.offset + 30 + le16(lh + 26) + le16(lh + 28);
        if (dataAt > size || it.csize > size - dataAt) bad("zip data runs past the file for " + it.name);
        in.seekg((std::streamoff)dataAt);
        Sink sink(c.target(it.name), it.usize, limits.write);
        if (it.method == 0) {
            if (it.csize != it.usize) bad("stored entry sizes disagree for " + it.name);
            for (uint64_t left = it.csize; left;) {
                auto n = (size_t)std::min<uint64_t>(left, chunk.size());
                in.read((char*)chunk.data(), (std::streamsize)n);
                if (!in) bad("zip data ended early for " + it.name);
                sink.put(chunk.data(), n);
                left -= n;
            }
        } else {
            z_stream z{};
            if (inflateInit2(&z, -MAX_WBITS) != Z_OK) throw Error(Err::Storage, "cannot start decompression");
            struct End { z_stream& z; ~End() { inflateEnd(&z); } } end{z};
            int rc = Z_OK;
            for (uint64_t left = it.csize; rc != Z_STREAM_END;) {
                if (z.avail_in == 0) {
                    if (left == 0) bad("compressed data ended early for " + it.name);
                    auto n = (size_t)std::min<uint64_t>(left, chunk.size());
                    in.read((char*)chunk.data(), (std::streamsize)n);
                    if (!in) bad("zip data ended early for " + it.name);
                    z.next_in = chunk.data(); z.avail_in = (uInt)n; left -= n;
                }
                z.next_out = out.data(); z.avail_out = (uInt)out.size();
                rc = inflate(&z, Z_NO_FLUSH);
                if (rc != Z_OK && rc != Z_STREAM_END) bad("corrupt compressed data in " + it.name);
                sink.put(out.data(), out.size() - z.avail_out);              // stops the moment it exceeds the declared size
            }
        }
        if (sink.written != it.usize) bad("size differs from the zip directory for " + it.name);
        if ((uint32_t)sink.crc != it.crc) bad("checksum mismatch in " + it.name);
        c.total += sink.written;
        c.entries.push_back({it.name, sink.written, false, sink.finish()});
    }
    return c.entries;
}

std::vector<ExtractedEntry> extractTar(const fs::path& archive, const fs::path& dest, const ExtractLimits& limits) {
    gzFile gz = gzopen(archive.string().c_str(), "rb");     // reads plain tar transparently as well
    if (!gz) throw Error(Err::Storage, "cannot open the archive");
    struct Close { gzFile f; ~Close() { gzclose(f); } } close{gz};
    Collector c{limits, dest, {}, {}, 0};
    unsigned char header[512];
    uint64_t consumed = 0;
    auto readExact = [&](unsigned char* out, size_t n) {
        size_t got = 0;
        while (got < n) {
            int r = gzread(gz, out + got, (unsigned)(n - got));
            if (r <= 0) return false;
            got += (size_t)r;
        }
        consumed += n;
        if (consumed > limits.maxTotalBytes + (uint64_t)limits.maxEntries * 1024) throw Error(Err::Budget, "archive expands past the budget");
        return true;
    };
    int zeroBlocks = 0;
    for (;;) {
        if (!readExact(header, 512)) { if (zeroBlocks) break; bad("tar ended without an end marker"); }
        if (std::all_of(header, header + 512, [](unsigned char b) { return b == 0; })) { if (++zeroBlocks == 2) break; continue; }
        zeroBlocks = 0;
        unsigned sum = 0, stored = 0;
        for (int i = 0; i < 512; ++i) sum += (i >= 148 && i < 156) ? ' ' : header[i];
        for (int i = 148; i < 156 && header[i] >= '0' && header[i] <= '7'; ++i) stored = stored * 8 + (header[i] - '0');
        if (sum != stored) bad("tar header checksum mismatch");
        std::string name((const char*)header, strnlen((const char*)header, 100));
        if (std::memcmp(header + 257, "ustar", 5) == 0) {
            std::string prefix((const char*)header + 345, strnlen((const char*)header + 345, 155));
            if (!prefix.empty()) name = prefix + "/" + name;
        }
        uint64_t size = 0;
        if (header[124] & 0x80) {                              // 8 GB and more: a plain big-endian number
            if (header[124] != 0x80 || header[125] || header[126] || header[127]) bad("bad tar size for " + name);
            for (int i = 128; i < 136; ++i) size = size << 8 | header[i];
        } else for (int i = 124; i < 136 && header[i] >= '0' && header[i] <= '7'; ++i) size = size * 8 + (header[i] - '0');
        char type = (char)header[156];
        if (type == '0' || type == '\0') {
            c.admit(name, false, size);
            Sink sink(c.target(name), size, limits.write);
            std::vector<unsigned char> block(512);
            for (uint64_t left = size; left;) {
                if (!readExact(block.data(), 512)) bad("tar data ended early for " + name);
                auto n = (size_t)std::min<uint64_t>(left, 512);
                sink.put(block.data(), n);
                left -= n;
            }
            c.total += size;
            c.entries.push_back({name, size, false, sink.finish()});
        } else if (type == '5') {
            c.admit(name, true, 0);
            std::error_code ec;
            if (limits.write) fs::create_directories(c.target(name), ec);
            auto trimmed = name; while (!trimmed.empty() && trimmed.back() == '/') trimmed.pop_back();
            c.entries.push_back({trimmed, 0, true, ""});
        } else if (type == '1' || type == '2') bad("links are not allowed: " + name);
        else if (type == 'x' || type == 'g' || type == 'L' || type == 'K') unsupported("tar extended headers");
        else bad("special files are not allowed: " + name);
    }
    return c.entries;
}
}

Format formatOf(const std::string& n) {
    auto ends = [&](const char* e) { auto l = std::strlen(e); return n.size() > l && n.compare(n.size() - l, l, e) == 0; };
    if (ends(".zip")) return Format::Zip;
    if (ends(".tar.gz") || ends(".tgz")) return Format::TarGz;
    if (ends(".tar")) return Format::Tar;
    return Format::Single;
}

std::vector<ExtractedEntry> extract(const fs::path& archive, Format format, const fs::path& dest, const ExtractLimits& limits) {
    std::error_code ec;
    if (fs::exists(dest, ec) && !fs::is_empty(dest, ec)) throw Error(Err::Storage, "the destination is not empty");
    if (limits.write) fs::create_directories(dest, ec);
    switch (format) {
        case Format::Zip: return extractZip(archive, dest, limits);
        case Format::Tar: case Format::TarGz: return extractTar(archive, dest, limits);
        case Format::Single: unsupported("single files are installed without extraction");
    }
    return {};
}
}
