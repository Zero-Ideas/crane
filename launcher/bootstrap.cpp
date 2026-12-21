// The recovery stub that lives at <root>/bootstrap/bootstrap.bin. It changes nothing: it first finishes or
// abandons an interrupted trial, then starts the active launcher slot; if that slot no longer matches its
// recorded hashes it starts the recorded previous version instead, and refuses when neither is intact.
// Everything after its own flags goes to the launcher and the stub returns the launcher's exit code.
// Its own exit codes: 10 nothing is installed, 11 no version could start, 12 usage.
#include "slots.hpp"
#include "json.hpp"
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sodium.h>
#include <string>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

constexpr int NothingInstalled = 10, CannotStart = 11, BadUsage = 12;

[[noreturn]] void usage() {
    std::cerr << "usage: CraneBootstrap [--root DIR] [--login] [--smoke-test] [launcher arguments...]\n";
    std::exit(BadUsage);
}

fs::path defaultRoot() {
#ifdef _WIN32
    PWSTR dir = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &dir))) return {};
    fs::path p = fs::path(dir) / "Crane" / "Launcher";
    CoTaskMemFree(dir);
    return p;
#else
    const char* x = std::getenv("XDG_DATA_HOME");
    fs::path base = x && *x ? fs::path(x) : fs::path(std::getenv("HOME") ? std::getenv("HOME") : ".") / ".local" / "share";
    return base / "Crane" / "Launcher";
#endif
}

// The profile database schema from the SQLite header (user_version, big endian at offset 60). The stub links
// no database: an absent or unreadable file counts as the oldest schema, and a slot that needs a newer one is
// then refused instead of started.
int64_t profileSchema(const fs::path& db) {
    char header[100] = {};
    std::ifstream in(db, std::ios::binary);
    in.read(header, sizeof header);
    if (in.gcount() != (std::streamsize)sizeof header || std::memcmp(header, "SQLite format 3", 16) != 0) return 1;
    return ((int64_t)(unsigned char)header[60] << 24) | ((int64_t)(unsigned char)header[61] << 16) |
           ((int64_t)(unsigned char)header[62] << 8) | (unsigned char)header[63];
}

// A slot records its files and hashes but no entry, so the kind's fixed entry name applies (the same one the
// launcher's start command and the signed manifests use).
std::string entryFor() {
    std::string name = "CraneLauncher";
#ifdef _WIN32
    name += ".exe";
#endif
    return name;
}

// The recorded range of a slot, for the schema check that resolve() applies only to the current version.
crane::launcher::SlotInfo slotRecord(const fs::path& slot) {
    std::ifstream in(slot / "slot.json", std::ios::binary);
    if (!in) throw crane::launcher::Error(crane::launcher::Code::BadSlot, "slot has no slot.json: " + slot.string());
    auto doc = json::parse(in, nullptr, false);
    if (doc.is_discarded() || !doc.is_object())
        throw crane::launcher::Error(crane::launcher::Code::BadSlot, "slot.json is unreadable: " + slot.string());
    return {doc.value("version", ""), doc.value("schema_min", (int64_t)1), doc.value("schema_max", (int64_t)1)};
}

#ifdef _WIN32
// Windows command-line quoting: wrap arguments that hold spaces, tabs or quotes, and double the backslashes
// that precede a quote or trail a quoted argument.
std::wstring wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }   // argv text, like every other launcher input
std::wstring quoted(const std::string& a) {
    if (!a.empty() && a.find_first_of(" \t\"") == a.npos) return wide(a);
    std::wstring q = L"\"";
    size_t back = 0;
    for (char c : a) {
        if (c == '\\') { ++back; continue; }
        if (c == '"') { q.append(back * 2 + 1, '\\'); q += L'"'; back = 0; continue; }
        q.append(back, '\\'); back = 0;
        q += wide(std::string(1, c));
    }
    if (back) q.append(back * 2, '\\');
    return q += L'"';
}

struct Child {
    HANDLE process = nullptr, thread = nullptr;
    bool ok() const { return process != nullptr; }
};
Child start(const fs::path& exe, const std::vector<std::string>& args) {
    std::wstring cmd = L"\"" + exe.wstring() + L"\"";
    for (auto& a : args) cmd += L" " + quoted(a);
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES;                 // the launcher shares the stub's console and redirects
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) return {};
    return {pi.hProcess, pi.hThread};
}
long long pidOf(const Child& c) { return (long long)GetProcessId(c.process); }
int waited(Child c) {
    int code = CannotStart;
    if (WaitForSingleObject(c.process, INFINITE) == WAIT_OBJECT_0) {
        DWORD exit = 0;
        GetExitCodeProcess(c.process, &exit);
        code = (int)exit;
    }
    CloseHandle(c.process);
    CloseHandle(c.thread);
    return code;
}
void detached(Child c) { CloseHandle(c.process); CloseHandle(c.thread); }
#else
struct Child {
    pid_t pid = -1;
    bool ok() const { return pid > 0; }
};
Child start(const fs::path& exe, const std::vector<std::string>& args) {
    pid_t pid = ::fork();
    if (pid != 0) return {pid};                     // parent, or -1 when fork failed
    std::vector<char*> argv{const_cast<char*>(exe.c_str())};
    for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    ::execv(exe.c_str(), argv.data());
    _exit(127);
}
long long pidOf(const Child& c) { return (long long)c.pid; }
int waited(Child c) {
    int status = 0;
    if (::waitpid(c.pid, &status, 0) < 0 || !WIFEXITED(status)) return CannotStart;
    return WEXITSTATUS(status);
}
void detached(Child) {}                             // the launcher keeps running on its own
#endif
}

