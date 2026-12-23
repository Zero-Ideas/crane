#include "project.hpp"
#include "progress.hpp"
#include <algorithm>
#include <fstream>
#include <set>
#include <sodium.h>
#include <zlib.h>

namespace crane::studio {
namespace {
[[noreturn]] void refuse(const std::string& why) { throw std::runtime_error(why); }
void need(bool ok, const std::string& why) { if (!ok) refuse(why); }
std::string utf8(const fs::path& p) { auto u = p.generic_u8string(); return {(const char*)u.data(), u.size()}; }
std::string trimmed(std::string s) {
    auto blank = [](unsigned char c) { return c <= ' '; };
    while (!s.empty() && blank(s.back())) s.pop_back();
    size_t i = 0; while (i < s.size() && blank(s[i])) ++i;
    return s.substr(i);
}
std::string text(const json& j, const char* k) { return j.is_object() && j.contains(k) && j[k].is_string() ? trimmed(j[k].get<std::string>()) : std::string(); }
json list(const json& j, const char* k) { return j.is_object() && j.contains(k) && j[k].is_array() ? j[k] : json::array(); }
std::string tomlText(const std::string& s) { return json(s).dump(); }      // JSON and TOML basic strings escape alike
std::string lower(std::string s) { std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); }); return s; }
bool ends(const std::string& s, const char* e) { std::string x = e; return s.size() > x.size() && lower(s).compare(s.size() - x.size(), x.size(), x) == 0; }
bool packed(const fs::path& p) { auto n = utf8(p.filename()); return ends(n, ".zip") || ends(n, ".tar") || ends(n, ".tar.gz") || ends(n, ".tgz"); }
std::string buildName(const json& b, const fs::path& source) {
    auto n = lower(utf8(source.filename()));
    auto stem = text(b, "os") + "-" + text(b, "arch");
    return stem + (packed(source) ? ends(n, ".tar") ? ".tar" : ends(n, ".zip") ? ".zip" : ".tar.gz" : ".zip");
}
struct Scratch {
    fs::path path;
    explicit Scratch(fs::path p) : path(std::move(p)) { fs::create_directories(path); }
    ~Scratch() { std::error_code e; fs::remove_all(path, e); }
};
}

std::string slugOf(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        if (std::isalnum(c) && c < 128) out += (char)std::tolower(c);
        else if (!out.empty() && out.back() != '-') out += '-';
    }
    while (!out.empty() && out.back() == '-') out.pop_back();
    if (!out.empty() && !std::isalpha((unsigned char)out[0])) out = "app-" + out;   // identifiers start with a letter
    if (out.size() > 40) { out.resize(40); while (out.back() == '-') out.pop_back(); }
    return out;
}
std::vector<std::string> splitArguments(const std::string& line) {
    std::vector<std::string> out;
    std::string word; bool in = false, any = false;
    for (char c : line) {
        if (c == '"') { in = !in; any = true; }
        else if (c == ' ' && !in) { if (any) out.push_back(word); word.clear(); any = false; }
        else { word += c; any = true; }
    }
    need(!in, "A launch option has an unfinished quote");
    if (any) out.push_back(word);
    out.erase(std::remove(out.begin(), out.end(), ""), out.end());
    return out;
}
std::string nextVersion(const std::string& v) {
    auto core = v.substr(0, v.find('-'));
    auto dot = core.rfind('.');
    if (dot == std::string::npos || core.size() - dot > 10) return v;
    try { return core.substr(0, dot + 1) + std::to_string(std::stoll(core.substr(dot + 1)) + 1); } catch (const std::exception&) { return v; }
}

