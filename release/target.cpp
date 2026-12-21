#include "target.hpp"
#include "codec.hpp"
#include "download.hpp"
#include <algorithm>
#include <cstdlib>
#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#elif defined(__linux__)
#include <gnu/libc-version.h>
#include <sys/utsname.h>
#endif

namespace crane::release {

const char* name(SelectError e) {
    switch (e) {
        case SelectError::NoCompatibleTarget: return "NO_COMPATIBLE_TARGET";
        case SelectError::AmbiguousTarget: return "AMBIGUOUS_TARGET";
        case SelectError::UnsupportedHost: return "UNSUPPORTED_HOST";
        case SelectError::InvalidArtifact: return "INVALID_ARTIFACT";
    }
    return "UNKNOWN";
}

namespace {
[[noreturn]] void invalid(const std::string& why) { throw SelectException(SelectError::InvalidArtifact, why); }

std::vector<unsigned long> parts(const std::string& v) {
    if (v.empty()) invalid("empty version");
    std::vector<unsigned long> out;
    size_t at = 0;
    for (;;) {
        auto end = v.find('.', at);
        auto part = v.substr(at, end == std::string::npos ? std::string::npos : end - at);
        if (part.empty() || part.size() > 9 || part.find_first_not_of("0123456789") != std::string::npos) invalid("bad version: " + v);
        out.push_back(std::stoul(part));
        if (end == std::string::npos) return out;
        at = end + 1;
    }
}
bool oneOf(const std::string& v, std::initializer_list<const char*> options) {
    return std::any_of(options.begin(), options.end(), [&](const char* o) { return v == o; });
}
}

int compareVersions(const std::string& a, const std::string& b) {
    auto x = parts(a), y = parts(b);
    for (size_t i = 0; i < std::max(x.size(), y.size()); ++i) {
        auto l = i < x.size() ? x[i] : 0ul, r = i < y.size() ? y[i] : 0ul;
        if (l != r) return l < r ? -1 : 1;
    }
    return 0;
}

HostFacts detectHost() {
    HostFacts h;
#if defined(_WIN32)
    h.os = "windows";
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    if (auto fn = (RtlGetVersionFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")) {
        OSVERSIONINFOW v{sizeof v};
        if (fn(&v) == 0) h.osVersion = std::to_string(v.dwMajorVersion) + "." + std::to_string(v.dwMinorVersion) + "." + std::to_string(v.dwBuildNumber);
    }
    USHORT process = 0, native = 0;   // the machine's CPU, not an emulated process's
    using IsWow64Process2Fn = BOOL(WINAPI*)(HANDLE, USHORT*, USHORT*);
    if (auto fn = (IsWow64Process2Fn)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "IsWow64Process2"); fn && fn(GetCurrentProcess(), &process, &native)) {
        h.arch = native == 0xAA64 ? "arm64" : native == 0x8664 ? "x64" : "unsupported";
    } else {
        SYSTEM_INFO si; GetNativeSystemInfo(&si);
        h.arch = si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64 ? "x64" : si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64 ? "arm64" : "unsupported";
    }
#elif defined(__APPLE__)
    h.os = "macos";
    char buf[64]; size_t n = sizeof buf;
    if (sysctlbyname("kern.osproductversion", buf, &n, nullptr, 0) == 0) h.osVersion = buf;
    int arm = 0; size_t an = sizeof arm;
    h.arch = (sysctlbyname("hw.optional.arm64", &arm, &an, nullptr, 0) == 0 && arm) ? "arm64" : "x64";
#elif defined(__linux__)
    h.os = "linux";
    utsname u{};
    if (uname(&u) == 0) { std::string m = u.machine; h.arch = m == "x86_64" ? "x64" : (m == "aarch64" || m == "arm64") ? "arm64" : "unsupported"; }
#if defined(__GLIBC__)
    h.libc = "glibc"; h.libcVersion = gnu_get_libc_version();
#else
    h.libc = "musl";
#endif
#else
    h.os = "unsupported"; h.arch = "unsupported";
#endif
    return h;
}

Selection selectTarget(const HostFacts& host, const std::vector<Artifact>& artifacts) {
    if (!oneOf(host.os, {"windows", "macos", "linux"}) || !oneOf(host.arch, {"x64", "arm64"}))
        throw SelectException(SelectError::UnsupportedHost, "Crane has no builds for " + host.os + " on " + host.arch);
    struct Candidate { size_t index; int exact; };   // exact: 1 for the host's own architecture, 0 for universal
    std::vector<Candidate> ok;
    std::vector<std::string> reasons;
    for (size_t i = 0; i < artifacts.size(); ++i) {
        auto& a = artifacts[i];
        auto label = a.file.empty() ? a.os + "/" + a.arch : a.file;
        if (!oneOf(a.os, {"windows", "macos", "linux"}) || !oneOf(a.arch, {"x64", "arm64", "universal"})) invalid("unknown target in " + label);
        if (a.arch == "universal" && a.os != "macos") invalid("universal is only valid on macOS: " + label);
        if ((a.os == "linux") != (!a.libc.empty()) || (a.libc.empty() != a.minLibc.empty())) invalid("libc fields must be present exactly on Linux artifacts: " + label);
        if (a.os == "linux" && !oneOf(a.libc, {"glibc", "musl"})) invalid("unknown libc in " + label);
        if (a.os != host.os) { reasons.push_back(label + ": built for " + a.os); continue; }
        if (a.arch != "universal" && a.arch != host.arch) {
            reasons.push_back(label + ": built for " + a.arch + (host.allowEmulation ? "" : ", emulation is off"));
            continue;
        }
        if (!a.minOs.empty()) {
            if (host.osVersion.empty() || compareVersions(host.osVersion, a.minOs) < 0) { reasons.push_back(label + ": needs OS " + a.minOs + " or newer"); continue; }
        }
        if (a.os == "linux") {
            if (a.libc != host.libc) { reasons.push_back(label + ": needs " + a.libc + ", host has " + (host.libc.empty() ? "unknown" : host.libc)); continue; }
            if (host.libcVersion.empty() || compareVersions(host.libcVersion, a.minLibc) < 0) { reasons.push_back(label + ": needs " + a.libc + " " + a.minLibc + " or newer"); continue; }
        }
        ok.push_back({i, a.arch == host.arch ? 1 : 0});
    }
    if (ok.empty()) throw SelectException(SelectError::NoCompatibleTarget, "No build in this release can start on this device", reasons);
    int best = 0;
    for (auto& c : ok) best = std::max(best, c.exact);
    std::vector<size_t> top;
    for (auto& c : ok) if (c.exact == best) top.push_back(c.index);
    // The same component for the same target twice is a publisher error. Never pick one by position.
    std::vector<std::string> byComponent;
    for (auto i : top) {
        auto& c = artifacts[i].component;
        if (std::find(byComponent.begin(), byComponent.end(), c) != byComponent.end())
            throw SelectException(SelectError::AmbiguousTarget, "Two builds claim the same target", {artifacts[i].file});
        byComponent.push_back(c);
    }
    auto base = std::find_if(top.begin(), top.end(), [&](size_t i) { return artifacts[i].component.empty(); });
    if (base == top.end()) throw SelectException(SelectError::NoCompatibleTarget, "The release has no base build for this device", reasons);
    return {*base, best ? "native " + host.arch + " build" : "universal build"};
}

namespace {
// One signed statement of what an archive contains. Paths follow the exact rules extraction enforces, so
// producer, client and archive reader cannot disagree.
std::vector<InventoryFile> parseInventory(const tuf::Value& v, const std::string& label) {
    if (v.kind != tuf::Value::Arr) invalid("inventory must be an array: " + label);
    std::vector<InventoryFile> out;
    for (auto& item : v.a) {
        if (item.kind != tuf::Value::Obj) invalid("inventory entry must be an object: " + label);
        InventoryFile f;
        bool havePath = false, haveSum = false, haveLength = false;
        for (size_t k = 0; k < item.keys.size(); ++k) {
            auto& key = item.keys[k]; auto& val = item.a[k];
            if (key == "length") {
                if (val.kind != tuf::Value::Int || val.i < 0) invalid("inventory length must be a non-negative integer: " + label);
                f.length = (uint64_t)val.i; haveLength = true;
            } else {
                if (val.kind != tuf::Value::Str) invalid("inventory field must be text: " + label);
                if (key == "path") { f.path = val.s; havePath = true; }
                else if (key == "sha256") { f.sha256 = val.s; haveSum = true; }
                else invalid("unknown inventory field " + key);
            }
        }
        if (!havePath || !haveSum || !haveLength) invalid("inventory entry needs path, sha256 and length: " + label);
        if (f.sha256.size() != 64 || f.sha256.find_first_not_of("0123456789abcdef") != std::string::npos)
            invalid("inventory sha256 must be 64 lower-case hex characters: " + label);
        if (!f.path.empty() && f.path.back() == '/') invalid("inventory paths name files: " + label);
        out.push_back(std::move(f));
    }
    std::vector<InventoryEntry> check;
    for (auto& f : out) check.push_back({f.path, f.length, false, false});
    try { validateInventory(check); } catch (const tuf::Error& e) { invalid(std::string("inventory: ") + e.what()); }
    return out;
}
}

std::vector<Artifact> parseArtifacts(const std::string& jsonText) {
    tuf::Value v;
    try { v = tuf::parse(jsonText); } catch (const tuf::Error& e) { invalid(std::string("artifact list: ") + e.what()); }
    if (v.kind != tuf::Value::Arr || v.a.empty() || v.a.size() > 64) invalid("artifact list must hold 1 to 64 entries");
    static const char* const allowed[] = {"os", "arch", "min_os", "libc", "min_libc", "file", "entry", "component", "inventory"};
    std::vector<Artifact> out;
    for (auto& item : v.a) {
        if (item.kind != tuf::Value::Obj) invalid("artifact must be an object");
        auto label = [&] {
            for (size_t k = 0; k < item.keys.size(); ++k)
                if (item.keys[k] == "file" && item.a[k].kind == tuf::Value::Str) return item.a[k].s;
            return std::string();
        }();
        Artifact a;
        for (size_t k = 0; k < item.keys.size(); ++k) {
            if (std::none_of(std::begin(allowed), std::end(allowed), [&](const char* n) { return item.keys[k] == n; })) invalid("unknown artifact field " + item.keys[k]);
            auto& key = item.keys[k];
            if (key == "inventory") { a.inventory = parseInventory(item.a[k], label); continue; }
            if (item.a[k].kind != tuf::Value::Str || item.a[k].s.size() > 512) invalid("artifact field must be short text: " + key);
            auto& val = item.a[k].s;
            if (key == "os") a.os = val; else if (key == "arch") a.arch = val; else if (key == "min_os") a.minOs = val;
            else if (key == "libc") a.libc = val; else if (key == "min_libc") a.minLibc = val; else if (key == "file") a.file = val;
            else if (key == "entry") a.entry = val; else a.component = val;
        }
        if (a.os.empty() || a.arch.empty() || a.file.empty()) invalid("artifact needs os, arch and file");
        if (!a.inventory.empty() && std::none_of(a.inventory.begin(), a.inventory.end(), [&](const InventoryFile& f) { return f.path == a.entry; }))
            invalid("entry must be one of the inventory paths: " + a.file);
        out.push_back(std::move(a));
    }
    return out;
}
}
