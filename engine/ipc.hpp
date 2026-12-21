#pragma once
// Local-only transport for the command layer. Windows: a named pipe whose ACL admits only the
// current user and rejects remote clients. Elsewhere: a Unix socket in a 0700 profile folder
// with peer credential checks. Frames are a 4-byte little-endian length followed by JSON.
// The first frame of every connection is a hello that negotiates the protocol version and
// proves the client means this profile before any command data is exchanged.
#include "engine.hpp"
#include <atomic>
#include <list>

namespace crane::ipc {

std::string profileId(const fs::path& home);   // stable, non-secret id derived from the profile path

class Server {
    struct Impl;
    std::unique_ptr<Impl> p;
public:
    // Throws if another engine already serves this profile. Callers then act as clients.
    Server(Engine& engine, const fs::path& home);
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
};

class Client {
    struct Impl;
    std::unique_ptr<Impl> p;
public:
    // Throws with a clear message when no engine runs for this profile or the handshake fails.
    // `versions` is only overridden by tests to exercise negotiation.
    explicit Client(const fs::path& home, std::vector<int> versions = {Engine::protocol}, std::string profileOverride = {});
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;
    json call(const json& request);                // throws only on transport failure
    std::string callRaw(const std::string& frame); // lets tests send malformed or oversized frames
    int version() const;
};
}
