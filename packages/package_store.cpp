#include "package_store.hpp"
#include "json.hpp"
#include "codec.hpp"
#include "download.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <memory>
#include <mutex>
#include <set>
#include <sodium.h>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace crane::packages {
using json = nlohmann::json;
using tuf::Err;
using tuf::Error;

namespace {
[[noreturn]] void bad(const std::string& m) { throw Error(Err::Malformed, m); }
[[noreturn]] void storage(const std::string& m) { throw Error(Err::Storage, m); }
void hit(const char* p) { if (PackageStore::failpoint) PackageStore::failpoint(p); }

std::string randomId() { unsigned char b[6]; randombytes_buf(b, sizeof b); return tuf::toHex(b, sizeof b); }
std::string sha256File(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) storage("cannot read " + p.string());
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
bool linkLike(const fs::path& p) {
    std::error_code ec;
    auto t = fs::symlink_status(p, ec).type();
    return t == fs::file_type::symlink || t == fs::file_type::junction;
}
bool validPart(const std::string& s) {
    if (s.empty() || s.size() > 96 || s == "leases") return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-'; }) && s[0] != '.';
}
bool pidAlive(long pid) {
    if (pid <= 0) return false;
#ifdef _WIN32
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!h) return false;
    DWORD code = 0;
    bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
    CloseHandle(h);
    return alive;
#else
    return ::kill((pid_t)pid, 0) == 0 || errno == EPERM;
#endif
}
long selfPid() {
#ifdef _WIN32
    return (long)GetCurrentProcessId();
#else
    return (long)getpid();
#endif
}

// Signed names are UTF-8. A narrow fs::path would read them in the system code page on Windows.
std::string utf8Of(const fs::path& p) { auto u = p.generic_u8string(); return {(const char*)u.data(), u.size()}; }
using FileMap = std::map<std::string, std::pair<uint64_t, std::string>>;
FileMap listFiles(const fs::path& dir) {
    FileMap out;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(dir, ec); it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) storage("cannot list " + dir.string());
        if (linkLike(it->path())) bad("links are not allowed in an installed version: " + it->path().string());
        if (it->is_directory(ec)) continue;
        if (!it->is_regular_file(ec)) bad("special file in an installed version: " + it->path().string());
        out[utf8Of(it->path().lexically_relative(dir))] = {(uint64_t)it->file_size(ec), sha256File(it->path())};
    }
    return out;
}
std::string lower(std::string s) { std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); }); return s; }

// Builds a verified version folder at `tmp` from a payload. Returns its file map.
FileMap stage(const Package& pkg, const Payload& payload, const fs::path& tmp) {
    auto fmt = formatOf(payload.fileName);
    std::error_code ec;
    if (fmt == Format::Single) {
        if (payload.inventory.size() != 1) bad("a single-file payload needs exactly one signed inventory entry");
        auto& want = payload.inventory[0];
        crane::release::validateInventory({{want.path, want.size, false, false}});
        fs::create_directories((tmp / fs::u8path(want.path)).parent_path(), ec);
        fs::copy_file(payload.file, tmp / fs::u8path(want.path), fs::copy_options::none, ec);
        if (ec) storage("cannot copy the payload: " + ec.message());
    } else {
        if (payload.inventory.empty()) bad("an archive needs a signed inventory");
        // Never unpack more than was signed for, whatever the archive claims: the free space was checked against that.
        auto limits = payload.limits;
        uint64_t declared = 0;
        for (auto& f : payload.inventory) declared += f.size;
        limits.maxTotalBytes = std::min(limits.maxTotalBytes, declared);
        extract(payload.file, fmt, tmp, limits);
    }
    hit("extracted");
    auto actual = listFiles(tmp);
    if (actual.size() != payload.inventory.size()) bad("the payload does not contain exactly what its signed inventory declares");
    for (auto& want : payload.inventory) {
        auto it = actual.find(want.path);
        if (it == actual.end()) bad("signed file missing from the payload: " + want.path);
        if (it->second.first != want.size || it->second.second != lower(want.sha256)) bad("file differs from its signed inventory entry: " + want.path);
    }
    if (pkg.kind == "portable" || pkg.kind == "declarative") {
        if (payload.entry.empty() || !actual.count(payload.entry)) bad("the entry file is not in the payload: " + payload.entry);
    }
    for (auto& keep : pkg.preserve)   // user data lives in data/. A preserved path may never be an installed program file
        for (auto& [path, meta] : actual)
            if (path == keep || path.rfind(keep + "/", 0) == 0 || payload.entry == keep) bad("preserved data conflicts with an installed file: " + keep);
    return actual;
}

// ---- journaled moves --------------------------------------------------------------
// One durable journal per store at <source root>/.move.json. A phase is written before the step it describes is
// performed: prepared (locations and both volume identities recorded), copied (every file staged and rehashed
// against the receipt), committed (the destination receipts are authoritative), cleaned (the verified owned
// originals at the source are gone). The journal lives at the source, so it survives the destination disappearing.
constexpr const char* MoveJournalFile = ".move.json";

// Identity of the volume holding `p`. Absent when there is no volume at all, which is DRIVE_OFFLINE. The volume
// serial is used on Windows and st_dev elsewhere; when the query is refused but the path exists, the root path
// stands in so a move can still be reconciled on filesystems without a serial.
std::optional<std::string> volumeIdOf(const fs::path& p) {
    std::error_code ec;
    if (!fs::exists(p, ec)) return std::nullopt;
#ifdef _WIN32
    DWORD serial = 0;
    auto root = p.root_path().wstring();
    if (!root.empty() && GetVolumeInformationW(root.c_str(), nullptr, 0, &serial, nullptr, nullptr, nullptr, 0)) {
        char h[9];
        std::snprintf(h, sizeof h, "%08x", serial);
        return "vsn:" + std::string(h);
    }
#else
    struct stat st;
    if (::stat(p.string().c_str(), &st) == 0) return "dev:" + std::to_string((uint64_t)st.st_dev);
#endif
    return "path:" + p.root_path().generic_string();
}

