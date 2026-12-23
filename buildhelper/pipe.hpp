#pragma once
// How the launcher finds the background program: a pipe named after the folder both live in. No other includes, because
// the launcher starts once for every compile and has to be small.
#include <windows.h>
#include <string>

namespace bh {
inline std::wstring pipeName(std::wstring home) {
    while (!home.empty() && (home.back() == L'\\' || home.back() == L'/')) home.pop_back();
    unsigned long long h = 14695981039346656037ull;
    for (wchar_t c : home) { if (c >= L'A' && c <= L'Z') c += 32; if (c == L'/') c = L'\\'; h = (h ^ c) * 1099511628211ull; }
    wchar_t b[64]; swprintf_s(b, L"\\\\.\\pipe\\build-helper-%016llx", h); return b;
}
inline bool readAll(HANDLE h, void* out, DWORD n) { for (auto* b = (char*)out; n;) { DWORD got = 0; if (!ReadFile(h, b, n, &got, nullptr) || !got) return false; b += got; n -= got; } return true; }
inline bool writeAll(HANDLE h, const void* in, DWORD n) { for (auto* b = (const char*)in; n;) { DWORD put = 0; if (!WriteFile(h, b, n, &put, nullptr) || !put) return false; b += put; n -= put; } return true; }
inline bool readFrame(HANDLE h, std::string& s) { DWORD n; if (!readAll(h, &n, 4) || n > (1u << 30)) return false; s.resize(n); return !n || readAll(h, s.data(), n); }
inline bool writeFrame(HANDLE h, const std::string& s) { DWORD n = (DWORD)s.size(); return writeAll(h, &n, 4) && writeAll(h, s.data(), n); }
inline HANDLE openPipe(const std::wstring& name, DWORD patience) {
    for (auto until = GetTickCount64() + patience;;) {
        HANDLE h = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (h != INVALID_HANDLE_VALUE) return h;
        if (GetLastError() != ERROR_PIPE_BUSY || GetTickCount64() > until) return nullptr;
        WaitNamedPipeW(name.c_str(), 200);
    }
}
}
