#pragma once
// Mixed GitHub and peer delivery (PR 13). A Swarm is a TargetSource that serves each chunk from any permitted provider and
// verifies it against the signed chunk hash before returning it, so a slow, corrupt or vanished source costs only that chunk.
// Restrictions are evaluated live at every reservation and again at commit, so withdrawn consent, a revocation or leaving a
// network stops work immediately.
#include "download.hpp"
#include <functional>
#include <map>

namespace crane::distribution {

enum class Scope { Public, Network };
struct Provider {
    std::string id, kind;                 // kind: "github" or "peer"
    Scope scope = Scope::Public;
    std::string network;                  // for Network scope: the network this provider serves
    release::TargetSource* source = nullptr;
};
struct UserPolicy { bool allowGithub = true, allowPeers = true; };
struct DevicePolicy { bool metered = false, batterySaver = false; };

// What the job is, and the live answers to every restriction that applies to it.
struct Job {
    tuf::Descriptor descriptor;
    std::string audience = "public";      // public, or private to `network`
    std::string network;
    std::function<bool(const std::string&)> member;       // is this device currently allowed in that network
    std::function<bool()> revoked;                         // has the publisher withdrawn these bytes
    std::function<UserPolicy()> user = [] { return UserPolicy{}; };
    std::function<DevicePolicy()> device = [] { return DevicePolicy{}; };
};
// Empty string means the provider may be used right now. Otherwise the reason it may not.
std::string whyNot(const Provider& p, const Job& j);

struct ProviderStats { uint64_t chunks = 0, bytes = 0; int corrupt = 0, failures = 0; bool banned = false; };

class Swarm : public release::TargetSource {
    Job job_;
    std::vector<Provider> providers_;
    release::ChunkMap map_;
    std::map<std::string, ProviderStats> stats_;
    std::map<std::string,std::string> dropped_;
    std::map<std::pair<std::string, size_t>, bool> badChunk_;   // provider, chunk: it sent wrong bytes for this one
public:
    static constexpr int BanAfterCorrupt = 2;
    Swarm(Job job, std::vector<Provider> providers);
    // Throws Revoked when withdrawn, Denied when no source is permitted at all, and Transport ("waiting for a source")
    // when permitted sources exist but none could supply this chunk. Verified chunks are never lost by a retry.
    std::string readRange(const std::string& path, uint64_t offset, uint64_t length) override;
    // The last check before activation: the same restrictions as at reservation.
    void commitCheck() const override;
    std::string accessScope() const override {return job_.audience=="private"?job_.network:"";}
    const auto& droppedRoutes() const {return dropped_;}
    const std::map<std::string, ProviderStats>& stats() const { return stats_; }
};

// Seeding: off by default. A person turns it on, chooses what it covers and how fast, and can stop it at any time.
struct SeedConsent { bool enabled = false; Scope scope = Scope::Public; uint64_t capBytesPerSecond = 2u << 20; int64_t until = 0; };
struct SeedRequest { std::string requester, audience = "public", network; uint64_t bytes = 0; };
class Seeder {
    SeedConsent consent_;
    std::function<bool(const std::string& network, const std::string& device)> member_;
    int64_t second_ = -1;
    uint64_t spent_ = 0;
public:
    Seeder(SeedConsent c, std::function<bool(const std::string&, const std::string&)> member) : consent_(c), member_(std::move(member)) {}
    void setConsent(SeedConsent c) { consent_ = c; }
    // Empty means allowed. Checked for every request, so withdrawing consent stops the next chunk.
    std::string allow(const SeedRequest& r, int64_t now, const DevicePolicy& device, bool revoked);
};
}
