// PR 08 tests: manifests, hostile archives, installs, updates beside a running process, repair, uninstall, moves.
#include "archive.hpp"
#include "codec.hpp"
#include "library.hpp"
#include "manifest.hpp"
#include "package_store.hpp"
#include <cstring>
#include <fstream>
#include <iostream>
#include <atomic>
#include <set>
#include <sodium.h>
#include <thread>
#include <zlib.h>
#ifdef _WIN32
#include <windows.h>
#endif
using namespace crane::packages;
using namespace std::chrono_literals;
using crane::tuf::Err;
namespace fs = std::filesystem;

static int checks = 0;
#define CHECK(cond) do { ++checks; if (!(cond)) throw std::runtime_error(std::string(__FILE__ ":") + std::to_string(__LINE__) + ": " #cond); } while (0)
#define EXPECT(code, expr) do { ++checks; std::optional<Err> got; try { (void)(expr); } catch (const crane::tuf::Error& e) { got = e.code; } \
    if (got != std::optional<Err>(code)) throw std::runtime_error(std::string(__FILE__ ":") + std::to_string(__LINE__) + ": expected " + crane::tuf::name(code) + ": " #expr); } while (0)

static fs::path base, exePath;
static int counter = 0;
static std::string slurp(const fs::path& p) { std::ifstream in(p, std::ios::binary); return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()); }
static void put(const fs::path& p, const std::string& s) { fs::create_directories(p.parent_path()); std::ofstream(p, std::ios::binary) << s; }
static std::string sha(const std::string& s) { return crane::tuf::sha256Hex(s); }

