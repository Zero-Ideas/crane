#pragma once
// Package codes: somebody who has one reads a package straight from the computer that shares it.
//
// A code is "pkg-" and 32 characters: ten random bytes, which name and encrypt everything said about it at the meeting
// point, and the first ten bytes of the publisher's root fingerprint, so another holder of the code can't pass off a
// different publisher's package. It works for as long as the package is shared, for any number of people.
//
// The sharing side waits at a door on the meeting point (rendezvous/src/index.js). Whoever has the code knocks, gets a
// one-time invite back, and connects with it as people do (Tunnel, and Bulk for speed). It can then only read: the
// owner's `read` decides what exists. Everything read is checked against signed metadata by the caller.
#include "json.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace crane {
std::string newPackageCode(const std::string& rootFingerprint);      // the fingerprint in hex
std::string cleanPackageCode(const std::string& typed);              // as newPackageCode wrote it, or empty when it isn't one
bool codeMatchesRoot(const std::string& code, const std::string& rootFingerprint);
std::string shareIce();                                              // the STUN server, or none when tests stay on this computer
void shareCleanup();                                                 // before a library that shared or read is unloaded

// Answers for shared packages on its own thread until it is destroyed.
class ShareHost {
public:
    struct Item {
        std::string code;
        nlohmann::json details;                                      // shown to whoever has the code
        // Up to `length` bytes of a file from `offset`, or nothing when there is no such file. Runs on the host's thread.
        std::function<std::optional<std::string>(const std::string& path, uint64_t offset, uint64_t length)> read;
    };
    struct Status { bool ready = false; int guests = 0; std::string trouble; };
    ShareHost();
    ~ShareHost();
    void set(std::vector<Item> items);                               // replaces the list. Unchanged codes stay connected
    Status status(const std::string& code) const;
private:
    struct Impl;
    std::unique_ptr<Impl> p;
};

// The other end. Calls block, and throw std::runtime_error with a sentence for the user.
class ShareGuest {
public:
    struct Range { uint64_t offset = 0, length = 0; };
    using Got = std::function<void(size_t range, uint64_t at, std::string bytes)>;   // `at` counts from the range's start
    explicit ShareGuest(std::string code);                           // connects
    ~ShareGuest();
    nlohmann::json details() const;
    // Hands over every range in pieces of `piece` bytes, reconnecting when the connection drops. False: no such file.
    // Past the end of a file a range just ends early.
    bool read(const std::string& path, const std::vector<Range>& ranges, uint64_t piece, const Got& got);
private:
    struct Impl;
    std::unique_ptr<Impl> p;
};
}
