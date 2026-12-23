#include "author.hpp"
#include "json.hpp"
#include <fstream>
#include <sodium.h>
#include <cstdio>
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

namespace crane::release {
using json = nlohmann::json;
using tuf::Err;
using tuf::Error;

namespace {
[[noreturn]] void storage(const std::string& m) { throw Error(Err::Storage, m); }
std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) storage("cannot read " + p.string());
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
void writeAtomic(const fs::path& file, const std::string& bytes) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    auto tmp = file; tmp += ".tmp";
    { std::ofstream out(tmp, std::ios::binary | std::ios::trunc); out.write(bytes.data(), (std::streamsize)bytes.size()); out.flush(); if (!out) storage("cannot write " + file.string()); }
    fs::rename(tmp, file, ec);
    if (ec) storage("cannot replace " + file.string());
}
std::string iso(int64_t t) {
    std::time_t x = (std::time_t)t; std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &x);
#else
    gmtime_r(&x, &tm);
#endif
    char b[32]; std::strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%SZ", &tm); return b;
}
json keyObject(const KeyPair& k) { return {{"keytype", "ed25519"}, {"scheme", "ed25519"}, {"keyval", {{"public", tuf::toHex(k.pk, 32)}}}}; }
std::string signEnvelope(const json& body, std::vector<const KeyPair*> signers) {
    auto canon = tuf::canonical(tuf::parse(body.dump()));
    json sigs = json::array();
    for (auto* k : signers) {
        unsigned char sig[64];
        crypto_sign_detached(sig, nullptr, (const unsigned char*)canon.data(), canon.size(), k->sk);
        sigs.push_back({{"keyid", k->id()}, {"sig", tuf::toHex(sig, 64)}});
    }
    return json{{"signed", body}, {"signatures", sigs}}.dump();
}
json hashesOf(const std::string& s) { return {{"sha256", tuf::sha256Hex(s)}}; }
}

std::string sha256OfFile(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) storage("cannot read " + file.string());
    crypto_hash_sha256_state st; crypto_hash_sha256_init(&st);
    std::vector<char> buf(1 << 20);
    while (in) { in.read(buf.data(), (std::streamsize)buf.size()); if (in.gcount() > 0) crypto_hash_sha256_update(&st, (const unsigned char*)buf.data(), (unsigned long long)in.gcount()); }
    if (in.bad()) storage("cannot read " + file.string());
    unsigned char d[32]; crypto_hash_sha256_final(&st, d);
    return tuf::toHex(d, 32);
}
KeyPair KeyPair::generate() { KeyPair k; crypto_sign_keypair(k.pk, k.sk); return k; }
std::string KeyPair::id() const { return tuf::sha256Hex(tuf::canonical(tuf::parse(keyObject(*this).dump()))); }
void createPrivate(const fs::path& file,const std::string& bytes) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
#ifdef _WIN32
    auto out=_wfopen(file.c_str(),L"wbx");
#else
    int fd=::open(file.c_str(),O_CREAT|O_EXCL|O_WRONLY|O_CLOEXEC,0600);
    auto out=fd<0?nullptr:fdopen(fd,"wb");
    if(fd>=0&&!out)::close(fd);
#endif
    if(!out)storage("Could not create private file. Choose an unused path in a private folder.");
    bool complete=std::fwrite(bytes.data(),1,bytes.size(),out)==bytes.size();
    if(std::fclose(out)!=0||!complete){
        fs::remove(file,ec);
        storage("Could not write private file");
    }
}
void KeyPair::save(const fs::path& file) const {
    createPrivate(file,tuf::toHex(sk,64));
}
KeyPair KeyPair::load(const fs::path& file) {
    auto text = slurp(file);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    KeyPair k;
    if (!tuf::fromHex(text, k.sk, 64)) storage("malformed key file " + file.string());
    crypto_sign_ed25519_sk_to_pk(k.pk, k.sk);
    return k;
}
AuthorKeys loadKeys(const fs::path& dir) {
    return {KeyPair::load(dir / "root.key"), KeyPair::load(dir / "timestamp.key"), KeyPair::load(dir / "snapshot.key"),
            KeyPair::load(dir / "targets.key"), KeyPair::load(dir / "publisher.key")};
}
void generateKeys(const fs::path& dir) {
    for (auto n : {"root", "timestamp", "snapshot", "targets", "publisher"}) {
        auto f = dir / (std::string(n) + ".key");
        if (fs::exists(f)) throw Error(Err::Storage, "a key already exists: " + f.string());
        KeyPair::generate().save(f);
    }
}
void requireOutside(const fs::path& keyDir, const fs::path& project) {
    std::error_code ec;
    auto k = fs::weakly_canonical(keyDir, ec), p = fs::weakly_canonical(project, ec);
    auto rel = k.lexically_relative(p);
    if (!rel.empty() && *rel.begin() != "..") throw Error(Err::Unsupported, "signing keys must be kept outside the project folder");
}

