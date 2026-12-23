#include "library.hpp"
#include "progress.hpp"
#include "json.hpp"
#include <algorithm>
#include <fstream>
#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace crane::packages {
using json = nlohmann::json;
using tuf::Err;
using tuf::Error;

namespace {
constexpr int64_t MaxSmall = 60 << 20;   // a release lock lists every file and chunk, so big applications need room
std::string slurp(const fs::path& p) { std::ifstream in(p, std::ios::binary); return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()); }
void writeAtomic(const fs::path& file, const std::string& bytes) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    auto tmp = file; tmp += ".tmp";
    { std::ofstream out(tmp, std::ios::binary | std::ios::trunc); out.write(bytes.data(), (std::streamsize)bytes.size()); out.flush(); if (!out) throw Error(Err::Storage, "cannot write " + file.string()); }
    fs::rename(tmp, file, ec);
    if (ec) throw Error(Err::Storage, "cannot replace " + file.string());
}
// A small signed file, read through the repository and checked before it is parsed.
std::string fetchTarget(tuf::Repository& repo, const tuf::Session& session, release::TargetSource& source, const std::string& path) {
    auto hit = repo.lookup(session, path);
    if (!hit.found) throw Error(Err::Repository, "the repository does not authorize " + path);
    if (hit.descriptor.length > MaxSmall) throw Error(Err::Budget, path + " is too large");
    auto bytes = source.readRange(path, 0, (uint64_t)hit.descriptor.length);
    tuf::Repository::verifyBytes(hit.descriptor, bytes);
    return bytes;
}
Package packageFromLock(const json& lock) {
    Package p;
    p.id = lock["package"]["id"]; p.version = lock["package"]["version"]; p.publisher = lock["package"]["publisher"];
    p.branch = lock.value("branch", "");
    auto& in = lock["install"];
    p.kind = in.value("kind", ""); p.entry = in.value("entry", "");
    for (auto& x : in.value("preserve", json::array())) p.preserve.push_back(x);
    for (auto& x : in.value("shortcuts", json::array())) p.shortcuts.push_back(x);
    if (lock.contains("launch") && lock["launch"].is_object() && lock["launch"].contains("profiles")) {
        p.launchable = true; p.defaultProfile = lock["launch"].value("default", "");
        for (auto& pr : lock["launch"]["profiles"]) { Package::Profile x{pr["id"], pr["label"], {}}; for (auto& a : pr["args"]) x.args.push_back(a); p.profiles.push_back(std::move(x)); }
    }
    return p;
}
std::string manifestPathOf(const std::string& package, const std::string& version) { return package + "/" + version + "/manifest.json"; }

struct Fetched { json lock; Package pkg; release::Resolved resolved; };
Fetched fetchRelease(tuf::Repository& repo, const tuf::Session& session, release::ReleaseReader& reader, release::TargetSource& source, const std::string& package, const std::string& version) {
    Fetched f;
    f.resolved = reader.resolve(session, manifestPathOf(package, version));
    if (f.resolved.package != package || f.resolved.version != version) throw Error(Err::Repository, "the manifest does not describe " + package + " " + version);
    auto lockText = fetchTarget(repo, session, source, package + "/" + version + "/lock.json");
    f.lock = json::parse(lockText, nullptr, false);
    if (f.lock.is_discarded() || !f.lock.contains("package") || f.lock["package"].value("id", "") != package || f.lock["package"].value("version", "") != version)
        throw Error(Err::Malformed, "the release lock does not match the manifest");
    if (f.lock.contains("extensions")) {
        const auto& ext = f.lock.at("extensions");
        if (!ext.is_object() || ext.size() > 32) throw Error(Err::Malformed, "Invalid extension list");
        for (auto& [id, spec] : ext.items()) {
            if (!spec.is_object() || !spec.contains("required") || !spec.at("required").is_boolean()
                || !spec.contains("major") || !spec.at("major").is_number_unsigned() || spec.at("major") == 0)
                throw Error(Err::Malformed, "Invalid extension descriptor");
            if (spec.at("required").get<bool>()) throw Error(Err::Unsupported, "Unsupported required extension: " + id);
        }
    }
    bool found = false;
    for (auto& a : f.lock["artifacts"]) found = found || (a.value("sha256", "") == f.resolved.build.sha256);
    if (!found) throw Error(Err::Repository, "the release lock does not describe the selected build");
    f.pkg = packageFromLock(f.lock);
    return f;
}
}