int main(int argc, char** argv) try {
    if (sodium_init() < 0) { std::cerr << "CraneBootstrap: initialization failed\n"; return CannotStart; }
    fs::path root;
    bool login = false, smoke = false;
    std::vector<std::string> pass;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--root") {
            if (i + 1 >= argc || !*argv[i + 1]) usage();
            root = fs::absolute(fs::u8path(argv[++i]));
        } else if (a == "--login") login = true;
        else if (a == "--smoke-test") smoke = true;
        else pass.push_back(a);
    }
    if (root.empty()) {
        root = defaultRoot();
        if (root.empty()) { std::cerr << "CraneBootstrap: cannot locate the default installation root. Use --root DIR\n"; return CannotStart; }
    }
    auto schema = profileSchema(root / "profile" / "journal.db");
    // recover() finishes or abandons a crash-interrupted trial before anything starts. Safe at every start.
    crane::launcher::Installation inst(root, crane::launcher::Owner::User, schema);
    inst.recover();
    auto active = inst.active();

    if (smoke) {   // CTest and the update trial check the installation without starting anything
        if (!active.current.count("launcher")) {
            std::cout << json{{"installed", false}}.dump() << std::endl;
            return NothingInstalled;
        }
        try {
            inst.resolve("launcher");
            std::cout << json{{"installed", true}, {"version", active.current.at("launcher")}}.dump() << std::endl;
            return 0;
        } catch (const crane::launcher::Error& e) {
            std::cout << json{{"installed", true}, {"damaged", crane::launcher::name(e.code)}, {"error", e.what()}}.dump() << std::endl;
            return CannotStart;
        }
    }

    std::string version, source, reason;
    fs::path slot;
    if (!active.current.count("launcher")) {
        std::cerr << "CraneBootstrap: no launcher is installed under " << root.string() << "\n";
        return NothingInstalled;
    }
    try {
        slot = inst.resolve("launcher");                        // rechecks every recorded file hash
        version = active.current.at("launcher");
        source = "current";
    } catch (const crane::launcher::Error& e) {
        // Fall back only on a damaged slot. A schema refusal means rollback would lose data: fail closed.
        if (e.code != crane::launcher::Code::BadSlot) {
            std::cerr << "CraneBootstrap: version " << active.current.at("launcher") << " cannot start (" << e.what() << ")\n";
            return CannotStart;
        }
        auto previous = active.previous.find("launcher");
        if (previous == active.previous.end() || !inst.hasSlot("launcher", previous->second)) {
            std::cerr << "CraneBootstrap: version " << active.current.at("launcher") << " cannot start (" << e.what()
                      << ") and no previous version is intact\n";
            return CannotStart;
        }
        slot = inst.root() / "slots" / "launcher" / previous->second;
        auto record = slotRecord(slot);
        if (schema < record.schemaMin || schema > record.schemaMax) {
            std::cerr << "CraneBootstrap: version " << previous->second << " cannot read profile schema " << schema << "\n";
            return CannotStart;
        }
        version = previous->second;
        source = "previous";
        reason = std::string("version ") + active.current.at("launcher") + " failed verification (" + e.what() + ")";
    }
    auto exe = slot / entryFor();
    if (!fs::is_regular_file(exe)) {
        std::cerr << "CraneBootstrap: the recorded entry is missing from version " << version << "\n";
        return CannotStart;
    }
    auto args = pass;
    if (login) args.push_back("--login");
    auto child = start(exe, args);
    if (!child.ok()) {
        std::cerr << "CraneBootstrap: cannot start version " << version << " from " << slot.string() << "\n";
        return CannotStart;
    }
    json report = {{"started", version}, {"source", source}};
    if (!reason.empty()) report["reason"] = reason;
    if (login) report["pid"] = pidOf(child);
    std::cout << report.dump() << std::endl;
    if (login) { detached(child); return 0; }                   // the launcher serves its profile headless
    return waited(child);
} catch (const std::exception& e) {
    std::cerr << "CraneBootstrap: " << e.what() << "\n";
    return CannotStart;
}
