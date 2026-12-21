#include "slots.hpp"
#include "json.hpp"
#include <algorithm>
#include <chrono>
#include <fstream>
#include <sodium.h>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace crane::launcher {
using json = nlohmann::json;

const char* name(Code c) {
    switch (c) {
        case Code::ExternalOwner: return "EXTERNAL_OWNER";
        case Code::BadSlot: return "BAD_SLOT";
        case Code::InvalidInput: return "INVALID_INPUT";
        case Code::TrialFailed: return "TRIAL_FAILED";
        case Code::RollbackBlocked: return "ROLLBACK_BLOCKED";
        case Code::Storage: return "STORAGE";
        case Code::NothingToRollBack: return "NOTHING_TO_ROLL_BACK";
    }
    return "UNKNOWN";
}

namespace {
[[noreturn]] void fail(Code c, const std::string& m) { throw Error(c, m); }
void hit(const char* point) { if (Installation::failpoint) Installation::failpoint(point); }

std::string hex(const unsigned char* d, size_t n) {
    static const char digits[] = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) { s += digits[d[i] >> 4]; s += digits[d[i] & 15]; }
    return s;
}
std::string randomId() { unsigned char b[8]; randombytes_buf(b, sizeof b); return hex(b, sizeof b); }
std::string sha256File(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) fail(Code::BadSlot, "cannot read " + p.string());
    crypto_hash_sha256_state st;
    crypto_hash_sha256_init(&st);
    std::vector<char> buf(1 << 20);
    while (in) {
        in.read(buf.data(), (std::streamsize)buf.size());
        if (in.gcount() > 0) crypto_hash_sha256_update(&st, (const unsigned char*)buf.data(), (unsigned long long)in.gcount());
    }
    unsigned char d[32];
    crypto_hash_sha256_final(&st, d);
    return hex(d, 32);
}
void syncPath(const fs::path& p) {
#ifdef _WIN32
    HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) fail(Code::Storage, "cannot sync " + p.string());
    bool ok = FlushFileBuffers(h) != 0;
    CloseHandle(h);
    if (!ok) fail(Code::Storage, "cannot flush " + p.string());
#else
    int fd = ::open(p.c_str(), O_RDONLY);
    if (fd < 0) fail(Code::Storage, "cannot sync " + p.string());
    bool ok = ::fsync(fd) == 0;
    ::close(fd);
    if (!ok) fail(Code::Storage, "cannot flush " + p.string());
#endif
}
bool validName(const std::string& s) {
    if (s.empty() || s.size() > 64 || s == "." || s == "..") return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'; });
}
bool validKind(const std::string& k) { return k == "launcher" || k == "core"; }

std::map<std::string, std::pair<int64_t, std::string>> listFiles(const fs::path& dir) {
    std::map<std::string, std::pair<int64_t, std::string>> out;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(dir, ec); it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) fail(Code::BadSlot, "cannot list " + dir.string());
        auto st = it->symlink_status();
        if (fs::is_symlink(st)) fail(Code::BadSlot, "links are not allowed in a slot: " + it->path().string());
        if (fs::is_directory(st)) continue;
        if (!fs::is_regular_file(st)) fail(Code::BadSlot, "special file in slot: " + it->path().string());
        auto rel = fs::relative(it->path(), dir).generic_string();
        if (rel == "slot.json") continue;
        out[rel] = {(int64_t)fs::file_size(it->path()), sha256File(it->path())};
    }
    return out;
}
}

Installation::Installation(fs::path root, Owner owner, int64_t schema) : root_(std::move(root)), owner_(owner), schema_(schema) {
    std::error_code ec;
    fs::create_directories(root_ / "slots", ec);
    fs::create_directories(root_ / "profile", ec);
    fs::create_directories(root_ / "bootstrap", ec);
    if (ec) fail(Code::Storage, "cannot create the installation folder");
}
void Installation::requireUserOwned() const {
    if (owner_ != Owner::User) fail(Code::ExternalOwner, "this installation is managed by the operating system. Use its package manager");
}

void Installation::write(const fs::path& file, const std::string& bytes) {
    auto tmp = file; tmp += ".tmp-" + randomId();
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), (std::streamsize)bytes.size());
        out.flush();
        if (!out) { out.close(); std::error_code ec; fs::remove(tmp, ec); fail(Code::Storage, "cannot write " + file.string()); }
    }
    syncPath(tmp);
    std::error_code ec;
    fs::rename(tmp, file, ec);                       // the atomic step
    if (ec) { fs::remove(tmp, ec); fail(Code::Storage, "cannot replace " + file.string()); }
}