Library::Library(fs::path file) : file_(std::move(file)) {
    std::error_code ec;
    if (!fs::exists(file_, ec)) return;
    auto doc = json::parse(slurp(file_), nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) throw Error(Err::Storage, "the library file is unreadable");
    for (auto& s : doc.value("subscriptions", json::array()))
        subs_.push_back({s.value("publisher", ""), s.value("package", ""), s.value("branch", ""), s.value("policy", "notify"), s.value("pinned", ""), s.value("last_revision", 0)});
}
void Library::save() const {
    json list = json::array();
    for (auto& s : subs_) list.push_back({{"publisher", s.publisher}, {"package", s.package}, {"branch", s.branch}, {"policy", s.policy}, {"pinned", s.pinned}, {"last_revision", s.lastRevision}});
    writeAtomic(file_, json{{"subscriptions", list}}.dump(2));
}
void Library::subscribe(Subscription s) {
    if (s.policy != "notify" && s.policy != "auto" && s.policy != "pin") throw Error(Err::Malformed, "unknown subscription policy");
    if (s.policy == "pin" && s.pinned.empty()) throw Error(Err::Malformed, "a pinned subscription needs a version");
    for (auto& x : subs_) if (x.package == s.package && x.branch == s.branch) {
        if (x.publisher != s.publisher) throw Error(Err::Repository, "unsubscribe before changing publisher");
        s.lastRevision = std::max(s.lastRevision, x.lastRevision); x = s; save(); return;
    }
    subs_.push_back(std::move(s));
    save();
}
void Library::unsubscribe(const std::string& publisher, const std::string& package, const std::string& branch) {
    subs_.erase(std::remove_if(subs_.begin(), subs_.end(), [&](auto& s) { return s.publisher == publisher && s.package == package && s.branch == branch; }), subs_.end());
    save();
}
void Library::pin(const std::string& package, const std::string& branch, const std::string& version) {
    for (auto& s : subs_) if (s.package == package && s.branch == branch) { s.policy = "pin"; s.pinned = version; save(); return; }
    throw Error(Err::Repository, "not subscribed");
}
void Library::unpin(const std::string& package, const std::string& branch) {
    for (auto& s : subs_) if (s.package == package && s.branch == branch) { s.policy = "notify"; s.pinned.clear(); save(); return; }
    throw Error(Err::Repository, "not subscribed");
}

BranchPointer readPointer(tuf::Repository& repo, const tuf::Session& session, release::TargetSource& source, const std::string& package, const std::string& branch) {
    auto doc = json::parse(fetchTarget(repo, session, source, package + "/branches/" + branch + ".json"), nullptr, false);
    if (doc.is_discarded() || !doc.is_object() || !doc.contains("revision") || !doc["revision"].is_number_integer()) throw Error(Err::Malformed, "the branch pointer is malformed");
    return {doc["revision"], doc.value("version", ""), doc.value("release", ""), doc.value("previous", ""), doc.value("withdrawn", "")};
}

std::vector<Update> Library::updates(tuf::Repository& repo, const tuf::Session& session, release::TargetSource& source, const PackageStore& store,
                                     const std::string& package, const std::string& branch) {
    std::vector<Update> out;
    for (auto& s : subs_) {
        if (!package.empty() && (s.package != package || s.branch != branch)) continue;
        auto pointer = readPointer(repo, session, source, s.package, s.branch);
        if (pointer.revision < s.lastRevision)
            throw Error(Err::BadVersion, "the branch for " + s.package + " went back to revision " + std::to_string(pointer.revision) + " after " + std::to_string(s.lastRevision) + " was seen", s.package, pointer.revision);
        if (pointer.revision != s.lastRevision) { s.lastRevision = pointer.revision; save(); }
        if (pointer.version.empty()) continue;                       // withdrawn: nothing to offer
        auto receipt = store.receipt({s.publisher, s.package, s.branch});
        Update u{s, receipt ? receipt->version : "", pointer.version, pointer.release, false};
        if (s.policy == "pin") { u.blockedByPin = pointer.version != s.pinned; u.available = s.pinned; }
        if (u.available != u.installed) out.push_back(std::move(u));
    }
    return out;
}

