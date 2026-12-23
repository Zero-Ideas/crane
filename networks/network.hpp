#pragma once
// Decentralized networks (PR 11 and PR 12). Every enrolled device keeps a Replica. One admin key per epoch, certified by an
// offline recovery root, is the only writer of the ordered control log. Replicas verify every record themselves, so a
// relay or a peer can forward records but can never create authority.
//
// Signed objects here are canonical JSON with Ed25519 signatures. The design asks for a reviewed format such as COSE
// Sign1. This is not that, and it is not a wire protocol.
#include "codec.hpp"
#include "json.hpp"
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>

namespace crane::networks {
using json = nlohmann::json;

struct KeyPair {
    unsigned char pk[32] = {}, sk[64] = {};
    static KeyPair generate();
    std::string pub() const;      // hex
};
bool verifyDetached(const std::string& pubHex, const std::string& message, const std::string& sigHex);
std::string signDetached(const KeyPair& k, const std::string& message);

// One entry of the control log.
struct Record {
    json signedPart;              // v, net, epoch, seq, parent, type, payload, time
    std::string sig;              // hex
    std::string digest() const;   // of the canonical signed part
    std::string type() const { return signedPart.value("type", ""); }
    int64_t seq() const { return signedPart.value("seq", -1); }
    int64_t epoch() const { return signedPart.value("epoch", 0); }
    json toJson() const { return {{"signed", signedPart}, {"sig", sig}}; }
    static Record fromJson(const json& j);
};

// A device joining under a public rule. Self-signed, so any replica can check it without asking the owner.
struct Enrollment {
    std::string net, admissionId, device, nonce, sig;
    json toJson() const { return {{"net", net}, {"admission", admissionId}, {"device", device}, {"nonce", nonce}, {"sig", sig}}; }
    static Enrollment fromJson(const json& j);
    static Enrollment make(const std::string& net, const std::string& admissionId, const KeyPair& device);
};

enum class Outcome { Applied, Duplicate, Buffered, Rejected, Fork };
struct Result { Outcome outcome; std::string reason; };

struct Heads { std::string net; int64_t epoch = 0, seq = -1; std::string head; bool suspended = false; };

struct Rule { std::string id, role; int64_t from = 0, to = 0, revision = 0, epoch = 0; std::vector<std::string> resources; bool revoked = false; };
struct Member { std::string memberId, role; std::set<std::string> devices; bool removed = false; };
struct Checkpoint { int64_t epoch = 0, seq = 0, expires = 0, issued = 0; std::string head; };
struct CatalogBinding { std::string publisher, package, audience; std::vector<std::string> branches, mirrors; bool redistribution = false; };
struct AuditEntry { int64_t seq = 0, time = 0; std::string type, summary; };

class Replica {
public:
    static constexpr size_t MaxBuffered = 256, MaxEnrollments = 100000, MaxPostBytes = 32 * 1024;
    static constexpr int64_t SessionSeconds = 300, ClockSlack = 300;

    // A device that pins a network by its genesis fingerprint. Nothing is accepted until the genesis record verifies.
    explicit Replica(std::string pinnedNetworkId);
    const std::string& networkId() const { return pinned_; }

    Result offer(const Record& r);
    Result offerEnrollment(const Enrollment& e, int64_t now, bool requireFresh = true);
    Heads heads() const;
    std::vector<Record> range(int64_t fromSeq, int64_t toSeq) const;         // inclusive. Bounded by the caller
    std::vector<Enrollment> enrollments() const;
    // Exchanges whatever the other side lacks. Both sides verify everything. Returns how many records changed state.
    static size_t sync(Replica& a, Replica& b, int64_t now);

    // Questions every endpoint asks locally. Deny by default.
    bool isMember(const std::string& devicePub) const;
    bool publicAccess(const std::string& devicePub, int64_t now) const;
    bool privateAccess(const std::string& devicePub, int64_t now) const;    // needs a grant, a fresh checkpoint and no fork
    int64_t sessionExpiry(int64_t now, int64_t deviceCredentialExpiry) const;
    bool checkpointFresh(int64_t now) const;
    bool suspended() const { return !evidence_.empty(); }
    size_t forkEvidence() const { return evidence_.size(); }

    const std::map<std::string, Rule>& rules() const { return rules_; }
    const std::map<std::string, Member>& members() const { return members_; }
    const std::vector<CatalogBinding>& catalog() const { return catalog_; }
    const std::vector<AuditEntry>& audit() const { return audit_; }
    const std::vector<json>& posts() const { return posts_; }
    int64_t epoch() const { return epoch_; }
    const std::set<std::string>& invalidInvites() const { return deadInvites_; }

    // Local persistence. load() re-verifies every record from the genesis, so a damaged or forged file changes nothing.
    json save() const;
    static std::optional<Replica> load(const std::string& pinnedNetworkId, const json& saved, int64_t now);

private:
    std::string pinned_;
    std::string rootPub_;
    std::map<int64_t, std::string> admins_;           // epoch -> admin public key
    std::vector<Record> chain_;                        // contiguous, verified
    std::map<int64_t, Record> buffered_;               // gaps, bounded. Applied only after a contiguous verified chain
    std::map<std::string, Record> alternatives_;       // valid-looking records that conflicted with the chain
    std::vector<Record> evidence_;
    int64_t epoch_ = 0;
    std::map<std::string, Rule> rules_;
    std::map<std::string, Member> members_;
    std::map<std::string, std::string> deviceMember_;  // device -> member id
    std::set<std::string> denied_;                      // tombstoned devices
    std::set<std::string> deadInvites_, invites_;
    std::map<std::string, Enrollment> enrolled_;        // key: admission/device
    std::optional<Checkpoint> checkpoint_;
    std::vector<CatalogBinding> catalog_;
    std::vector<AuditEntry> audit_;
    std::vector<json> posts_;
    int64_t lastSeen_ = 0;

