// PR 05 tests for the recovery bootstrap and start-at-login registration. The bootstrap runs as a real
// process against a scratch installation: it must recover an interrupted trial first, start only what the
// installation verified, fall back to the recorded previous version, refuse otherwise, and register the
// login stub only in a test-only registry location.
// usage: crane_bootstrap_tests <CraneBootstrap.exe> <payload executable> <CraneLauncher.exe>
#include "slots.hpp"
#include "json.hpp"
#include <chrono>
#include <fstream>
#include <iostream>
#include <sstream>
#include <sodium.h>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
using namespace crane::launcher;
namespace fs = std::filesystem;
using json = nlohmann::json;
using namespace std::chrono_literals;

static int checks = 0;
#define CHECK(cond) do { ++checks; if (!(cond)) throw std::runtime_error(std::string(__FILE__ ":") + std::to_string(__LINE__) + ": " #cond); } while (0)
struct SimulatedCrash : std::exception {};

static fs::path bootstrap, payload, launcherExe, base;
static int counter = 0;

static std::string slurp(const fs::path& p) { std::ifstream in(p, std::ios::binary); return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()); }
static void put(const fs::path& p, const std::string& s) { fs::create_directories(p.parent_path()); std::ofstream(p, std::ios::binary) << s; }
static std::string narrow(const fs::path& p) { auto u = p.u8string(); return {(const char*)u.data(), u.size()}; }   // what the launcher reports as "path"

// Command-line quoting for children of the test, mirroring the stub's own rules.
static std::string quoted(const std::string& a) {
    bool need = a.empty() || a.find_first_of(" \t\"") != a.npos;
    if (!need) return a;
    std::string q = "\"";
    size_t back = 0;
    for (char c : a) {
        if (c == '\\') { ++back; continue; }
        if (c == '"') { q.append(back * 2 + 1, '\\'); q += '"'; back = 0; continue; }
        q.append(back, '\\'); back = 0;
        q += c;
    }
    if (back) q.append(back * 2, '\\');
    return q += '"';
}

