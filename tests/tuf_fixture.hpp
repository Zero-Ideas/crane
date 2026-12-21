#pragma once
// Shared by the native TUF tests: assertion macros and an in-process repository builder with throwaway keys.
#include "updater.hpp"
#include "json.hpp"
#include <fstream>
#include <iostream>
#include <optional>
#include <set>
#include <sodium.h>
using namespace crane::tuf;
namespace fs = std::filesystem;
using json = nlohmann::json;

static int checks = 0;
#define CHECK(cond) do { ++checks; if (!(cond)) throw std::runtime_error(std::string(__FILE__ ":") + std::to_string(__LINE__) + ": " #cond); } while (0)
template<class F> static std::optional<Err> failure(F f) {
    try { f(); } catch (const Error& e) { return e.code; }
    return std::nullopt;
}
#define EXPECT(code, expr) do { ++checks; auto got = failure([&] { (void)(expr); }); if (got != std::optional<Err>(code)) throw std::runtime_error(std::string(__FILE__ ":") + std::to_string(__LINE__) + ": expected " + name(code) + " got " + (got ? name(*got) : "no error") + ": " #expr); } while (0)

struct Kp {
    unsigned char pk[32], sk[64]; std::string id;
    Kp() { crypto_sign_keypair(pk, sk); id = toHex(pk, 32); }
    json entry() const { return {{"keytype", "ed25519"}, {"scheme", "ed25519"}, {"keyval", {{"public", toHex(pk, 32)}}}}; }
};
static const int64_t NOW = 1800000000, DAY = 86400;
static std::string iso(int64_t t) {
    std::time_t x = (std::time_t)t; std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &x);
#else
    gmtime_r(&x, &tm);
#endif
    char b[32]; std::strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%SZ", &tm); return b;
}
// Signs the canonical bytes of `signedPart`, exactly as a repository tool would.
static std::string sign(const json& signedPart, std::vector<const Kp*> signers) {
    auto canon = canonical(parse(signedPart.dump()));
    json sigs = json::array();
    for (auto* k : signers) {
        unsigned char sig[64];
        crypto_sign_detached(sig, nullptr, (const unsigned char*)canon.data(), canon.size(), k->sk);
        sigs.push_back({{"keyid", k->id}, {"sig", toHex(sig, 64)}});
    }
    return json{{"signed", signedPart}, {"signatures", sigs}}.dump();
}
static json role(std::vector<const Kp*> ks, int threshold) {
    json ids = json::array(); for (auto* k : ks) ids.push_back(k->id);
    return {{"keyids", ids}, {"threshold", threshold}};
}
static json common(const char* type, int64_t version, int64_t expires) {
    return {{"_type", type}, {"spec_version", "1.0.31"}, {"version", version}, {"expires", iso(expires)}};
}
static json hashesOf(const std::string& data) { return {{"sha256", sha256Hex(data)}}; }
static json entryFor(const std::string& data) { return {{"length", data.size()}, {"hashes", hashesOf(data)}}; }

struct Files : Source {
    std::map<std::string, std::string> files;
    std::set<std::string> denied, offline;
    std::function<void()> onFetch;                 // runs at the start of every fetch, for concurrency tests
    Fetch fetch(const std::string& n, size_t max) override {
        if (onFetch) { auto hook = onFetch; hook(); }
        if (denied.count(n)) return {Fetch::Denied, {}};
        if (offline.count(n)) return {Fetch::Offline, {}};
        auto it = files.find(n);
        if (it == files.end()) return {Fetch::Missing, {}};
        return {Fetch::Ok, it->second.substr(0, max + 1)};
    }
};

struct Delegated {
    std::string name;
    Kp key;
    json paths;
    bool terminating = false;
    json extra = json::object();       // extra targets besides the defaults
    int64_t version = 1;
    bool withAtlas = false;
};