    std::string headDigest() const { return chain_.empty() ? std::string() : chain_.back().digest(); }
    Result apply(const Record& r);
    Result validate(const Record& r, std::string* authority) const;
    bool resolveFork(const Record& rotate);
    void drain();
    void reset();
};

// ---- the owner's side ---------------------------------------------------------------------
// The offline root. It only certifies genesis and replacement admin keys.
class Recovery {
public:
    KeyPair root;
    Recovery() : root(KeyPair::generate()) {}
    // Returns the genesis record. Its network id is the fingerprint peers pin.
    Record genesis(const std::string& name, const std::string& adminPub, int64_t now) const;
    Record rotate(const std::string& net, int64_t newEpoch, int64_t seq, const std::string& parent, const std::string& newAdminPub, int64_t now) const;
    static std::string networkIdOf(const Record& genesis);
};

// The one writer of the control log for one epoch.
class Admin {
    std::string net_;
    int64_t epoch_;
    KeyPair key_;
    int64_t seq_ = 0;
    std::string head_;
    int64_t clock_ = 0;
    Record make(const std::string& type, const json& payload, int64_t now);
public:
    Admin(std::string net, int64_t epoch, KeyPair key, const Record& genesisOrRotate);
    const KeyPair& key() const { return key_; }
    int64_t epoch() const { return epoch_; }
    int64_t nextSeq() const { return seq_ + 1; }
    // Catch up with records another replica already holds, for a restarted admin device.
    void resume(const Heads& h) { seq_ = h.seq; head_ = h.head; }

    Record admissionRule(const std::string& id, const std::string& role, const std::vector<std::string>& resources, int64_t from, int64_t to, int64_t revision, int64_t now);
    Record revokeAdmission(const std::string& id, int64_t now);
    Record grant(const std::string& memberId, const std::string& devicePub, const std::string& role, int64_t now);
    Record tombstone(const std::string& memberId, int64_t now);
    Record checkpoint(const Heads& heads, int64_t validSeconds, int64_t now);
    // `extra`: more payload fields that replicas keep but do not interpret (category, source, title).
    Record bind(const CatalogBinding& b, int64_t now, const json& extra = json::object());
    Record post(const std::string& channel, int64_t revision, const std::string& markdown, int64_t now);
    Record inviteRecord(const std::string& inviteId, int64_t maxUses, int64_t expires, int64_t now);
    Record revokeInvite(const std::string& inviteId, int64_t now);
};

// ---- limited-use invitations and approvals (issuer only) -------------------------------------
struct JoinEnvelope {
    std::string requestId, inviteId, device, proof, sig;
    json toJson() const { return {{"request", requestId}, {"invite", inviteId}, {"device", device}, {"proof", proof}, {"sig", sig}}; }
    // `secret` is the bearer secret the applicant was given. It never travels. Only a proof derived from it does.
    static JoinEnvelope make(const std::string& inviteId, const std::string& secret, const KeyPair& device, const std::string& requestId);
};
struct Decision { std::string requestId, state, reason; std::optional<Record> grant; };   // state: granted, denied, pending

class Issuer {
public:
    struct Invite { std::string id, secret; int64_t maxUses = 1, expires = 0; bool needsApproval = true; Record record; };
    // The ledger is durable. A decision is written before it is returned, so a retry gets the same answer.
    Issuer(Admin& admin, const Replica& replica, std::function<void(const json&)> persist = {});
    Invite issue(int64_t maxUses, int64_t expires, bool needsApproval, int64_t now);
    // Serialised. Rechecks expiry, epoch, revocation, device, existing membership, use limit and request id.
    Decision redeem(const JoinEnvelope& e, int64_t now);
    Decision decide(const std::string& requestId, bool approve, int64_t now);   // owner's answer to a pending request
    std::vector<std::string> pending() const;
    // After recovery the epoch changes and every outstanding code stops working. Never restore an old ledger.
    void newEpoch(int64_t epoch);
    json ledger() const;
    void restore(const json& saved);
    size_t uses(const std::string& inviteId) const;
    // Applicants are limited per device and in total.
    static constexpr size_t MaxPending = 100, MaxPerDevice = 3;
private:
    struct State {
        int64_t maxUses = 1, expires = 0, uses = 0, epoch = 0;
        std::string verifier;
        bool needsApproval = true, revoked = false;
    };
    Admin& admin_;
    const Replica& replica_;
    std::function<void(const json&)> persist_;
    mutable std::mutex mutex_;
    int64_t epoch_;
    std::map<std::string, State> invites_;
    std::map<std::string, Decision> decisions_;
    std::map<std::string, std::string> requestDigests_;
    std::map<std::string, JoinEnvelope> pending_;
    std::map<std::string, size_t> perDevice_;
    Decision finish(const JoinEnvelope& e, const std::string& state, const std::string& reason, std::optional<Record> grant = std::nullopt);
};
}
