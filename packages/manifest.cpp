#include "manifest.hpp"
#include <cstring>
#include <algorithm>
#include <cctype>
#include <functional>
#include <set>
#include <tuple>

namespace crane::packages {

const Node* Node::get(const std::string& key) const {
    for (auto& [k, v] : fields) if (k == key) return &v;
    return nullptr;
}
Node* Node::get(const std::string& key) {
    for (auto& [k, v] : fields) if (k == key) return &v;
    return nullptr;
}

namespace {
[[noreturn]] void bad(const std::string& why) { throw Invalid("SCHEMA", why); }

// ---------- TOML subset -----------------------------------------------------------------
struct Reader {
    const std::string& t;
    size_t pos = 0;
    int depth = 0;
    void spaces() { while (pos < t.size() && (t[pos] == ' ' || t[pos] == '\t')) ++pos; }
    void skipBlank() {   // whitespace, newlines and comments between array items
        for (;;) {
            while (pos < t.size() && (t[pos] == ' ' || t[pos] == '\t' || t[pos] == '\n' || t[pos] == '\r')) ++pos;
            if (pos < t.size() && t[pos] == '#') { while (pos < t.size() && t[pos] != '\n') ++pos; } else return;
        }
    }
    std::string quoted() {
        std::string out;
        ++pos;
        for (;;) {
            if (pos >= t.size() || t[pos] == '\n') bad("unterminated string");
            unsigned char c = (unsigned char)t[pos++];
            if (c == '"') return out;
            if (c < 0x20 && c != '\t') bad("control character in string");
            if (c != '\\') { out += (char)c; continue; }
            if (pos >= t.size()) bad("unterminated escape");
            char e = t[pos++];
            switch (e) {
                case '"': out += '"'; break; case '\\': out += '\\'; break; case 'n': out += '\n'; break;
                case 't': out += '\t'; break; case 'r': out += '\r'; break;
                case 'u': {
                    if (pos + 4 > t.size()) bad("bad unicode escape");
                    unsigned cp = 0;
                    for (int k = 0; k < 4; ++k) {
                        char h = t[pos++]; cp <<= 4;
                        if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0'); else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10); else bad("bad unicode escape");
                    }
                    if (cp >= 0xD800 && cp <= 0xDFFF) bad("surrogate escape");
                    if (cp < 0x80) out += (char)cp;
                    else if (cp < 0x800) { out += (char)(0xC0 | cp >> 6); out += (char)(0x80 | (cp & 0x3F)); }
                    else { out += (char)(0xE0 | cp >> 12); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
                    break;
                }
                default: bad("unknown escape");
            }
        }
    }
    Node value() {
        if (++depth > 16) bad("nesting too deep");
        struct Leave { int& d; ~Leave() { --d; } } leave{depth};
        Node n;
        if (pos >= t.size()) bad("value expected");
        char c = t[pos];
        if (c == '"') {
            if (t.compare(pos, 3, "\"\"\"") == 0) bad("multi-line strings are not supported");
            n.kind = Node::String; n.s = quoted();
        } else if (c == '[') {
            n.kind = Node::Array; ++pos;
            for (;;) {
                skipBlank();
                if (pos < t.size() && t[pos] == ']') { ++pos; break; }
                n.items.push_back(value());
                if (n.items.size() > 1024) bad("array too long");
                skipBlank();
                if (pos < t.size() && t[pos] == ',') { ++pos; continue; }
                skipBlank();
                if (pos < t.size() && t[pos] == ']') { ++pos; break; }
                bad("',' or ']' expected");
            }
        } else if (c == '{') bad("inline tables are not supported");
        else if (t.compare(pos, 4, "true") == 0) { pos += 4; n.kind = Node::Bool; n.b = true; }
        else if (t.compare(pos, 5, "false") == 0) { pos += 5; n.kind = Node::Bool; n.b = false; }
        else if (c == '-' || (c >= '0' && c <= '9')) {
            size_t start = pos;
            if (c == '-') ++pos;
            while (pos < t.size() && t[pos] >= '0' && t[pos] <= '9') ++pos;
            if (pos == start || (pos == start + 1 && c == '-') || pos - start > 16) bad("bad integer");
            if (pos < t.size() && (t[pos] == '.' || t[pos] == 'e' || t[pos] == 'E' || t[pos] == '_')) bad("only whole numbers are supported");
            n.kind = Node::Int; n.i = std::stoll(t.substr(start, pos - start));
            if (n.i > 9007199254740991LL || n.i < -9007199254740991LL) bad("integer out of range");
        } else bad("unsupported value");
        return n;
    }
    std::string key() {
        spaces();
        if (pos < t.size() && t[pos] == '"') return quoted();
        size_t start = pos;
        while (pos < t.size() && ((t[pos] >= 'a' && t[pos] <= 'z') || (t[pos] >= 'A' && t[pos] <= 'Z') || (t[pos] >= '0' && t[pos] <= '9') || t[pos] == '_' || t[pos] == '-')) ++pos;
        if (pos == start) bad("key expected");
        return t.substr(start, pos - start);
    }
};

Node* child(Node& table, const std::string& name) {
    if (auto* c = table.get(name)) return c;
    table.fields.emplace_back(name, Node{});
    return &table.fields.back().second;
}
}

Node parseToml(const std::string& text) {
    if (text.size() > MaxManifestBytes) bad("MANIFEST_SIZE");
    for (unsigned char c : text) if (c == 0) bad("NUL in manifest");
    Node root;
    Node* current = &root;
    std::set<const Node*> definedTables;              // an explicit [table] may appear once
    std::set<const Node*> explicitTables;
    Reader r{text};
    while (true) {
        r.skipBlank();
        if (r.pos >= text.size()) break;
        if (text[r.pos] == '[') {
            bool array = text.compare(r.pos, 2, "[[") == 0;
            r.pos += array ? 2 : 1;
            std::vector<std::string> path;
            for (;;) {
                path.push_back(r.key());
                r.spaces();
                if (r.pos < text.size() && text[r.pos] == '.') { ++r.pos; continue; }
                break;
            }
            if (text.compare(r.pos, array ? 2 : 1, array ? "]]" : "]") != 0) bad("table header not closed");
            r.pos += array ? 2 : 1;
            Node* at = &root;
            for (size_t k = 0; k < path.size(); ++k) {
                bool last = k + 1 == path.size();
                auto* n = child(*at, path[k]);
                if (last && array) {
                    if (n->kind == Node::Table && n->fields.empty() && n->items.empty()) n->kind = Node::Array;
                    if (n->kind != Node::Array) bad("[" + path[k] + "] is not an array of tables");
                    n->items.emplace_back();
                    at = &n->items.back();
                } else {
                    if (n->kind == Node::Array) {
                        if (last) bad("[" + path[k] + "] redefines an array of tables");
                        if (n->items.empty()) bad("empty array of tables");
                        n = &n->items.back();
                    }
                    if (n->kind != Node::Table) bad("[" + path[k] + "] is not a table");
                    if (last && !explicitTables.insert(n).second) bad("table defined twice");
                    at = n;
                }
            }
            current = at;
        } else {
            auto k = r.key();
            r.spaces();
            if (r.pos >= text.size() || text[r.pos] != '=') bad("'=' expected after " + k);
            ++r.pos;
            r.spaces();
            if (current->has(k)) bad("duplicate key " + k);
            auto v = r.value();
            current->fields.emplace_back(k, std::move(v));
        }
        r.spaces();
        if (r.pos < text.size() && text[r.pos] == '#') while (r.pos < text.size() && text[r.pos] != '\n') ++r.pos;
        if (r.pos < text.size() && text[r.pos] != '\n' && text[r.pos] != '\r') bad("unexpected text after value");
    }
    return root;
}

// ---------- validation ------------------------------------------------------------------
namespace {
bool alnumLower(char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); }
bool dotted(const std::string& s, size_t maxLen, size_t minParts = 1) {
    if (s.empty() || s.size() > maxLen) return false;
    size_t parts = 0, start = 0;
    for (;;) {
        auto end = s.find('.', start);
        auto seg = s.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (seg.empty() || !(seg[0] >= 'a' && seg[0] <= 'z')) return false;
        if (!std::all_of(seg.begin(), seg.end(), [](char c) { return alnumLower(c) || c == '-'; })) return false;
        ++parts;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return parts >= minParts;
}
bool semver(const std::string& s) {
    if (s.empty() || s.size() > 96) return false;
    auto dash = s.find('-');
    auto core = s.substr(0, dash);
    if (dash != std::string::npos) {
        auto pre = s.substr(dash + 1);
        if (pre.empty() || !std::all_of(pre.begin(), pre.end(), [](char c) { return std::isalnum((unsigned char)c) || c == '.' || c == '-'; })) return false;
    }
    int parts = 0; size_t start = 0;
    for (;;) {
        auto end = core.find('.', start);
        auto seg = core.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (seg.empty() || !std::all_of(seg.begin(), seg.end(), ::isdigit) || (seg.size() > 1 && seg[0] == '0')) return false;
        ++parts;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return parts == 3;
}
bool dottedNumber(const std::string& s) {
    if (s.empty() || s.size() > 32) return false;
    int parts = 0; size_t start = 0;
    for (;;) {
        auto end = s.find('.', start);
        auto seg = s.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (seg.empty() || !std::all_of(seg.begin(), seg.end(), ::isdigit)) return false;
        ++parts;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return parts <= 4;
}
bool safePath(const std::string& s) {
    if (s.empty() || s.size() > 512 || s[0] == '/') return false;
    if (s.find("//") != std::string::npos) return false;
    if (std::any_of(s.begin(), s.end(), [](unsigned char c) { return c < 0x20 || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|'; })) return false;
    size_t start = 0;
    for (;;) {
        auto end = s.find('/', start);
        auto seg = s.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (seg == "." || seg == "..") return false;
        if (end == std::string::npos) return true;
        start = end + 1;
    }
}
bool httpsUrl(const std::string& s) {
    if (s.size() < 9 || s.size() > 1024 || s.rfind("https://", 0) != 0) return false;
    if (std::any_of(s.begin(), s.end(), [](unsigned char c) { return std::isspace(c); })) return false;
    auto host = s.substr(8, s.find('/', 8) == std::string::npos ? std::string::npos : s.find('/', 8) - 8);
    return !host.empty() && host.find('@') == std::string::npos;
}
bool hex64(const std::string& s) { return s.size() == 64 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }); }

using Check = std::function<bool(const std::string&)>;
struct Field { const char* name; Node::Kind kind; bool required; Check text; std::vector<const char*> oneOf; size_t maxText = 0; };

const Node& table(const Node& n, const char* what) { if (n.kind != Node::Table) bad(std::string(what) + " must be a table"); return n; }
void checkField(const Node& t, const Field& f, const std::string& where) {
    auto* v = t.get(f.name);
    if (!v) { if (f.required) bad(where + "." + f.name + " is required"); return; }
    if (v->kind != f.kind) bad(where + "." + f.name + " has the wrong type");
    if (f.kind == Node::String) {
        if (v->s.empty() || (f.maxText && v->s.size() > f.maxText)) bad(where + "." + f.name + " has a bad length");
        if (f.text && !f.text(v->s)) bad(where + "." + f.name + " has a bad format");
        if (!f.oneOf.empty() && std::none_of(f.oneOf.begin(), f.oneOf.end(), [&](const char* o) { return v->s == o; })) bad(where + "." + f.name + " is not an allowed value");
    }
}
void strictTable(const Node& t, const std::vector<Field>& fields, const std::string& where) {
    table(t, where.c_str());
    for (auto& [k, v] : t.fields)
        if (std::none_of(fields.begin(), fields.end(), [&](const Field& f) { return k == f.name; })) bad(where + "." + k + " is not a known field");
    for (auto& f : fields) checkField(t, f, where);
}
const Check kDotted = [](const std::string& s) { return dotted(s, 96); };
const Check kSemver = semver;
const Check kPath = safePath;
const Check kUrl = httpsUrl;
const Check kNumber = dottedNumber;
std::vector<std::string> strings(const Node& n, const char* where, size_t minItems, size_t maxItems, const Check& each, const std::vector<const char*>& allowed = {}) {
    if (n.kind != Node::Array || n.items.size() < minItems || n.items.size() > maxItems) bad(std::string(where) + " has a bad length");
    std::vector<std::string> out;
    for (auto& i : n.items) {
        if (i.kind != Node::String || i.s.empty()) bad(std::string(where) + " items must be text");
        if (each && !each(i.s)) bad(std::string(where) + " has a bad item");
        if (!allowed.empty() && std::none_of(allowed.begin(), allowed.end(), [&](const char* a) { return i.s == a; })) bad(std::string(where) + " has an unknown item");
        if (std::find(out.begin(), out.end(), i.s) != out.end()) bad(std::string(where) + " has a repeated item");
        out.push_back(i.s);
    }
    return out;
}
[[noreturn]] void semantic(const char* code) { throw Invalid(code, ""); }
void require(bool ok, const char* code) { if (!ok) semantic(code); }
}

bool folderName(const std::string& s) {
    if (s.empty() || s.size() > 64 || s.front() == ' ' || s.front() == '.' || s.back() == ' ' || s.back() == '.') return false;
    if (std::any_of(s.begin(), s.end(), [](unsigned char c) { return c < 0x20 || std::strchr("\\/:*?\"<>|", c); })) return false;
    std::string stem = s.substr(0, s.find('.'));
    std::transform(stem.begin(), stem.end(), stem.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    for (auto* r : {"con", "prn", "aux", "nul"}) if (stem == r) return false;
    return !(stem.size() == 4 && (stem.rfind("com", 0) == 0 || stem.rfind("lpt", 0) == 0) && std::isdigit((unsigned char)stem[3]));
}

void validate(const Node& doc) {
    table(doc, "manifest");
    for (auto& [k, v] : doc.fields)
        if (std::set<std::string>{"schema", "package", "release", "github", "install", "artifact", "component", "dependency", "page", "launch", "extensions"}.count(k) == 0) bad(k + " is not a known section");
    for (auto* required : {"schema", "package", "release", "install"}) if (!doc.has(required)) bad(std::string(required) + " is required");
    if (doc.get("schema")->kind != Node::Int || doc.get("schema")->i != 1) bad("schema must be 1");

    strictTable(*doc.get("package"), {{"id", Node::String, true, kDotted, {}, 96}, {"name", Node::String, true, nullptr, {}, 128}, {"version", Node::String, true, kSemver, {}, 96},
                {"publisher", Node::String, true, kDotted, {}, 96}, {"license", Node::String, true, nullptr, {}, 128}, {"minimum_client", Node::String, true, kSemver, {}, 96}}, "package");
    auto& release = *doc.get("release");
    strictTable(release, {{"branch", Node::String, true, kDotted, {}, 96}, {"notes", Node::String, true, nullptr, {}, 16384}, {"visibility", Node::String, true, nullptr, {"public", "private"}},
                {"sources", Node::Array, true}, {"allow_redistribution", Node::Bool, true}}, "release");
    auto sources = strings(*release.get("sources"), "release.sources", 1, 2, nullptr, {"github", "peers"});
    bool github = std::find(sources.begin(), sources.end(), "github") != sources.end();
    bool peers = std::find(sources.begin(), sources.end(), "peers") != sources.end();
    if (github && !doc.has("github")) bad("github details are required when github is a source");
    if (peers && !release.get("allow_redistribution")->b) bad("peer distribution needs allow_redistribution");
    if (auto* g = doc.get("github"))
        strictTable(*g, {{"repository", Node::String, true, [](const std::string& s) { auto slash = s.find('/'); return slash != std::string::npos && slash > 0 && slash + 1 < s.size() && s.find('/', slash + 1) == std::string::npos; }, {}, 200},
                         {"tag", Node::String, true, nullptr, {}, 128}}, "github");

    auto& install = *doc.get("install");
    strictTable(install, {{"kind", Node::String, true, nullptr, {"portable", "archive", "content", "declarative", "addon", "collection"}}, {"entry", Node::String, false, kPath, {}, 512},
                {"shortcuts", Node::Array, false}, {"preserve", Node::Array, false}, {"host", Node::String, false, kDotted, {}, 96}, {"folder", Node::String, false, folderName, {}, 64}}, "install");
    auto kind = install.get("kind")->s;
    if (auto* s = install.get("shortcuts")) strings(*s, "install.shortcuts", 1, 2, nullptr, {"applications", "desktop"});
    if (auto* p = install.get("preserve")) strings(*p, "install.preserve", 1, 32, kPath);
    if (kind == "collection") { if (!doc.has("dependency") || doc.has("artifact")) bad("a collection needs dependencies and no artifacts"); }
    else if (!doc.has("artifact")) bad("artifacts are required");

    if (auto* a = doc.get("artifact")) {
        if (a->kind != Node::Array || a->items.empty() || a->items.size() > 128) bad("artifact must list 1 to 128 builds");
        for (auto& item : a->items)
            strictTable(item, {{"os", Node::String, true, nullptr, {"windows", "linux", "macos"}}, {"arch", Node::String, true, nullptr, {"arm64", "x64", "universal"}}, {"min_os", Node::String, false, kNumber, {}, 32},
                        {"libc", Node::String, false, nullptr, {"glibc", "musl"}}, {"min_libc", Node::String, false, kNumber, {}, 32}, {"file", Node::String, true, kPath, {}, 512},
                        {"entry", Node::String, false, kPath, {}, 512}, {"component", Node::String, false, kDotted, {}, 96}}, "artifact");
    }
    if (auto* c = doc.get("component")) {
        if (c->kind != Node::Array || c->items.empty() || c->items.size() > 32) bad("component must list 1 to 32 entries");
        for (auto& item : c->items)
            strictTable(item, {{"id", Node::String, true, kDotted, {}, 96}, {"label", Node::String, true, nullptr, {}, 128}, {"required", Node::Bool, true}, {"selected", Node::Bool, true}}, "component");
    }
    if (auto* d = doc.get("dependency")) {
        if (d->kind != Node::Array || d->items.empty() || d->items.size() > 32) bad("dependency must list 1 to 32 entries");
        for (auto& item : d->items)
            strictTable(item, {{"id", Node::String, true, kDotted, {}, 96}, {"publisher", Node::String, true, hex64, {}, 64}, {"branch", Node::String, true, kDotted, {}, 96},
                        {"minimum", Node::String, true, kSemver, {}, 96}, {"before", Node::String, true, kSemver, {}, 96}, {"component", Node::String, false, kDotted, {}, 96}}, "dependency");
    }
    if (auto* p = doc.get("page")) {
        strictTable(*p, {{"summary", Node::String, true, nullptr, {}, 180}, {"about", Node::String, false, nullptr, {}, 8192}, {"accent", Node::String, false, nullptr, {"lagoon", "violet", "apricot"}},
                    {"artwork", Node::String, false, nullptr, {"ridge", "none"}}, {"highlights", Node::Array, false}, {"documentation", Node::String, false, kUrl, {}, 1024},
                    {"support", Node::String, false, kUrl, {}, 1024}, {"blocks", Node::Array, false}}, "page");
        if (auto* h = p->get("highlights")) strings(*h, "page.highlights", 1, 6, [](const std::string& s) { return s.size() <= 80; });
    }
    if (auto* l = doc.get("launch")) {
        if (kind != "portable" && kind != "declarative") bad("only portable and declarative packages can launch");
        strictTable(*l, {{"kind", Node::String, true, nullptr, {"application"}}, {"target", Node::String, true, nullptr, {"installed-entry"}}, {"default_profile", Node::String, true, kDotted, {}, 96}, {"profile", Node::Array, true}}, "launch");
        auto& profiles = *l->get("profile");
        if (profiles.items.empty() || profiles.items.size() > 12) bad("launch.profile must list 1 to 12 profiles");
        for (auto& item : profiles.items) {
            strictTable(item, {{"id", Node::String, true, kDotted, {}, 96}, {"label", Node::String, true, nullptr, {}, 64}, {"args", Node::Array, true}}, "launch.profile");
            auto& args = *item.get("args");
            if (args.items.size() > 16) bad("too many launch arguments");
            for (auto& a : args.items)
                if (a.kind != Node::String || a.s.empty() || a.s.size() > 512 || std::any_of(a.s.begin(), a.s.end(), [](unsigned char c) { return c < 0x20; })) bad("bad launch argument");
        }
    }
    if (auto* e = doc.get("extensions")) {
        table(*e, "extensions");
        for (auto& [name, ext] : e->fields) {
            if (!dotted(name, 96, 2)) bad("extension names need a dotted reverse-domain form");
            table(ext, "extension");
            for (auto& [k, v] : ext.fields) if (k != "major" && k != "required" && k != "data") bad("unknown extension field " + k);
            if (!ext.has("major") || ext.get("major")->kind != Node::Int || ext.get("major")->i < 1 || !ext.has("required") || ext.get("required")->kind != Node::Bool) bad("extension needs major and required");
            if (ext.get("required")->b) semantic("UNSUPPORTED_EXTENSION");              // never guessed at
        }
    }

    // --- meaning (decisions.md section 16) ---
    std::set<std::string> components, deps;
    if (auto* c = doc.get("component")) for (auto& i : c->items) require(components.insert(i.get("id")->s).second, "DUPLICATE_COMPONENT");
    if (auto* d = doc.get("dependency")) for (auto& i : d->items) require(deps.insert(i.get("id")->s).second, "DUPLICATE_DEPENDENCY");
    require(components.empty() || kind == "declarative", "COMPONENT_KIND");
    require(!install.has("shortcuts") || doc.has("launch"), "SHORTCUT");
    require(install.has("host") == (kind == "addon") && (kind != "addon" || deps.count(install.get("host")->s)), "HOST");
    if (auto* c = doc.get("component")) for (auto& i : c->items) require(!i.get("required")->b || i.get("selected")->b, "REQUIRED_COMPONENT");
    if (auto* d = doc.get("dependency")) for (auto& i : d->items) require(!i.has("component") || components.count(i.get("component")->s), "DEPENDENCY_COMPONENT");
    if (auto* l = doc.get("launch")) {
        std::set<std::string> ids;
        for (auto& i : l->get("profile")->items) require(ids.insert(i.get("id")->s).second, "DUPLICATE_PROFILE");
        require(ids.count(l->get("default_profile")->s), "DEFAULT_PROFILE");
    }
    std::set<std::tuple<std::string, std::string, std::string, std::string>> targets;
    if (auto* a = doc.get("artifact")) {
        for (auto& item : a->items) {
            auto os = item.get("os")->s, arch = item.get("arch")->s;
            require(arch != "universal" || os == "macos", "ARCH");
            require(item.has("libc") == item.has("min_libc") && item.has("libc") == (os == "linux"), "LIBC");
            std::string part = item.has("component") ? item.get("component")->s : "";
            require(part.empty() || components.count(part), "COMPONENT");
            std::string libc = item.has("libc") ? item.get("libc")->s : "";
            require(targets.insert({os, arch, libc, part}).second, "DUPLICATE_TARGET");
            bool base = part.empty();
            if (base && (kind == "portable" || kind == "declarative")) require(item.has("entry") || install.has("entry"), "NO_ENTRY");
            else require(!item.has("entry"), "UNEXPECTED_ENTRY");
        }
    }
    require(kind == "portable" || kind == "declarative" || !install.has("entry"), "UNEXPECTED_ENTRY");
    std::set<std::string> all = components; all.insert("");
    for (auto& [os, arch, libc, part] : targets)
        for (auto& p : all) require(targets.count({os, arch, libc, p}), "MISSING_TARGET");
}

Package read(const Node& d) {
    Package p;
    auto text = [](const Node* n, const char* k) { auto* v = n->get(k); return v ? v->s : std::string(); };
    p.id = text(d.get("package"), "id"); p.name = text(d.get("package"), "name"); p.version = text(d.get("package"), "version");
    p.publisher = text(d.get("package"), "publisher"); p.branch = text(d.get("release"), "branch");
    auto& install = *d.get("install");
    p.kind = text(&install, "kind"); p.entry = text(&install, "entry"); p.folder = text(&install, "folder");
    if (auto* x = install.get("preserve")) for (auto& i : x->items) p.preserve.push_back(i.s);
    if (auto* x = install.get("shortcuts")) for (auto& i : x->items) p.shortcuts.push_back(i.s);
    if (auto* c = d.get("component")) for (auto& i : c->items) p.components.push_back(i.get("id")->s);
    if (auto* a = d.get("artifact"))
        for (auto& i : a->items) p.artifacts.push_back({text(&i, "os"), text(&i, "arch"), text(&i, "min_os"), text(&i, "libc"), text(&i, "min_libc"), text(&i, "file"), text(&i, "entry"), text(&i, "component")});
    if (auto* l = d.get("launch")) {
        p.launchable = true; p.defaultProfile = text(l, "default_profile");
        for (auto& i : l->get("profile")->items) {
            Package::Profile pr{text(&i, "id"), text(&i, "label"), {}};
            for (auto& a : i.get("args")->items) pr.args.push_back(a.s);
            p.profiles.push_back(std::move(pr));
        }
    }
    return p;
}
}