struct Run { int code = -1; std::string out, err; fs::path outFile; };
static Run run(const fs::path& exe, const std::vector<std::string>& args) {
    Run r;
    auto outPath = base / ("run-out-" + std::to_string(++counter)), errPath = base / ("run-err-" + std::to_string(counter));
    r.outFile = outPath;
#ifdef _WIN32
    std::string cmd = "\"" + exe.string() + "\"";
    for (auto& a : args) cmd += " " + quoted(a);
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    HANDLE out = CreateFileW(outPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    HANDLE err = CreateFileW(errPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(out != INVALID_HANDLE_VALUE && err != INVALID_HANDLE_VALUE);
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = out; si.hStdError = err; si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    std::wstring wcmd(cmd.begin(), cmd.end());
    CHECK(CreateProcessW(nullptr, wcmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi));
    CloseHandle(out); CloseHandle(err);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = (DWORD)-1;
    GetExitCodeProcess(pi.hProcess, &code);
    r.code = (int)code;
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
#else
    pid_t pid = ::fork();
    if (pid == 0) {
        int out = ::open(outPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        int err = ::open(errPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        ::dup2(out, 1); ::dup2(err, 2);
        std::vector<char*> argv{const_cast<char*>(exe.c_str())};
        for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        ::execv(exe.c_str(), argv.data());
        _exit(127);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    r.code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
#endif
    r.out = slurp(outPath);
    r.err = slurp(errPath);
    return r;
}

// The stub prints one JSON line before it reports or waits; the detached launcher adds a second one later.
static json firstLine(const std::string& s) {
    std::istringstream in(s);
    for (std::string line; std::getline(in, line); ) if (!line.empty()) return json::parse(line);
    throw std::runtime_error("no output");
}

// A launcher slot payload: the real executable under the kind's entry name plus a data file that differs per
// version, so damage is observable.
static std::string entry() {
#ifdef _WIN32
    return "CraneLauncher.exe";
#else
    return "CraneLauncher";
#endif
}
static fs::path slotSource(const std::string& version) {
    auto dir = base / ("src-" + version + "-" + std::to_string(++counter));
    fs::create_directories(dir);
    fs::copy_file(payload, dir / entry(), fs::copy_options::overwrite_existing);
    put(dir / "data" / "version.txt", version);
    return dir;
}
struct World {
    fs::path root;
    std::unique_ptr<Installation> inst;
    World() {
        root = base / ("w" + std::to_string(++counter));
        inst = std::make_unique<Installation>(root, Owner::User, 1);
    }
    void launcher(const std::string& version) { inst->install("launcher", {version, 1, 1}, slotSource(version)); }
    void activate(const std::string& version) { ProcessProbe p(entry(), {"--help"}, 20s); inst->activate("launcher", version, p); }
    void damage(const std::string& version) {
        std::fstream f(root / "slots" / "launcher" / version / "data" / "version.txt", std::ios::binary | std::ios::in | std::ios::out);
        f.put('X');                                                    // one recorded file no longer matches
    }
};

static void startsCurrent() {
    World w;
    w.launcher("1.0.0");
    w.activate("1.0.0");
    auto r = run(bootstrap, {"--root", w.root.string(), "--help"});
    CHECK(r.code == 0);
    auto line = firstLine(r.out);
    CHECK(line["started"] == "1.0.0" && line["source"] == "current");
    // the launcher's own exit code comes through unchanged
    r = run(bootstrap, {"--root", w.root.string(), "--profile", (base / "no-engine").string(), "status"});
    CHECK(r.code == 5);                                                // cranectl reports ENGINE_NOT_RUNNING with exit 5
}

static void loginStartsDetached() {
    World w;
    w.launcher("1.0.0");
    w.activate("1.0.0");
    auto profile = base / ("login-engine-" + std::to_string(++counter));
    auto r = run(bootstrap, {"--root", w.root.string(), "--profile", profile.string(), "--login"});
    CHECK(r.code == 0);
    auto line = firstLine(r.out);
    auto pid = line["pid"].get<long long>();
    CHECK(line["started"] == "1.0.0" && pid > 0);
    // the detached launcher serves the profile: wait for its hello on the inherited stdout
    json serving;
    auto deadline = std::chrono::steady_clock::now() + 20s;
    while (serving.is_null() && std::chrono::steady_clock::now() < deadline) {
        std::ifstream in(r.outFile);
        for (std::string l; std::getline(in, l); ) if (l.find("\"serving\"") != std::string::npos) serving = json::parse(l);
        if (serving.is_null()) std::this_thread::sleep_for(50ms);
    }
    CHECK(!serving.is_null() && serving["serving"] == true);
    // nothing may outlive the test
#ifdef _WIN32
    HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, (DWORD)pid);
    CHECK(h != nullptr);
    TerminateProcess(h, 0);
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
#else
    ::kill((pid_t)pid, SIGTERM);
#endif
}

static void recoversTrial() {
    World w;
    w.launcher("1.0.0");
    w.activate("1.0.0");
    w.launcher("1.1.0");
    // interrupt a trial after it was recorded: current is still 1.0.0 and active.json carries the trial
    Installation::failpoint = [](const char* point) { if (std::string(point) == "trial-written") throw SimulatedCrash(); };
    bool crashed = false;
    try { w.activate("1.1.0"); } catch (const SimulatedCrash&) { crashed = true; }
    Installation::failpoint = nullptr;
    CHECK(crashed && w.inst->active().trial.has_value());
    auto r = run(bootstrap, {"--root", w.root.string(), "--help"});
    CHECK(r.code == 0 && firstLine(r.out)["started"] == "1.0.0");
    Installation after(w.root, Owner::User, 1);
    CHECK(!after.active().trial.has_value());                          // the stub finished the interrupted trial
    CHECK(after.active().current.at("launcher") == "1.0.0");
}

static void fallsBack() {
    World w;
    w.launcher("1.0.0");
    w.activate("1.0.0");
    w.launcher("1.1.0");
    w.activate("1.1.0");
    w.damage("1.1.0");
    auto r = run(bootstrap, {"--root", w.root.string(), "--help"});
    CHECK(r.code == 0);
    auto line = firstLine(r.out);
    CHECK(line["started"] == "1.0.0" && line["source"] == "previous");
    CHECK(line["reason"].get<std::string>().find("1.1.0") != std::string::npos);
    // a damaged current over a damaged previous refuses instead of starting anything
    w.damage("1.0.0");
    CHECK(run(bootstrap, {"--root", w.root.string(), "--help"}).code == 11);
    // the same refusal when there is no previous at all
    World alone;
    alone.launcher("1.0.0");
    alone.activate("1.0.0");
    alone.damage("1.0.0");
    CHECK(run(bootstrap, {"--root", alone.root.string(), "--help"}).code == 11);
}

static void reportsNothing() {
    auto empty = base / ("empty-" + std::to_string(++counter));
    auto r = run(bootstrap, {"--root", empty.string(), "--smoke-test"});
    CHECK(r.code == 10);
    CHECK(firstLine(r.out)["installed"] == false);
    CHECK(run(bootstrap, {"--root", empty.string()}).code == 10);      // a plain start reports the same condition
}

static void loginRegistration() {
    auto home = base / ("login-" + std::to_string(++counter));
    auto args = [&](const std::string& action, const std::string& extra = {}) {
        std::vector<std::string> a = {"--profile", (home / "home").string(), "login-start", action};
        if (!extra.empty()) a.push_back(extra);
        return a;
    };
    auto registered = [&](const fs::path& homeDir) { return homeDir / "home" / "bootstrap" / "bootstrap.bin"; };
#ifdef _WIN32
    // The tests never write the real Run key: both the subkey and the value name are overridden.
    std::string subkey = "Software\\CraneBootstrapTest-" + std::to_string(GetCurrentProcessId());
    _putenv_s("CRANE_LOGIN_RUN_SUBKEY", subkey.c_str());
    _putenv_s("CRANE_LOGIN_VALUE_NAME", "CraneTest");
    auto data = [&]() -> std::wstring {
        HKEY key = nullptr;
        CHECK(RegOpenKeyExW(HKEY_CURRENT_USER, std::wstring(subkey.begin(), subkey.end()).c_str(), 0, KEY_READ, &key) == ERROR_SUCCESS);
        wchar_t buf[1400] = {};
        DWORD size = sizeof buf;
        LONG rc = RegQueryValueExW(key, L"CraneTest", nullptr, nullptr, (LPBYTE)buf, &size);
        RegCloseKey(key);
        if (rc != ERROR_SUCCESS) return {};
        return std::wstring(buf, size / sizeof(wchar_t));
    };
    auto r = run(launcherExe, args("status"));
    CHECK(r.code == 0 && json::parse(r.out)["registered"] == false);
    // install with an explicit bootstrap path: the file is copied through replaceBootstrap, then registered
    r = run(launcherExe, args("install", bootstrap.string()));
    CHECK(r.code == 0 && json::parse(r.out)["registered"] == true);
    CHECK(slurp(registered(home)) == slurp(bootstrap));                // exact bytes, digest-checked on the way in
    auto value = data();
    CHECK(value.substr(0, 2) == L"\"" && value.find(L"\" --login") != std::wstring::npos);
    CHECK(value.find(std::wstring(registered(home).string().begin(), registered(home).string().end())) != std::wstring::npos);
    CHECK(value.find(L"--root") != std::wstring::npos);                // a custom profile root is passed through
    r = run(launcherExe, args("status"));
    CHECK(r.code == 0 && json::parse(r.out)["path"] == narrow(registered(home)));
    // install without a path finds the bootstrap beside the running launcher executable
    auto second = base / ("login-" + std::to_string(++counter));
    r = run(launcherExe, {"--profile", (second / "home").string(), "login-start", "install"});
    CHECK(r.code == 0 && fs::exists(registered(second)));
    // remove unregisters, and a refused install registers nothing
    r = run(launcherExe, args("remove"));
    CHECK(r.code == 0 && json::parse(r.out)["registered"] == false);
    CHECK(data().empty());
    r = run(launcherExe, args("install", (base / "missing-bootstrap.bin").string()));
    CHECK(r.code != 0 && data().empty());
    RegDeleteTreeW(HKEY_CURRENT_USER, std::wstring(subkey.begin(), subkey.end()).c_str());
    _putenv_s("CRANE_LOGIN_RUN_SUBKEY", "");
    _putenv_s("CRANE_LOGIN_VALUE_NAME", "");
#else
    // The desktop registration cannot run here; exercise the same command shape against a scratch location.
    setenv("XDG_CONFIG_HOME", (home / "config").c_str(), 1);
    auto r = run(launcherExe, args("status"));
    CHECK(r.code == 0 && json::parse(r.out)["registered"] == false);
    r = run(launcherExe, args("install", bootstrap.string()));
    CHECK(r.code == 0 && fs::exists(registered(home)));
    r = run(launcherExe, args("status"));
    CHECK(r.code == 0 && json::parse(r.out)["registered"] == true);
    r = run(launcherExe, args("remove"));
    CHECK(r.code == 0 && json::parse(r.out)["registered"] == false);
    unsetenv("XDG_CONFIG_HOME");
#endif
}

int main(int argc, char** argv) {
    if (argc < 4) { std::cerr << "usage: crane_bootstrap_tests <CraneBootstrap> <payload executable> <CraneLauncher>\n"; return 2; }
    if (sodium_init() < 0) return 1;
    try {
        bootstrap = fs::absolute(argv[1]);
        payload = fs::absolute(argv[2]);
        launcherExe = fs::absolute(argv[3]);
        base = fs::canonical(fs::temp_directory_path()) / ("CraneBootstrap-" + std::to_string(randombytes_random()));
        fs::create_directories(base);
        startsCurrent();
        loginStartsDetached();
        recoversTrial();
        fallsBack();
        reportsNothing();
        loginRegistration();
        std::error_code ec; fs::remove_all(base, ec);
        std::cout << checks << " checks passed\n";
    } catch (const std::exception& e) { std::cerr << "FAILED: " << e.what() << "\n"; return 1; }
    return 0;
}