struct Author::State {
    int64_t timestamp = 0, snapshot = 0, targets = 0, publisher = 0;
    std::map<std::string, TargetFileEntry> entries;
    json toJson() const {
        json t = json::object();
        for (auto& [k, v] : entries) t[k] = {{"length", v.length}, {"sha256", v.sha256}, {"custom", v.custom}};
        return {{"timestamp", timestamp}, {"snapshot", snapshot}, {"targets", targets}, {"publisher", publisher}, {"entries", t}};
    }
};

namespace {
json rootBody(const AuthorKeys& k, int64_t expires) {
    json keys = json::object();
    for (auto* x : {&k.root, &k.timestamp, &k.snapshot, &k.targets}) keys[x->id()] = keyObject(*x);
    auto spec = [](const KeyPair& x) { return json{{"keyids", json::array({x.id()})}, {"threshold", 1}}; };
    return {{"_type", "root"}, {"spec_version", "1.0.31"}, {"version", 1}, {"expires", iso(expires)}, {"consistent_snapshot", true}, {"keys", keys},
            {"roles", {{"root", spec(k.root)}, {"timestamp", spec(k.timestamp)}, {"snapshot", spec(k.snapshot)}, {"targets", spec(k.targets)}}}};
}
}

void Author::init(const fs::path& repo, const AuthorKeys& keys, int64_t now, int64_t lifetime) {
    if (fs::exists(repo / "metadata" / "1.root.json")) throw Error(Err::Storage, "a repository already exists here");
    writeAtomic(repo / "metadata" / "1.root.json", signEnvelope(rootBody(keys, now + 365 * 24 * 3600), {&keys.root}));
    Author a(repo, keys, now, lifetime);
    a.commit();
}

Author::Author(const fs::path& repo, AuthorKeys keys, int64_t now, int64_t lifetime) : repo_(repo), keys_(std::move(keys)), now_(now), lifetime_(lifetime), s_(std::make_unique<State>()) {
    auto state = repo_ / "author-state.json";
    if (fs::exists(state)) {
        auto doc = json::parse(slurp(state), nullptr, false);
        if (doc.is_discarded()) storage("author-state.json is unreadable");
        s_->timestamp = doc.value("timestamp", 0); s_->snapshot = doc.value("snapshot", 0); s_->targets = doc.value("targets", 0); s_->publisher = doc.value("publisher", 0);
        json entries = doc.value("entries", json::object());
        for (auto& [k, v] : entries.items()) s_->entries[k] = {v.value("length", 0), v.value("sha256", ""), v.value("custom", "")};
    }
}
Author::~Author() = default;
std::string Author::anchor() const { return slurp(repo_ / "metadata" / "1.root.json"); }

std::optional<TargetFileEntry> Author::get(const std::string& path) const {
    auto it = s_->entries.find(path);
    if (it == s_->entries.end()) return std::nullopt;
    return it->second;
}
void Author::put(const std::string& path, const std::string& bytes, const std::string& customJson) {
    if (!tuf::validLogicalPath(path)) throw Error(Err::Malformed, "unsafe target path");
    if (!customJson.empty()) tuf::parse(customJson);                                  // must be valid JSON
    writeAtomic(targets() / fs::path(path), bytes);
    s_->entries[path] = {(int64_t)bytes.size(), tuf::sha256Hex(bytes), customJson.empty() ? "" : tuf::canonical(tuf::parse(customJson))};
}
void Author::putFile(const std::string& path, const fs::path& file, const std::string& sha256, const std::string& customJson, bool take) {
    if (!tuf::validLogicalPath(path)) throw Error(Err::Malformed, "unsafe target path");
    auto custom = customJson.empty() ? "" : tuf::canonical(tuf::parse(customJson));
    auto dst = targets() / fs::path(path), tmp = dst; tmp += ".tmp";
    std::error_code ec;
    fs::create_directories(dst.parent_path(), ec);
    fs::remove(tmp, ec);
    if (take) { fs::rename(file, tmp, ec); if (ec) take = false; }            // another drive: copy
    if (!take) { fs::copy_file(file, tmp, fs::copy_options::overwrite_existing, ec); if (ec) { auto why = ec.message(); fs::remove(tmp, ec); storage("cannot copy the package: " + why); } }
    try {
        if (sha256OfFile(tmp) != sha256) throw Error(Err::LengthOrHash, "the file changed");   // what will be served, not what was read before
        auto size = (int64_t)fs::file_size(tmp);
        fs::rename(tmp, dst);
        s_->entries[path] = {size, sha256, custom};
    } catch (...) { fs::remove(tmp, ec); throw; }
}
std::vector<std::string> Author::paths() const { std::vector<std::string> out; for (auto& [k, v] : s_->entries) out.push_back(k); return out; }
void Author::remove(const std::string& path) { s_->entries.erase(path); std::error_code ec; fs::remove(targets() / fs::path(path), ec); }