Active Installation::active() const {
    Active a;
    auto file = root_ / "active.json";
    std::error_code ec;
    if (!fs::exists(file, ec)) return a;
    std::ifstream in(file, std::ios::binary);
    auto doc = json::parse(in, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) fail(Code::Storage, "active.json is unreadable");
    a.generation = doc.value("generation", 0);
    json current = doc.value("current", json::object()), previous = doc.value("previous", json::object());   // locals: items() must not outlive its owner
    for (auto& [k, v] : current.items()) if (v.is_string()) a.current[k] = v.get<std::string>();
    for (auto& [k, v] : previous.items()) if (v.is_string()) a.previous[k] = v.get<std::string>();
    if (doc.contains("trial") && doc["trial"].is_object()) {
        auto& t = doc["trial"];
        a.trial = Trial{t.value("id", ""), t.value("kind", ""), t.value("candidate", ""), t.value("previous", "")};
    }
    return a;
}
void Installation::save(const Active& a) {
    json doc = {{"generation", a.generation}, {"current", a.current}, {"previous", a.previous}};
    if (a.trial) doc["trial"] = {{"id", a.trial->id}, {"kind", a.trial->kind}, {"candidate", a.trial->candidate}, {"previous", a.trial->previous}};
    write(root_ / "active.json", doc.dump(2));
}

namespace {
// Checks a slot against its own record and refuses anything undeclared.
SlotInfo verifySlot(const fs::path& dir) {
    std::ifstream in(dir / "slot.json", std::ios::binary);
    if (!in) fail(Code::BadSlot, "slot has no slot.json: " + dir.string());
    auto doc = json::parse(in, nullptr, false);
    if (doc.is_discarded() || !doc.is_object() || !doc.contains("files") || !doc["files"].is_object()) fail(Code::BadSlot, "slot.json is unreadable");
    SlotInfo info;
    info.version = doc.value("version", "");
    info.schemaMin = doc.value("schema_min", 1);
    info.schemaMax = doc.value("schema_max", 1);
    auto actual = listFiles(dir);
    if (actual.size() != doc["files"].size()) fail(Code::BadSlot, "slot contents differ from its record");
    for (auto& [rel, entry] : doc["files"].items()) {
        auto it = actual.find(rel);
        if (it == actual.end()) fail(Code::BadSlot, "slot is missing " + rel);
        if (it->second.first != entry.value("size", -1) || it->second.second != entry.value("sha256", "")) fail(Code::BadSlot, "file changed after installation: " + rel);
    }
    return info;
}
}

void Installation::install(const std::string& kind, const SlotInfo& info, const fs::path& sourceDir) {
    requireUserOwned();
    if (!validKind(kind) || !validName(info.version)) fail(Code::InvalidInput, "bad kind or version");
    if (info.schemaMin < 1 || info.schemaMax < info.schemaMin) fail(Code::InvalidInput, "bad schema range");
    auto target = slotDir(kind, info.version);
    std::error_code ec;
    if (fs::exists(target, ec)) fail(Code::InvalidInput, "this version is already installed. Slots are immutable");
    auto parent = root_ / "slots" / kind;
    fs::create_directories(parent, ec);
    auto tmp = parent / (".tmp-" + randomId());                    // same volume as the destination, so the final rename is atomic
    fs::create_directories(tmp, ec);
    try {
        auto before = listFiles(sourceDir);                         // refuses links and special files
        json files = json::object();
        for (auto& [rel, meta] : before) {
            auto dst = tmp / fs::path(rel);
            fs::create_directories(dst.parent_path(), ec);
            fs::copy_file(sourceDir / fs::path(rel), dst, fs::copy_options::none, ec);
            if (ec) fail(Code::Storage, "cannot copy " + rel + ": " + ec.message());
            if (sha256File(dst) != meta.second) fail(Code::BadSlot, "copy of " + rel + " does not match its source");
            files[rel] = {{"size", meta.first}, {"sha256", meta.second}};
        }
        hit("installed-copy");
        json record = {{"version", info.version}, {"schema_min", info.schemaMin}, {"schema_max", info.schemaMax}, {"files", files}};
        write(tmp / "slot.json", record.dump(2));
        verifySlot(tmp);                                            // verified before it can ever be started
        hit("before-publish");
        fs::rename(tmp, target, ec);
        if (ec) fail(Code::Storage, "cannot publish the slot: " + ec.message());
        hit("after-publish");
    } catch (...) {
        std::error_code ignore;
        fs::remove_all(tmp, ignore);
        throw;
    }
}