// A complete repository: roots, timestamp, snapshot, top-level targets and any number of delegated roles.
struct Repo {
    Kp root, timestamp, snapshot, targets;
    std::vector<Delegated> delegated;
    int64_t expires = NOW + 7 * DAY;
    bool consistent = true;
    std::string payload = "Crane test artifact\n";
    Files files;
    std::string anchor;
    int64_t timestampVersion = 1, snapshotVersion = 1, targetsVersion = 1;
    json extraDelegations = json::array();   // raw role objects appended after the generated ones

    json rootBody(int64_t version, const Kp& rootKey, int64_t exp) const {
        json keys;
        for (auto* k : {&rootKey, &timestamp, &snapshot, &targets}) keys[k->id] = k->entry();
        json s = common("root", version, exp);
        s["consistent_snapshot"] = consistent;
        s["keys"] = keys;
        s["roles"] = {{"root", role({&rootKey}, 1)}, {"timestamp", role({&timestamp}, 1)}, {"snapshot", role({&snapshot}, 1)}, {"targets", role({&targets}, 1)}};
        return s;
    }
    void publish() {
        auto name = [&](int64_t v, const std::string& r) { return consistent ? std::to_string(v) + "." + r + ".json" : r + ".json"; };
        json snapMeta = json::object();
        json keys = json::object(), roles = json::array();
        for (auto& d : delegated) {
            json t = common("targets", d.version, expires);
            t["targets"] = d.extra;
            if (d.withAtlas) t["targets"]["apps/atlas.bin"] = entryFor(payload);
            auto bytes = sign(t, {&d.key});
            files.files[name(d.version, d.name)] = bytes;
            snapMeta[d.name + ".json"] = {{"version", d.version}, {"length", bytes.size()}, {"hashes", hashesOf(bytes)}};
            keys[d.key.id] = d.key.entry();
            roles.push_back({{"name", d.name}, {"keyids", json::array({d.key.id})}, {"threshold", 1}, {"terminating", d.terminating}, {"paths", d.paths}});
        }
        for (auto& r : extraDelegations) roles.push_back(r);
        json t = common("targets", targetsVersion, expires);
        t["targets"] = json::object();
        if (!roles.empty()) t["delegations"] = {{"keys", keys}, {"roles", roles}};
        auto targetsBytes = sign(t, {&targets});
        files.files[name(targetsVersion, "targets")] = targetsBytes;
        snapMeta["targets.json"] = {{"version", targetsVersion}, {"length", targetsBytes.size()}, {"hashes", hashesOf(targetsBytes)}};
        json sn = common("snapshot", snapshotVersion, expires);
        sn["meta"] = snapMeta;
        auto snapBytes = sign(sn, {&snapshot});
        files.files[name(snapshotVersion, "snapshot")] = snapBytes;
        json ts = common("timestamp", timestampVersion, expires);
        ts["meta"] = {{"snapshot.json", {{"version", snapshotVersion}, {"length", snapBytes.size()}, {"hashes", hashesOf(snapBytes)}}}};
        files.files["timestamp.json"] = sign(ts, {&timestamp});
    }
    Delegated& studio() { return delegated.at(0); }
    explicit Repo(bool defaults = true) {
        if (defaults) {
            Delegated d; d.name = "studio"; d.paths = json::array({"apps/*"}); d.withAtlas = true;
            delegated.push_back(std::move(d));
        }
        anchor = sign(rootBody(1, root, expires), {&root});
        files.files["1.root.json"] = anchor;
        publish();
    }
    void reanchor() {
        anchor = sign(rootBody(1, root, expires), {&root});
        files.files.clear();
        files.files["1.root.json"] = anchor;
        publish();
    }
};

struct Env {
    fs::path base;
    Env() { base = fs::canonical(fs::temp_directory_path()) / ("CraneTuf-" + std::to_string(randombytes_random())); fs::create_directories(base); }
    ~Env() { std::error_code ec; fs::remove_all(base, ec); }
    int n = 0;
    fs::path store() { return base / ("s" + std::to_string(++n)); }
};
static Policy at(int64_t now) { Policy p; p.clock = [now] { return now; }; return p; }