struct MoveAppRec {
    std::string publisher, package, slot, version, digest, staging;
    bool committed = false, cleaned = false;
    std::string key() const { return publisher + "~" + package + "~" + slot; }
};
struct MoveJournalRec { fs::path from, to; std::string fromVolume, toVolume, phase; std::vector<MoveAppRec> apps; };

MoveAppRec appFromJson(const json& a) {
    MoveAppRec app;
    app.publisher = a.value("publisher", ""); app.package = a.value("package", ""); app.slot = a.value("slot", "");
    app.version = a.value("version", ""); app.digest = a.value("digest", ""); app.staging = a.value("staging", "");
    app.committed = a.value("committed", false); app.cleaned = a.value("cleaned", false);
    return app;
}
// A journal is honored only when every identity in it is a plain part name and the version cannot escape a root.
bool usableApp(const MoveAppRec& a) {
    if (!validPart(a.publisher) || !validPart(a.package) || !validPart(a.slot)) return false;
    return !a.version.empty() && a.version.size() <= 96 && a.version.find_first_of("/\\") == std::string::npos && a.version[0] != '.';
}
// The staging path in a journal is acted on only when it is a .move- folder inside the recorded destination.
bool safeStaging(const fs::path& toRoot, const std::string& staging) {
    fs::path p(staging);
    if (p.filename().string().rfind(".move-", 0) != 0) return false;
    std::error_code ec;
    auto rel = fs::relative(p, toRoot, ec).generic_string();
    return !ec && !rel.empty() && rel.rfind("..", 0) != 0;
}
std::optional<MoveJournalRec> readMoveJournal(const fs::path& file, json& doc) {
    std::ifstream in(file, std::ios::binary);
    doc = json::parse(in, nullptr, false);
    if (doc.is_discarded() || !doc.is_object() || !doc.contains("apps") || !doc["apps"].is_array()) return std::nullopt;
    MoveJournalRec j;
    j.from = fs::path(doc.value("from", std::string())); j.to = fs::path(doc.value("to", std::string()));
    j.fromVolume = doc.value("from_volume", std::string()); j.toVolume = doc.value("to_volume", std::string());
    j.phase = doc.value("phase", "");
    if (j.from.empty() || j.to.empty() || j.toVolume.empty()) return std::nullopt;
    for (auto& a : doc["apps"]) {
        auto app = appFromJson(a);
        if (!usableApp(app)) return std::nullopt;
        j.apps.push_back(std::move(app));
    }
    return j;
}
// Leases live at the root a process was started from. Only liveness is checked here; deletion happens in the cleanup.
size_t liveLeaseCount(const fs::path& root, const std::string& key) {
    std::error_code ec;
    auto dir = root / "leases" / key;
    if (!fs::exists(dir, ec)) return 0;
    size_t live = 0;
    for (auto& e : fs::directory_iterator(dir, ec)) {
        long pid = 0;
        { std::ifstream in(e.path()); in >> pid; }
        if (pidAlive(pid)) ++live;
    }
    return live;
}
}

std::vector<std::string> permissionsOf(const Package& pkg) {
    std::vector<std::string> out;
    for (auto& s : pkg.shortcuts) out.push_back("shortcut:" + s);
    for (auto& p : pkg.preserve) out.push_back("data:" + p);
    for (auto& pr : pkg.profiles) { std::string a; for (auto& x : pr.args) a += (a.empty() ? "" : " ") + x; out.push_back("launch:" + pr.id + ":" + a); }
    std::sort(out.begin(), out.end());
    return out;
}
std::string launchJsonOf(const Package& pkg) {
    if (!pkg.launchable) return "";
    json profiles = json::array();
    for (auto& p : pkg.profiles) profiles.push_back({{"id", p.id}, {"label", p.label}, {"args", p.args}});
    return tuf::canonical(tuf::parse(json{{"default", pkg.defaultProfile}, {"profiles", profiles}}.dump()));
}

void Lease::release() {
    if (file_.empty()) return;
    std::error_code ec;
    fs::remove(file_, ec);
    file_.clear();
}

PackageStore::PackageStore(fs::path root) : root_(std::move(root)) {
    std::error_code ec;
    fs::create_directories(root_ / "leases", ec);
    if (ec || !fs::is_directory(root_)) storage("cannot use the package folder " + root_.string());
    try { reconcileMovesAt(root_); }                                                     // an interrupted move is finished or
    catch (const Error& e) { moveIssues_.push_back({false, e.what() }); }                // discarded before anything else runs
}
fs::path PackageStore::slotDir(const PackageId& id) const {
    if (!validPart(id.publisher) || !validPart(id.package) || !validPart(id.slot)) throw Error(Err::Malformed, "unusable package identity");
    return root_ / id.publisher / id.package / id.slot;
}
fs::path PackageStore::leaseDir(const PackageId& id) const { slotDir(id); return root_ / "leases" / id.key(); }
fs::path PackageStore::versionDir(const PackageId& id, const std::string& version) const {
    if (version.empty() || version.size() > 96 || version.find_first_of("/\\") != std::string::npos || version[0] == '.') bad("unusable version");
    return versionsDir(id) / version;
}