void Installation::adopt(const fs::path& exe, const SlotInfo& info, const std::string& entryName) {
    requireUserOwned();
    if (!validName(entryName)) fail(Code::InvalidInput, "bad entry name");
    auto stage = root_ / ("adopt-" + randomId());
    std::error_code ec;
    fs::create_directories(stage, ec);
    struct Cleanup { fs::path p; ~Cleanup() { std::error_code e; fs::remove_all(p, e); } } cleanup{stage};
    fs::copy_file(exe, stage / entryName, fs::copy_options::none, ec);   // a copy: the portable file is never moved or edited
    if (ec) fail(Code::Storage, "cannot copy the portable executable: " + ec.message());
    install("core", info, stage);
    auto a = active();
    a.previous["core"] = a.current.count("core") ? a.current["core"] : std::string();
    if (a.previous["core"].empty()) a.previous.erase("core");
    a.current["core"] = info.version;
    a.trial.reset();
    ++a.generation;
    hit("before-commit");
    save(a);
    hit("after-commit");
}

void Installation::activate(const std::string& kind, const std::string& version, HealthProbe& probe) {
    requireUserOwned();
    if (!validKind(kind) || !validName(version)) fail(Code::InvalidInput, "bad kind or version");
    auto dir = slotDir(kind, version);
    auto info = verifySlot(dir);
    if (schema_ < info.schemaMin || schema_ > info.schemaMax) fail(Code::InvalidInput, "this version cannot read the current profile database");
    auto a = active();
    auto old = a.current.count(kind) ? a.current[kind] : std::string();
    if (old == version) return;
    Trial t{randomId(), kind, version, old};
    auto trialState = a;
    trialState.trial = t;
    ++trialState.generation;
    save(trialState);                                              // current is untouched. This only records that a trial is running
    hit("trial-written");
    bool healthy = false;
    try { healthy = probe.run(dir, kind, t.id); } catch (...) { healthy = false; }
    hit("probe-done");
    if (!healthy) {
        a.generation = trialState.generation + 1;
        a.trial.reset();
        save(a);
        fail(Code::TrialFailed, "version " + version + " did not become healthy. " + (old.empty() ? "Nothing was active before." : "Version " + old + " is still active."));
    }
    a.previous[kind] = old;
    if (old.empty()) a.previous.erase(kind);
    a.current[kind] = version;
    a.trial.reset();
    a.generation = trialState.generation + 1;
    hit("before-commit");
    save(a);                                                        // the commit point
    hit("after-commit");
}

void Installation::rollback(const std::string& kind) {
    requireUserOwned();
    if (!validKind(kind)) fail(Code::InvalidInput, "bad kind");
    auto a = active();
    if (!a.previous.count(kind) || !a.current.count(kind)) fail(Code::NothingToRollBack, "there is no earlier version to return to");
    auto prev = a.previous[kind];
    auto info = verifySlot(slotDir(kind, prev));
    if (schema_ < info.schemaMin || schema_ > info.schemaMax)
        fail(Code::RollbackBlocked, "version " + prev + " cannot read the profile as newer versions left it. Rolling back would lose data");
    std::swap(a.previous[kind], a.current[kind]);
    a.trial.reset();
    ++a.generation;
    hit("before-commit");
    save(a);
    hit("after-commit");
}

void Installation::recover() {
    requireUserOwned();
    std::error_code ec;
    for (auto& kind : {"launcher", "core"}) {
        auto parent = root_ / "slots" / kind;
        if (!fs::exists(parent, ec)) continue;
        for (auto& e : fs::directory_iterator(parent, ec))
            if (e.path().filename().string().rfind(".tmp-", 0) == 0) fs::remove_all(e.path(), ec);       // unpublished installs
    }
    for (auto& e : fs::directory_iterator(root_, ec)) {
        auto n = e.path().filename().string();
        if (n.rfind("adopt-", 0) == 0 || n.find(".tmp-") != std::string::npos) fs::remove_all(e.path(), ec);
    }
    auto a = active();
    if (a.trial) {                       // a trial never changed `current`, so abandoning it restores exactly the last committed state
        a.trial.reset();
        ++a.generation;
        save(a);
    }
}