namespace {
Review reviewOf(const Fetched& f, const std::string& package, const std::string& version) {
    Review r{package, version, f.pkg.publisher, f.pkg.kind, permissionsOf(f.pkg), f.resolved.artifact.file, ""};
    r.digest = tuf::sha256Hex(json{{"package", package}, {"version", version}, {"publisher", r.publisher}, {"kind", r.kind}, {"permissions", r.permissions},
                                    {"artifact", r.artifact}, {"build", f.resolved.build.sha256}, {"release", f.lock.value("digest", "")}}.dump());
    return r;
}
}
Review reviewRelease(tuf::Repository& repo, const tuf::Session& session, release::ReleaseReader& reader, release::TargetSource& source, const std::string& package, const std::string& version) {
    return reviewOf(fetchRelease(repo, session, reader, source, package, version), package, version);
}

void downloadUpdate(const Update& u,tuf::Repository& repo,const tuf::Session& session,release::ReleaseReader& reader,
                    release::TargetSource& source,const fs::path& staging) {
    auto f=fetchRelease(repo,session,reader,source,u.subscription.package,u.available);
    if(f.pkg.publisher!=u.subscription.publisher || f.lock.value("digest","")!=u.release)
        throw Error(Err::Repository,"Subscription publisher or release changed");
    f.lock.erase("digest");
    if(tuf::sha256Hex(tuf::canonical(tuf::parse(f.lock.dump())))!=u.release)
        throw Error(Err::Repository,"Release lock digest mismatch");
    if(!u.installed.empty())release::requireUpgrade(u.installed,u.available);
    release::reportTotal((uint64_t)f.resolved.build.length);
    release::reportLog("Downloading update " + u.subscription.package + " " + u.available);
    release::Stager(repo,source,staging).stage(f.resolved.build);
    release::reportLog("Downloaded " + u.subscription.package + " " + u.available + "; install it from the library");
}

namespace {
Payload payloadOf(const Fetched& f, const fs::path& file) {
    Payload payload;
    payload.file = file; payload.fileName = f.resolved.artifact.file; payload.digest = f.resolved.build.sha256;
    auto custom = tuf::parse(f.resolved.build.custom.empty() ? "{}" : f.resolved.build.custom);
    auto* inv = custom.get("inventory");
    if (!inv || inv->kind != tuf::Value::Arr) throw Error(Err::Malformed, "the build carries no signed inventory");
    for (auto& i : inv->a) {
        auto* path = i.get("path"); auto* size = i.get("size"); auto* sum = i.get("sha256");
        if (!path || !size || !sum || path->kind != tuf::Value::Str || size->kind != tuf::Value::Int || sum->kind != tuf::Value::Str) throw Error(Err::Malformed, "bad inventory entry");
        payload.inventory.push_back({path->s, (uint64_t)size->i, sum->s});
    }
    payload.entry = !f.resolved.artifact.entry.empty() ? f.resolved.artifact.entry : f.pkg.entry;
    return payload;
}
}

RepairReport repairRelease(PackageStore& store, tuf::Repository& repo, const tuf::Session& session, release::ReleaseReader& reader, release::TargetSource& source,
                           const PackageId& id, const fs::path& staging, bool replaceEdits) {
    auto r = store.receipt(id);
    if (!r) throw Error(Err::Storage, "not installed");
    if (store.liveLeases(id) > 0) throw Error(Err::Storage, "Close the application first");
    auto f = fetchRelease(repo, session, reader, source, id.package, r->version);
    if (f.pkg.publisher != id.publisher || f.resolved.build.sha256 != r->digest) throw Error(Err::Repository, "this is not the version that is installed", id.package);
    release::reportTotal((uint64_t)f.resolved.build.length);
    release::reportLog("Getting a clean copy of " + id.package + " " + r->version + " (" + release::byteText((uint64_t)f.resolved.build.length) + ")");
    release::Stager stager(repo, source, staging);
    auto staged = stager.stage(f.resolved.build);
    auto report = store.repair(id, f.pkg, payloadOf(f, staged.file), replaceEdits);
    stager.discard(f.resolved.build);
    for (auto& p : report.restored) release::reportLog("Put back " + p);
    for (auto& p : report.setAside) release::reportLog("Moved away " + p);
    return report;
}

