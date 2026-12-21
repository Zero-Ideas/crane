#include "ipc.hpp"
#include <thread>
#ifdef _WIN32
#include <windows.h>
#include <sddl.h>
#else
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace crane::ipc {
namespace {
constexpr size_t MaxFrame = Engine::MaxRequestBytes;
constexpr size_t MaxReply = 4 * 1024 * 1024;

#ifdef _WIN32
using Handle = HANDLE;
const Handle Invalid = INVALID_HANDLE_VALUE;
bool readExact(Handle h, void* out, size_t n) {
    auto* b = (char*)out;
    while (n) {
        DWORD got = 0;
        if (!ReadFile(h, b, (DWORD)std::min<size_t>(n, 1 << 20), &got, nullptr) || !got) return false;
        b += got; n -= got;
    }
    return true;
}
bool writeAll(Handle h, const void* in, size_t n) {
    auto* b = (const char*)in;
    while (n) {
        DWORD put = 0;
        if (!WriteFile(h, b, (DWORD)std::min<size_t>(n, 1 << 20), &put, nullptr) || !put) return false;
        b += put; n -= put;
    }
    return true;
}
void closeHandle(Handle h) { if (h != Invalid) CloseHandle(h); }
std::wstring pipeName(const std::string& id) { return L"\\\\.\\pipe\\crane-" + std::wstring(id.begin(), id.end()); }

std::vector<unsigned char> userSid(HANDLE token) {
    DWORD n = 0; GetTokenInformation(token, TokenUser, nullptr, 0, &n);
    std::vector<unsigned char> buf(n);
    if (!n || !GetTokenInformation(token, TokenUser, buf.data(), n, &n)) return {};
    auto* sid = ((TOKEN_USER*)buf.data())->User.Sid;
    auto len = GetLengthSid(sid);
    return std::vector<unsigned char>((unsigned char*)sid, (unsigned char*)sid + len);
}
std::vector<unsigned char> currentSid() {
    HANDLE t = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return {};
    auto sid = userSid(t); CloseHandle(t); return sid;
}
bool processIsCurrentUser(DWORD pid) {
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return false;
    HANDLE t = nullptr; bool same = false;
    if (OpenProcessToken(proc, TOKEN_QUERY, &t)) { auto theirs = userSid(t); same = !theirs.empty() && theirs == currentSid(); CloseHandle(t); }
    CloseHandle(proc);
    return same;
}
#else
using Handle = int;
const Handle Invalid = -1;
bool readExact(Handle h, void* out, size_t n) {
    auto* b = (char*)out;
    while (n) { auto got = ::read(h, b, n); if (got <= 0) return false; b += got; n -= (size_t)got; }
    return true;
}
bool writeAll(Handle h, const void* in, size_t n) {
    auto* b = (const char*)in;
    while (n) { auto put = ::send(h, b, n, 0); if (put <= 0) return false; b += put; n -= (size_t)put; }
    return true;
}
void closeHandle(Handle h) { if (h != Invalid) ::close(h); }
#endif

bool readFrame(Handle h, std::string& out, size_t limit, bool* tooLarge = nullptr) {
    unsigned char hdr[4];
    if (!readExact(h, hdr, 4)) return false;
    size_t n = hdr[0] | hdr[1] << 8 | hdr[2] << 16 | (size_t)hdr[3] << 24;
    if (n > limit) { if (tooLarge) *tooLarge = true; return false; }   // never allocate for an oversized claim
    out.resize(n);
    return !n || readExact(h, out.data(), n);
}
bool writeFrame(Handle h, const std::string& s) {
    unsigned char hdr[4] = {(unsigned char)s.size(), (unsigned char)(s.size() >> 8), (unsigned char)(s.size() >> 16), (unsigned char)(s.size() >> 24)};
    return writeAll(h, hdr, 4) && writeAll(h, s.data(), s.size());
}
}

std::string profileId(const fs::path& home) {
    std::error_code ec;
    auto canon = fs::weakly_canonical(home, ec);
    auto text = utf8(ec ? home : canon);
#ifdef _WIN32
    for (auto& c : text) c = (char)std::tolower((unsigned char)c);
#endif
    unsigned char d[12]; char hex[25];
    crypto_generichash(d, sizeof d, (const unsigned char*)text.data(), text.size(), nullptr, 0);
    sodium_bin2hex(hex, sizeof hex, d, sizeof d);
    return hex;
}

// ---- Server ----------------------------------------------------------------------------
struct Server::Impl {
    Engine& engine;
    std::string id;
    fs::path home;
    std::atomic<bool> stopping{false};
    std::mutex mutex;
    std::list<Handle> clients;
    std::vector<std::thread> threads;
    std::thread acceptor;
    Handle listener = Invalid;
#ifdef _WIN32
    std::vector<unsigned char> sid;
    SECURITY_ATTRIBUTES attrs{};
    PSECURITY_DESCRIPTOR descriptor = nullptr;
#endif

    Impl(Engine& e, const fs::path& h) : engine(e), id(profileId(h)), home(h) {}

    void serve(Handle h) {
        try {
            std::string frame; bool large = false;
            if (!readFrame(h, frame, 4096, &large)) return;
            json hello = json::parse(frame, nullptr, false);
            auto fail = [&](const char* code, const char* msg, json extra = {}) {
                json e = {{"code", code}, {"message", msg}}; for (auto& [k, v] : extra.items()) e[k] = v;
                writeFrame(h, json{{"hello", {{"ok", false}, {"error", e}}}}.dump());
            };
            if (hello.is_discarded() || !hello.contains("hello") || !hello["hello"].is_object()) return fail("INVALID_REQUEST", "Expected hello");
            auto& hi = hello["hello"];
            if (hi.value("profile", "") != id) return fail("WRONG_PROFILE", "This engine serves a different profile");
            int chosen = 0;
            if (hi.contains("versions") && hi["versions"].is_array())
                for (auto& v : hi["versions"]) if (v.is_number_integer() && v.get<int>() == Engine::protocol) chosen = Engine::protocol;
            if (!chosen) return fail("UNSUPPORTED_VERSION", "No common protocol version", {{"supported", json::array({Engine::protocol})}});
            if (!writeFrame(h, json{{"hello", {{"ok", true}, {"version", chosen}, {"profile", id}}}}.dump())) return;
            for (;;) {
                large = false;
                if (!readFrame(h, frame, MaxFrame, &large)) {
                    if (large) writeFrame(h, engine.handle(std::string(MaxFrame + 1, ' ')));   // reports LIMIT_EXCEEDED, then drops the link
                    return;
                }
                if (!writeFrame(h, engine.handle(frame))) return;
            }
        } catch (...) {}
    }
    void track(Handle h) {
        std::lock_guard lock(mutex);
        clients.push_back(h);
    }
    void forget(Handle h) {
        std::lock_guard lock(mutex);
        clients.remove(h);
    }
};

#ifdef _WIN32
Server::Server(Engine& e, const fs::path& home) : p(std::make_unique<Impl>(e, home)) {
    auto& s = *p;
    s.sid = currentSid();
    require(!s.sid.empty(), "Cannot identify the current user");
    LPWSTR sidText = nullptr;
    require(ConvertSidToStringSidW((PSID)s.sid.data(), &sidText), "Cannot build the pipe ACL");
    std::wstring sddl = L"D:P(A;;GA;;;" + std::wstring(sidText) + L")";   // current user only
    LocalFree(sidText);
    require(ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &s.descriptor, nullptr), "Cannot build the pipe ACL");
    s.attrs = {sizeof s.attrs, s.descriptor, FALSE};
    auto name = pipeName(s.id);
    auto* impl = p.get();   // captured by value below: this lambda outlives the constructor
    auto create = [impl, name](bool first) {
        return CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
                                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                PIPE_UNLIMITED_INSTANCES, 64 * 1024, 64 * 1024, 0, &impl->attrs);
    };
    s.listener = create(true);
    if (s.listener == Invalid) { LocalFree(s.descriptor); throw std::runtime_error("An engine is already running for this profile"); }
    s.acceptor = std::thread([this, create] {
        auto& s = *p;
        Handle pipe = s.listener;
        while (!s.stopping) {
            bool ok = ConnectNamedPipe(pipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED;
            if (s.stopping) { closeHandle(pipe); break; }
            if (!ok) { closeHandle(pipe); pipe = create(false); if (pipe == Invalid) break; continue; }
            ULONG pid = 0;
            if (!GetNamedPipeClientProcessId(pipe, &pid) || !processIsCurrentUser(pid)) { DisconnectNamedPipe(pipe); continue; }
            Handle mine = pipe;
            pipe = create(false);
            s.track(mine);
            s.threads.emplace_back([&s, mine] { s.serve(mine); s.forget(mine); closeHandle(mine); });   // no flush: a client stuck writing would block it forever
            if (pipe == Invalid) break;
        }
    });
}
Server::~Server() {
    auto& s = *p;
    s.stopping = true;
    {   // unblock the acceptor with a throwaway connection, then cancel client reads
        auto name = pipeName(s.id);
        HANDLE h = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        closeHandle(h);
    }
    if (s.acceptor.joinable()) s.acceptor.join();
    {
        std::lock_guard lock(s.mutex);
        for (auto h : s.clients) CancelIoEx(h, nullptr);
    }
    for (auto& t : s.threads) if (t.joinable()) t.join();
    if (s.descriptor) LocalFree(s.descriptor);
}
#else
Server::Server(Engine& e, const fs::path& home) : p(std::make_unique<Impl>(e, home)) {
    auto& s = *p;
    fs::create_directories(home);
    chmod(home.c_str(), 0700);
    auto sock = home / "engine.sock";
    require(utf8(sock).size() < sizeof(sockaddr_un::sun_path), "Profile path too long for a local socket");
    s.listener = ::socket(AF_UNIX, SOCK_STREAM, 0);
    require(s.listener >= 0, "Cannot create the engine socket");
    sockaddr_un addr{}; addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sock.c_str(), sizeof addr.sun_path - 1);
    if (::connect(s.listener, (sockaddr*)&addr, sizeof addr) == 0) { closeHandle(s.listener); throw std::runtime_error("An engine is already running for this profile"); }
    ::unlink(sock.c_str());
    mode_t old = umask(0177);
    int rc = ::bind(s.listener, (sockaddr*)&addr, sizeof addr);
    umask(old);
    if (rc != 0 || ::listen(s.listener, 8) != 0) { closeHandle(s.listener); throw std::runtime_error("Cannot listen on the engine socket"); }
    chmod(sock.c_str(), 0600);
    s.acceptor = std::thread([this] {
        auto& s = *p;
        while (!s.stopping) {
            pollfd pf{s.listener, POLLIN, 0};
            if (::poll(&pf, 1, 200) <= 0) continue;
            int c = ::accept(s.listener, nullptr, nullptr);
            if (c < 0) continue;
            uid_t uid = (uid_t)-1;
#ifdef SO_PEERCRED
            ucred cred{}; socklen_t len = sizeof cred;
            if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0) uid = cred.uid;
#else
            gid_t gid; if (getpeereid(c, &uid, &gid) != 0) uid = (uid_t)-1;
#endif
            if (uid != geteuid()) { closeHandle(c); continue; }
            s.track(c);
            s.threads.emplace_back([&s, c] { s.serve(c); s.forget(c); closeHandle(c); });
        }
    });
}
Server::~Server() {
    auto& s = *p;
    s.stopping = true;
    if (s.acceptor.joinable()) s.acceptor.join();
    {
        std::lock_guard lock(s.mutex);
        for (auto h : s.clients) ::shutdown(h, SHUT_RDWR);
    }
    for (auto& t : s.threads) if (t.joinable()) t.join();
    closeHandle(s.listener);
    std::error_code ec; fs::remove(s.home / "engine.sock", ec);
}
#endif

