// bhcc: stands in front of a compiler in a build and lets Build Helper decide where the work is done.
//
//   bhcc <compiler> <arguments>          compiles on a helper, or here once there is room. Anything else (a link, nvcc) runs here
//   bhcc run [--gpu] [--with FILE].. [--out FILE].. [--limit SECONDS] -- <program> <arguments>
//                                        runs a test on a helper that allows it, or here
//   bhcc --jobs                          how many jobs to give ninja (-j) with the helpers that are there now
//
// It must never break a build: without Build Helper it just runs the command, a sensible number at a time.
#include "pipe.hpp"
#include <algorithm>
#include <cstdio>
#include <vector>
#include <fcntl.h>
#include <io.h>

static std::string utf8(const std::wstring& s) { int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), 0, 0, 0, 0); std::string o(n, 0); WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), o.data(), n, 0, 0); return o; }
static void put(std::string& s, const std::string& t) { DWORD n = (DWORD)t.size(); s.append((char*)&n, 4); s += t; }
static std::wstring var(const wchar_t* n) { DWORD k = GetEnvironmentVariableW(n, nullptr, 0); if (!k) return {}; std::wstring s(k, 0); s.resize(GetEnvironmentVariableW(n, s.data(), k)); return s; }
// The command line after its first `skip` words, exactly as it was written.
static wchar_t* rest(int skip) {
    wchar_t* p = GetCommandLineW();
    while (skip--) { bool in = false; while (*p && (in || (*p != L' ' && *p != L'\t'))) { if (*p == L'"') in = !in; ++p; } while (*p == L' ' || *p == L'\t') ++p; }
    return p;
}
static std::wstring named;                                      // a test given by its place, which Windows wouldn't look for everywhere
static int runHere(wchar_t* line) {
    STARTUPINFOW si{sizeof si}; PROCESS_INFORMATION pi{}; fflush(stdout);
    if (!CreateProcessW(named.empty() ? nullptr : named.c_str(), line, nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) { fwprintf(stderr, L"bhcc: cannot start %s (error %lu)\n", line, GetLastError()); return 127; }
    WaitForSingleObject(pi.hProcess, INFINITE); DWORD rc = 1; GetExitCodeProcess(pi.hProcess, &rc); return (int)rc;
}
static int alone(wchar_t* line) {                               // no Build Helper: as many at once as there are threads
    int n = std::clamp((int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS), 1, 64); HANDLE h[64];
    for (int i = 0; i < n; ++i) h[i] = CreateMutexW(nullptr, FALSE, (L"Local\\bhcc-" + std::to_wstring(i)).c_str());
    WaitForMultipleObjects(n, h, FALSE, INFINITE); return runHere(line);
}
int wmain(int argc, wchar_t** argv) {
    if (argc < 2) { fputs("Usage: bhcc <compiler> <arguments>, bhcc run -- <program>, or bhcc --jobs\n", stderr); return 2; }
    auto home = var(L"BUILD_HELPER_HOME");
    if (home.empty()) { std::wstring self(32768, 0); self.resize(GetModuleFileNameW(nullptr, self.data(), 32768)); for (int i = 0; i < 2; ++i) self.resize(self.find_last_of(L'\\') == std::wstring::npos ? 0 : self.find_last_of(L'\\')); home = self; }
    HANDLE pipe = bh::openPipe(bh::pipeName(home), 15000);
    std::wstring first = argv[1];
    if (first == L"--jobs") {
        std::string r; if (!pipe || !bh::writeFrame(pipe, "J") || !bh::readFrame(pipe, r)) r = std::to_string(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
        puts(r.c_str()); return 0;
    }
    bool program = first == L"run"; int skip = 1;
    if (program) { for (skip = 2; skip < argc && wcscmp(argv[skip], L"--"); ++skip) {} if (++skip >= argc) { fputs("bhcc run: put -- in front of the program\n", stderr); return 2; }
        for (auto* end : {L"", L".exe"}) { wchar_t full[32768]; auto n = std::wstring(argv[skip]) + end; auto a = GetFullPathNameW(n.c_str(), 32768, full, nullptr) ? GetFileAttributesW(full) : INVALID_FILE_ATTRIBUTES; if (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY)) { named = full; break; } } }
    std::string ask = program ? "R" : "C";
    std::wstring cwd(32768, 0); cwd.resize(GetCurrentDirectoryW(32768, cwd.data())); put(ask, utf8(cwd));
    if (!program) for (auto* v : {L"INCLUDE", L"EXTERNAL_INCLUDE", L"CL", L"_CL_", L"VSLANG"}) put(ask, utf8(var(v)));
    for (int i = program ? 2 : 1; i < argc; ++i) put(ask, utf8(argv[i]));
    std::string r;
    if (!pipe || !bh::writeFrame(pipe, ask) || !bh::readFrame(pipe, r) || r.empty()) { if (pipe) CloseHandle(pipe); return alone(rest(skip)); }
    if (r[0] == 'D') {                                         // done elsewhere: exit code, output, errors
        DWORD rc, n; memcpy(&rc, &r[1], 4); memcpy(&n, &r[5], 4);
        _setmode(1, _O_BINARY); _setmode(2, _O_BINARY); fwrite(&r[9], 1, n, stdout); fflush(stdout); fwrite(r.data() + 9 + n, 1, r.size() - 9 - n, stderr); return (int)rc;
    }
    // Its place here is given back when this program ends, however it ends.
    int rc = runHere(rest(skip)); bh::writeFrame(pipe, "E"); return rc;
}
