#pragma once
// Small things every part of Build Helper uses: text, files, hashes, compression. Windows only.
#include "json.hpp"
#include <sodium.h>
#include <windows.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bh {
namespace fs = std::filesystem;
using json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using Bytes = std::shared_ptr<const std::string>;
using Hash = std::string;                                      // 32 raw bytes

inline void need(bool ok, const std::string& why) { if (!ok) throw std::runtime_error(why); }
std::wstring wide(const std::string& utf8);
std::string utf8(const std::wstring& text);
inline std::string utf8(const fs::path& p) { return utf8(p.wstring()); }
inline fs::path path(const std::string& s) { return fs::path(wide(s)); }
std::string lower(std::string s);                              // ASCII, which is enough for comparing paths the same tool wrote
std::string hex(const std::string& raw);
std::string unhex(const std::string& text);                    // empty when it isn't hex
Hash hashOf(const std::string& data);
std::string randomBytes(size_t n);
int64_t now();                                                 // seconds since 1970
double seconds(Clock::duration d);

std::optional<std::string> slurp(const fs::path& p);           // nothing when it can't be read
void spill(const fs::path& p, const std::string& data);        // whole or not at all. Throws
std::string squeeze(const std::string& data);                  // zlib, quick, with the plain size in front
std::string expand(const std::string& squeezed, size_t limit); // throws when it is damaged or larger than the limit
void imports(const fs::path& exe, std::set<std::wstring>& found);   // the DLLs a program loads from its own folder
std::string systemError(DWORD code = GetLastError());

struct Handle {
    HANDLE h = nullptr;
    Handle() = default;
    explicit Handle(HANDLE x) : h(x == INVALID_HANDLE_VALUE ? nullptr : x) {}
    Handle(Handle&& o) noexcept : h(std::exchange(o.h, nullptr)) {}
    Handle& operator=(Handle&& o) noexcept { std::swap(h, o.h); return *this; }
    ~Handle() { if (h) CloseHandle(h); }
    explicit operator bool() const { return h != nullptr; }
};

// Threads that take work from one list.
class Pool {
    std::mutex m; std::condition_variable cv; std::deque<std::function<void()>> list; std::vector<std::thread> threads; bool over = false;
public:
    explicit Pool(size_t n);
    ~Pool();                                                   // what waits is dropped, what runs is waited for
    void add(std::function<void()> f);
};
}