// ---- Client ----------------------------------------------------------------------------
struct Client::Impl { Handle h = Invalid; int version = 0; };

Client::Client(const fs::path& home, std::vector<int> versions, std::string profileOverride) : p(std::make_unique<Impl>()) {
    auto id = profileId(home);                                         // where to connect
    auto claimed = profileOverride.empty() ? id : profileOverride;     // what the hello claims (tests only)
#ifdef _WIN32
    auto name = pipeName(id);
    for (int tries = 0; tries < 2 && p->h == Invalid; ++tries) {
        p->h = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (p->h == Invalid) {
            auto err = GetLastError();
            if (err == ERROR_PIPE_BUSY) WaitNamedPipeW(name.c_str(), 2000);
            else if (err == ERROR_FILE_NOT_FOUND) throw std::runtime_error("ENGINE_NOT_RUNNING");
            else throw std::runtime_error("Cannot reach the engine");
        }
    }
    require(p->h != Invalid, "Cannot reach the engine");
    ULONG pid = 0;   // refuse a server that is not running as this user
    if (!GetNamedPipeServerProcessId(p->h, &pid) || !processIsCurrentUser(pid)) { closeHandle(p->h); throw std::runtime_error("The engine does not belong to this user"); }
#else
    auto sock = home / "engine.sock";
    p->h = ::socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un addr{}; addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sock.c_str(), sizeof addr.sun_path - 1);
    if (p->h < 0 || ::connect(p->h, (sockaddr*)&addr, sizeof addr) != 0) { closeHandle(p->h); throw std::runtime_error("ENGINE_NOT_RUNNING"); }
    struct stat st{};
    if (stat(sock.c_str(), &st) != 0 || st.st_uid != geteuid()) { closeHandle(p->h); throw std::runtime_error("The engine does not belong to this user"); }