// ---- archive writers ----------------------------------------------------------------
struct Item { std::string name; std::string data; bool deflate = false; bool dir = false; uint32_t unixMode = 0; bool encrypted = false; uint32_t lieSize = 0; };
static void w16(std::string& s, uint16_t v) { s += (char)(v & 255); s += (char)(v >> 8); }
static void w32(std::string& s, uint32_t v) { for (int i = 0; i < 4; ++i) s += (char)((v >> (8 * i)) & 255); }
static fs::path makeZip(const std::vector<Item>& items) {
    std::string out, cd;
    for (auto& it : items) {
        std::string payload = it.data;
        uint16_t method = 0;
        if (it.deflate && !it.data.empty()) {
            z_stream z{};
            deflateInit2(&z, 6, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
            payload.assign(deflateBound(&z, (uLong)it.data.size()), '\0');
            z.next_in = (Bytef*)it.data.data(); z.avail_in = (uInt)it.data.size();
            z.next_out = (Bytef*)payload.data(); z.avail_out = (uInt)payload.size();
            deflate(&z, Z_FINISH);
            payload.resize(z.total_out);
            deflateEnd(&z);
            method = 8;
        }
        uint32_t crc = (uint32_t)crc32(crc32(0, nullptr, 0), (const Bytef*)it.data.data(), (uInt)it.data.size());
        uint32_t usize = it.lieSize ? it.lieSize : (uint32_t)it.data.size();
        uint32_t offset = (uint32_t)out.size();
        uint16_t flags = it.encrypted ? 1 : 0;
        out += std::string("PK\x03\x04", 4); w16(out, 20); w16(out, flags); w16(out, method); w16(out, 0); w16(out, 0x21);
        w32(out, crc); w32(out, (uint32_t)payload.size()); w32(out, usize); w16(out, (uint16_t)it.name.size()); w16(out, 0);
        out += it.name; out += payload;
        cd += std::string("PK\x01\x02", 4); w16(cd, 0x0314); w16(cd, 20); w16(cd, flags); w16(cd, method); w16(cd, 0); w16(cd, 0x21);
        w32(cd, crc); w32(cd, (uint32_t)payload.size()); w32(cd, usize); w16(cd, (uint16_t)it.name.size()); w16(cd, 0); w16(cd, 0);
        w16(cd, 0); w16(cd, 0); w32(cd, it.unixMode << 16); w32(cd, offset);
        cd += it.name;
    }
    uint32_t cdOffset = (uint32_t)out.size();
    out += cd;
    out += std::string("PK\x05\x06", 4); w16(out, 0); w16(out, 0); w16(out, (uint16_t)items.size()); w16(out, (uint16_t)items.size());
    w32(out, (uint32_t)cd.size()); w32(out, cdOffset); w16(out, 0);
    auto p = base / ("a" + std::to_string(++counter) + ".zip");
    put(p, out);
    return p;
}
struct TarItem { std::string name; std::string data; char type = '0'; };
static fs::path makeTar(const std::vector<TarItem>& items, bool gz) {
    std::string out;
    for (auto& it : items) {
        std::string h(512, '\0');
        std::memcpy(h.data(), it.name.data(), std::min<size_t>(it.name.size(), 100));
        std::snprintf(h.data() + 100, 8, "%07o", 0644);
        std::snprintf(h.data() + 124, 12, "%011o", (unsigned)it.data.size());
        std::memset(h.data() + 148, ' ', 8);
        h[156] = it.type;
        std::memcpy(h.data() + 257, "ustar", 5); h[262] = '\0'; h[263] = '0'; h[264] = '0';
        unsigned sum = 0; for (unsigned char c : h) sum += c;
        std::snprintf(h.data() + 148, 8, "%06o", sum); h[154] = '\0'; h[155] = ' ';
        out += h; out += it.data; out += std::string((512 - it.data.size() % 512) % 512, '\0');
    }
    out += std::string(1024, '\0');
    auto p = base / ("t" + std::to_string(++counter) + (gz ? ".tar.gz" : ".tar"));
    if (gz) { gzFile f = gzopen(p.string().c_str(), "wb"); gzwrite(f, out.data(), (unsigned)out.size()); gzclose(f); }
    else put(p, out);
    return p;
}

// ---- helpers ---------------------------------------------------------------------------
static Package atlas() {
    std::ifstream in("docs/distribution/atlas.toml", std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(!text.empty());
    auto doc = parseToml(text);
    validate(doc);
    return read(doc);
}
struct Build { Payload payload; std::string exeBytes; };
static Build build(const std::string& version, bool realExe = true) {
    std::vector<Item> items = {{"Atlas.exe", realExe ? slurp(exePath) + std::string("\0", 1) + version : "stub " + version, true}, {"assets/readme.txt", "readme " + version, true}, {"assets/", "", false, true}};
    Build b;
    auto zip = makeZip(items);
    b.payload.file = zip; b.payload.fileName = "Atlas-Windows-x64.zip"; b.payload.digest = sha(slurp(zip)); b.payload.entry = "Atlas.exe";
    for (auto& i : items) if (!i.dir) b.payload.inventory.push_back({i.name, i.data.size(), sha(i.data)});
    b.exeBytes = items[0].data;
    return b;
}
static Package ver(Package p, const std::string& v) { p.version = v; return p; }
static PackageId id(const char* slot = "beta") { return {"studio", "studio.atlas", slot}; }
static fs::path freshRoot() { return base / ("root" + std::to_string(++counter)); }

#ifdef _WIN32
static long spawnServe(const fs::path& exe, const fs::path& profile, void** handle) {
    std::wstring cmd = L"\"" + exe.wstring() + L"\" --profile \"" + profile.wstring() + L"\" serve";
    STARTUPINFOW si{sizeof si}; PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) throw std::runtime_error("cannot start the application");
    CloseHandle(pi.hThread);
    *handle = pi.hProcess;
    return (long)pi.dwProcessId;
}
static void stopProcess(void* handle) { TerminateProcess((HANDLE)handle, 0); WaitForSingleObject((HANDLE)handle, 5000); CloseHandle((HANDLE)handle); }
#endif

struct Crash : std::exception {};

static void manifests() {
    std::ifstream in("docs/distribution/atlas.toml", std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto baseDoc = parseToml(text);
    validate(baseDoc);
    auto pkg = read(baseDoc);
    CHECK(pkg.id == "studio.atlas" && pkg.artifacts.size() == 5 && pkg.launchable && pkg.profiles.size() == 2 && pkg.preserve == std::vector<std::string>({"user-data"}));
    // the same mutation cases as docs/distribution/check-package.py
    auto at = [](Node& doc, const std::string& path) -> Node& {
        Node* n = &doc; size_t start = 0;
        for (;;) {
            auto dot = path.find('.', start);
            auto part = path.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
            if (std::all_of(part.begin(), part.end(), ::isdigit)) n = &n->items.at(std::stoul(part));
            else { auto* c = n->get(part); if (!c) { n->fields.emplace_back(part, Node{}); c = &n->fields.back().second; } n = c; }
            if (dot == std::string::npos) return *n;
            start = dot + 1;
        }
    };
    auto str = [](const std::string& s) { Node n; n.kind = Node::String; n.s = s; return n; };
    auto num = [](int64_t v) { Node n; n.kind = Node::Int; n.i = v; return n; };
    auto boolean = [](bool v) { Node n; n.kind = Node::Bool; n.b = v; return n; };
    struct Case { std::string path; Node value; std::string expect; };
    Node ext; ext.kind = Node::Table;
    { Node e; e.kind = Node::Table; e.fields.emplace_back("major", Node{Node::Int, {}, 1}); e.fields.emplace_back("required", boolean(true)); ext.fields.emplace_back("org.test", e); }
    Node extOptional = ext; extOptional.get("org.test")->get("major")->i = 7; extOptional.get("org.test")->get("required")->b = false;
    std::vector<Case> cases = {
        {"schema", num(2), "SCHEMA"}, {"release.allow_redistribution", boolean(false), "SCHEMA"}, {"artifact.0.arch", str("universal"), "ARCH"},
        {"artifact.1.arch", str("x64"), "DUPLICATE_TARGET"}, {"artifact.2.file", str("dist/../other"), "SCHEMA"}, {"page.documentation", str("file:///bad"), "SCHEMA"},
        {"launch.default_profile", str("missing"), "DEFAULT_PROFILE"}, {"launch.profile.1.id", str("standard"), "DUPLICATE_PROFILE"}, {"install.kind", str("content"), "SCHEMA"},
        {"package.new_key", boolean(true), "SCHEMA"}, {"artifact.0.libc", str("glibc"), "LIBC"}, {"launch.profile.0.args", str("shell"), "SCHEMA"},
        {"extensions", ext, "UNSUPPORTED_EXTENSION"}, {"extensions", extOptional, "OK"}, {"page.accent", str("apricot"), "OK"}};
    for (auto& c : cases) {
        auto doc = baseDoc;
        at(doc, c.path) = c.value;
        std::string got = "OK";
        try { validate(doc); } catch (const Invalid& e) { got = e.code; }
        if (got != c.expect) throw std::runtime_error("manifest case " + c.path + ": got " + got + ", wanted " + c.expect);
        ++checks;
    }
    // malformed documents
    for (const char* badText : {"a = 1\na = 2\n", "[t]\n[t]\n", "k = {x = 1}\n", "k = \"open\n", "k = 1.5\n", "k = \"\"\"multi\"\"\"\n", "[[a]]\nx = 1\n[a]\ny = 2\n", "= 1\n", "k = nope\n"}) {
        bool refused = false;
        try { parseToml(badText); } catch (const Invalid&) { refused = true; }
        CHECK(refused);
    }
    bool tooBig = false;
    try { parseToml(std::string(MaxManifestBytes + 1, '#')); } catch (const Invalid&) { tooBig = true; }
    CHECK(tooBig);
    std::cout << "Manifest parsing and the 15 checker cases OK\n";
}

static void archives() {
    auto dest = [&] { return base / ("x" + std::to_string(++counter)); };
    // a good zip (stored and deflated) and a good tar.gz extract with correct hashes
    {
        auto z = makeZip({{"a/one.txt", "hello", false}, {"a/two.txt", std::string(5000, 'z'), true}, {"a/", "", false, true}});
        auto d = dest();
        auto entries = extract(z, Format::Zip, d);
        CHECK(slurp(d / "a" / "two.txt") == std::string(5000, 'z') && entries.size() == 3);
        for (auto& e : entries) if (e.path == "a/one.txt") CHECK(e.sha256 == sha("hello"));
        auto t = makeTar({{"dir/", "", '5'}, {"dir/f.txt", "tarred"}}, true);
        auto d2 = dest();
        extract(t, Format::TarGz, d2);
        CHECK(slurp(d2 / "dir" / "f.txt") == "tarred");
        auto d3 = dest();
        extract(makeTar({{"p.txt", "plain"}}, false), Format::Tar, d3);
        CHECK(slurp(d3 / "p.txt") == "plain");
    }
    // hostile archives are all refused, and the refusal comes before anything escapes the destination
    struct Hostile { const char* what; fs::path file; Format fmt; Err code; };
    std::vector<Hostile> hostile = {
        {"parent traversal", makeZip({{"../evil.txt", "x"}}), Format::Zip, Err::Malformed},
        {"nested traversal", makeZip({{"a/../../evil.txt", "x"}}), Format::Zip, Err::Malformed},
        {"absolute path", makeZip({{"/etc/evil", "x"}}), Format::Zip, Err::Malformed},
        {"drive path", makeZip({{"C:/evil.txt", "x"}}), Format::Zip, Err::Malformed},
        {"backslash", makeZip({{"a\\b.txt", "x"}}), Format::Zip, Err::Malformed},
        {"device name", makeZip({{"con.txt", "x"}}), Format::Zip, Err::Malformed},
        {"duplicate by case", makeZip({{"A.txt", "1"}, {"a.txt", "2"}}), Format::Zip, Err::Malformed},
        {"symlink entry", makeZip({{"link", "target", false, false, 0120777}}), Format::Zip, Err::Malformed},
        {"encrypted entry", makeZip({{"secret", "x", false, false, 0, true}}), Format::Zip, Err::Unsupported},
        {"declared size lie", makeZip({{"big", std::string(100000, 'q'), true, false, 0, false, 10}}), Format::Zip, Err::Malformed},
        {"tar symlink", makeTar({{"l", "", '2'}}, false), Format::Tar, Err::Malformed},
        {"tar hardlink", makeTar({{"l", "", '1'}}, true), Format::TarGz, Err::Malformed},
        {"tar device", makeTar({{"d", "", '3'}}, false), Format::Tar, Err::Malformed},
        {"tar traversal", makeTar({{"../up.txt", "x"}}, true), Format::TarGz, Err::Malformed},
        {"tar pax header", makeTar({{"x", "", 'x'}}, false), Format::Tar, Err::Unsupported},
    };
    for (auto& h : hostile) {
        auto d = dest();
        std::optional<Err> got;
        try { extract(h.file, h.fmt, d); } catch (const crane::tuf::Error& e) { got = e.code; }
        if (got != std::optional<Err>(h.code)) throw std::runtime_error(std::string("hostile archive not refused correctly: ") + h.what);
        ++checks;
        CHECK(!fs::exists(base / "evil.txt") && !fs::exists(d.parent_path() / "evil.txt") && !fs::exists(d.parent_path().parent_path() / "evil.txt"));
    }
    // corrupt data, budgets and truncation
    {
        auto z = makeZip({{"f", "payload", false}});
        auto bytes = slurp(z); bytes[bytes.find("payload")] ^= 1; put(z, bytes);
        EXPECT(Err::Malformed, extract(z, Format::Zip, dest()));                       // checksum mismatch
        ExtractLimits tiny; tiny.maxTotalBytes = 100;
        EXPECT(Err::Budget, extract(makeZip({{"big", std::string(1000, 'a'), true}}), Format::Zip, dest(), tiny));
        ExtractLimits few; few.maxEntries = 2;
        EXPECT(Err::Budget, extract(makeZip({{"a", "1"}, {"b", "2"}, {"c", "3"}}), Format::Zip, dest(), few));
        auto t = makeTar({{"f.txt", std::string(5000, 'x')}}, false);
        auto tb = slurp(t); tb.resize(700); put(t, tb);
        EXPECT(Err::Malformed, extract(t, Format::Tar, dest()));                       // truncated
        auto d = dest(); fs::create_directories(d); put(d / "occupied", "x");
        EXPECT(Err::Storage, extract(makeZip({{"n", "1"}}), Format::Zip, d));           // never extracts into a folder with content
        EXPECT(Err::Unsupported, extract(z, Format::Single, dest()));
    }
    std::cout << "Hostile and corrupt archives refused, good ones extract OK\n";
}

static void installs() {
    auto pkg = atlas();
    // install, verify, and the entry actually runs
    PackageStore store(freshRoot());
    auto v1 = build("2.4.0");
    CHECK(store.install(id(), pkg, v1.payload) == Activation::Active);
    auto r = store.receipt(id());
    CHECK(r && r->version == "2.4.0" && r->files.size() == 2 && r->digest == v1.payload.digest);
    store.verify(id());
    auto entry = store.entryPath(id());
    CHECK(slurp(entry) == v1.exeBytes && fs::exists(store.dataDir(id())));
    CHECK(std::system(("\"" + entry.string() + "\" --help > nul 2>&1").c_str()) == 0);
    // independently tracked slots never share files
    CHECK(store.install(id("stable"), pkg, v1.payload) == Activation::Active);
    CHECK(store.installed().size() == 2 && store.versionDir(id(), "2.4.0") != store.versionDir(id("stable"), "2.4.0"));
    // an install is identical or refused. A reinstall of the same bytes is fine
    CHECK(store.install(id(), pkg, v1.payload) == Activation::Active);
    // undeclared output, changed bytes and missing entries are refused
    {
        auto extra = build("2.4.1", false);
        extra.payload.inventory.pop_back();                                            // the archive holds a file the signed list does not name
        EXPECT(Err::Malformed, store.install(id("t1"), pkg, extra.payload));
        auto changed = build("2.4.2", false);
        changed.payload.inventory[0].sha256 = sha("different");
        EXPECT(Err::Malformed, store.install(id("t2"), pkg, changed.payload));
        auto noEntry = build("2.4.3", false);
        noEntry.payload.entry = "Missing.exe";
        EXPECT(Err::Malformed, store.install(id("t3"), pkg, noEntry.payload));
        auto unsigned_ = build("2.4.4", false);
        unsigned_.payload.inventory.clear();
        EXPECT(Err::Malformed, store.install(id("t4"), pkg, unsigned_.payload));
        for (auto* s : {"t1", "t2", "t3", "t4"}) CHECK(!store.receipt(id(s)));          // nothing half-installed
        // a package trying to place a file into another application's folder
        auto z = makeZip({{"Atlas.exe", "x"}, {"../../other/studio.other/beta/versions/1/evil.dll", "x"}});
        Payload evil; evil.file = z; evil.fileName = "x.zip"; evil.digest = sha(slurp(z)); evil.entry = "Atlas.exe";
        evil.inventory = {{"Atlas.exe", 1, sha("x")}};
        EXPECT(Err::Malformed, store.install(id("t5"), pkg, evil));
        // preserved data may not shadow a program file
        auto p2 = pkg; p2.preserve = {"assets"};
        EXPECT(Err::Malformed, store.install(id("t6"), p2, build("2.4.5", false).payload));
        // not enough room
        PackageStore::reserveMargin = ~0ull / 2;
        EXPECT(Err::Budget, store.install(id("t7"), pkg, build("2.4.6", false).payload));
        PackageStore::reserveMargin = 1 << 20;
        // kinds this release does not install
        auto declarative = pkg; declarative.kind = "declarative";
        EXPECT(Err::Unsupported, store.install(id("t8"), declarative, v1.payload));
    }
    std::cout << "Install, slots, refusals (undeclared, changed, escaping, no room) OK\n";

#ifdef _WIN32
    {   // update beside a running process, defer activation until it exits
        PackageStore s(freshRoot());
        auto old = build("1.0.0");
        s.install(id(), ver(pkg, "1.0.0"), old.payload);
        auto profile = base / "app-profile"; fs::create_directories(profile);
        void* handle = nullptr;
        auto pid = spawnServe(s.entryPath(id()), profile, &handle);
        auto lease = s.acquire(id(), pid);
        CHECK(s.liveLeases(id()) == 1);
        auto stale = s.acquire(id(), 999999);                                          // a dead process never blocks anything
        CHECK(s.liveLeases(id()) == 1);
        auto next = build("1.1.0");
        CHECK(s.install(id(), ver(pkg, "1.1.0"), next.payload) == Activation::Deferred);             // built beside the running copy
        CHECK(s.receipt(id())->version == "1.0.0" && s.pending(id())->version == "1.1.0");
        s.verify(id());                                                                // the running version is untouched
        CHECK(s.activatePending(id()) == Activation::Deferred);
        EXPECT(Err::Repository, s.uninstall(id()));                                    // not while it runs
        EXPECT(Err::Repository, s.repair(id(), ver(pkg, "1.0.0"), old.payload));
        stopProcess(handle);
        CHECK(s.activatePending(id()) == Activation::Active);
        CHECK(s.receipt(id())->version == "1.1.0" && !s.pending(id()) && fs::exists(s.versionDir(id(), "1.0.0")));   // kept for rollback
        lease.release(); stale.release();
        auto third = build("1.2.0");
        s.install(id(), ver(pkg, "1.2.0"), third.payload);
        CHECK(!fs::exists(s.versionDir(id(), "1.0.0")) && fs::exists(s.versionDir(id(), "1.1.0")));                 // older versions are pruned
        std::cout << "Update beside a running process, deferred activation OK\n";
    }
#endif
    {   // repair
        PackageStore s(freshRoot());
        auto v = build("3.0.0", false);
        s.install(id(), ver(pkg, "3.0.0"), v.payload);
        put(s.dataDir(id()) / "projects" / "map.atlas", "my work");
        put(s.versionDir(id(), "3.0.0") / "Atlas.exe", "tampered");
        EXPECT(Err::Repository, s.verify(id()));
        EXPECT(Err::Repository, s.entryPath(id()));                                    // a changed binary is never launched
        auto report = s.repair(id(), ver(pkg, "3.0.0"), v.payload);
        CHECK(report.restored == std::vector<std::string>({"Atlas.exe"}));
        s.verify(id());
        CHECK(slurp(s.entryPath(id())) == v.exeBytes && slurp(s.dataDir(id()) / "projects" / "map.atlas") == "my work");   // user data untouched
        // archive-style repair keeps what the user edited and restores what is missing
        put(s.versionDir(id(), "3.0.0") / "assets" / "readme.txt", "my notes");
        fs::remove(s.versionDir(id(), "3.0.0") / "Atlas.exe");
        auto gentle = s.repair(id(), ver(pkg, "3.0.0"), v.payload, false);
        CHECK(gentle.restored == std::vector<std::string>({"Atlas.exe"}) && gentle.keptModified == std::vector<std::string>({"assets/readme.txt"}));
        CHECK(slurp(s.versionDir(id(), "3.0.0") / "assets" / "readme.txt") == "my notes");
        // Settings and logs a program writes beside itself are its own business. Files that run are not.
        auto at = s.versionDir(id(), "3.0.0");
        put(at / "atlas.cfg", "volume=3"); put(at / "logs" / "today.log", "hello");
        CHECK(slurp(s.entryPath(id())) == v.exeBytes);
        auto own = s.inspect(id());
        CHECK(own.programs.empty() && own.changed == std::vector<std::string>({"assets/readme.txt"}) && own.added == std::vector<std::string>({"atlas.cfg", "logs/today.log"}));
        CHECK(s.repair(id(), ver(pkg, "3.0.0"), v.payload, false).restored.empty() && slurp(at / "atlas.cfg") == "volume=3");
        for (auto* bad : {"version.DLL", "Atlas.exe.manifest", "logs/run.bat"}) {
            put(at / bad, "planted");
            EXPECT(Err::Repository, s.entryPath(id()));
            auto fixed = s.repair(id(), ver(pkg, "3.0.0"), v.payload, false);
            CHECK(fixed.setAside == std::vector<std::string>({bad}) && !fs::exists(at / bad) && slurp(s.entryPath(id())) == v.exeBytes);
        }
        put(at / "Atlas.exe", "tampered");
        EXPECT(Err::Repository, s.entryPath(id()));
        CHECK(s.repair(id(), ver(pkg, "3.0.0"), v.payload, false).restored == std::vector<std::string>({"Atlas.exe"}));
        CHECK(slurp(s.entryPath(id())) == v.exeBytes && slurp(at / "atlas.cfg") == "volume=3" && slurp(at / "assets" / "readme.txt") == "my notes");
        s.repair(id(), ver(pkg, "3.0.0"), v.payload);                                  // everything: exactly as signed again
        s.verify(id());
        std::cout << "Repair OK\n";
    }
    {   // uninstall keeps user data unless asked
        PackageStore s(freshRoot());
        auto v = build("4.0.0", false);
        s.install(id(), ver(pkg, "4.0.0"), v.payload);
        put(s.dataDir(id()) / "keep.txt", "mine");
        s.uninstall(id());
        CHECK(!s.receipt(id()) && !fs::exists(s.versionDir(id(), "4.0.0")) && slurp(s.dataDir(id()) / "keep.txt") == "mine");
        s.install(id(), ver(pkg, "4.0.0"), v.payload);
        CHECK(slurp(s.dataDir(id()) / "keep.txt") == "mine");                          // a reinstall finds it again
        s.uninstall(id(), true);
        CHECK(!fs::exists(s.dataDir(id())));
        std::cout << "Uninstall keeps data OK\n";
    }
    {   // a crash at every step of an update leaves a complete, verified version
        for (auto [point, newVersion] : std::vector<std::pair<const char*, bool>>{{"extracted", false}, {"before-publish-dir", false}, {"after-publish-dir", false}, {"before-receipt", false}, {"after-receipt", true}}) {
            auto root = freshRoot();
            Package p = pkg;
            { PackageStore s(root); s.install(id(), ver(p, "5.0.0"), build("5.0.0", false).payload); }
            PackageStore::failpoint = [point](const char* x) { if (std::string(x) == point) throw Crash(); };
            { PackageStore s(root); try { s.install(id(), ver(p, "5.1.0"), build("5.1.0", false).payload); } catch (const Crash&) {} }
            PackageStore::failpoint = nullptr;
            PackageStore s(root);
            CHECK(s.receipt(id())->version == (newVersion ? "5.1.0" : "5.0.0"));
            s.verify(id());
            s.cleanCache();
            for (auto& e : fs::directory_iterator(root / "studio/studio.atlas/beta/versions")) CHECK(e.path().filename().string().rfind(".tmp-", 0) != 0);
            if (!newVersion) { s.install(id(), ver(p, "5.1.0"), build("5.1.0", false).payload); CHECK(s.receipt(id())->version == "5.1.0"); }
        }
        std::cout << "Crash at every step of an update recovers OK\n";
    }
    {   // verified move and import, a missing drive, a tampered source, and a scoped cache cleanup
        auto from = freshRoot(), to = freshRoot();
        PackageStore src(from);
        auto v = build("6.0.0", false);
        src.install(id(), ver(pkg, "6.0.0"), v.payload);
        src.install(id("stable"), ver(pkg, "6.0.0"), v.payload);
        put(src.dataDir(id()) / "data.txt", "carried along");
        put(from / "notes.txt", "not ours");
        { PackageStore blocker(freshRoot()); }
        auto filePath = base / "i-am-a-file"; put(filePath, "x");
        EXPECT(Err::Storage, PackageStore(filePath / "drive"));                          // the destination does not exist: refused, nothing moved
        put(src.versionDir(id("stable"), "6.0.0") / "Atlas.exe", "tampered at the source");
        PackageStore dst(to);
        auto report = dst.importFrom(from);
        CHECK(report.moved == std::vector<std::string>({id().key()}) && report.refused.size() == 1 && report.refused[0].find("stable") != std::string::npos);
        dst.verify(id());
        CHECK(slurp(dst.dataDir(id()) / "data.txt") == "carried along" && !dst.receipt(id("stable")));
        CHECK(src.receipt(id()).has_value());                                           // the source is never changed
        EXPECT(Err::Storage, dst.importFrom(base / "no-such-folder"));
        CHECK(dst.importFrom(from).moved.empty());                                      // already here
        // a copy cut short leaves nothing the store believes in
        auto to2 = freshRoot();
        PackageStore d2(to2);
        PackageStore::failpoint = [](const char* x) { if (std::string(x) == "import-copied") throw Crash(); };
        try { d2.importFrom(from); } catch (const Crash&) {}
        PackageStore::failpoint = nullptr;
        CHECK(d2.installed().empty());
        put(to2 / "studio/studio.atlas/.import-dead/file", "leftover");
        put(to2 / "unmanaged.txt", "keep me");
        auto cleaned = d2.cleanCache();
        CHECK(!fs::exists(to2 / "studio/studio.atlas/.import-dead") && slurp(to2 / "unmanaged.txt") == "keep me");
        CHECK(d2.importFrom(from).moved.size() == 1);
        // cleanup never follows a link out of the managed folder
        auto victim = base / "victim"; put(victim / "precious.txt", "do not delete");
        std::error_code linkErr;
        fs::create_directory_symlink(victim, dst.root() / "studio/studio.atlas/beta/versions/.tmp-link", linkErr);
        if (!linkErr) { auto c = dst.cleanCache(); CHECK(fs::exists(victim / "precious.txt") && !c.skipped.empty()); }
        else std::cout << "(symlink creation not permitted here: link check skipped)\n";
        std::cout << "Verified move/import, missing destination, scoped cleanup OK\n";
    }
}

static void launchFrom(const PackageStore& s, const PackageId& which) {   // the entry really runs, after full verification
    CHECK(std::system(("\"" + s.entryPath(which).string() + "\" --help > nul 2>&1").c_str()) == 0);
}

static void moveJournal() {
    auto pkg = atlas();
    {   // the destination drive disappears during the copy: DRIVE_OFFLINE, the source keeps working
        auto from = freshRoot(), to = freshRoot();
        PackageStore src(from);
        auto v = build("7.0.0");                                        // a real executable: the entry is actually launched
        src.install(id(), ver(pkg, "7.0.0"), v.payload);
        src.install(id("stable"), ver(pkg, "7.0.0"), v.payload);
        put(src.dataDir(id()) / "data.txt", "carried along");
        PackageStore dst(to);
        PackageStore::failpoint = [to](const char* x) {                 // pull the drive after the first app is staged
            if (std::string(x) == "move-app-copied") { std::error_code ig; fs::remove_all(to, ig); throw Crash(); }
        };
        try { dst.moveFrom(from); CHECK(false); } catch (const MoveError& e) { CHECK(e.code == MoveError::DriveOffline); }
        PackageStore::failpoint = nullptr;
        CHECK(!fs::exists(to / "studio/studio.atlas/beta/receipt.json"));   // nothing counts at the destination

        PackageStore src2(from);                                        // opening the store reports the missing drive
        CHECK(src2.moveIssues().size() == 1 && src2.moveIssues()[0].driveOffline);
        CHECK(src2.receipt(id()) && src2.receipt(id("stable")));        // the source is untouched
        src2.verify(id());
        CHECK(slurp(src2.versionDir(id(), "7.0.0") / "Atlas.exe") == v.exeBytes);
        launchFrom(src2, id());                                         // the application still launches from the source
        CHECK(fs::exists(from / ".move.json"));                         // the journal waits until the drive is back
        { PackageStore again(from); CHECK(again.moveIssues().size() == 1 && again.moveIssues()[0].driveOffline); CHECK(again.receipt(id())); }   // reconciliation repeats safely

        PackageStore dst2(to);                                          // the drive comes back, empty
        auto done = dst2.moveFrom(from);                                // the dead attempt is discarded, then the move completes
        CHECK(done.moved == std::vector<std::string>({id().key(), id("stable").key()}));
        CHECK(dst2.receipt(id()) && dst2.receipt(id("stable")));
        dst2.verify(id());
        CHECK(slurp(dst2.dataDir(id()) / "data.txt") == "carried along");
        launchFrom(dst2, id());
        { PackageStore src3(from); CHECK(src3.installed().empty() && src3.moveIssues().empty()); }   // exactly one location holds the application
        CHECK(slurp(from / "studio/studio.atlas/beta/data/data.txt") == "carried along");   // user data at the source is never deleted
        CHECK(!fs::exists(from / ".move.json"));
        std::cout << "A drive vanishing mid-move reports DRIVE_OFFLINE and the move completes when it returns OK\n";
    }
    {   // a crash between commit and cleanup: the destination is authoritative, the cleanup finishes at the next start
        auto from = freshRoot(), to = freshRoot();
        PackageStore src(from);
        auto v = build("8.0.0");                                        // a real executable: the entry is actually launched
        src.install(id(), ver(pkg, "8.0.0"), v.payload);
        PackageStore dst(to);
        PackageStore::failpoint = [](const char* x) { if (std::string(x) == "move-committed") throw Crash(); };
        try { dst.moveFrom(from); } catch (const Crash&) {}
        PackageStore::failpoint = nullptr;
        CHECK(dst.receipt(id()));
        dst.verify(id());                                               // the destination is authoritative right away
        CHECK(src.receipt(id()).has_value());                           // the originals are still at the source
        launchFrom(dst, id());
        { PackageStore src4(from); CHECK(src4.moveIssues().empty()); }  // the next start finishes the cleanup
        CHECK(!fs::exists(from / "studio/studio.atlas/beta/receipt.json") && !fs::exists(from / ".move.json"));
        dst.verify(id());
        std::cout << "A crash between commit and cleanup recovers at the next start OK\n";
    }
    {   // cleanup interrupted halfway: some originals deleted, some not, finished on the next start
        auto from = freshRoot(), to = freshRoot();
        PackageStore src(from);
        auto v = build("9.0.0", false);
        src.install(id(), ver(pkg, "9.0.0"), v.payload);
        src.install(id("stable"), ver(pkg, "9.0.0"), v.payload);
        PackageStore dst(to);
        PackageStore::failpoint = [](const char* x) { if (std::string(x) == "move-cleaned-one") throw Crash(); };
        try { dst.moveFrom(from); } catch (const Crash&) {}
        PackageStore::failpoint = nullptr;
        CHECK(!fs::exists(from / "studio/studio.atlas/beta/receipt.json") && fs::exists(from / "studio/studio.atlas/stable/receipt.json"));
        CHECK(dst.receipt(id()) && dst.receipt(id("stable")));
        dst.verify(id()); dst.verify(id("stable"));
        { PackageStore src5(from); CHECK(src5.moveIssues().empty()); }  // the next start deletes the rest
        CHECK(!fs::exists(from / "studio/studio.atlas/stable/receipt.json") && !fs::exists(from / ".move.json"));
        dst.verify(id()); dst.verify(id("stable"));
        std::cout << "Cleanup interrupted halfway finishes on the next start OK\n";
    }
    {   // a different volume presented at the destination path is refused and nothing is deleted
        auto from = freshRoot(), to = freshRoot();
        PackageStore src(from);
        auto v = build("10.0.0", false);
        src.install(id(), ver(pkg, "10.0.0"), v.payload);
        PackageStore dst(to);
        PackageStore::failpoint = [](const char* x) { if (std::string(x) == "move-committed") throw Crash(); };
        try { dst.moveFrom(from); } catch (const Crash&) {}
        PackageStore::failpoint = nullptr;
        auto journal = from / ".move.json";
        auto bytes = slurp(journal);
        std::string key = "\"to_volume\": \"";
        auto keyPos = bytes.find(key);
        CHECK(keyPos != std::string::npos);
        auto recorded = bytes.substr(keyPos + key.size(), bytes.find('"', keyPos + key.size()) - (keyPos + key.size()));
        CHECK(recorded.rfind("vsn:", 0) == 0);                          // the volume serial is in the journal
        put(journal, bytes.substr(0, keyPos + key.size()) + "vsn:deadbeef" + bytes.substr(keyPos + key.size() + recorded.size()));   // the drive was swapped
        { PackageStore src6(from); CHECK(src6.moveIssues().size() == 1 && src6.moveIssues()[0].driveOffline); }
        CHECK(fs::exists(from / "studio/studio.atlas/beta/receipt.json"));   // nothing was deleted
        CHECK(slurp(from / "studio/studio.atlas/beta/versions/10.0.0/Atlas.exe") == v.exeBytes);
        try { dst.moveFrom(from); CHECK(false); } catch (const MoveError& e) { CHECK(e.code == MoveError::DriveOffline); }   // a retry is refused too
        put(journal, bytes);                                            // the recorded volume returns
        { PackageStore src7(from); CHECK(src7.moveIssues().empty()); }
        CHECK(!fs::exists(from / "studio/studio.atlas/beta/receipt.json") && !fs::exists(journal));
        CHECK(dst.receipt(id()));
        dst.verify(id());
        std::cout << "A different volume at the destination path is refused, nothing deleted OK\n";
    }
    {   // reconciliation is safe to run repeatedly, explicitly and at every open
        auto from = freshRoot(), to = freshRoot();
        PackageStore src(from);
        auto v = build("11.0.0", false);
        src.install(id(), ver(pkg, "11.0.0"), v.payload);
        put(src.dataDir(id()) / "keep.txt", "mine");
        PackageStore dst(to);
        PackageStore::failpoint = [](const char* x) { if (std::string(x) == "move-committed") throw Crash(); };
        try { dst.moveFrom(from); } catch (const Crash&) {}
        PackageStore::failpoint = nullptr;
        PackageStore s(from);
        for (int i = 0; i < 3; ++i) s.reconcileMoves();
        CHECK(s.moveIssues().empty() && !fs::exists(from / ".move.json"));
        CHECK(!fs::exists(from / "studio/studio.atlas/beta/receipt.json"));
        CHECK(slurp(from / "studio/studio.atlas/beta/data/keep.txt") == "mine");   // the source keeps user data
        for (int i = 0; i < 2; ++i) { PackageStore r(from); CHECK(r.moveIssues().empty() && r.installed().empty()); }
        CHECK(dst.receipt(id()));
        dst.verify(id());
        CHECK(slurp(dst.dataDir(id()) / "keep.txt") == "mine");
        std::cout << "Repeated reconciliation is safe OK\n";
    }
}

#ifdef _WIN32
static void launchVersusUpdate() {
    auto pkg = atlas();
    pkg.launchable = true; pkg.defaultProfile = "serve"; pkg.shortcuts.clear();
    pkg.profiles = {{"serve", "Serve", {"--profile", (base / "serve-profile").generic_string(), "serve"}}};
    int sawOld = 0, sawNew = 0;
    for (int round = 0; round < 12; ++round) {
        PackageStore s(freshRoot());
        auto v1 = build("1.0.0"), v2 = build("2.0.0");
        s.install(id(), ver(pkg, "1.0.0"), v1.payload);
        Launcher launcher(s);
        launcher.acknowledge(id());
        std::atomic<bool> go{false};
        Running run; Activation result = Activation::Active;
        std::exception_ptr failure;
        std::thread launch([&, round] { while (!go) std::this_thread::yield(); std::this_thread::sleep_for(std::chrono::milliseconds((round % 2) * 900)); try { run = launcher.start({id(), "serve", Origin::Local}); } catch (...) { failure = std::current_exception(); } });
        std::thread update([&] { while (!go) std::this_thread::yield(); try { result = s.install(id(), ver(pkg, "2.0.0"), v2.payload); } catch (...) { failure = std::current_exception(); } });
        { auto hold = s.lockSlot(id()); go = true; std::this_thread::sleep_for(std::chrono::milliseconds(20)); }   // both queue behind the lock, then race for it
        launch.join(); update.join();
        if (failure) std::rethrow_exception(failure);
        std::string leaseVersion;
        for (auto& e : fs::directory_iterator(s.root() / "leases" / id().key())) { std::ifstream in(e.path()); long pid; in >> pid >> leaseVersion; }
        // exactly one complete generation: either the app started on the old one and the update waits, or the update committed first and the app started on the new one
        if (leaseVersion == "1.0.0") { ++sawOld; CHECK(result == Activation::Deferred && s.receipt(id())->version == "1.0.0" && s.pending(id()) && s.pending(id())->version == "2.0.0"); }
        else { ++sawNew; CHECK(leaseVersion == "2.0.0" && result == Activation::Active && s.receipt(id())->version == "2.0.0"); }
        CHECK(launcher.stop(id(), run.pid, 100ms, true));
    }
    std::cout << "A launch and an update commit never interleave (" << sawOld << " started old, " << sawNew << " started new) OK\n";
}
#endif

int main(int argc, char** argv) {
    if (argc < 2) { std::cerr << "usage: packages_tests <real executable>\n"; return 2; }
    if (sodium_init() < 0) return 1;
    try {
        exePath = fs::absolute(argv[1]);
        base = fs::canonical(fs::temp_directory_path()) / ("CranePkg-" + std::to_string(randombytes_random()));
        fs::create_directories(base);
        manifests();
        archives();
        installs();
        moveJournal();
#ifdef _WIN32
        launchVersusUpdate();
#endif
        std::error_code ec; fs::remove_all(base, ec);
        std::cout << checks << " checks passed\n";
    } catch (const std::exception& e) { std::cerr << "FAILED: " << e.what() << "\n"; return 1; }
    return 0;
}
