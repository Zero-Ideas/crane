#include "roles.hpp"
#include <algorithm>
#include <sodium.h>
#include <memory>
#include <openssl/pem.h>
#include <openssl/rsa.h>

namespace crane::tuf {
namespace {
[[noreturn]] void bad(const std::string& why) { throw Error(Err::Malformed, why); }

const Value& need(const Value& obj, const char* key, Value::Kind kind, const char* what) {
    auto* v = obj.get(key);
    if (!v || v->kind != kind) bad(std::string(what) + ": missing or wrong type for " + key);
    return *v;
}
const Value* maybe(const Value& obj, const char* key, Value::Kind kind, const char* what) {
    auto* v = obj.get(key);
    if (!v) return nullptr;
    if (v->kind != kind) bad(std::string(what) + ": wrong type for " + key);
    return v;
}
bool isHex(const std::string& s, size_t n) { unsigned char tmp[64]; return n%2==0 && n/2 <= sizeof tmp && fromHex(s, tmp, n / 2); }

void common(const Value& s, const char* type, int64_t& version, int64_t& expires) {
    if (need(s, "_type", Value::Str, type).s != type) bad(std::string("not a ") + type + " role");
    auto& spec = need(s, "spec_version", Value::Str, type).s;
    if (spec.rfind("1.", 0) != 0) throw Error(Err::Unsupported, "unsupported spec_version " + spec);
    version = need(s, "version", Value::Int, type).i;
    if (version < 1) bad("version must be at least 1");
    expires = parseTime(need(s, "expires", Value::Str, type).s);
}

using PublicKey = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
PublicKey parsePem(const std::string& text) {
    std::unique_ptr<BIO, decltype(&BIO_free)> in(BIO_new_mem_buf(text.data(), int(text.size())), BIO_free);
    return PublicKey(in ? PEM_read_bio_PUBKEY(in.get(), nullptr, nullptr, nullptr) : nullptr, EVP_PKEY_free);
}
bool supportedPem(const std::string& type, const std::string& scheme, const std::string& text) {
    if (text.size() > 8192 || !text.starts_with("-----BEGIN PUBLIC KEY-----")) return false;
    auto key = parsePem(text);
    if (!key) return false;
    if (type == "rsa" && EVP_PKEY_is_a(key.get(), "RSA") && EVP_PKEY_get_bits(key.get()) >= 2048 && EVP_PKEY_get_bits(key.get()) <= 8192)
        return scheme == "rsassa-pss-sha256" || scheme == "rsassa-pss-sha384" || scheme == "rsassa-pss-sha512";
    if (type != "ecdsa" || !EVP_PKEY_is_a(key.get(), "EC")) return false;
    char curve[80]{};
    if (EVP_PKEY_get_group_name(key.get(), curve, sizeof curve, nullptr) != 1) return false;
    return (scheme == "ecdsa-sha2-nistp256" && std::string_view(curve) == "prime256v1") ||
           (scheme == "ecdsa-sha2-nistp384" && std::string_view(curve) == "secp384r1");
}
bool verifyPem(const Key& k, const std::string& hex, const std::string& data) {
    unsigned char sig[1024];
    if (hex.empty() || hex.size() > 2*sizeof sig || !fromHex(hex, sig, hex.size()/2)) return false;
    auto key = parsePem(k.pem);
    auto digest = k.scheme.ends_with("256") ? EVP_sha256() : k.scheme.ends_with("384") ? EVP_sha384() : EVP_sha512();
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    EVP_PKEY_CTX* params = nullptr;
    if (!ctx || !key || EVP_DigestVerifyInit(ctx.get(), &params, digest, nullptr, key.get()) != 1) return false;
    if (k.scheme.starts_with("rsassa-") &&
        (EVP_PKEY_CTX_set_rsa_padding(params, RSA_PKCS1_PSS_PADDING) <= 0 ||
         EVP_PKEY_CTX_set_rsa_mgf1_md(params, digest) <= 0)) return false;
    return EVP_DigestVerify(ctx.get(), sig, hex.size()/2, reinterpret_cast<const unsigned char*>(data.data()), data.size()) == 1;
}
KeySet parseKeys(const Value& obj) {
    KeySet set;
    for (size_t k = 0; k < obj.keys.size(); ++k) {
        auto& id = obj.keys[k]; auto& key = obj.a[k];
        if (key.kind != Value::Obj) bad("key must be an object");
        auto& type = need(key, "keytype", Value::Str, "key").s;
        auto& scheme = need(key, "scheme", Value::Str, "key").s;
        auto& val = need(key, "keyval", Value::Obj, "key");
        auto& pub = need(val, "public", Value::Str, "key").s;
        Key parsed;
        if (type == "ed25519" && scheme == "ed25519" && fromHex(pub, parsed.pub, 32)) set.keys[id] = parsed;
        else if (supportedPem(type, scheme, pub)) set.keys[id] = Key{{},scheme,pub};
        else set.unsupported.insert(id);
    }
    return set;
}
RoleSpec parseSpec(const Value& v, const KeySet& keys, const char* what) {
    if (v.kind != Value::Obj) bad(std::string(what) + ": role must be an object");
    RoleSpec spec;
    for (auto& k : need(v, "keyids", Value::Arr, what).a) {
        if (k.kind != Value::Str) bad("key id must be text");
        if (std::find(spec.keyids.begin(), spec.keyids.end(), k.s) != spec.keyids.end()) bad("duplicate key id in role");
        spec.keyids.push_back(k.s);
    }
    spec.threshold = need(v, "threshold", Value::Int, what).i;
    if (spec.threshold < 1) bad("threshold must be at least 1");
    int64_t usable = 0;
    for (auto& id : spec.keyids) usable += keys.keys.count(id);
    if (usable < spec.threshold) throw Error(Err::Unsupported, std::string(what) + ": threshold cannot be met with supported keys");
    return spec;
}
MetaRef parseMetaRef(const Value& v, const char* what) {
    if (v.kind != Value::Obj) bad(std::string(what) + ": meta entry must be an object");
    MetaRef ref;
    ref.version = need(v, "version", Value::Int, what).i;
    if (ref.version < 1) bad("meta version must be at least 1");
    if (auto* len = maybe(v, "length", Value::Int, what)) { if (len->i < 0) bad("negative length"); ref.length = len->i; }
    if (auto* h = maybe(v, "hashes", Value::Obj, what)) {
        for (size_t k = 0; k < h->keys.size(); ++k) {
            if (h->a[k].kind != Value::Str) bad("hash must be text");
            if (h->keys[k] == "sha256") { if (!isHex(h->a[k].s, 64)) bad("bad sha256 value"); ref.sha256 = h->a[k].s; }
            else if(h->keys[k]=="sha512"){ if(!isHex(h->a[k].s,128))bad("bad sha512 value"); ref.sha512=h->a[k].s; }
            else throw Error(Err::Unsupported, "unsupported hash algorithm " + h->keys[k]);
        }
    }
    return ref;
}
}

bool validRoleName(const std::string& n) {
    if (n.empty() || n.size() > 64) return false;
    return std::all_of(n.begin(), n.end(), [](unsigned char c) { return c >= 32 && c != 127; });
}
bool validLogicalPath(const std::string& p) {
    if (p.empty() || p.size() > 1024 || p[0] == '/') return false;
    size_t start = 0;
    while (start <= p.size()) {
        auto end = p.find('/', start);
        auto seg = p.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (seg.empty() || seg == "." || seg == "..") return false;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return p.find('\\') == std::string::npos && p.find('\0') == std::string::npos;
}

Envelope parseEnvelope(std::string_view bytes) {
    auto v = parse(bytes);
    if (v.kind != Value::Obj) bad("metadata must be an object");
    auto* sig = v.get("signatures");
    auto* sgn = v.get("signed");
    if (!sig || sig->kind != Value::Arr || !sgn || sgn->kind != Value::Obj) bad("metadata needs signed and signatures");
    Envelope env;
    env.signedValue = *sgn;
    env.canonicalBytes = canonical(*sgn);   // never rebuilt from typed fields
    std::set<std::string> seen;
    for (auto& s : sig->a) {
        if (s.kind != Value::Obj) bad("signature must be an object");
        auto& id = need(s, "keyid", Value::Str, "signature").s;
        auto& hex = need(s, "sig", Value::Str, "signature").s;
        if (!seen.insert(id).second) bad("duplicate signature for one key id");
        env.signatures.emplace_back(id, hex);
    }
    return env;
}

int64_t countValid(const Envelope& env, const KeySet& keys, const RoleSpec& role) {
    std::set<std::string> counted;
    for (auto& [id, hex] : env.signatures) {
        if (std::find(role.keyids.begin(), role.keyids.end(), id) == role.keyids.end()) continue;
        auto key = keys.keys.find(id);
        if (key == keys.keys.end()) continue;
        if (!key->second.pem.empty()) {
            if (verifyPem(key->second, hex, env.canonicalBytes)) counted.insert(id);
            continue;
        }
        unsigned char sig[64];
        if (!fromHex(hex, sig, 64)) continue;   // wrong length or encoding: this signature simply does not count
        if (crypto_sign_verify_detached(sig, (const unsigned char*)env.canonicalBytes.data(), env.canonicalBytes.size(), key->second.pub) == 0)
            counted.insert(id);
    }
    return (int64_t)counted.size();
}
void requireThreshold(const Envelope& env, const KeySet& keys, const RoleSpec& role, const std::string& roleName) {
    auto n = countValid(env, keys, role);
    if (n < role.threshold)
        throw Error(Err::Unsigned, roleName + " is signed by " + std::to_string(n) + " of " + std::to_string(role.threshold) + " required keys", roleName);
}

void verifyBytes(const MetaRef& ref, std::string_view bytes, const std::string& what) {
    if(ref.sha512){
        unsigned char got[64],want[64];
        crypto_hash_sha512(got,reinterpret_cast<const unsigned char*>(bytes.data()),bytes.size());
        if(!fromHex(*ref.sha512,want,64)||sodium_memcmp(got,want,64))
            throw Error(Err::LengthOrHash, what + ": SHA-512 differs from signed metadata");
    }
    if (ref.length && (int64_t)bytes.size() != *ref.length) throw Error(Err::LengthOrHash, what + ": length differs from signed metadata");
    if (ref.sha256) {
        auto got = sha256Hex(bytes);
        std::string want = *ref.sha256;
        std::transform(want.begin(), want.end(), want.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        if (sodium_memcmp(got.data(), want.data(), 64) != 0) throw Error(Err::LengthOrHash, what + ": hash differs from signed metadata");
    }
}

Root parseRoot(const Envelope& env) {
    auto& s = env.signedValue;
    Root r;
    common(s, "root", r.version, r.expires);
    if (auto* c = maybe(s, "consistent_snapshot", Value::Bool, "root")) r.consistentSnapshot = c->b;
    r.keys = parseKeys(need(s, "keys", Value::Obj, "root"));
    auto& roles = need(s, "roles", Value::Obj, "root");
    for (auto n : {"root", "timestamp", "snapshot", "targets"})
        r.roles[n] = parseSpec(need(roles, n, Value::Obj, "root roles"), r.keys, n);
    return r;
}
Timestamp parseTimestamp(const Envelope& env) {
    auto& s = env.signedValue;
    Timestamp t;
    common(s, "timestamp", t.version, t.expires);
    auto& meta = need(s, "meta", Value::Obj, "timestamp");
    if (meta.keys.size() != 1 || meta.keys[0] != "snapshot.json") bad("timestamp must reference exactly snapshot.json");
    t.snapshot = parseMetaRef(meta.a[0], "timestamp");
    return t;
}
Snapshot parseSnapshot(const Envelope& env) {
    auto& s = env.signedValue;
    Snapshot sn;
    common(s, "snapshot", sn.version, sn.expires);
    auto& meta = need(s, "meta", Value::Obj, "snapshot");
    for (size_t k = 0; k < meta.keys.size(); ++k) {
        auto& n = meta.keys[k];
        if (n.size() <= 5 || n.compare(n.size() - 5, 5, ".json") != 0 || !validRoleName(n.substr(0, n.size() - 5))) bad("bad role file name in snapshot: " + n);
        sn.meta[n] = parseMetaRef(meta.a[k], "snapshot");
    }
    return sn;
}

Targets parseTargets(const Envelope& env) {
    auto& s = env.signedValue;
    Targets t;
    common(s, "targets", t.version, t.expires);
    auto& list = need(s, "targets", Value::Obj, "targets");
    for (size_t k = 0; k < list.keys.size(); ++k) {
        auto& path = list.keys[k]; auto& e = list.a[k];
        if (!validLogicalPath(path)) bad("unsafe target path: " + path);
        if (e.kind != Value::Obj) bad("target entry must be an object");
        TargetEntry te;
        te.length = need(e, "length", Value::Int, "target").i;
        if (te.length < 0) bad("negative target length");
        auto& hashes = need(e, "hashes", Value::Obj, "target");
        auto* h = hashes.get("sha256");
        if (!h || h->kind != Value::Str || !isHex(h->s, 64)) throw Error(Err::Unsupported, "every Crane target needs a sha256 hash");
        for (auto& other : hashes.keys) if (other != "sha256" && other != "sha512") throw Error(Err::Unsupported, "unsupported hash algorithm " + other);
        if(auto* sum=hashes.get("sha512")){
            if(sum->kind!=Value::Str||!isHex(sum->s,128))bad("bad sha512 value");
            te.sha512=sum->s;
        }
        te.sha256 = h->s;
        std::transform(te.sha256.begin(), te.sha256.end(), te.sha256.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        if (auto* c = e.get("custom")) te.custom = canonical(*c);
        t.targets[path] = std::move(te);
    }
    if (auto* d = maybe(s, "delegations", Value::Obj, "targets")) {
        if (d->get("succinct_roles")) throw Error(Err::Unsupported, "succinct delegations are not supported");
        t.delegationKeys = parseKeys(need(*d, "keys", Value::Obj, "delegations"));
        std::set<std::string> names;
        for (auto& r : need(*d, "roles", Value::Arr, "delegations").a) {
            if (r.kind != Value::Obj) bad("delegated role must be an object");
            Delegation dl;
            dl.name = need(r, "name", Value::Str, "delegated role").s;
            if (!validRoleName(dl.name) || dl.name == "root" || dl.name == "timestamp" || dl.name == "snapshot" || dl.name == "targets")
                bad("unusable delegated role name");
            if (!names.insert(dl.name).second) bad("duplicate delegated role name");
            dl.spec = parseSpec(r, t.delegationKeys, dl.name.c_str());
            if (auto* term = maybe(r, "terminating", Value::Bool, "delegated role")) dl.terminating = term->b;
            auto* paths = maybe(r, "paths", Value::Arr, "delegated role");
            auto* pre = maybe(r, "path_hash_prefixes", Value::Arr, "delegated role");
            if ((paths != nullptr) == (pre != nullptr)) bad("a delegated role needs exactly one of paths or path_hash_prefixes");
            if (paths) for (auto& p : paths->a) {
                if (p.kind != Value::Str || p.s.empty()) bad("bad path pattern");
                if (p.s.find_first_of("[]\\") != std::string::npos) throw Error(Err::Unsupported, "unsupported path pattern " + p.s);
                dl.paths.push_back(p.s);
            }
            if (pre) for (auto& p : pre->a) {
                if (p.kind != Value::Str || p.s.empty() || p.s.size() > 64 || p.s.find_first_not_of("0123456789abcdef") != std::string::npos) bad("bad hash prefix");
                dl.hashPrefixes.push_back(p.s);
            }
            t.delegations.push_back(std::move(dl));
        }
    }
    return t;
}

namespace {
bool globSegment(std::string_view pat, std::string_view s) {
    // '*' and '?' only, case-sensitive on every platform
    size_t p = 0, i = 0, star = std::string_view::npos, mark = 0;
    while (i < s.size()) {
        if (p < pat.size() && (pat[p] == '?' || pat[p] == s[i])) { ++p; ++i; }
        else if (p < pat.size() && pat[p] == '*') { star = p++; mark = i; }
        else if (star != std::string_view::npos) { p = star + 1; i = ++mark; }
        else return false;
    }
    while (p < pat.size() && pat[p] == '*') ++p;
    return p == pat.size();
}
std::vector<std::string_view> split(std::string_view s) {
    std::vector<std::string_view> out;
    size_t start = 0;
    for (;;) {
        auto end = s.find('/', start);
        out.push_back(s.substr(start, end == std::string_view::npos ? end : end - start));
        if (end == std::string_view::npos) return out;
        start = end + 1;
    }
}
}

bool delegatedTo(const Delegation& d, const std::string& path) {
    if (!d.hashPrefixes.empty()) {
        auto h = sha256Hex(path);
        return std::any_of(d.hashPrefixes.begin(), d.hashPrefixes.end(), [&](auto& p) { return h.rfind(p, 0) == 0; });
    }
    auto target = split(path);
    for (auto& pattern : d.paths) {
        auto parts = split(pattern);
        if (parts.size() != target.size()) continue;
        bool all = true;
        for (size_t k = 0; k < parts.size() && all; ++k) all = globSegment(parts[k], target[k]);
        if (all) return true;
    }
    return false;
}
}
