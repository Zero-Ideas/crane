#include "updater.hpp"
#include <algorithm>
#include <fstream>
#include <sodium.h>

namespace crane::tuf {
namespace fs = std::filesystem;

namespace {
int64_t systemNow() { return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

// The ordered, in-memory trust state of one refresh. Every transition mirrors specification section 5.
struct Trusted {
    Root root;
    std::optional<Timestamp> timestamp;
    std::optional<Snapshot> snapshot;
    std::optional<Snapshot> snapshotFloor;   // an older, root-verified cached snapshot. Only ever a rollback floor
    std::map<std::string, Targets> targets;
    std::map<std::string, std::string> verifiedParent;
    int64_t now = 0;

    bool expired(int64_t expires) const { return now >= expires; }

    void updateRoot(const std::string& bytes) {
        auto env = parseEnvelope(bytes);
        auto next = parseRoot(env);
        requireThreshold(env, root.keys, root.roles.at("root"), "root");          // authorized by the current root
        if (next.version != root.version + 1) throw Error(Err::BadVersion, "root version must be " + std::to_string(root.version + 1), "root", next.version);
        requireThreshold(env, next.keys, next.roles.at("root"), "root");          // and by its own keys
        root = std::move(next);
    }
    void updateTimestamp(const std::string& bytes) {
        if (expired(root.expires)) throw Error(Err::Expired, "final root.json is expired", "root", root.version);
        auto env = parseEnvelope(bytes);
        auto next = parseTimestamp(env);
        requireThreshold(env, root.keys, root.roles.at("timestamp"), "timestamp");
        if (timestamp) {
            if (next.version < timestamp->version) throw Error(Err::BadVersion, "timestamp version went backwards", "timestamp", next.version);
            if (next.version == timestamp->version) throw Error(Err::EqualVersion, "timestamp is not newer", "timestamp", next.version);
            if (next.snapshot.version < timestamp->snapshot.version) throw Error(Err::BadVersion, "snapshot version went backwards", "snapshot", next.snapshot.version);
        }
        timestamp = std::move(next);
        if (expired(timestamp->expires)) throw Error(Err::Expired, "timestamp.json is expired", "timestamp", timestamp->version);
    }
    // A cached snapshot that is no longer current still records what was once true. Keep it as a floor.
    void noteCachedSnapshot(const std::string& bytes) {
        try {
            auto env = parseEnvelope(bytes);
            auto cached = parseSnapshot(env);
            requireThreshold(env, root.keys, root.roles.at("snapshot"), "snapshot");
            if (!snapshotFloor || cached.version > snapshotFloor->version) snapshotFloor = std::move(cached);
        } catch (const Error&) {}
    }
    void updateSnapshot(const std::string& bytes, bool alreadyTrusted) {
        if (!timestamp) throw Error(Err::Repository, "snapshot before timestamp");
        if (expired(timestamp->expires)) throw Error(Err::Expired, "timestamp.json is expired", "timestamp", timestamp->version);
        if (!alreadyTrusted) verifyBytes(timestamp->snapshot, bytes, "snapshot.json");
        auto env = parseEnvelope(bytes);
        auto next = parseSnapshot(env);
        requireThreshold(env, root.keys, root.roles.at("snapshot"), "snapshot");
        if (next.version != timestamp->snapshot.version) throw Error(Err::BadVersion, "snapshot version differs from the timestamp's", "snapshot", next.version);
        const auto* before = snapshot ? &*snapshot : snapshotFloor ? &*snapshotFloor : nullptr;
        if (before && next.version < before->version) throw Error(Err::BadVersion, "snapshot version went backwards", "snapshot", next.version);
        if (before) {
            for (auto& [file, old] : before->meta) {
                auto it = next.meta.find(file);
                if (it == next.meta.end()) throw Error(Err::Repository, "new snapshot is missing " + file, "snapshot", next.version);
                if (it->second.version < old.version) throw Error(Err::BadVersion, file + " went backwards", "snapshot", next.version);
            }
        }
        snapshot = std::move(next);
        if (expired(snapshot->expires)) throw Error(Err::Expired, "snapshot.json is expired", "snapshot", snapshot->version);
    }
    void updateTargets(const std::string& bytes, const std::string& role, const std::string& parent) {
        if (!snapshot) throw Error(Err::Repository, "targets before snapshot");
        if (expired(snapshot->expires)) throw Error(Err::Expired, "snapshot.json is expired", "snapshot", snapshot->version);
        auto meta = snapshot->meta.find(role + ".json");
        if (meta == snapshot->meta.end()) throw Error(Err::Repository, "snapshot has no entry for " + role, role);
        verifyBytes(meta->second, bytes, role + ".json");
        auto env = parseEnvelope(bytes);
        auto next = parseTargets(env);
        if (parent == "root") requireThreshold(env, root.keys, root.roles.at("targets"), role);
        else {
            auto& up = targets.at(parent);
            auto d = std::find_if(up.delegations.begin(), up.delegations.end(), [&](auto& x) { return x.name == role; });
            if (d == up.delegations.end()) throw Error(Err::Repository, parent + " does not delegate to " + role, role);
            requireThreshold(env, up.delegationKeys, d->spec, role);
        }
        if (next.version != meta->second.version) throw Error(Err::BadVersion, role + " version differs from the snapshot's", role, next.version);
        if (expired(next.expires)) throw Error(Err::Expired, role + ".json is expired", role, next.version);
        verifiedParent[role] = parent;
        targets.insert_or_assign(role, std::move(next));
    }
};

bool specChanged(const Root& a, const Root& b, const char* role) {
    auto& x = a.roles.at(role); auto& y = b.roles.at(role);
    if (x.threshold != y.threshold) return true;
    auto kx = x.keyids, ky = y.keyids;
    std::sort(kx.begin(), kx.end()); std::sort(ky.begin(), ky.end());
    if (kx != ky) return true;
    for (auto& id : kx) {
        auto ia = a.keys.keys.find(id), ib = b.keys.keys.find(id);
        if ((ia == a.keys.keys.end()) != (ib == b.keys.keys.end())) return true;
        if (ia != a.keys.keys.end() && ia->second != ib->second) return true;
    }
    return false;
}
}

std::string identityOf(const Anchor& a) { return sha256Hex(parseEnvelope(a.rootBytes).canonicalBytes); }

struct Repository::Impl {
    Anchor anchor;
    Store store;
    Source& source;
    Policy policy;
    std::string identity;
    std::unique_ptr<Trusted> trusted;
    int64_t generation = 0;
    std::vector<std::string> requests;
    size_t bytesUsed = 0;
    std::chrono::steady_clock::time_point started;