Activation installRelease(PackageStore& store, tuf::Repository& repo, const tuf::Session& session, release::ReleaseReader& reader, release::TargetSource& source,
                          const std::string& package, const std::string& branch, const std::string& version, const fs::path& staging, bool allowDowngrade, const std::string& approvedReview, const fs::path& folder, const fs::path& keep) {
    auto f = fetchRelease(repo, session, reader, source, package, version);
    if (!approvedReview.empty() && reviewOf(f, package, version).digest != approvedReview)
        throw Error(Err::Stale, "this release changed since you reviewed it. Review it again", package);
    PackageId id{f.pkg.publisher, package, branch};
    if (auto current = store.receipt(id); current && !allowDowngrade) release::requireUpgrade(current->version, version);
    release::reportTotal((uint64_t)f.resolved.build.length);
    release::reportLog("Downloading " + package + " " + version + " (" + release::byteText((uint64_t)f.resolved.build.length) + ")");
    release::Stager stager(repo, source, staging);
    auto staged = stager.stage(f.resolved.build);
    release::reportLog("Downloaded and verified " + f.resolved.artifact.file);
    auto payload = payloadOf(f, staged.file);
    uint64_t unpacked = 0;
    for (auto& i : payload.inventory) unpacked += i.size;
    release::reportInstallTotal(unpacked ? unpacked : (uint64_t)f.resolved.build.length);
    release::reportLog("Installing " + std::to_string(payload.inventory.size()) + " files (" + release::byteText(unpacked) + ")");
    auto result = store.install(id, f.pkg, payload, [&] {
        if(auto current=store.receipt(id);current&&!allowDowngrade) release::requireUpgrade(current->version,version);
        repo.revalidate(f.resolved.manifest);
        repo.revalidate(f.resolved.build);
        source.commitCheck();
    }, folder);
    if (!keep.empty() && tuf::validLogicalPath(f.resolved.build.path)) {   // failing to keep it is no reason to undo the installation
        std::error_code ec;
        auto to = keep / fs::u8path(f.resolved.build.path);
        fs::create_directories(to.parent_path(), ec);
        fs::rename(staged.file, to, ec);
    }
    stager.discard(f.resolved.build);
    if (release::current) {                                  // a single file is copied, not unpacked: count it here
        auto s = release::current->snapshot();
        if (s.installed < s.installTotal) release::reportInstalled(s.installTotal - s.installed);
    }
    release::reportLog(result == Activation::Active ? "Installed " + package + " " + version
                                                    : "Downloaded " + package + " " + version + "; it is applied when the application exits");
    return result;
}

// ---- launch --------------------------------------------------------------------------
namespace {
fs::path ackFile(const PackageStore& s, const PackageId& id) { return s.slotPath(id) / "ack.json"; }
std::vector<std::string> acknowledged(const PackageStore& s, const PackageId& id) {
    std::error_code ec;
    if (!fs::exists(ackFile(s, id), ec)) return {};
    auto doc = json::parse(slurp(ackFile(s, id)), nullptr, false);
    std::vector<std::string> out;
    if (doc.is_object()) for (auto& p : doc.value("permissions", json::array())) if (p.is_string()) out.push_back(p.get<std::string>());
    return out;
}
}

void Launcher::acknowledge(const PackageId& id,const std::string& version,const std::vector<std::string>& permissions) {
    auto guard=store_.lockSlot(id);
    auto r = store_.receipt(id);
    if (!r) throw LaunchError(LaunchError::NotInstalled, "not installed");
    if(!version.empty()&&(version!=r->version||permissions!=r->permissions))
        throw LaunchError(LaunchError::ReviewRequired,"The installed release changed. Review it again.");
    writeAtomic(ackFile(store_, id), json{{"permissions", r->permissions}, {"version", r->version}}.dump());
}