std::string projectManifest(const json& p) {
    need(p.is_object(), "The project settings are not valid");
    auto name = text(p, "name"), version = text(p, "version"), kind = text(p, "kind"), publisher = slugOf(text(p, "publisher"));
    need(!name.empty(), "Give the package a name");
    need(!publisher.empty(), "Enter who is publishing it");
    need(kind == "portable" || kind == "archive", "Choose whether this is a program or files");
    auto id = text(p, "id");
    if (id.empty()) { auto slug = slugOf(name); need(!slug.empty(), "Use at least one letter or number in the name"); id = publisher + "." + slug; }
    auto branch = text(p, "branch"); if (branch.empty()) branch = "stable";
    auto license = text(p, "license"); if (license.empty()) license = "All rights reserved";
    auto notes = text(p, "notes"); if (notes.empty()) notes = "Version " + version;
    auto builds = list(p, "builds");
    need(!builds.empty(), "Choose the files to publish");
    std::string t = "schema = 1\n[package]\nid = " + tomlText(id) + "\nname = " + tomlText(name) + "\nversion = " + tomlText(version) +
        "\npublisher = " + tomlText(publisher) + "\nlicense = " + tomlText(license) + "\nminimum_client = \"0.1.0\"\n[release]\nbranch = " + tomlText(branch) +
        "\nnotes = " + tomlText(notes) + "\nvisibility = \"public\"\nsources = [\"peers\"]\nallow_redistribution = true\n[install]\nkind = " + tomlText(kind) + "\n";
    if (auto f = text(p, "folder"); !f.empty()) {
        need(packages::folderName(f), "The install folder name can't contain \\ / : * ? \" < > | or end with a dot");
        t += "folder = " + tomlText(f) + "\n";
    }
    std::string wants;
    if (kind == "portable") for (auto& x : list(p, "shortcuts")) if (x == "desktop" || x == "applications") wants += (wants.empty() ? "" : ", ") + tomlText(x.get<std::string>());
    if (!wants.empty()) t += "shortcuts = [" + wants + "]\n";
    for (auto& b : builds) {
        auto os = text(b, "os"), source = text(b, "source"), entry = text(b, "entry");
        need(!source.empty(), "Choose the files to publish");
        t += "[[artifact]]\nos = " + tomlText(os) + "\narch = " + tomlText(text(b, "arch")) + "\n";
        if (os == "linux") t += "libc = \"glibc\"\nmin_libc = \"2.17\"\n";
        t += "file = " + tomlText("dist/" + buildName(b, fs::u8path(source))) + "\n";
        if (kind == "portable") { need(!entry.empty(), "Choose which program to run"); t += "entry = " + tomlText(entry) + "\n"; }
    }
    auto summary = text(p, "summary"); if (summary.empty()) summary = name;
    if (summary.size() > 180) { summary.resize(177); while (!summary.empty() && ((unsigned char)summary.back() & 0xC0) == 0x80) summary.pop_back(); if (!summary.empty() && (unsigned char)summary.back() >= 0xC0) summary.pop_back(); summary += "..."; }
    t += "[page]\nsummary = " + tomlText(summary) + "\n";
    for (auto* k : {"about", "accent", "documentation", "support"}) if (auto v = text(p, k); !v.empty()) t += std::string(k) + " = " + tomlText(v) + "\n";
    std::string lines;
    for (auto& h : list(p, "highlights")) if (h.is_string() && !trimmed(h).empty()) lines += (lines.empty() ? "" : ", ") + tomlText(trimmed(h));
    if (!lines.empty()) t += "highlights = [" + lines + "]\n";
    if (kind == "portable") {
        auto profiles = list(p, "profiles");
        if (profiles.empty()) profiles.push_back({{"label", "Standard"}, {"args", ""}});
        std::set<std::string> ids; std::string rows, first;
        for (auto& pr : profiles) {
            auto label = text(pr, "label"); need(!label.empty(), "Name every launch option");
            auto base = slugOf(label), pid = base.empty() ? "option" : base;
            for (int n = 2; !ids.insert(pid).second; ++n) pid = (base.empty() ? "option" : base) + "-" + std::to_string(n);
            if (first.empty()) first = pid;
            rows += "[[launch.profile]]\nid = " + tomlText(pid) + "\nlabel = " + tomlText(label) + "\nargs = [";
            bool comma = false;
            for (auto& a : splitArguments(text(pr, "args"))) { rows += (comma ? ", " : "") + tomlText(a); comma = true; }
            rows += "]\n";
        }
        t += "[launch]\nkind = \"application\"\ntarget = \"installed-entry\"\ndefault_profile = " + tomlText(first) + "\n" + rows;
    }
    auto problems = validateProject(t);
    if (!problems.empty()) {
        auto& m = problems.front().message;
        if (m.find("package.version") != m.npos) refuse("The version needs three numbers, like 1.0.0");
        if (m.find("page.documentation") != m.npos || m.find("page.support") != m.npos) refuse("Links must start with https://");
        if (m.find("page.highlights") != m.npos) refuse("Use at most 6 highlights of up to 80 characters each, with no repeats");
        if (problems.front().code == "DUPLICATE_TARGET") refuse("Two builds are for the same system. Change one or remove it");
        refuse(m + ". " + problems.front().action);
    }
    return t;
}

