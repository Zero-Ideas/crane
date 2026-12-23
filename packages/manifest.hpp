#pragma once
// Package author manifests (PR 08): a bounded TOML reader and the validation rules from
// docs/distribution/package.schema.json and decisions.md section 16. Validation looks at structure and meaning only.
// It never opens an artifact, so a passing manifest says nothing about the bytes it names.
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace crane::packages {

struct Node {
    enum Kind { Table, Array, String, Int, Bool } kind = Table;
    std::string s;
    int64_t i = 0;
    bool b = false;
    std::vector<Node> items;                              // array items
    std::vector<std::pair<std::string, Node>> fields;     // table fields in file order
    const Node* get(const std::string& key) const;
    Node* get(const std::string& key);
    bool has(const std::string& key) const { return get(key) != nullptr; }
};

// Failure reasons use the same stable codes as the Python checker so fixtures can be shared.
struct Invalid : std::runtime_error {
    std::string code;     // SCHEMA, ARCH, LIBC, DUPLICATE_TARGET, MISSING_TARGET, ...
    Invalid(std::string c, const std::string& detail) : std::runtime_error(c + " " + detail), code(std::move(c)) {}
};

constexpr size_t MaxManifestBytes = 262144;
Node parseToml(const std::string& text);        // throws Invalid("SCHEMA", ...) on anything it does not support
void validate(const Node& doc);                 // throws Invalid

// What the rest of the system needs from a valid manifest.
struct Artifact { std::string os, arch, minOs, libc, minLibc, file, entry, component; };
struct Package {
    std::string id, name, version, publisher, kind, entry, branch;
    std::vector<std::string> preserve, shortcuts, components;
    std::vector<Artifact> artifacts;
    struct Profile { std::string id, label; std::vector<std::string> args; };
    std::vector<Profile> profiles;
    std::string defaultProfile;
    bool launchable = false;
    std::string folder;                                   // the install folder name the publisher suggests. The person installing decides
};
// One plain folder name that is safe on every platform: no separators, reserved names or trailing dots.
bool folderName(const std::string& s);
Package read(const Node& valid);                // call only after validate()
}