// ---- install folders a person chose ------------------------------------------------
namespace {
constexpr const char* LocationFile = "location.json";
constexpr const char* FolderMarker = ".crane-app.json";
fs::path cleanFolder(const fs::path& p) {
    auto n = fs::absolute(p).lexically_normal();
    return n.has_filename() ? n : n.parent_path();
}
bool within(const fs::path& inner, const fs::path& outer) {
    std::error_code ec;
    auto rel = fs::weakly_canonical(inner, ec).lexically_relative(fs::weakly_canonical(outer, ec));
    return !rel.empty() && *rel.begin() != "..";
}
}
std::optional<fs::path> PackageStore::location(const PackageId& id) const {
    std::error_code ec;
    auto file = slotDir(id) / LocationFile;
    if (!fs::exists(file, ec)) return std::nullopt;
    std::ifstream in(file, std::ios::binary);
    auto doc = json::parse(in, nullptr, false);
    auto text = doc.is_object() ? doc.value("folder", std::string()) : std::string();
    auto folder = fs::u8path(text);
    if (text.empty() || !folder.is_absolute()) storage("the install location is unreadable: " + file.string());
    return folder;
}
fs::path PackageStore::versionsDir(const PackageId& id) const {
    auto folder = location(id);
    return (folder ? *folder : slotDir(id)) / "versions";
}
bool PackageStore::ownsFolder(const PackageId& id, const fs::path& folder) const {
    std::ifstream in(folder / FolderMarker, std::ios::binary);
    auto doc = in ? json::parse(in, nullptr, false) : json();
    return doc.is_object() && doc.value("app", "") == id.key() && doc.value("store", "") == utf8Of(cleanFolder(root_));
}
void PackageStore::claimFolder(const PackageId& id, const fs::path& folder) {
    std::error_code ec;
    if (!folder.has_relative_path()) throw Error(Err::Unsupported, "choose a folder, not a whole drive");
    if (within(folder, root_) || within(root_, folder)) throw Error(Err::Unsupported, "choose a folder outside Crane's own data");
    if (linkLike(folder)) throw Error(Err::Unsupported, "the install folder must not be a link");
    if (fs::exists(folder, ec)) {
        if (!fs::is_directory(folder, ec)) throw Error(Err::Unsupported, "the install folder is a file: " + utf8Of(folder));
        if (!fs::is_empty(folder, ec) && !ownsFolder(id, folder))
            throw Error(Err::Unsupported, "the install folder already has other files in it. Choose a new or empty folder: " + utf8Of(folder));
    }
    fs::create_directories(folder, ec);
    if (ec) storage("cannot create the install folder " + utf8Of(folder) + ": " + ec.message());
    writeAtomic(folder / FolderMarker, json{{"app", id.key()}, {"store", utf8Of(cleanFolder(root_))}}.dump(2));
    writeAtomic(slotDir(id) / LocationFile, json{{"folder", utf8Of(folder)}}.dump(2));
}
// Forgets the chosen folder and deletes only what Crane put there. Files somebody added beside it stay.
void PackageStore::releaseFolder(const PackageId& id) {
    auto folder = location(id);
    if (!folder) return;
    std::error_code ec;
    if (ownsFolder(id, *folder)) {
        fs::remove_all(*folder / "versions", ec);
        if (fs::exists(*folder / "versions", ec)) storage("some files in " + utf8Of(*folder) + " are in use. Close them and try again");
        fs::remove(*folder / FolderMarker, ec);
        fs::remove(*folder, ec);                       // refused, as wanted, when anything else is in it
    }
    fs::remove(slotDir(id) / LocationFile, ec);
}

void PackageStore::writeAtomic(const fs::path& file, const std::string& bytes) {
    auto tmp = file; tmp += ".tmp-" + randomId();
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), (std::streamsize)bytes.size());
        out.flush();
        if (!out) { out.close(); std::error_code ec; fs::remove(tmp, ec); storage("cannot write " + file.string()); }
    }
    std::error_code ec;
    fs::rename(tmp, file, ec);
    if (ec) { fs::remove(tmp, ec); storage("cannot replace " + file.string()); }
}

namespace {
json toJson(const Receipt& r) {
    json files = json::object();
    for (auto& [k, v] : r.files) files[k] = {{"size", v.first}, {"sha256", v.second}};
    return {{"publisher", r.id.publisher}, {"package", r.id.package}, {"slot", r.id.slot}, {"version", r.version}, {"digest", r.digest},
            {"kind", r.kind}, {"entry", r.entry}, {"files", files}, {"preserve", r.preserve}, {"permissions", r.permissions}, {"launch", r.launch}, {"generation", r.generation}};
}
std::optional<Receipt> fromFile(const fs::path& file) {
    std::error_code ec;
    if (!fs::exists(file, ec)) return std::nullopt;
    std::ifstream in(file, std::ios::binary);
    auto doc = json::parse(in, nullptr, false);
    if (doc.is_discarded() || !doc.is_object() || !doc.contains("files") || !doc["files"].is_object()) storage("receipt is unreadable: " + file.string());
    Receipt r;
    r.id = {doc.value("publisher", ""), doc.value("package", ""), doc.value("slot", "")};
    r.version = doc.value("version", ""); r.digest = doc.value("digest", ""); r.kind = doc.value("kind", ""); r.entry = doc.value("entry", "");
    r.generation = doc.value("generation", 0);
    for (auto& [k, v] : doc["files"].items()) r.files[k] = {v.value("size", 0ull), v.value("sha256", "")};
    for (auto& p : doc.value("preserve", json::array())) if (p.is_string()) r.preserve.push_back(p.get<std::string>());
    for (auto& p : doc.value("permissions", json::array())) if (p.is_string()) r.permissions.push_back(p.get<std::string>());
    r.launch = doc.value("launch", "");
    return r;
}

// Deletes the verified owned originals of `app` at the source of a move, but only after the destination receipt and
// its every file match the journal exactly. User data at the source is never deleted. Records an issue and returns
// false when anything is not exactly as the journal recorded; the journal then stays for the next start.
bool cleanMovedApp(const MoveJournalRec& j, const MoveAppRec& app, std::vector<MoveIssue>& issues, std::vector<std::string>& refused) {
    auto dstSlot = j.to / app.publisher / app.package / app.slot;
    auto rr = fromFile(dstSlot / "receipt.json");
    if (!rr || rr->id.publisher != app.publisher || rr->id.package != app.package || rr->id.slot != app.slot
        || rr->version != app.version || rr->digest != app.digest) {
        issues.push_back({false, "the destination receipt of " + app.key() + " does not match the move journal"});
        refused.push_back(app.key() + ": the destination does not match the journal");
        return false;
    }
    try {
        if (listFiles(dstSlot / "versions" / app.version) != rr->files) throw Error(Err::Repository, "files differ from the receipt");
    } catch (const Error& e) {
        issues.push_back({false, "the destination copy of " + app.key() + " is not verified: " + e.what()});
        refused.push_back(app.key() + ": the destination copy is not verified");
        return false;
    }
    auto srcSlot = j.from / app.publisher / app.package / app.slot;
    auto srcReceipt = fromFile(srcSlot / "receipt.json");
    if (!srcReceipt) return true;                     // an earlier pass already cleaned this one
    if (liveLeaseCount(j.from, app.key()) > 0) {      // the move rule waits for process exit; a live app is left alone
        issues.push_back({false, "the application " + app.key() + " is still running from the source"});
        refused.push_back(app.key() + ": still running at the source");
        return false;
    }
    try {
        for (auto& [path, meta] : listFiles(srcSlot / "versions" / srcReceipt->version))   // what remains must still be receipted bytes
            if (auto it = srcReceipt->files.find(path); it != srcReceipt->files.end() && it->second != meta)
                throw Error(Err::Repository, "the source file " + path + " changed");
    } catch (const Error& e) {
        issues.push_back({false, "the source originals of " + app.key() + " cannot be verified: " + e.what()});
        refused.push_back(app.key() + ": the source cannot be verified");
        return false;
    }
    std::error_code ec;
    fs::remove_all(srcSlot / "versions", ec);
    fs::remove(srcSlot / "receipt.json", ec);         // removed last: its presence marks the originals
    fs::remove(srcSlot / "pending.json", ec);
    fs::remove(srcSlot / "ack.json", ec);
    fs::remove_all(j.from / "leases" / app.key(), ec);
    if (fs::is_empty(srcSlot, ec)) { fs::remove(srcSlot, ec); fs::remove(srcSlot.parent_path(), ec); fs::remove(srcSlot.parent_path().parent_path(), ec); }
    if (fs::exists(srcSlot / "receipt.json", ec)) {   // something refused deletion: finish on the next start
        issues.push_back({false, "the originals of " + app.key() + " could not be deleted at the source"});
        refused.push_back(app.key() + ": the originals could not be deleted");
        return false;
    }
    return true;
}
}

