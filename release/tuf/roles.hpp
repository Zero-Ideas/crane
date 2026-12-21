#pragma once
// Typed TUF roles, signature thresholds and delegation matching. Everything is immutable once parsed.
#include "codec.hpp"
#include <map>
#include <optional>
#include <set>

namespace crane::tuf {

struct Key {
    unsigned char pub[32]{};
    std::string scheme, pem;
    bool operator==(const Key&) const = default;
};
struct KeySet {
    std::map<std::string, Key> keys;
    std::set<std::string> unsupported;    // key ids of any other scheme. Never count toward a threshold
};
struct RoleSpec { std::vector<std::string> keyids; int64_t threshold = 1; };

struct Envelope {
    Value signedValue;
    std::string canonicalBytes;           // the exact bytes that were signed
    std::vector<std::pair<std::string, std::string>> signatures;   // key id, hex signature
};
Envelope parseEnvelope(std::string_view bytes);
// Number of distinct authorized key ids with a valid signature over the canonical bytes.
int64_t countValid(const Envelope& env, const KeySet& keys, const RoleSpec& role);
void requireThreshold(const Envelope& env, const KeySet& keys, const RoleSpec& role, const std::string& roleName);

struct MetaRef {
    int64_t version = 0;
    std::optional<int64_t> length;
    std::optional<std::string> sha256, sha512;
};
void verifyBytes(const MetaRef& ref, std::string_view bytes, const std::string& what);

struct Root {
    int64_t version = 0, expires = 0;
    bool consistentSnapshot = false;
    KeySet keys;
    std::map<std::string, RoleSpec> roles;   // root, timestamp, snapshot, targets
};
struct Timestamp { int64_t version = 0, expires = 0; MetaRef snapshot; };
struct Snapshot { int64_t version = 0, expires = 0; std::map<std::string, MetaRef> meta; };
struct Delegation {
    std::string name;
    RoleSpec spec;
    bool terminating = false;
    std::vector<std::string> paths, hashPrefixes;
};
struct TargetEntry { int64_t length = 0; std::string sha256, custom, sha512; };
struct Targets {
    int64_t version = 0, expires = 0;
    std::map<std::string, TargetEntry> targets;
    KeySet delegationKeys;
    std::vector<Delegation> delegations;
};

Root parseRoot(const Envelope&);
Timestamp parseTimestamp(const Envelope&);
Snapshot parseSnapshot(const Envelope&);
Targets parseTargets(const Envelope&);

bool validLogicalPath(const std::string& path);   // relative, no empty or dot segments, no backslash or NUL
bool validRoleName(const std::string& name);
bool delegatedTo(const Delegation& d, const std::string& path);
}
