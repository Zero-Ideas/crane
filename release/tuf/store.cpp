#include "store.hpp"
#include <fstream>
#include <sodium.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace crane::tuf {
namespace fs = std::filesystem;
namespace {
[[noreturn]] void fail(const std::string& what) { throw Error(Err::Storage, what); }

void syncFile(const fs::path& p) {
#ifdef _WIN32
    HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) fail("cannot open " + p.string() + " to sync it");
    bool ok = FlushFileBuffers(h) != 0;
    CloseHandle(h);
    if (!ok) fail("cannot flush " + p.string());
#else
    int fd = ::open(p.c_str(), O_RDONLY);
    if (fd < 0) fail("cannot open " + p.string() + " to sync it");
    bool ok = ::fsync(fd) == 0;
    ::close(fd);
    if (!ok) fail("cannot flush " + p.string());
#endif
}
void syncDir(const fs::path& d) {
#ifndef _WIN32
    int fd = ::open(d.c_str(), O_RDONLY);
    if (fd >= 0) { ::fsync(fd); ::close(fd); }
#else
    (void)d;   // NTFS journals the rename itself
#endif
}
}

struct Store::Lock {
#ifdef _WIN32
    HANDLE h = INVALID_HANDLE_VALUE;
    ~Lock() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
#else
    int fd = -1;
    ~Lock() { if (fd >= 0) ::close(fd); }
#endif
};

bool Store::validFileName(const std::string& f) {
    if (f.size() < 6 || f.size() > 80 || f.compare(f.size() - 5, 5, ".json") != 0) return false;
    for (size_t k = 0; k + 5 < f.size(); ++k) {
        char c = f[k];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
    }
    return true;
}

Store::Store(fs::path dir) : dir_(std::move(dir)) {
    std::error_code ec;
    fs::create_directories(dir_, ec);
    if (ec || !fs::is_directory(dir_)) fail("cannot create the trust store at " + dir_.string());
}
Store::~Store() = default;

void Store::lock() {
    if (lock_) return;
    auto l = std::make_unique<Lock>();
    auto path = dir_ / ".lock";
#ifdef _WIN32
    l->h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (l->h == INVALID_HANDLE_VALUE) fail("another process is refreshing this repository");
#else
    l->fd = ::open(path.c_str(), O_RDWR | O_CREAT, 0600);
    if (l->fd < 0 || ::flock(l->fd, LOCK_EX | LOCK_NB) != 0) fail("another process is refreshing this repository");
#endif
    lock_ = std::move(l);
}

void Store::unlock() { lock_.reset(); }

std::optional<std::string> Store::read(const std::string& file) {
    if (!validFileName(file) && file != "generation" && file != "identity" && file != "pending") fail("invalid store file name");
    auto p = dir_ / file;
    std::error_code ec;
    if (!fs::exists(p, ec)) return std::nullopt;
    std::ifstream in(p, std::ios::binary);
    if (!in) fail("cannot read " + file);
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad()) fail("cannot read " + file);
    return data;
}

void Store::write(const std::string& file, const std::string& bytes) {
    if (!validFileName(file) && file != "generation" && file != "identity" && file != "pending") fail("invalid store file name");
    unsigned char r[6]; randombytes_buf(r, sizeof r);
    auto tmp = dir_ / (file + ".tmp-" + toHex(r, sizeof r));
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), (std::streamsize)bytes.size());
        out.flush();
        if (!out) { out.close(); std::error_code ec; fs::remove(tmp, ec); fail("cannot write " + file + " (disk full or read-only?)"); }
    }
    try {
        syncFile(tmp);
        std::error_code ec;
        fs::rename(tmp, dir_ / file, ec);
        if (ec) fail("cannot replace " + file + ": " + ec.message());
        syncDir(dir_);
    } catch (...) { std::error_code ec; fs::remove(tmp, ec); throw; }
}

void Store::erase(const std::string& file) {
    if (!validFileName(file)) fail("invalid store file name");
    std::error_code ec;
    fs::remove(dir_ / file, ec);
    if (ec) fail("cannot remove " + file);
}

void Store::commitRoot(const std::string& bytes, int64_t version, const std::vector<std::string>& invalidate) {
    write("root.json", bytes);
    if (failpoint) failpoint("root-written");
    if (!invalidate.empty()) {
        // The intent names the root version it belongs to. Recovery applies it only if that root is durable,
        // so a crash can neither skip the invalidation nor apply it without the root change.
        std::string intent = std::to_string(version);
        for (auto& f : invalidate) intent += "\n" + f;
        write("pending", intent);
        if (failpoint) failpoint("invalidation-pending");
        for (auto& f : invalidate) erase(f);
        std::error_code ec; fs::remove(dir_ / "pending", ec);
        if (failpoint) failpoint("invalidation-done");
    }
}

void Store::recover() {
    auto intent = read("pending");
    if (!intent) return;
    size_t nl = intent->find('\n');
    int64_t version = 0;
    try { version = std::stoll(intent->substr(0, nl)); } catch (...) { fail("corrupt recovery record"); }
    auto root = read("root.json");
    bool durable = false;
    if (root) {
        try { auto env = parse(*root); auto* s = env.get("signed"); auto* v = s ? s->get("version") : nullptr; durable = v && v->kind == Value::Int && v->i >= version; }
        catch (const Error&) { fail("the stored root is corrupt. Recovery is required"); }
    }
    if (durable && nl != std::string::npos) {
        size_t at = nl + 1;
        while (at <= intent->size()) {
            auto end = intent->find('\n', at);
            auto f = intent->substr(at, end == std::string::npos ? std::string::npos : end - at);
            if (!f.empty()) erase(f);
            if (end == std::string::npos) break;
            at = end + 1;
        }
    }
    std::error_code ec;
    fs::remove(dir_ / "pending", ec);
}

int64_t Store::generation() {
    auto g = read("generation");
    if (!g) return 0;
    try { return std::stoll(*g); } catch (...) { fail("corrupt generation record"); }
}
int64_t Store::bumpGeneration() {
    auto next = generation() + 1;
    write("generation", std::to_string(next));
    return next;
}
std::optional<std::string> Store::identity() { return read("identity"); }
void Store::setIdentity(const std::string& id) { write("identity", id); }
}