std::optional<Receipt> PackageStore::receipt(const PackageId& id) const { return fromFile(slotDir(id) / "receipt.json"); }
std::optional<Receipt> PackageStore::pending(const PackageId& id) const { return fromFile(slotDir(id) / "pending.json"); }

Receipt PackageStore::build(const PackageId& id, const Package& pkg, const std::string& version, const std::string& digest, const fs::path& dir) const {
    Receipt r;
    r.id = id; r.version = version; r.digest = digest; r.kind = pkg.kind;
    r.files = listFiles(dir);
    r.preserve = pkg.preserve;
    r.permissions = permissionsOf(pkg);
    r.launch = launchJsonOf(pkg);
    return r;
}

Activation PackageStore::publish(const PackageId& id, const Receipt& next, const std::function<void()>& authorize) {
    auto slot = slotDir(id);
    auto current = receipt(id);
    Receipt r = next;
    r.generation = (current ? current->generation : 0) + 1;
    if (current && current->version != r.version && liveLeases(id) > 0) {   // something is running from the old version: do not switch under it
        if(authorize)authorize();
        writeAtomic(slot / "pending.json", toJson(r).dump(2));
        return Activation::Deferred;
    }
    hit("before-receipt");
    if(authorize)authorize();
    writeAtomic(slot / "receipt.json", toJson(r).dump(2));                  // the commit point
    hit("after-receipt");
    std::error_code ec;
    fs::remove(slot / "pending.json", ec);
    // keep the version we just left for rollback. Everything older goes
    std::set<std::string> keep{r.version};
    if (current) keep.insert(current->version);
    for (auto& e : fs::directory_iterator(versionsDir(id), ec)) {
        auto name = e.path().filename().string();
        if (!keep.count(name) && name.rfind(".tmp-", 0) != 0) fs::remove_all(e.path(), ec);
    }
    return Activation::Active;
}

Activation PackageStore::install(const PackageId& id, const Package& pkg, const Payload& payload, const std::function<void()>& authorize, const fs::path& folder) {
    if (pkg.kind != "portable" && pkg.kind != "archive") throw Error(Err::Unsupported, "this install kind is not available yet: " + pkg.kind);
    auto slot = slotDir(id);
    std::error_code ec;
    fs::create_directories(slot, ec);
    bool claimed = false;
    if (receipt(id)) {
        auto at = location(id);
        if (!folder.empty() && cleanFolder(folder) != (at ? cleanFolder(*at) : fs::path()))
            throw Error(Err::Repository, "this is already installed in another folder. Remove it first to choose a new one");
        if (at && !ownsFolder(id, *at)) storage("the install folder is not available: " + utf8Of(*at) + ". Reconnect its drive, or remove the application and install it again");
    } else {
        releaseFolder(id);                             // left by an install that never finished
        if (!folder.empty()) { claimFolder(id, cleanFolder(folder)); claimed = true; }
    }
    struct Unclaim {                                   // a failed first install leaves nothing behind
        PackageStore& store; const PackageId& id; bool& on;
        ~Unclaim() { if (on) try { if (!store.receipt(id)) store.releaseFolder(id); } catch (...) {} }
    } unclaim{*this, id, claimed};
    auto versions = versionsDir(id);
    fs::create_directories(versions, ec);
    fs::create_directories(slot / "data", ec);
    if (ec) storage("cannot create the install folder");

    uint64_t needed = 0;
    for (auto& f : payload.inventory) needed += f.size;
    std::error_code sp;
    auto space = fs::space(versions, sp);
    if (!sp && space.available < needed + reserveMargin) throw Error(Err::Budget, "there is not enough free space to install this");

    auto tmp = versions / (".tmp-" + randomId());
    fs::create_directories(tmp, ec);
    try {
        stage(pkg, payload, tmp);
        auto receiptNext = build(id, pkg, pkg.version, payload.digest, tmp);
        receiptNext.entry = payload.entry;
        auto guard = lockSlot(id);
        auto target = versionDir(id, pkg.version);
        hit("before-publish-dir");
        if (fs::exists(target, ec)) {
            auto existing = listFiles(target);                           // versions are immutable: identical is fine, different is not
            if (existing != receiptNext.files) throw Error(Err::Repository, "this version is already installed with different contents");
            fs::remove_all(tmp, ec);
        } else {
            fs::rename(tmp, target, ec);
            if (ec) storage("cannot publish the version folder: " + ec.message());
        }
        hit("after-publish-dir");
        return publish(id, receiptNext, authorize);
    } catch (...) {
        std::error_code ignore;
        fs::remove_all(tmp, ignore);
        throw;
    }
}

