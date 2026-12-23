#pragma once
// Package codes: somebody who has one reads a package straight from the computer that shares it.
//
// A code is "pkg-" and 32 characters: ten random bytes, which name and encrypt everything said about it at the meeting
// point, and ten bytes of a hash over the publisher's root fingerprint and the package's name, so another holder of the
// code can't pass off a different publisher's package, or a different one of theirs. (Codes made before 0.1.8 have the
// first ten bytes of the fingerprint itself, and so name only the publisher.) It works for as long as the package is shared, for any number of people.
//
// Several computers can share one code: the publisher's, and any that kept the signed copy they installed. The reader is
// sent to one of them and moves on to another when it goes away, can't be reached or hands out something wrong.
//
// The sharing side waits at a door on the meeting point (rendezvous/src/index.js). Whoever has the code knocks, gets a
// one-time invite back, and connects with it as people do (Tunnel, and Bulk for speed). It can then only read: the
// owner's `read` decides what exists. Everything read is checked against signed metadata by the caller.
#include "json.hpp"
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace crane {
// Codes people copy: a prefix and groups of 8 characters. Reading one forgives capitals, spaces and lookalike letters.
std::string codeText(const std::string& prefix, const std::string& bytes);
std::string codeBytes(const std::string& prefix, size_t bytes, const std::string& typed);   // empty when it isn't one
std::string newPackageCode(const std::string& rootFingerprint, const std::string& name = {});   // the fingerprint in hex; the name as <package>/<branch>
std::string cleanPackageCode(const std::string& typed);              // as newPackageCode wrote it, or empty when it isn't one
bool codeMatches(const std::string& code, const std::string& rootFingerprint, const std::string& name);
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
        uint64_t revision = 0;                                       // how new this copy is. People are sent to the newest first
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
    // What the computer that answered last handed out was wrong or too old: from now on others are asked instead. False
    // when it isn't known which one that was. `forgive` starts over.
    struct NobodyElse : std::runtime_error { using runtime_error::runtime_error; };
    static bool refuse(const std::string& code);
    static void forgive(const std::string& code);
    struct Range { uint64_t offset = 0, length = 0; std::string path; };   // no path: the one given to read()
    using Got = std::function<void(size_t range, uint64_t at, std::string bytes)>;   // `at` counts from the range's start
    explicit ShareGuest(std::string code, std::atomic<bool>* cancel = nullptr);   // connects. Setting `cancel` ends any call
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