#endif
    json hello = {{"hello", {{"versions", versions}, {"profile", claimed}, {"client", "crane"}}}};
    std::string frame;
    if (!writeFrame(p->h, hello.dump()) || !readFrame(p->h, frame, 4096)) { closeHandle(p->h); throw std::runtime_error("The engine closed the connection"); }
    auto reply = json::parse(frame, nullptr, false);
    if (reply.is_discarded() || !reply.contains("hello")) { closeHandle(p->h); throw std::runtime_error("Unexpected handshake reply"); }
    if (!reply["hello"].value("ok", false)) {
        auto code = reply["hello"]["error"].value("code", "FAILED");
        closeHandle(p->h);
        throw std::runtime_error(code + ": " + reply["hello"]["error"].value("message", ""));
    }
    p->version = reply["hello"].value("version", 0);
}
Client::~Client() { closeHandle(p->h); }
int Client::version() const { return p->version; }
std::string Client::callRaw(const std::string& frame) {
    bool sent = writeFrame(p->h, frame);   // a refused frame closes the link mid-write. The refusal is still readable
    std::string reply;
    require(readFrame(p->h, reply, MaxReply), sent ? "The engine closed the connection" : "The engine refused the request");
    return reply;
}
json Client::call(const json& request) {
    auto text = request.dump();
    require(text.size() <= MaxFrame, "Request too large");
    auto reply = json::parse(callRaw(text), nullptr, false);
    require(!reply.is_discarded(), "Malformed reply from the engine");
    return reply;
}
}