Activation PackageStore::activatePending(const PackageId& id) {
    auto guard = lockSlot(id);
    auto p = pending(id);
    if (!p) return Activation::Active;
    if (liveLeases(id) > 0) return Activation::Deferred;
    auto dir = versionDir(id, p->version);
    auto actual = listFiles(dir);                                        // recheck what was verified earlier, right before use
    if (actual != p->files) throw Error(Err::Repository, "the waiting update changed on disk");
    auto slot = slotDir(id);
    auto current = receipt(id);
    Receipt r = *p;
    r.generation = (current ? current->generation : 0) + 1;
    writeAtomic(slot / "receipt.json", toJson(r).dump(2));
    std::error_code ec;
    fs::remove(slot / "pending.json", ec);
    std::set<std::string> keep{r.version};
    if (current) keep.insert(current->version);
    for (auto& e : fs::directory_iterator(versionsDir(id), ec)) {
        auto name = e.path().filename().string();
        if (!keep.count(name) && name.rfind(".tmp-", 0) != 0) fs::remove_all(e.path(), ec);
    }
    return Activation::Active;
}

SlotGuard PackageStore::lockSlot(const PackageId& id) {
    static std::mutex tableLock;
    static std::map<std::string, std::unique_ptr<std::mutex>> table;
    auto slot = slotDir(id);
    std::error_code ec;
    fs::create_directories(slot, ec);
    std::mutex* m;
    { std::lock_guard g(tableLock); auto& e = table[slot.string()]; if (!e) e = std::make_unique<std::mutex>(); m = e.get(); }
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!m->try_lock()) {
        if (std::chrono::steady_clock::now() > deadline) storage("another operation is using this application");
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    auto path = slot / ".lock";
#ifdef _WIN32
    HANDLE h = INVALID_HANDLE_VALUE;
    while ((h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)) == INVALID_HANDLE_VALUE) {
        if (std::chrono::steady_clock::now() > deadline) { m->unlock(); storage("another process is using this application"); }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return SlotGuard((void*)1, [h, m](void*) { CloseHandle(h); m->unlock(); });
#else
    int fd = ::open(path.c_str(), O_RDWR | O_CREAT, 0600);
    while (fd >= 0 && ::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        if (std::chrono::steady_clock::now() > deadline) { ::close(fd); m->unlock(); storage("another process is using this application"); }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (fd < 0) { m->unlock(); storage("cannot lock the application folder"); }
    return SlotGuard((void*)1, [fd, m](void*) { ::close(fd); m->unlock(); });
#endif
}

Lease PackageStore::acquire(const PackageId& id, long pid) {
    auto dir = leaseDir(id);
    std::error_code ec;
    fs::create_directories(dir, ec);
    auto r = receipt(id);
    auto file = dir / (randomId() + ".lease");
    std::ofstream(file) << (pid ? pid : selfPid()) << "\n" << (r ? r->version : std::string()) << "\n";
    if (!std::ifstream(file)) storage("cannot take a lease");
    return Lease(file);
}
size_t PackageStore::liveLeases(const PackageId& id) {
    auto dir = leaseDir(id);
    std::error_code ec;
    if (!fs::exists(dir, ec)) return 0;
    size_t live = 0;
    for (auto& e : fs::directory_iterator(dir, ec)) {
        long pid = 0;
        { std::ifstream in(e.path()); in >> pid; }
        if (pidAlive(pid)) ++live; else fs::remove(e.path(), ec);       // a crashed process cannot block updates forever
    }
    return live;
}

void PackageStore::verify(const PackageId& id) const {
    auto r = receipt(id);
    if (!r) throw Error(Err::Repository, "not installed");
    auto actual = listFiles(versionDir(id, r->version));
    if (actual != r->files) throw Error(Err::Repository, "installed files differ from their receipt");
}
bool runsCode(const std::string& path, bool added) {
    auto name = lower(path.substr(path.rfind('/') + 1));
    auto dot = name.rfind('.');
    auto ext = dot == std::string::npos ? std::string() : name.substr(dot + 1);
    // What the system runs, or loads into a program just because it lies beside it.
    static const std::set<std::string> native = {"exe", "dll", "com", "scr", "pif", "cpl", "ocx", "sys", "drv", "msi", "bat", "cmd", "ps1", "psm1", "vbs", "vbe", "wsf", "hta",
                                                 "manifest", "local", "lnk", "pyd", "node", "so", "dylib", "sh", "command", "appimage"};
    // Code a program brings for itself. It may make more of these while it runs, such as caches, but not change the signed ones.
    static const std::set<std::string> own = {"js", "mjs", "cjs", "py", "pyw", "pyc", "lua", "rb", "pl", "php", "jar", "class", "asar", "wasm"};
    if (native.count(ext) || name.find(".so.") != std::string::npos) return true;
#ifndef _WIN32
    if (ext.empty()) return true;
#endif
    return !added && own.count(ext);
}
Differences PackageStore::inspect(const PackageId& id, bool programsOnly) const {
    auto r = receipt(id);
    if (!r) throw Error(Err::Repository, "not installed");
    Differences d;
    auto dir = versionDir(id, r->version);
    std::set<std::string> seen;
    std::error_code ec;
    if (fs::exists(dir, ec)) for (auto it = fs::recursive_directory_iterator(dir, ec); it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) storage("cannot list " + dir.string());
        if (linkLike(it->path())) bad("links are not allowed in an installed version: " + it->path().string());
        if (it->is_directory(ec)) continue;
        if (!it->is_regular_file(ec)) bad("special file in an installed version: " + it->path().string());
        auto path = utf8Of(it->path().lexically_relative(dir));
        seen.insert(path);
        auto want = r->files.find(path);
        if (want == r->files.end()) { (runsCode(path, true) ? d.programs : d.added).push_back(path); continue; }
        bool runs = runsCode(path) || path == r->entry;
        if (programsOnly && !runs) continue;
        if (it->file_size(ec) != want->second.first || sha256File(it->path()) != want->second.second) (runs ? d.programs : d.changed).push_back(path);
    }
    for (auto& [path, meta] : r->files) if (!seen.count(path)) (runsCode(path) || path == r->entry ? d.programs : d.missing).push_back(path);
    for (auto* v : {&d.programs, &d.changed, &d.missing, &d.added}) std::sort(v->begin(), v->end());
    return d;
}
fs::path PackageStore::entryPath(const PackageId& id) const {
    if (auto d = inspect(id, true); !d.programs.empty())
        throw Error(Err::Repository, "This program's files are not what its publisher signed, so it wasn't started: " + d.programs.front() +
                    (d.programs.size() > 1 ? " and " + std::to_string(d.programs.size() - 1) + " more" : "") + ". Fix the installation, then launch it again");
    auto r = receipt(id);
    if (r->entry.empty()) throw Error(Err::Repository, "this package has no entry file");
    return versionDir(id, r->version) / fs::u8path(r->entry);
}

