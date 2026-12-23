#include "util.hpp"
#include <zlib.h>

namespace bh {
std::wstring wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring out(n, 0); MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n); return out;
}
std::string utf8(const std::wstring& s) {
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string out(n, 0); WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n, nullptr, nullptr); return out;
}
std::string lower(std::string s) { for (auto& c : s) if (c >= 'A' && c <= 'Z') c += 32; return s; }
std::string hex(const std::string& r) { std::string s(r.size() * 2 + 1, 0); sodium_bin2hex(s.data(), s.size(), (const unsigned char*)r.data(), r.size()); s.pop_back(); return s; }
std::string unhex(const std::string& t) {
    std::string out(t.size() / 2, 0); size_t n = 0;
    if (t.size() % 2 || sodium_hex2bin((unsigned char*)out.data(), out.size(), t.data(), t.size(), nullptr, &n, nullptr) || n != out.size()) return {};
    return out;
}
Hash hashOf(const std::string& d) { Hash h(32, 0); crypto_generichash((unsigned char*)h.data(), 32, (const unsigned char*)d.data(), d.size(), nullptr, 0); return h; }
std::string randomBytes(size_t n) { std::string s(n, 0); randombytes_buf(s.data(), n); return s; }
int64_t now() { return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }
double seconds(Clock::duration d) { return std::chrono::duration<double>(d).count(); }

std::optional<std::string> slurp(const fs::path& p) {
    Handle f(CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    LARGE_INTEGER size;
    if (!f || !GetFileSizeEx(f.h, &size)) return {};
    std::string out((size_t)size.QuadPart, 0);
    for (size_t at = 0; at < out.size();) {
        DWORD got = 0;
        if (!ReadFile(f.h, out.data() + at, (DWORD)std::min<size_t>(out.size() - at, 1 << 26), &got, nullptr)) return {};
        if (!got) { out.resize(at); break; }
        at += got;
    }
    return out;
}
void spill(const fs::path& p, const std::string& data) {
    static std::atomic<uint32_t> count{0};
    auto temp = p; temp += L"." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(++count) + L".tmp";
    {
        Handle f(CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
        need(bool(f), "Cannot write " + utf8(p.filename()) + ": " + systemError());
        for (size_t at = 0; at < data.size();) {
            DWORD put = 0;
            if (!WriteFile(f.h, data.data() + at, (DWORD)std::min<size_t>(data.size() - at, 1 << 26), &put, nullptr)) {
                auto why = systemError(); f = {}; DeleteFileW(temp.c_str());
                throw std::runtime_error("Cannot write " + utf8(p.filename()) + ": " + why);
            }
            at += put;
        }
    }
    for (int k = 0;; ++k) {                                    // a reader has it open for a moment
        if (MoveFileExW(temp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING)) return;
        auto code = GetLastError();
        if (k >= 40 || (code != ERROR_ACCESS_DENIED && code != ERROR_SHARING_VIOLATION)) {
            DeleteFileW(temp.c_str()); throw std::runtime_error("Cannot replace " + utf8(p.filename()) + ": " + systemError(code));
        }
        Sleep(10);
    }
}
std::string squeeze(const std::string& d) {
    uLongf n = compressBound((uLong)d.size());
    std::string out(8 + n, 0); uint64_t raw = d.size(); std::memcpy(out.data(), &raw, 8);
    need(compress2((Bytef*)out.data() + 8, &n, (const Bytef*)d.data(), (uLong)d.size(), 1) == Z_OK, "Cannot compress");
    out.resize(8 + n); return out;
}
std::string expand(const std::string& z, size_t limit) {
    uint64_t raw = 0; need(z.size() >= 8, "Damaged data"); std::memcpy(&raw, z.data(), 8);
    need(raw <= limit, "Too much data");
    std::string out((size_t)raw, 0); uLongf n = (uLongf)raw;
    char none; need(uncompress(raw ? (Bytef*)out.data() : (Bytef*)&none, &n, (const Bytef*)z.data() + 8, (uLong)(z.size() - 8)) == Z_OK && n == raw, "Damaged data");
    return out;
}
std::string systemError(DWORD code) {
    wchar_t* text = nullptr;
    DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0, (wchar_t*)&text, 0, nullptr);
    std::wstring s(text ? text : L"", n); if (text) LocalFree(text);
    while (!s.empty() && (s.back() <= L' ' || s.back() == L'.')) s.pop_back();
    return utf8(s) + " (" + std::to_string(code) + ")";
}
// The DLLs a program loads from its own folder, by reading its import table.
void imports(const fs::path& exe, std::set<std::wstring>& found) {
    auto t = slurp(exe); if (!t || t->size() < 0x200) return; const auto& d = *t;
    auto u32 = [&](size_t a) { uint32_t v = 0; if (a + 4 <= d.size()) std::memcpy(&v, d.data() + a, 4); return v; };
    size_t pe = u32(0x3c); if (u32(pe) != 0x4550) return; uint16_t sections = (uint16_t)u32(pe + 6), optional = (uint16_t)u32(pe + 20); size_t table = pe + 24 + optional;
    auto at = [&](uint32_t rva) -> size_t { for (int i = 0; i < sections; ++i) { size_t s = table + 40 * i; uint32_t va = u32(s + 12), n = u32(s + 16), raw = u32(s + 20); if (rva >= va && rva < va + n) return raw + rva - va; } return 0; };
    struct Table { int entry, step, nameAt; };
    for (auto [entry, step, nameAt] : {Table{120, 20, 12}, Table{216, 32, 4}}) {   // imports, and imports loaded late
        size_t p = at(u32(pe + 24 + entry)); if (!p) continue;
        for (int k = 0; k < 500; ++k, p += step) {
            auto n = u32(p + nameAt); if (!n) break; auto s = at(n); if (!s) break; std::string name(d.c_str() + s);
            if (name.size() > 200 || name.find_first_of("\\/:") != std::string::npos) continue;
            auto f = exe.parent_path() / path(name); std::error_code ec; if (fs::is_regular_file(f, ec) && found.insert(path(lower(name)).wstring()).second) imports(f, found);
        }
    }
}
Pool::Pool(size_t n) {
    for (size_t i = 0; i < n; ++i) threads.emplace_back([this] {
        for (;;) {
            std::function<void()> f;
            { std::unique_lock l(m); cv.wait(l, [&] { return over || !list.empty(); }); if (over) return; f = std::move(list.front()); list.pop_front(); }
            try { f(); } catch (...) {}
        }
    });
}
Pool::~Pool() { { std::lock_guard l(m); over = true; } cv.notify_all(); for (auto& t : threads) t.join(); }
void Pool::add(std::function<void()> f) { { std::lock_guard l(m); list.push_back(std::move(f)); } cv.notify_one(); }
}