void Author::commit() {
    auto expires = now_ + lifetime_;
    auto common = [&](const char* type, int64_t version) {
        return json{{"_type", type}, {"spec_version", "1.0.31"}, {"version", version}, {"expires", iso(expires)}};
    };
    ++s_->publisher; ++s_->targets; ++s_->snapshot; ++s_->timestamp;
    if (timeVersions_) s_->timestamp = std::max(s_->timestamp, now_);
    json t = common("targets", s_->publisher);
    t["targets"] = json::object();
    for (auto& [path, e] : s_->entries) {
        json entry = {{"length", e.length}, {"hashes", {{"sha256", e.sha256}}}};
        if (!e.custom.empty()) entry["custom"] = json::parse(e.custom);
        t["targets"][path] = entry;
    }
    auto publisher = signEnvelope(t, {&keys_.publisher});
    json top = common("targets", s_->targets);
    top["targets"] = json::object();
    top["delegations"] = {{"keys", {{keys_.publisher.id(), keyObject(keys_.publisher)}}},
                          {"roles", json::array({{{"name", "publisher"}, {"keyids", json::array({keys_.publisher.id()})}, {"threshold", 1}, {"terminating", true}, {"paths", json::array({"*/*/*", "*/*/*/*"})}}})}};
    auto topBytes = signEnvelope(top, {&keys_.targets});
    json sn = common("snapshot", s_->snapshot);
    sn["meta"] = {{"targets.json", {{"version", s_->targets}, {"length", topBytes.size()}, {"hashes", hashesOf(topBytes)}}},
                  {"publisher.json", {{"version", s_->publisher}, {"length", publisher.size()}, {"hashes", hashesOf(publisher)}}}};
    auto snapBytes = signEnvelope(sn, {&keys_.snapshot});
    json ts = common("timestamp", s_->timestamp);
    if (timestampLifetime_ > 0) ts["expires"] = iso(now_ + timestampLifetime_);
    ts["meta"] = {{"snapshot.json", {{"version", s_->snapshot}, {"length", snapBytes.size()}, {"hashes", hashesOf(snapBytes)}}}};
    auto tsBytes = signEnvelope(ts, {&keys_.timestamp});
    // Write order matters to readers: versioned files first, the timestamp that points at them last.
    writeAtomic(metadata() / (std::to_string(s_->publisher) + ".publisher.json"), publisher);
    writeAtomic(metadata() / (std::to_string(s_->targets) + ".targets.json"), topBytes);
    writeAtomic(metadata() / (std::to_string(s_->snapshot) + ".snapshot.json"), snapBytes);
    writeAtomic(repo_ / "author-state.json", s_->toJson().dump(2));
    writeAtomic(metadata() / "timestamp.json", tsBytes);
}

std::string refreshTimestamp(const std::string& current, const KeyPair& key, int64_t now, int64_t lifetime) {
    auto doc = json::parse(current, nullptr, false);
    if (doc.is_discarded() || !doc.contains("signed") || doc["signed"].value("_type", "") != "timestamp") storage("not a timestamp file");
    json body = doc["signed"];
    body["version"] = std::max<int64_t>(body.value("version", int64_t(0)) + 1, now);
    body["expires"] = iso(now + lifetime);
    return signEnvelope(body, {&key});
}

tuf::Fetch DirSource::fetch(const std::string& name, size_t maxBytes) {
    if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos || name.find("..") != std::string::npos) return {tuf::Fetch::Denied, {}};
    auto file = dir_ / name;
    std::error_code ec;
    if (!fs::exists(file, ec)) return {tuf::Fetch::Missing, {}};
    std::ifstream in(file, std::ios::binary);
    if (!in) return {tuf::Fetch::Transient, {}};
    auto size = fs::file_size(file, ec);
    std::string data((size_t)std::min<uintmax_t>(ec ? maxBytes : size, maxBytes) + 1, '\0');
    in.read(data.data(), (std::streamsize)data.size());
    data.resize((size_t)in.gcount());
    return {tuf::Fetch::Ok, std::move(data)};
}
std::string DirTargets::readRange(const std::string& logicalPath, uint64_t offset, uint64_t length) {
    if (!tuf::validLogicalPath(logicalPath)) throw Error(Err::Malformed, "unsafe target path");
    std::ifstream in(dir_ / fs::path(logicalPath), std::ios::binary);
    if (!in) throw Error(Err::Transport, "no such file " + logicalPath);
    in.seekg((std::streamoff)offset);
    std::string out(length, '\0');
    in.read(out.data(), (std::streamsize)length);
    out.resize((size_t)in.gcount());
    return out;
}
}