RepairReport PackageStore::repair(const PackageId& id, const Package& pkg, const Payload& clean, bool replaceEdits) {
    auto r = receipt(id);
    if (!r) throw Error(Err::Repository, "not installed");
    auto guard = lockSlot(id);
    if (liveLeases(id) > 0) throw Error(Err::Repository, "close the application before repairing it");
    auto dir = versionDir(id, r->version);
    std::error_code ec;
    auto actual = fs::exists(dir, ec) ? listFiles(dir) : FileMap{};
    RepairReport report;
    for (auto& [path, meta] : r->files) {
        auto it = actual.find(path);
        if (it == actual.end()) report.restored.push_back(path);
        else if (it->second != meta) (replaceEdits || runsCode(path) || path == r->entry ? report.restored : report.keptModified).push_back(path);
    }
    if (!replaceEdits) for (auto& [path, meta] : actual) if (!r->files.count(path) && runsCode(path, true)) report.setAside.push_back(path);
    if (report.restored.empty() && report.setAside.empty() && (!replaceEdits || actual.size() == r->files.size())) return report;

    auto tmp = versionsDir(id) / (".tmp-" + randomId());
    fs::create_directories(tmp, ec);
    try {
        auto fresh = stage(pkg, clean, tmp);
        if (fresh != r->files) throw Error(Err::Repository, "the clean copy is not the installed version");
        if (replaceEdits) {                                            // a clean copy replaces the folder. Data lives elsewhere
            auto old = versionsDir(id) / (".old-" + randomId());
            if (fs::exists(dir, ec)) fs::rename(dir, old, ec);
            if (ec) storage("cannot set the damaged copy aside: " + ec.message());
            fs::rename(tmp, dir, ec);
            if (ec) { fs::rename(old, dir, ec); storage("cannot place the clean copy"); }
            fs::remove_all(old, ec);
        } else {                                                       // keep what the program or the user changed or added
            auto aside = slotDir(id) / "set-aside" / randomId();
            for (auto& path : report.setAside) {
                auto to = aside / fs::u8path(path);
                fs::create_directories(to.parent_path(), ec);
                fs::rename(dir / fs::u8path(path), to, ec);
                if (ec) {                                              // the install folder can be on another drive
                    fs::copy_file(dir / fs::u8path(path), to, fs::copy_options::overwrite_existing, ec);
                    if (!ec) fs::remove(dir / fs::u8path(path), ec);
                }
                if (ec) storage("cannot move " + path + " away. Close the application and try again");
            }
            for (auto& path : report.restored) {
                auto from = tmp / fs::u8path(path), to = dir / fs::u8path(path);
                fs::create_directories(to.parent_path(), ec);
                fs::rename(from, to, ec);
                if (ec) storage("cannot restore " + path + ". Close the application and try again");
            }
            fs::remove_all(tmp, ec);
        }
    } catch (...) { std::error_code ignore; fs::remove_all(tmp, ignore); throw; }
    return report;
}

void PackageStore::uninstall(const PackageId& id, bool removeData) {
    auto slot = slotDir(id);
    auto guard = lockSlot(id);
    if (liveLeases(id) > 0) throw Error(Err::Repository, "close the application before removing it");
    std::error_code ec;
    releaseFolder(id);
    fs::remove_all(slot / "versions", ec);
    fs::remove(slot / "receipt.json", ec);
    fs::remove(slot / "pending.json", ec);
    if (removeData) fs::remove_all(slot / "data", ec);
    fs::remove_all(leaseDir(id), ec);
    if (fs::is_empty(slot, ec)) { fs::remove(slot, ec); fs::remove(slot.parent_path(), ec); fs::remove(slot.parent_path().parent_path(), ec); }
}

std::vector<PackageId> PackageStore::installed() const {
    std::vector<PackageId> out;
    std::error_code ec;
    for (auto& pub : fs::directory_iterator(root_, ec)) {
        if (!pub.is_directory(ec) || pub.path().filename() == "leases") continue;
        for (auto& pkg : fs::directory_iterator(pub.path(), ec))
            for (auto& slot : fs::directory_iterator(pkg.path(), ec))
                if (fs::exists(slot.path() / "receipt.json", ec))
                    out.push_back({pub.path().filename().string(), pkg.path().filename().string(), slot.path().filename().string()});
    }
    std::sort(out.begin(), out.end(), [](auto& a, auto& b) { return a.key() < b.key(); });
    return out;
}

MoveReport PackageStore::importFrom(const fs::path& other) {
    MoveReport report;
    std::error_code ec;
    if (!fs::exists(other, ec)) throw Error(Err::Storage, "the source folder is not available: " + other.string());
    PackageStore source(other);
    for (auto& id : source.installed()) {
        auto label = id.key();
        try {
            auto r = source.receipt(id);
            auto from = source.versionDir(id, r->version);
            if (listFiles(from) != r->files) { report.refused.push_back(label + ": files differ from the receipt"); continue; }
            auto slot = slotDir(id);
            if (fs::exists(slot / "receipt.json", ec)) { report.refused.push_back(label + ": already installed here"); continue; }
            auto staging = slot.parent_path() / (".import-" + randomId());
            fs::create_directories(staging / "versions", ec);
            try {
                fs::copy(from, staging / "versions" / r->version, fs::copy_options::recursive, ec);
                if (ec) storage("cannot copy " + label + ": " + ec.message());
                hit("import-copied");
                if (fs::exists(source.dataDir(id), ec)) fs::copy(source.dataDir(id), staging / "data", fs::copy_options::recursive, ec);
                else fs::create_directories(staging / "data", ec);
                if (listFiles(staging / "versions" / r->version) != r->files) throw Error(Err::Repository, "the copy of " + label + " does not match its receipt");
                fs::copy_file(source.slotDir(id) / "receipt.json", staging / "receipt.json", fs::copy_options::none, ec);
                if (ec) storage("cannot copy the receipt");
                fs::remove_all(slot, ec);                                  // an incomplete earlier attempt, never a receipted install
                fs::rename(staging, slot, ec);
                if (ec) storage("cannot place " + label + ": " + ec.message());
            } catch (...) { std::error_code ignore; fs::remove_all(staging, ignore); throw; }
            report.moved.push_back(label);
        } catch (const Error& e) { report.refused.push_back(label + ": " + e.what()); }
    }
    return report;
}