std::vector<std::string> programsIn(const fs::path& folder, const std::string& os, size_t limit) {
    std::vector<std::string> out;
    std::error_code ec;
    size_t seen = 0;
    for (auto it = fs::recursive_directory_iterator(folder, ec); !ec && it != fs::recursive_directory_iterator() && ++seen < 100000; it.increment(ec)) {
        std::error_code fe;
        if (!it->is_regular_file(fe)) continue;
        auto ext = lower(utf8(it->path().extension()));
        bool runs = os == "windows" ? ext == ".exe" : ext.empty() || ext == ".sh" || ext == ".x86_64" || ext == ".appimage" || (it->path().parent_path().filename() == "MacOS");
        if (runs) out.push_back(utf8(it->path().lexically_relative(folder)));
    }
    auto weight = [](const std::string& s) {                    // installers, crash reporters and helpers are rarely the program
        auto n = lower(s); int w = (int)std::count(s.begin(), s.end(), '/');
        for (auto* helper : {"unins", "setup", "install", "crash", "redist", "helper", "update", "report"}) if (n.find(helper) != n.npos) w += 100;
        return w;
    };
    std::sort(out.begin(), out.end(), [&](auto& a, auto& b) { auto x = weight(a), y = weight(b); return x != y ? x < y : a < b; });
    if (out.size() > limit) out.resize(limit);
    return out;
}

namespace {
// Video, archives and most game data don't get smaller. Trying anyway only costs time, so a few samples decide.
bool worthPacking(const fs::path& file, uint64_t size) {
    constexpr size_t Sample = 128 * 1024;
    if (size < 8 * Sample) return true;
    std::ifstream f(file, std::ios::binary);
    std::vector<unsigned char> in(Sample), out(compressBound(Sample));
    uint64_t packed = 0, read = 0;
    for (int k = 0; k < 8 && f; ++k) {
        f.seekg((std::streamoff)((size - Sample) / 7 * k));
        f.read((char*)in.data(), Sample);
        uLongf n = (uLongf)out.size();
        if (f.gcount() != (std::streamsize)Sample || compress2(out.data(), &n, in.data(), Sample, 1) != Z_OK) return true;
        packed += n; read += Sample;
    }
    return !read || packed < read / 100 * 97;
}
}

