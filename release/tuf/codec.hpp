#pragma once
// Strict, bounded JSON for TUF metadata and the canonical signing encoder.
// Review A of docs/distribution/TUF_IMPLEMENTATION.md. No dependency beyond libsodium.
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace crane::tuf {

enum class Err {
    Malformed,       // not valid metadata, or a limit was exceeded while parsing
    Unsupported,     // valid but outside the supported profile. Fails closed
    Unsigned,        // signature threshold not met
    BadVersion,      // rollback or wrong version
    EqualVersion,    // same version as trusted (callers decide whether that is benign)
    Expired,
    LengthOrHash,    // bytes do not match what signed metadata says
    Repository,      // inconsistent repository (missing role, bad relationship)
    Missing,         // the transport reports the file does not exist
    Denied,          // access refused. Never treated as end of a chain
    Transport,       // offline or transient failure
    Storage,         // trust store unreadable, unwritable or inconsistent
    Budget,          // size, count, time or cancellation budget exhausted
    Stale,           // a session no longer matches the trust generation
    Revoked,         // a signed revocation names these bytes
};
const char* name(Err e);   // python-tuf compatible where an equivalent exists

struct Error : std::runtime_error {
    Err code;
    std::string role;
    int64_t version;
    Error(Err c, const std::string& message, std::string r = {}, int64_t v = 0)
        : std::runtime_error(message), code(c), role(std::move(r)), version(v) {}
};

struct Value {
    enum Kind { Null, Bool, Int, Str, Arr, Obj } kind = Null;
    bool b = false;
    int64_t i = 0;
    std::string s;
    std::vector<Value> a;                // array items, or object values
    std::vector<std::string> keys;       // object keys, sorted by byte order, unique
    const Value* get(std::string_view key) const;   // nullptr when absent or not an object
};

// Throws Error(Malformed) on: invalid UTF-8, duplicate keys, trailing data, floats or exponents,
// integers outside int64, lone surrogates, control characters in strings, depth or count overflow.
Value parse(std::string_view text, size_t maxDepth = 32, size_t maxValues = 100000);
// Canonical form used for signatures: sorted keys, no whitespace, only \ and " escaped in strings.
std::string canonical(const Value& v);

std::string toHex(const unsigned char* data, size_t n);
bool fromHex(std::string_view hex, unsigned char* out, size_t n);    // exact length, lowercase or uppercase
std::string sha256Hex(std::string_view data);
// "YYYY-MM-DDTHH:MM:SSZ" only. Returns seconds since the Unix epoch.
int64_t parseTime(const std::string& text);
}