// Reconciles the move journal at `srcRoot`. Before the commit the source is authoritative: the staging copy at the
// destination is discarded and the application keeps working from the source. After the commit the destination is
// authoritative and the only remaining step is deleting the owned originals. A destination volume that is absent,
// or a different volume presented at the recorded path, is reported as an issue and nothing is discarded or deleted.
MoveReport PackageStore::reconcileMovesAt(const fs::path& srcRoot) {
    moveIssues_.clear();
    MoveReport report;
    auto journalFile = srcRoot / MoveJournalFile;
    std::error_code ec;
    if (!fs::exists(journalFile, ec)) return report;
    json doc;
    auto j = readMoveJournal(journalFile, doc);
    if (!j) {                                          // fail closed: an unreadable journal is never deleted
        moveIssues_.push_back({false, "the move journal at " + journalFile.string() + " is unreadable"});
        return report;
    }
    auto nowVolume = volumeIdOf(j->to);
    if (!nowVolume) {
        moveIssues_.push_back({true, "the destination drive of the move from " + j->from.string() + " is not available"});
        return report;
    }
    if (*nowVolume != j->toVolume) {
        moveIssues_.push_back({true, "a different volume is presented at the destination path " + j->to.string()});
        return report;
    }
    bool done = true;
    for (size_t i = 0; i < doc["apps"].size(); ++i) {
        auto app = appFromJson(doc["apps"][i]);
        if (app.cleaned) continue;
        if (!app.committed) {                          // interrupted before the commit: the source stays authoritative
            if (safeStaging(j->to, app.staging)) { std::error_code ig; fs::remove_all(fs::path(app.staging), ig); }
            else { moveIssues_.push_back({false, "the journal names a staging folder outside the destination: " + app.staging}); done = false; }
            continue;
        }
        if (cleanMovedApp(*j, app, moveIssues_, report.refused)) {
            doc["apps"][i]["cleaned"] = true;
            writeAtomic(journalFile, doc.dump(2));     // durable before the next original is touched
        } else done = false;
    }
    if (done) {                                        // every app reached its durable end: phase cleaned, journal goes
        doc["phase"] = "cleaned";
        writeAtomic(journalFile, doc.dump(2));
        std::error_code ig;
        fs::remove(journalFile, ig);
    }
    return report;
}