    Impl(Anchor a, fs::path dir, Source& s, Policy p) : anchor(std::move(a)), store(std::move(dir)), source(s), policy(std::move(p)) {
        if (!policy.clock) policy.clock = systemNow;
        auto env = parseEnvelope(anchor.rootBytes);
        auto root = parseRoot(env);
        requireThreshold(env, root.keys, root.roles.at("root"), "root");   // the anchor must satisfy its own threshold
        identity = sha256Hex(env.canonicalBytes);
    }

    std::string get(const std::string& name, size_t max) {
        if (policy.cancel && policy.cancel->load()) throw Error(Err::Budget, "cancelled");
        if (std::chrono::steady_clock::now() - started > policy.budget) throw Error(Err::Budget, "time budget exhausted");
        requests.push_back(name);
        auto f = source.fetch(name, max);
        switch (f.status) {
            case Fetch::Missing: throw Error(Err::Missing, name + " does not exist");
            case Fetch::Denied: throw Error(Err::Denied, "access to " + name + " was refused");
            case Fetch::Offline: case Fetch::Transient: throw Error(Err::Transport, "could not read " + name);
            case Fetch::Ok: break;
        }
        if (f.bytes.size() > max) throw Error(Err::Budget, name + " exceeds its size limit");
        bytesUsed += f.bytes.size();
        if (bytesUsed > policy.aggregateBytes) throw Error(Err::Budget, "aggregate download budget exhausted");
        return std::move(f.bytes);
    }
    // A cached copy is only a candidate. It is checked against its parent again on every use.
    static std::string cacheFile(const std::string& role) {
        // Never use a remote name as a path. Keep existing simple names, avoiding
        // aliases on case-insensitive volumes and reserved Windows device names.
        if(role.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-")==role.npos &&
           role!="con" && role!="prn" && role!="aux" && role!="nul" &&
           !role.starts_with("com") && !role.starts_with("lpt"))return role+".json";
        return "role-"+sha256Hex(role)+".json"; // longer than any accepted raw role
    }
    static std::string remoteRole(const std::string& role) {
        constexpr char hex[]="0123456789ABCDEF";
        std::string result;
        for(unsigned char c:role){
            if((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='-'||c=='_'||c=='.'||c=='~')
                result+=char(c);
            else {result+='%';result+=hex[c>>4];result+=hex[c&15];}
        }
        return result;
    }
    std::optional<std::string> local(const std::string& role) { return store.read(cacheFile(role)); }

    void loadRoot() {
        store.recover();
        auto id = store.identity();
        auto stored = store.read("root.json");
        std::string bytes;
        if (!stored) {
            if (id) throw Error(Err::Storage, "the trust store is initialized but its root is missing. Recovery is required");
            bytes = anchor.rootBytes;
            store.commitRoot(bytes, parseRoot(parseEnvelope(bytes)).version, {});
            store.setIdentity(identity);
        } else {
            if (!id || *id != identity) throw Error(Err::Storage, "this trust store belongs to a different repository");
            bytes = *stored;
        }
        Root root;
        try {
            auto env = parseEnvelope(bytes);
            root = parseRoot(env);
            requireThreshold(env, root.keys, root.roles.at("root"), "root");
        } catch (const Error& e) { throw Error(Err::Storage, std::string("the stored root is invalid: ") + e.what()); }
        trusted = std::make_unique<Trusted>();
        trusted->root = std::move(root);
        trusted->now = policy.clock();
    }

    void updateRootChain() {
        auto lower = trusted->root.version + 1;
        for (int n = 0; n < policy.maxRootRotations; ++n) {
            std::string data;
            try { data = get(std::to_string(lower + n) + ".root.json", policy.rootMax); }
            catch (const Error& e) {
                if (e.code == Err::Missing) return;   // a genuinely absent next root ends the chain. Nothing else does
                throw;
            }
            Root before = trusted->root;
            trusted->updateRoot(data);
            std::vector<std::string> drop;
            if (specChanged(before, trusted->root, "timestamp")) drop.push_back("timestamp.json");
            if (specChanged(before, trusted->root, "snapshot")) drop.push_back("snapshot.json");
            store.commitRoot(data, trusted->root.version, drop);
        }
        throw Error(Err::Budget, "root rotation budget exhausted. The current root cannot be shown to be the latest", "root");
    }

    void loadTimestamp() {
        if (auto l = local("timestamp")) {
            try { trusted->updateTimestamp(*l); } catch (const Error&) {}   // a stale cached copy still sets the rollback floor
        }
        auto data = get("timestamp.json", policy.timestampMax);
        try { trusted->updateTimestamp(data); }
        catch (const Error& e) { if (e.code == Err::EqualVersion) return; throw; }
        store.write("timestamp.json", data);
    }
    void loadSnapshot() {
        if (auto l = local("snapshot")) {
            try { trusted->updateSnapshot(*l, true); return; } catch (const Error&) { trusted->noteCachedSnapshot(*l); }
        }
        auto& ref = trusted->timestamp->snapshot;
        size_t max = ref.length ? (size_t)std::min<int64_t>(*ref.length, (int64_t)policy.snapshotMax) : policy.snapshotMax;
        auto name = trusted->root.consistentSnapshot ? std::to_string(ref.version) + ".snapshot.json" : "snapshot.json";
        auto data = get(name, max);
        trusted->updateSnapshot(data, false);
        store.write("snapshot.json", data);
    }
    const Targets& loadTargets(const std::string& role, const std::string& parent) {
        auto have = trusted->targets.find(role);
        if (have != trusted->targets.end()) {
            // One name can appear below two parents with different keys. This client
            // supports one authorizing parent per role within a refresh generation.
            if (trusted->verifiedParent.at(role) != parent)
                throw Error(Err::Repository, "multiple delegators for " + role, role);
            return have->second;
        }
        if (!validRoleName(role)) throw Error(Err::Unsupported, "unusable role name " + role, role);
        if (auto l = local(role)) {
            try { trusted->updateTargets(*l, role, parent); return trusted->targets.at(role); } catch (const Error&) { trusted->targets.erase(role); }
        }
        auto it = trusted->snapshot->meta.find(role + ".json");
        if (it == trusted->snapshot->meta.end()) throw Error(Err::Repository, "snapshot has no entry for " + role, role);
        auto& meta = it->second;
        size_t max = meta.length ? (size_t)std::min<int64_t>(*meta.length, (int64_t)policy.targetsMax) : policy.targetsMax;
        auto name = (trusted->root.consistentSnapshot ? std::to_string(meta.version) + "." : "") + remoteRole(role) + ".json";
        auto data = get(name, max);
        trusted->updateTargets(data, role, parent);
        store.write(cacheFile(role), data);
        return trusted->targets.at(role);
    }
};

Repository::Repository(Anchor a, fs::path dir, Source& s, Policy pol) : p(std::make_unique<Impl>(std::move(a), std::move(dir), s, std::move(pol))) {}
Repository::~Repository() = default;
std::string Repository::identity() const { return p->identity; }
std::vector<std::string> Repository::requests() const { return p->requests; }

Session Repository::refresh() {
    auto& s = *p;
    s.store.lock();
    struct Unlock { Store& st; ~Unlock() { st.unlock(); } } unlock{s.store};   // held only while refreshing
    s.started = std::chrono::steady_clock::now();
    s.bytesUsed = 0;
    s.loadRoot();
    s.updateRootChain();
    s.loadTimestamp();
    s.loadSnapshot();
    s.loadTargets("targets", "root");
    s.generation = s.store.bumpGeneration();
    return {s.identity, s.generation, s.trusted->now};
}

Lookup Repository::lookup(const Session& session, const std::string& path) {
    auto& s = *p;
    s.store.lock();                                                              // lookups write cached roles, so they take turns with refreshes
    struct Unlock { Store& st; ~Unlock() { st.unlock(); } } unlock{s.store};
    if (!s.trusted || session.identity != s.identity || session.generation != s.generation || s.store.generation() != s.generation)
        throw Error(Err::Stale, "this session no longer matches the trusted repository state");
    if (!validLogicalPath(path)) throw Error(Err::Malformed, "unsafe target path");
    struct Visit { std::string role, parent; };
    std::vector<Visit> toVisit{{"targets", "root"}};
    std::set<std::string> visited;
    std::map<std::string, std::string> parentOf;
    while (!toVisit.empty() && (int)visited.size() < s.policy.maxDelegations) {
        auto v = toVisit.back(); toVisit.pop_back();
        if (visited.count(v.role)) continue;
        auto& role = s.loadTargets(v.role, v.parent);   // an error here ends the lookup. A role is never treated as empty
        parentOf[v.role] = v.parent;
        auto hit = role.targets.find(path);
        if (hit != role.targets.end()) {
            Descriptor d;
            d.identity = s.identity; d.path = path; d.generation = s.generation;
            d.length = hit->second.length; d.sha256 = hit->second.sha256; d.custom = hit->second.custom;
            d.sha512=hit->second.sha512;
            for (std::string r = v.role; r != "root"; r = parentOf.at(r)) d.chain.insert(d.chain.begin(), r);
            return {true, std::move(d)};
        }
        visited.insert(v.role);
        std::vector<Visit> children;
        for (auto& dl : role.delegations) {
            if (!delegatedTo(dl, path)) continue;
            children.push_back({dl.name, v.role});
            if (dl.terminating) { toVisit.clear(); break; }   // nothing outside a terminating delegation may answer
        }
        toVisit.insert(toVisit.end(), children.rbegin(), children.rend());
    }
    if (!toVisit.empty() && (int)visited.size() >= s.policy.maxDelegations) throw Error(Err::Budget, "delegation traversal limit reached");
    return {};
}

void Repository::verify(const Descriptor& d, const fs::path& file) const {
    std::error_code ec;
    auto size = fs::file_size(file, ec);
    if (ec || (int64_t)size != d.length) throw Error(Err::LengthOrHash, "length differs from the authorized target");
    std::ifstream in(file, std::ios::binary);
    if (!in) throw Error(Err::Storage, "cannot read the staged file");
    crypto_hash_sha256_state st;
    crypto_hash_sha512_state extra;
    if(!d.sha512.empty())crypto_hash_sha512_init(&extra);
    crypto_hash_sha256_init(&st);
    std::vector<char> buf(1 << 20);
    while (in) {
        in.read(buf.data(), (std::streamsize)buf.size());
        if (in.gcount() > 0) crypto_hash_sha256_update(&st, (const unsigned char*)buf.data(), (unsigned long long)in.gcount());
        if(!d.sha512.empty()&&in.gcount()>0)crypto_hash_sha512_update(&extra,reinterpret_cast<const unsigned char*>(buf.data()),in.gcount());
    }
    if(in.bad())throw Error(Err::Storage,"reading the staged file failed");
    if(!d.sha512.empty()){
        unsigned char sum[64],want[64];
        crypto_hash_sha512_final(&extra,sum);
        if(!fromHex(d.sha512,want,64)||sodium_memcmp(sum,want,64))throw Error(Err::LengthOrHash,"SHA-512 differs from the authorized target");
    }
    unsigned char out[32];
    crypto_hash_sha256_final(&st, out);
    auto got = toHex(out, sizeof out);
    if (sodium_memcmp(got.data(), d.sha256.data(), std::min(got.size(), d.sha256.size())) != 0 || got.size() != d.sha256.size())
        throw Error(Err::LengthOrHash, "hash differs from the authorized target");
}

void Repository::verifyBytes(const Descriptor& d, std::string_view bytes) {
    if(!d.sha512.empty()){
        MetaRef ref;ref.sha512=d.sha512;
        tuf::verifyBytes(ref,bytes,d.path);
    }
    if ((int64_t)bytes.size() != d.length) throw Error(Err::LengthOrHash, "length differs from the authorized target");
    auto got = sha256Hex(bytes);
    if (got.size() != d.sha256.size() || sodium_memcmp(got.data(), d.sha256.data(), got.size()) != 0) throw Error(Err::LengthOrHash, "hash differs from the authorized target");
}

void Repository::revalidate(const Descriptor& d) {
    auto& s = *p;
    if (!s.trusted || d.identity != s.identity || s.store.generation() != d.generation)
        throw Error(Err::Stale, "trust changed since this target was authorized");
    auto now = s.policy.clock();
    auto expired = [&](int64_t e) { return now >= e; };
    if (expired(s.trusted->root.expires) || (s.trusted->timestamp && expired(s.trusted->timestamp->expires)) ||
        (s.trusted->snapshot && expired(s.trusted->snapshot->expires)))
        throw Error(Err::Expired, "repository metadata expired since this target was authorized");
    for (auto& r : d.chain) {
        auto it = s.trusted->targets.find(r);
        if (it == s.trusted->targets.end() || expired(it->second.expires)) throw Error(Err::Expired, r + " expired since this target was authorized", r);
    }
}

std::map<std::string, int64_t> Repository::storedVersions() {
    std::map<std::string, int64_t> out;
    std::error_code ec;
    for (auto& e : fs::directory_iterator(p->store.dir(), ec)) {
        auto name = e.path().filename().string();
        if (!Store::validFileName(name)) continue;
        auto bytes = p->store.read(name);
        if (!bytes) continue;
        try {
            auto env = parseEnvelope(*bytes);
            auto* v = env.signedValue.get("version");
            if (v && v->kind == Value::Int) out[name.substr(0, name.size() - 5)] = v->i;
        } catch (const Error&) {}
    }
    return out;
}
}