bool Installation::hasSlot(const std::string& kind, const std::string& version) const {
    if (!validKind(kind) || !validName(version)) return false;
    try { verifySlot(slotDir(kind, version)); return true; } catch (const Error&) { return false; }
}

fs::path Installation::resolve(const std::string& kind) const {
    auto a = active();
    auto it = a.current.find(kind);
    if (it == a.current.end()) fail(Code::BadSlot, "no " + kind + " is installed");
    auto dir = slotDir(kind, it->second);
    auto info=verifySlot(dir);
    if(schema_<info.schemaMin||schema_>info.schemaMax)
        fail(Code::RollbackBlocked,"Read-only repair required. The active build cannot read profile schema "+std::to_string(schema_));
    return dir;
}

void Installation::prune() {
    requireUserOwned();
    auto a = active();
    std::error_code ec;
    for (auto& kind : {"launcher", "core"}) {
        auto parent = root_ / "slots" / kind;
        if (!fs::exists(parent, ec)) continue;
        for (auto& e : fs::directory_iterator(parent, ec)) {
            auto v = e.path().filename().string();
            bool keep = (a.current.count(kind) && a.current.at(kind) == v) || (a.previous.count(kind) && a.previous.at(kind) == v) || v.rfind(".tmp-", 0) == 0;
            if (!keep) fs::remove_all(e.path(), ec);
        }
    }
}

void Installation::replaceBootstrap(const std::string& bytes, const std::string& expectedSha256) {
    requireUserOwned();
    unsigned char d[32];
    crypto_hash_sha256(d, (const unsigned char*)bytes.data(), bytes.size());
    if (hex(d, 32) != expectedSha256) fail(Code::InvalidInput, "bootstrap bytes do not match the expected digest");
    std::error_code ec;
    if (fs::exists(bootstrap(), ec)) fs::copy_file(bootstrap(), root_ / "bootstrap" / "bootstrap.prev", fs::copy_options::overwrite_existing, ec);
    hit("bootstrap-backup");
    write(bootstrap(), bytes);
}

bool ProcessProbe::run(const fs::path& slot, const std::string& kind, const std::string& trialId) {
    auto exe = slot / entry;
#ifdef _WIN32
    std::wstring cmd = L"\"" + exe.wstring() + L"\"";
    for (auto& a : args) cmd += L" " + std::wstring(a.begin(), a.end());
    SetEnvironmentVariableW(L"CRANE_TRIAL_ID", std::wstring(trialId.begin(), trialId.end()).c_str());
    SetEnvironmentVariableW(L"CRANE_TRIAL_KIND", std::wstring(kind.begin(), kind.end()).c_str());
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    BOOL started = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, slot.c_str(), &si, &pi);
    SetEnvironmentVariableW(L"CRANE_TRIAL_ID", nullptr);
    SetEnvironmentVariableW(L"CRANE_TRIAL_KIND", nullptr);
    if (!started) return false;
    bool healthy = false;
    if (WaitForSingleObject(pi.hProcess, (DWORD)timeout.count()) == WAIT_OBJECT_0) {
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        healthy = code == 0;
    } else TerminateProcess(pi.hProcess, 1);                     // only the process this probe started
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return healthy;
#else
    pid_t pid = ::fork();
    if (pid < 0) return false;
    if (pid == 0) {
        setenv("CRANE_TRIAL_ID", trialId.c_str(), 1);
        setenv("CRANE_TRIAL_KIND", kind.c_str(), 1);
        if (::chdir(slot.c_str()) != 0) _exit(127);
        std::vector<char*> argv{const_cast<char*>(exe.c_str())};
        for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        ::execv(exe.c_str(), argv.data());
        _exit(127);
    }
    auto deadline = std::chrono::steady_clock::now() + timeout;
    int status = 0;
    for (;;) {
        auto r = ::waitpid(pid, &status, WNOHANG);
        if (r == pid) return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if (r < 0) return false;
        if (std::chrono::steady_clock::now() > deadline) { ::kill(pid, SIGKILL); ::waitpid(pid, &status, 0); return false; }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
#endif
}
}