void packZip(const fs::path& source, const fs::path& zip, uint64_t big) {
    struct Item { fs::path file; std::string name; uint64_t size; };
    std::vector<Item> items;
    uint64_t total = 0;
    auto add = [&](const fs::path& f, const fs::path& name) { items.push_back({f, utf8(name), (uint64_t)fs::file_size(f)}); total += items.back().size; };
    need(fs::exists(source), "Cannot find " + utf8(source));
    if (fs::is_directory(source)) {
        for (auto& e : fs::recursive_directory_iterator(source)) {
            need(!e.is_symlink(), "Links can't be published: " + utf8(e.path()));
            if (e.is_directory()) continue;
            need(e.is_regular_file(), "This can't be published: " + utf8(e.path()));
            add(e.path(), e.path().lexically_relative(source));
        }
    } else add(source, source.filename());
    need(!items.empty(), "That folder is empty");
    std::sort(items.begin(), items.end(), [](auto& a, auto& b) { return a.name < b.name; });

    std::ofstream out(zip, std::ios::binary | std::ios::trunc);
    need((bool)out, "Cannot write the package file");
    const std::string full = "Cannot write the package file. Is the disk full?";
    constexpr uint32_t Elsewhere = 0xFFFFFFFFu;                              // zip64: the real value is in an extra field
    std::string directory;
    auto u16 = [](std::string& s, uint32_t v) { s += (char)(v & 255); s += (char)(v >> 8 & 255); };
    auto u32 = [&](std::string& s, uint32_t v) { u16(s, v & 0xffff); u16(s, v >> 16); };
    auto u64 = [&](std::string& s, uint64_t v) { u32(s, (uint32_t)v); u32(s, (uint32_t)(v >> 32)); };
    std::vector<unsigned char> in(1 << 20), buf(1 << 20);
    for (auto& it : items) {
        need(it.name.size() <= 512, "This path is too long to publish: " + it.name);
        auto offset = (uint64_t)out.tellp();
        bool wide = it.size >= big, squeeze = worthPacking(it.file, it.size);
        auto fields = [&](std::string& s, uint32_t crc, uint64_t csize, uint64_t size, uint32_t extra, bool far) {
            u16(s, wide || far ? 45 : 20); u16(s, 0x800); u16(s, squeeze ? 8 : 0); u16(s, 0); u16(s, 0x21);   // UTF-8 names, a fixed date: same files, same package
            u32(s, crc); u32(s, wide ? Elsewhere : (uint32_t)csize); u32(s, wide ? Elsewhere : (uint32_t)size); u16(s, (uint32_t)it.name.size()); u16(s, extra);
        };
        std::string head("PK\x03\x04", 4); fields(head, 0, 0, 0, wide ? 20 : 0, false); head += it.name;
        if (wide) { u16(head, 1); u16(head, 16); u64(head, 0); u64(head, 0); }
        out.write(head.data(), (std::streamsize)head.size());
        std::ifstream f(it.file, std::ios::binary);
        need((bool)f, "Cannot read " + utf8(it.file));
        z_stream z{};
        need(deflateInit2(&z, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK, "Cannot start compression");
        struct End { z_stream& z; ~End() { deflateEnd(&z); } } end{z};
        uint32_t crc = (uint32_t)crc32(0, nullptr, 0);
        uint64_t size = 0, csize = 0;
        for (bool last = false; !last;) {
            f.read((char*)in.data(), (std::streamsize)in.size());
            auto got = (uInt)f.gcount(); last = f.eof();
            need(last || (bool)f, "Cannot read " + utf8(it.file));
            crc = (uint32_t)crc32(crc, in.data(), got); size += got;
            need(size <= it.size, "A file changed while it was being packed: " + utf8(it.file));
            if (!squeeze) { out.write((char*)in.data(), got); csize += got; }
            else {
                z.next_in = in.data(); z.avail_in = got;
                do {
                    z.next_out = buf.data(); z.avail_out = (uInt)buf.size();
                    deflate(&z, last ? Z_FINISH : Z_NO_FLUSH);
                    auto n = buf.size() - z.avail_out; csize += n;
                    out.write((char*)buf.data(), (std::streamsize)n);
                } while (z.avail_out == 0);
            }
            need((bool)out, full);
        }
        need(size == it.size, "A file changed while it was being packed: " + utf8(it.file));
        auto after = out.tellp();
        std::string patch; u32(patch, crc);
        if (!wide) { u32(patch, (uint32_t)csize); u32(patch, (uint32_t)size); }
        out.seekp((std::streamoff)offset + 14); out.write(patch.data(), (std::streamsize)patch.size());
        if (wide) { std::string sizes; u64(sizes, size); u64(sizes, csize); out.seekp((std::streamoff)(offset + 30 + it.name.size() + 4)); out.write(sizes.data(), 16); }
        out.seekp(after);
        bool far = offset >= big;
        std::string extra; if (wide) { u64(extra, size); u64(extra, csize); } if (far) u64(extra, offset);
        if (!extra.empty()) { std::string h; u16(h, 1); u16(h, (uint32_t)extra.size()); extra = h + extra; }
        directory += std::string("PK\x01\x02", 4); u16(directory, 45); fields(directory, crc, csize, size, (uint32_t)extra.size(), far);
        u16(directory, 0); u16(directory, 0); u16(directory, 0); u32(directory, 0); u32(directory, far ? Elsewhere : (uint32_t)offset); directory += it.name + extra;
    }
    auto at = (uint64_t)out.tellp();
    std::string tail;
    bool wide = items.size() >= 0xFFFF || directory.size() >= big || at >= big;
    if (wide) {
        tail = std::string("PK\x06\x06", 4); u64(tail, 44); u16(tail, 45); u16(tail, 45); u32(tail, 0); u32(tail, 0);
        u64(tail, items.size()); u64(tail, items.size()); u64(tail, directory.size()); u64(tail, at);
        tail += std::string("PK\x06\x07", 4); u32(tail, 0); u64(tail, at + directory.size()); u32(tail, 1);
    }
    tail += std::string("PK\x05\x06", 4);
    auto count = wide ? 0xFFFFu : (uint32_t)items.size();
    u16(tail, 0); u16(tail, 0); u16(tail, count); u16(tail, count);
    u32(tail, wide ? Elsewhere : (uint32_t)directory.size()); u32(tail, wide ? Elsewhere : (uint32_t)at); u16(tail, 0);
    out << directory << tail;
    out.flush();
    need((bool)out, full);
}

Published publishProject(const json& spec, const fs::path& home, int64_t now) {
    auto manifest = projectManifest(spec);
    auto repo = home / "repository", keys = home / "keys";
    unsigned char r[6]; randombytes_buf(r, sizeof r);
    Scratch scratch(home / ("work-" + tuf::toHex(r, sizeof r)));
    auto dist = scratch.path / "dist";
    fs::create_directories(dist);
    for (auto& b : list(spec, "builds")) {
        auto source = fs::absolute(fs::u8path(text(b, "source")));
        need(fs::exists(source), "Cannot find " + utf8(source));
        release::requireOutside(keys, source);                   // never pack the signing keys
        auto file = dist / buildName(b, source);
        release::reportLog("Packing " + utf8(source.filename()) + " for " + text(b, "os") + " " + text(b, "arch"));
        if (packed(source) && fs::is_regular_file(source)) fs::copy_file(source, file);
        else packZip(source, file);
    }
    release::reportLog("Checking the package");
    auto lock = buildRelease(manifest, dist);
    auto doc = json::parse(lock);
    need(lock.size() < MaxLock, "This has too many files for one package. Put them in fewer, larger files and try again");
    auto host = release::detectHost();
    for (auto& a : doc["artifacts"])
        if (a["os"] == host.os && (a["arch"] == host.arch || a["arch"] == "universal")) {
            uint64_t unpacked = 0; for (auto& f : a["inventory"]) unpacked += f["size"].get<uint64_t>();
            if (unpacked > (4ull << 30)) { release::reportLog("Skipped the test install of this large package. Its contents were read and checked"); break; }
            release::reportLog("Test installing it");
            auto test = testRelease(lock, dist, host, fs::temp_directory_path() / ("cr-" + tuf::toHex(r, 4)));   // short: Windows allows 260 characters
            need(test.ok, test.problems.empty() ? "The test install failed" : "The test install failed: " + test.problems.front().message);
            break;
        }

    if (!fs::exists(repo / "metadata")) {                        // the first time: this publisher's repository and keys
        need(!fs::exists(keys), "The signing keys exist but the repository is gone. Restore " + utf8(repo) + " from a backup");
        release::generateKeys(keys);
        release::Author::init(repo, release::loadKeys(keys), now, 180 * 24 * 3600);
    }
    release::Author author(repo, release::loadKeys(keys), now, 180 * 24 * 3600);
    std::string id = doc["package"]["id"], version = doc["package"]["version"], branch = doc["branch"];
    need(!author.get(releasePath(id, version, "lock.json")), "Version " + version + " is already published. Raise the version, for example to " + nextVersion(version));
    // Installed copies read at most 64 MB of signed listings per publisher.
    uint64_t listing = 0;
    for (auto& path : author.paths()) listing += path.size() + 200 + json(author.get(path)->custom).dump().size();
    for (auto& a : doc["artifacts"]) listing += 400 + json(json{{"chunks", a["chunks"]}, {"inventory", a["inventory"]}}.dump()).dump().size();
    need(listing < 60000000, "You have published too many files in total for one publisher. Put files in fewer, larger archives");
    auto revision = branchRevision(author, id, branch);
    release::reportLog("Signing version " + version);
    auto done = publish(author, lock, dist, revision, true);
    return {version, branch, done.branchRevision, repo, repo / "metadata" / "1.root.json"};
}
}