Running Launcher::start(const LaunchRequest& req) {
    if (req.origin != Origin::Local) throw LaunchError(LaunchError::Blocked, "a link or a draft can open a review, never start an application");
    SlotGuard guard;
    try { guard = store_.lockSlot(req.id); } catch (const Error& e) { throw LaunchError(LaunchError::StartFailed, e.what()); }   // an update commit and a launch never interleave
    auto r = store_.receipt(req.id);
    if (!r) throw LaunchError(LaunchError::NotInstalled, "this package is not installed");
    if (acknowledged(store_, req.id) != r->permissions)
        throw LaunchError(LaunchError::ReviewRequired, "this version asks for permissions you have not reviewed");
    if (r->launch.empty()) throw LaunchError(LaunchError::Blocked, "this package has no launch profile");
    auto launch = json::parse(r->launch, nullptr, false);
    std::string wanted = req.profile.empty() ? launch.value("default", "") : req.profile;
    std::vector<std::string> args;
    bool found = false;
    for (auto& p : launch["profiles"]) if (p.value("id", "") == wanted) { found = true; for (auto& a : p["args"]) args.push_back(a); }
    if (!found) throw LaunchError(LaunchError::UnknownProfile, "no launch profile named " + wanted);
    fs::path entry;
    try { entry = store_.entryPath(req.id); }            // verifies every file first: a changed binary never starts
    catch (const Error& e) { throw LaunchError(LaunchError::Changed, e.what()); }
    auto cwd = store_.versionDir(req.id, r->version);
    auto data = store_.dataDir(req.id);
#ifdef _WIN32
    auto quote = [](const std::wstring& a) {
        std::wstring out = L"\"";
        size_t slashes = 0;
        for (wchar_t c : a) {
            if (c == L'\\') { ++slashes; continue; }
            if (c == L'"') { out.append(slashes * 2 + 1, L'\\'); out += L'"'; }
            else { out.append(slashes, L'\\'); out += c; }
            slashes = 0;
        }
        out.append(slashes * 2, L'\\');
        return out + L"\"";
    };
    std::wstring cmd = quote(entry.wstring());
    for (auto& a : args) cmd += L" " + quote(fs::u8path(a).wstring());
    wchar_t root[MAX_PATH]; GetEnvironmentVariableW(L"SystemRoot", root, MAX_PATH);
    std::wstring env;                                    // a clean slate: no Crane tokens, no inherited secrets
    auto add = [&](const std::wstring& k, const std::wstring& v) { env += k + L"=" + v; env.push_back(L'\0'); };
    add(L"SystemRoot", root); add(L"PATH", std::wstring(root) + L"\\system32");
    add(L"TEMP", (data / "tmp").wstring()); add(L"TMP", (data / "tmp").wstring());
    add(L"CRANE_APP_DATA", data.wstring()); add(L"CRANE_APP_VERSION", std::wstring(r->version.begin(), r->version.end()));
    env.push_back(L'\0');
    std::error_code ec;
    fs::create_directories(data / "tmp", ec);
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW, env.data(), cwd.c_str(), &si, &pi))
        throw LaunchError(LaunchError::StartFailed, "the application could not be started");
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    long pid = (long)pi.dwProcessId;
#else
    std::error_code ec;
    fs::create_directories(data / "tmp", ec);
    pid_t child = ::fork();
    if (child < 0) throw LaunchError(LaunchError::StartFailed, "the application could not be started");
    if (child == 0) {
        if (::chdir(cwd.c_str()) != 0) _exit(127);
        std::vector<std::string> envs = {"PATH=/usr/bin:/bin", "TMPDIR=" + (data / "tmp").string(), "CRANE_APP_DATA=" + data.string(), "CRANE_APP_VERSION=" + r->version};
        std::vector<char*> envp; for (auto& e : envs) envp.push_back(e.data()); envp.push_back(nullptr);
        std::vector<std::string> argvS = {entry.string()}; for (auto& a : args) argvS.push_back(a);
        std::vector<char*> argv; for (auto& a : argvS) argv.push_back(a.data()); argv.push_back(nullptr);
        ::execve(entry.c_str(), argv.data(), envp.data());
        _exit(127);
    }
    long pid = (long)child;
#endif
    return {pid, store_.acquire(req.id, pid)};
}

bool Launcher::stop(const PackageId&, long pid, std::chrono::milliseconds wait, bool force) {
#ifdef _WIN32
    struct Ctx { DWORD pid; };
    Ctx ctx{(DWORD)pid};
    EnumWindows([](HWND h, LPARAM l) -> BOOL { DWORD p = 0; GetWindowThreadProcessId(h, &p); if (p == ((Ctx*)l)->pid) PostMessageW(h, WM_CLOSE, 0, 0); return TRUE; }, (LPARAM)&ctx);
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, (DWORD)pid);
    if (!h) return true;                                  // already gone
    bool ended = WaitForSingleObject(h, (DWORD)wait.count()) == WAIT_OBJECT_0;
    if (!ended && force) { TerminateProcess(h, 1); ended = WaitForSingleObject(h, 5000) == WAIT_OBJECT_0; }
    CloseHandle(h);
    return ended;
#else
    ::kill((pid_t)pid, SIGTERM);
    auto deadline = std::chrono::steady_clock::now() + wait;
    while (std::chrono::steady_clock::now() < deadline) {
        int st; if (::waitpid((pid_t)pid, &st, WNOHANG) != 0) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (force) { ::kill((pid_t)pid, SIGKILL); int st; ::waitpid((pid_t)pid, &st, 0); return true; }
    return false;
#endif
}
}