// The journaled move of every verifiable install from `other` into this root. Decisions.md section 17: wait for
// process exit, reserve destination space, copy into staging, rehash, atomically change the receipts through a
// recovery journal, then delete only verified owned originals. A missing drive yields MoveError::DriveOffline.
MoveReport PackageStore::moveFrom(const fs::path& other) {
    std::error_code ec;
    if (!fs::exists(other, ec)) throw Error(Err::Storage, "the source folder is not available: " + other.string());
    if (fs::weakly_canonical(other, ec) == fs::weakly_canonical(root_, ec)) throw Error(Err::Storage, "a store cannot be moved onto itself");
    PackageStore src(other);                           // opening the source reconciles any earlier attempt first
    for (auto& i : src.moveIssues())
        if (i.driveOffline) throw MoveError(MoveError::DriveOffline, i.message);
    if (!src.moveIssues().empty()) throw Error(Err::Repository, src.moveIssues().front().message);   // an unresolved journal is never overridden

    MoveReport report;
    struct Candidate { PackageId id; Receipt receipt; };
    std::vector<Candidate> candidates;
    for (auto& appId : src.installed()) {
        auto label = appId.key();
        try {
            auto r = src.receipt(appId);
            if (src.location(appId)) { report.refused.push_back(label + ": it is in a folder you chose, so it stays there"); continue; }
            if (listFiles(src.versionDir(appId, r->version)) != r->files) { report.refused.push_back(label + ": files differ from the receipt"); continue; }
            if (fs::exists(slotDir(appId), ec)) { report.refused.push_back(label + ": already installed here"); continue; }
            if (src.liveLeases(appId) > 0) { report.refused.push_back(label + ": close the application before moving it"); continue; }   // wait for process exit
            candidates.push_back({appId, *r});
        } catch (const Error& e) { report.refused.push_back(label + ": " + e.what()); }
    }
    if (candidates.empty()) return report;

    uint64_t needed = 0;                               // reserve destination space before anything is copied
    for (auto& c : candidates) for (auto& [path, meta] : c.receipt.files) needed += meta.first;
    std::error_code sp;
    auto space = fs::space(root_, sp);
    if (!sp && space.available < needed + reserveMargin) throw Error(Err::Budget, "there is not enough free space to move these applications");
    auto toVolume = volumeIdOf(root_);
    if (!toVolume) throw MoveError(MoveError::DriveOffline, "the destination drive is not available: " + root_.string());
    auto fromVolume = volumeIdOf(other);

    auto jid = randomId();
    auto journalFile = other / MoveJournalFile;
    json doc;
    doc["id"] = jid;
    doc["from"] = other.generic_string(); doc["to"] = root_.generic_string();
    doc["from_volume"] = fromVolume.value_or("path:" + other.root_path().generic_string());
    doc["to_volume"] = *toVolume;
    doc["phase"] = "prepared";
    doc["apps"] = json::array();
    for (auto& c : candidates)
        doc["apps"].push_back({{"publisher", c.id.publisher}, {"package", c.id.package}, {"slot", c.id.slot},
                               {"version", c.receipt.version}, {"digest", c.receipt.digest},
                               {"staging", (slotDir(c.id).parent_path() / (".move-" + jid + "-" + c.id.slot)).generic_string()},
                               {"committed", false}, {"cleaned", false}});
    writeAtomic(journalFile, doc.dump(2));             // prepared: the locations and both volume identities, before anything is performed
    hit("move-prepared");

    bool durable = false;                              // once true a crash leaves the journal in charge
    try {
        for (size_t i = 0; i < doc["apps"].size(); ++i) {              // copy into staging on the destination, then rehash
            auto app = appFromJson(doc["apps"][i]);
            PackageId pid{app.publisher, app.package, app.slot};
            std::error_code ce, de;
            fs::create_directories(fs::path(app.staging) / "versions", ce);
            fs::copy(src.versionDir(pid, app.version), fs::path(app.staging) / "versions" / app.version, fs::copy_options::recursive, ce);
            if (!ce && fs::exists(src.dataDir(pid), de)) fs::copy(src.dataDir(pid), fs::path(app.staging) / "data", fs::copy_options::recursive, ce);
            else fs::create_directories(fs::path(app.staging) / "data", ce);
            if (!ce) {
                std::error_code re;
                fs::copy_file(src.slotPath(pid) / "receipt.json", fs::path(app.staging) / "receipt.json", fs::copy_options::none, re);
                ce = re;
            }
            if (ce) {
                if (!volumeIdOf(root_)) throw MoveError(MoveError::DriveOffline, "the destination drive disappeared during the move");
                throw Error(Err::Storage, "cannot copy " + app.key() + ": " + ce.message());
            }
            if (listFiles(fs::path(app.staging) / "versions" / app.version) != candidates[i].receipt.files)
                throw Error(Err::Repository, "the copy of " + app.key() + " does not match its receipt");
            hit("move-app-copied");
        }
        doc["phase"] = "copied";
        writeAtomic(journalFile, doc.dump(2));
        durable = true;
        hit("move-copied");

        for (size_t i = 0; i < doc["apps"].size(); ++i) {              // the rename is the atomic commit of one app
            auto app = appFromJson(doc["apps"][i]);
            std::error_code ce;
            fs::remove_all(slotDir({app.publisher, app.package, app.slot}), ce);   // refused at prepare when it existed, so this is never a receipted install
            fs::rename(fs::path(app.staging), slotDir({app.publisher, app.package, app.slot}), ce);
            if (ce) {
                if (!volumeIdOf(root_)) throw MoveError(MoveError::DriveOffline, "the destination drive disappeared during the move");
                throw Error(Err::Storage, "cannot place " + app.key() + ": " + ce.message());
            }
            doc["apps"][i]["committed"] = true;
            writeAtomic(journalFile, doc.dump(2));                     // each commit is durable before the next starts
            report.moved.push_back(app.key());
        }
        doc["phase"] = "committed";
        writeAtomic(journalFile, doc.dump(2));
        hit("move-committed");

        MoveJournalRec live{other, root_, fromVolume.value_or(""), *toVolume, "committed", {}};
        for (size_t i = 0; i < doc["apps"].size(); ++i) {
            auto app = appFromJson(doc["apps"][i]);
            if (cleanMovedApp(live, app, moveIssues_, report.refused)) {   // delete only the verified owned originals
                doc["apps"][i]["cleaned"] = true;
                writeAtomic(journalFile, doc.dump(2));
                hit("move-cleaned-one");
            }
        }
        bool all = true;
        for (auto& a : doc["apps"]) if (!a.value("cleaned", false)) all = false;
        if (all) {
            doc["phase"] = "cleaned";
            writeAtomic(journalFile, doc.dump(2));
            hit("move-cleaned");
            std::error_code ig;
            fs::remove(journalFile, ig);
        }
        return report;
    } catch (const MoveError&) { throw; }                              // a missing drive: the journal stays for reconciliation
    catch (...) {
        std::error_code ig;
        if (!durable) {                                                // nothing was committed: abandon the attempt cleanly
            if (!volumeIdOf(root_)) throw MoveError(MoveError::DriveOffline, "the destination drive disappeared during the move");   // the journal stays
            for (auto& a : doc["apps"])
                if (safeStaging(root_, a.value("staging", std::string()))) fs::remove_all(fs::path(a.value("staging", std::string())), ig);
            fs::remove(journalFile, ig);
        }
        throw;
    }
}

CacheReport PackageStore::cleanCache() {
    CacheReport report;
    std::error_code ec;
    auto size = [&](const fs::path& p) {
        uint64_t n = 0;
        for (auto it = fs::recursive_directory_iterator(p, ec); it != fs::recursive_directory_iterator(); it.increment(ec))
            if (!linkLike(it->path()) && it->is_regular_file(ec)) n += it->file_size(ec);
        return n;
    };
    auto drop = [&](const fs::path& p) {
        if (linkLike(p)) { report.skipped.push_back(p.string() + " (link)"); return; }   // never follow or delete through a link
        report.bytes += size(p);
        fs::remove_all(p, ec);
        report.removed.push_back(p.string());
    };
    for (auto& id : installed()) {
        auto slot = slotDir(id);
        auto r = receipt(id);
        auto p = pending(id);
        std::set<std::string> keep{r->version};
        if (p) keep.insert(p->version);
        for (auto& e : fs::directory_iterator(versionsDir(id), ec)) {
            auto n = e.path().filename().string();
            if (n.rfind(".tmp-", 0) == 0 || n.rfind(".old-", 0) == 0) drop(e.path());
        }
    }
    // Leftovers of interrupted imports and moves can sit where no install exists yet, so scan the whole managed tree.
    for (auto& pub : fs::directory_iterator(root_, ec)) {
        if (!pub.is_directory(ec) || pub.path().filename() == "leases" || linkLike(pub.path())) continue;
        for (auto& pkg : fs::directory_iterator(pub.path(), ec))
            if (!linkLike(pkg.path()) && pkg.is_directory(ec))
                for (auto& e : fs::directory_iterator(pkg.path(), ec)) {
                    auto n = e.path().filename().string();
                    if (n.rfind(".import-", 0) == 0 || n.rfind(".move-", 0) == 0) drop(e.path());
                }
    }
    return report;
}
}
