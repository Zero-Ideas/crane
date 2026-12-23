#include "network.hpp"
#include <algorithm>
#include <sodium.h>

namespace crane::networks {
using tuf::Error;

namespace {
std::string canon(const json& j) { return tuf::canonical(tuf::parse(j.dump())); }
std::string randomHex(size_t bytes) { std::vector<unsigned char> b(bytes); randombytes_buf(b.data(), bytes); return tuf::toHex(b.data(), bytes); }
Result no(const std::string& why) { return {Outcome::Rejected, why}; }
std::string memberIdOf(const std::string& device) { return "m-" + tuf::sha256Hex(device).substr(0, 16); }
bool hexKey(const std::string& s) { unsigned char t[32]; return tuf::fromHex(s, t, 32); }
bool text(const json& j, const char* k, size_t max = 256) { return j.contains(k) && j[k].is_string() && !j[k].get<std::string>().empty() && j[k].get<std::string>().size() <= max; }
}

KeyPair KeyPair::generate() { KeyPair k; crypto_sign_keypair(k.pk, k.sk); return k; }
std::string KeyPair::pub() const { return tuf::toHex(pk, 32); }
bool verifyDetached(const std::string& pubHex, const std::string& message, const std::string& sigHex) {
    unsigned char pk[32], sig[64];
    if (!tuf::fromHex(pubHex, pk, 32) || !tuf::fromHex(sigHex, sig, 64)) return false;
    return crypto_sign_verify_detached(sig, (const unsigned char*)message.data(), message.size(), pk) == 0;
}
std::string signDetached(const KeyPair& k, const std::string& message) {
    unsigned char sig[64];
    crypto_sign_detached(sig, nullptr, (const unsigned char*)message.data(), message.size(), k.sk);
    return tuf::toHex(sig, 64);
}

std::string Record::digest() const { return tuf::sha256Hex(canon(signedPart)); }
Record Record::fromJson(const json& j) {
    if (!j.is_object() || !j.contains("signed") || !j["signed"].is_object() || !j.contains("sig") || !j["sig"].is_string()) throw Error(tuf::Err::Malformed, "bad record");
    return {j["signed"], j["sig"]};
}
Enrollment Enrollment::fromJson(const json& j) {
    if (!j.is_object()) throw Error(tuf::Err::Malformed, "bad enrollment");
    return {j.value("net", ""), j.value("admission", ""), j.value("device", ""), j.value("nonce", ""), j.value("sig", "")};
}
static std::string enrollmentBytes(const Enrollment& e) { return canon({{"v", 1}, {"net", e.net}, {"admission", e.admissionId}, {"device", e.device}, {"nonce", e.nonce}}); }
Enrollment Enrollment::make(const std::string& net, const std::string& admissionId, const KeyPair& device) {
    Enrollment e{net, admissionId, device.pub(), randomHex(8), ""};
    e.sig = signDetached(device, enrollmentBytes(e));
    return e;
}

// ---- Recovery ------------------------------------------------------------------------------
std::string Recovery::networkIdOf(const Record& g) { return g.digest(); }
Record Recovery::genesis(const std::string& name, const std::string& adminPub, int64_t now) const {
    Record r;
    r.signedPart = {{"v", 1}, {"net", ""}, {"epoch", 1}, {"seq", 0}, {"parent", ""}, {"type", "genesis"}, {"time", now},
                    {"payload", {{"root", root.pub()}, {"admin", adminPub}, {"name", name}, {"nonce", randomHex(16)}}}};
    r.sig = signDetached(root, canon(r.signedPart));
    return r;
}
Record Recovery::rotate(const std::string& net, int64_t epoch, int64_t seq, const std::string& parent, const std::string& adminPub, int64_t now) const {
    Record r;
    r.signedPart = {{"v", 1}, {"net", net}, {"epoch", epoch}, {"seq", seq}, {"parent", parent}, {"type", "admin-rotate"}, {"time", now}, {"payload", {{"admin", adminPub}}}};
    r.sig = signDetached(root, canon(r.signedPart));
    return r;
}

// ---- Admin ---------------------------------------------------------------------------------
Admin::Admin(std::string net, int64_t epoch, KeyPair key, const Record& start) : net_(std::move(net)), epoch_(epoch), key_(key), seq_(start.seq()), head_(start.digest()) {}
Record Admin::make(const std::string& type, const json& payload, int64_t now) {
    Record r;
    r.signedPart = {{"v", 1}, {"net", net_}, {"epoch", epoch_}, {"seq", ++seq_}, {"parent", head_}, {"type", type}, {"time", now}, {"payload", payload}};
    r.sig = signDetached(key_, canon(r.signedPart));
    head_ = r.digest();
    return r;
}
Record Admin::admissionRule(const std::string& id, const std::string& role, const std::vector<std::string>& res, int64_t from, int64_t to, int64_t rev, int64_t now) {
    return make("admit-rule", {{"id", id}, {"role", role}, {"resources", res}, {"from", from}, {"to", to}, {"revision", rev}}, now);
}
Record Admin::revokeAdmission(const std::string& id, int64_t now) { return make("admit-revoke", {{"id", id}}, now); }
Record Admin::grant(const std::string& m, const std::string& d, const std::string& role, int64_t now) { return make("member-grant", {{"member", m}, {"device", d}, {"role", role}}, now); }
Record Admin::tombstone(const std::string& m, int64_t now) { return make("member-tombstone", {{"member", m}}, now); }
Record Admin::checkpoint(const Heads& h, int64_t valid, int64_t now) { return make("checkpoint", {{"seq", h.seq}, {"head", h.head}, {"expires", now + valid}}, now); }
Record Admin::bind(const CatalogBinding& b, int64_t now, const json& extra) {
    json payload = extra.is_object() ? extra : json::object();
    payload.update({{"publisher", b.publisher}, {"package", b.package}, {"audience", b.audience}, {"branches", b.branches}, {"mirrors", b.mirrors}, {"redistribution", b.redistribution}});
    return make("catalog-bind", payload, now);
}
Record Admin::post(const std::string& channel, int64_t revision, const std::string& md, int64_t now) { return make("post", {{"channel", channel}, {"revision", revision}, {"markdown", md}}, now); }
Record Admin::inviteRecord(const std::string& id, int64_t maxUses, int64_t expires, int64_t now) { return make("invite", {{"id", id}, {"max", maxUses}, {"expires", expires}}, now); }
Record Admin::revokeInvite(const std::string& id, int64_t now) { return make("invite-revoke", {{"id", id}}, now); }

// ---- Replica -------------------------------------------------------------------------------
Replica::Replica(std::string pinned) : pinned_(std::move(pinned)) {}
void Replica::reset() {
    rootPub_.clear(); admins_.clear(); chain_.clear(); buffered_.clear(); epoch_ = 0; rules_.clear(); members_.clear(); deviceMember_.clear();
    denied_.clear(); deadInvites_.clear(); invites_.clear(); checkpoint_.reset(); catalog_.clear(); audit_.clear(); posts_.clear(); lastSeen_ = 0;
}
Heads Replica::heads() const { return {pinned_, epoch_, chain_.empty() ? -1 : (int64_t)chain_.size() - 1, headDigest(), suspended()}; }
std::vector<Record> Replica::range(int64_t from, int64_t to) const {
    std::vector<Record> out;
    for (int64_t i = std::max<int64_t>(from, 0); i <= to && i < (int64_t)chain_.size(); ++i) out.push_back(chain_[(size_t)i]);
    return out;
}
std::vector<Enrollment> Replica::enrollments() const { std::vector<Enrollment> out; for (auto& [k, e] : enrolled_) out.push_back(e); return out; }

Result Replica::validate(const Record& r, std::string* authority) const {
    auto& s = r.signedPart;
    if (!s.is_object() || s.dump().size() > 64 * 1024) return no("record too large or malformed");
    if (s.value("v", 0) != 1 || !s.contains("type") || !s["type"].is_string() || !s.contains("payload") || !s["payload"].is_object()) return no("malformed record");
    if (!s.contains("seq") || !s["seq"].is_number_integer() || !s.contains("epoch") || !s["epoch"].is_number_integer() || !s.contains("time") || !s["time"].is_number_integer()
        || !s.contains("parent") || !s["parent"].is_string() || !s.contains("net") || !s["net"].is_string()) return no("malformed record");
    auto type = s["type"].get<std::string>();
    if (type == "genesis") {
        if (r.seq() != 0 || r.epoch() != 1 || !s["net"].get<std::string>().empty() || !s["parent"].get<std::string>().empty()) return no("bad genesis");
        if (!hexKey(s["payload"].value("root", "")) || !hexKey(s["payload"].value("admin", ""))) return no("bad genesis keys");
        if (r.digest() != pinned_) return no("this is a different network than the pinned one");
        *authority = s["payload"]["root"];
    } else {
        if (s["net"].get<std::string>() != pinned_) return no("record belongs to a different network");
        if (rootPub_.empty()) return no("no genesis yet");
        if (type == "admin-rotate") {
            if (r.epoch() != epoch_ + 1) return no("rotation must advance the epoch by one");
            if (!hexKey(s["payload"].value("admin", ""))) return no("bad admin key");
            *authority = rootPub_;
        } else {
            if (r.epoch() < epoch_) return no("stale epoch: the old admin key can no longer change anything");
            auto it = admins_.find(r.epoch());
            if (it == admins_.end()) return no("unknown epoch");
            *authority = it->second;
        }
    }
    if (!verifyDetached(*authority, canon(s), r.sig)) return no("signature does not verify");
    return {Outcome::Applied, ""};
}

Result Replica::apply(const Record& r) {
    auto& p = r.signedPart["payload"];
    auto type = r.type();
    int64_t time = r.signedPart["time"];
    std::string summary = type;
    if (type == "genesis") { rootPub_ = p["root"]; admins_[1] = p["admin"]; epoch_ = 1; summary = "network created: " + p.value("name", ""); }
    else if (type == "admin-rotate") {
        admins_[r.epoch()] = p["admin"]; epoch_ = r.epoch();
        for (auto& id : invites_) deadInvites_.insert(id);            // every outstanding code dies with the old epoch
        checkpoint_.reset();                                           // and a fresh checkpoint is needed from the new admin
        summary = "admin key replaced, epoch " + std::to_string(epoch_);
    } else if (type == "admit-rule") {
        if (!text(p, "id") || !text(p, "role", 32) || !p.contains("from") || !p.contains("to") || !p["from"].is_number_integer() || !p["to"].is_number_integer() || !p.contains("revision") || !p["revision"].is_number_integer()) return no("bad rule");
        if (p["role"] != "public") return no("only the public role can be granted by a rule");
        if (p["from"].get<int64_t>() > p["to"].get<int64_t>()) return no("rule window is backwards");
        auto id = p["id"].get<std::string>();
        auto it = rules_.find(id);
        if (it != rules_.end() && (it->second.revoked || p["revision"].get<int64_t>() <= it->second.revision)) return no("a revoked or older rule revision cannot be reissued");
        Rule rule{id, p["role"], p["from"], p["to"], p["revision"], r.epoch(), {}, false};
        for (auto& x : p.value("resources", json::array())) if (x.is_string()) rule.resources.push_back(x);
        rules_[id] = rule;
        summary = "admission rule " + id + " revision " + std::to_string(rule.revision);
    } else if (type == "admit-revoke") {
        if (!text(p, "id")) return no("bad revocation");
        auto& rule = rules_[p["id"].get<std::string>()];
        rule.id = p["id"]; rule.revoked = true;
        summary = "admission rule " + rule.id + " revoked";
    } else if (type == "member-grant") {
        if (!text(p, "member") || !hexKey(p.value("device", "")) || !text(p, "role", 32)) return no("bad grant");
        auto m = p["member"].get<std::string>(), d = p["device"].get<std::string>();
        auto& member = members_[m];
        member.memberId = m; member.role = p["role"]; member.devices.insert(d); member.removed = false;
        deviceMember_[d] = m;
        denied_.erase(d);                                              // an explicit grant is how a removed device returns
        summary = "device granted to " + m;
    } else if (type == "member-tombstone") {
        if (!text(p, "member")) return no("bad tombstone");
        auto it = members_.find(p["member"].get<std::string>());
        if (it == members_.end()) return no("unknown member");
        it->second.removed = true;
        for (auto& d : it->second.devices) denied_.insert(d);
        summary = "member " + it->first + " removed with " + std::to_string(it->second.devices.size()) + " device(s)";
    } else if (type == "checkpoint") {
        if (!p.contains("seq") || !p["seq"].is_number_integer() || p["seq"].get<int64_t>() != r.seq() - 1 || p.value("head", "") != headDigest() || !p.contains("expires") || !p["expires"].is_number_integer() || p["expires"].get<int64_t>() <= time)
            return no("a checkpoint must cover exactly the head before it and expire in the future");
        checkpoint_ = Checkpoint{r.epoch(), p["seq"], p["expires"], time, p["head"]};
        summary = "checkpoint valid until " + std::to_string(checkpoint_->expires);
    } else if (type == "catalog-bind") {
        if (!text(p, "publisher") || !text(p, "package")) return no("bad catalog binding");
        CatalogBinding b{p["publisher"], p["package"], p.value("audience", "public"), {}, {}, p.value("redistribution", false)};
        for (auto& x : p.value("branches", json::array())) if (x.is_string()) b.branches.push_back(x);
        for (auto& x : p.value("mirrors", json::array())) if (x.is_string()) b.mirrors.push_back(x);
        catalog_.erase(std::remove_if(catalog_.begin(), catalog_.end(), [&](auto& x) { return x.publisher == b.publisher && x.package == b.package; }), catalog_.end());
        catalog_.push_back(b);
        summary = "catalog binding for " + b.package;
    } else if (type == "post") {
        if (!text(p, "channel", 64) || !p.contains("markdown") || !p["markdown"].is_string() || p["markdown"].get<std::string>().size() > MaxPostBytes) return no("bad post");
        posts_.push_back(p);
        summary = "post in " + p["channel"].get<std::string>();
    } else if (type == "invite") {
        if (!text(p, "id")) return no("bad invite");
        invites_.insert(p["id"].get<std::string>());
        summary = "invitation issued";
    } else if (type == "invite-revoke") {
        if (!text(p, "id")) return no("bad invite revocation");
        deadInvites_.insert(p["id"].get<std::string>());
        summary = "invitation revoked";
    } else return no("unsupported record type " + type);          // unknown records fail closed
    chain_.push_back(r);
    lastSeen_ = std::max(lastSeen_, time);
    audit_.push_back({r.seq(), time, type, summary});
    return {Outcome::Applied, ""};
}

void Replica::drain() {
    for (;;) {
        auto it = buffered_.find((int64_t)chain_.size());
        if (it == buffered_.end()) return;
        auto rec = it->second;
        buffered_.erase(it);
        std::string who;
        if (validate(rec, &who).outcome != Outcome::Applied || rec.signedPart["parent"] != headDigest() || apply(rec).outcome != Outcome::Applied) return;
    }
}

bool Replica::resolveFork(const Record& rotate) {
    // The root names the head it accepts. Walk back from it through everything seen, down to the shared history.
    std::vector<Record> tail;
    std::string want = rotate.signedPart["parent"];
    std::vector<Record> prefix;
    for (int guard = 0; guard < 100000; ++guard) {
        size_t at = 0;
        for (; at < chain_.size(); ++at) if (chain_[at].digest() == want) break;
        if (at < chain_.size()) { prefix.assign(chain_.begin(), chain_.begin() + (long)at + 1); break; }
        auto alt = alternatives_.find(want);
        if (alt == alternatives_.end()) return false;
        tail.push_back(alt->second);
        want = alt->second.signedPart.value("parent", "");
    }
    if (prefix.empty()) return false;
    std::reverse(tail.begin(), tail.end());
    Replica backup = *this;                                              // a failed resolution must leave this replica exactly as it was
    auto fail = [&] { *this = backup; return false; };
    reset();
    for (auto& rec : prefix) { std::string who; if (validate(rec, &who).outcome != Outcome::Applied || apply(rec).outcome != Outcome::Applied) return fail(); }
    for (auto& rec : tail) { std::string who; if (validate(rec, &who).outcome != Outcome::Applied || rec.signedPart["parent"] != headDigest() || apply(rec).outcome != Outcome::Applied) return fail(); }
    alternatives_ = backup.alternatives_;
    return true;
}

Result Replica::offer(const Record& r) {
    std::string who;
    if (chain_.empty()) {
        auto v = validate(r, &who);
        if (v.outcome != Outcome::Applied) return v;
        auto res = apply(r);
        if (res.outcome == Outcome::Applied) drain();
        return res;
    }
    int64_t seq = r.seq();
    if (seq < 0) return no("bad sequence");
    if (seq < (int64_t)chain_.size()) {
        if (chain_[(size_t)seq].digest() == r.digest()) return {Outcome::Duplicate, ""};
        auto v = validate(r, &who);                                 // a different record at a position we already hold
        if (v.outcome != Outcome::Applied) return v;
        alternatives_[r.digest()] = r;
        evidence_.push_back(r);
        return {Outcome::Fork, "conflicting history at sequence " + std::to_string(seq)};
    }
    if (seq == (int64_t)chain_.size()) {
        auto v = validate(r, &who);
        if (v.outcome != Outcome::Applied) return v;
        if (r.signedPart["parent"] != headDigest()) {
            if (r.type() == "admin-rotate" && resolveFork(r)) {
                auto res = apply(r);
                if (res.outcome == Outcome::Applied) { evidence_.clear(); drain(); }
                return res;
            }
            alternatives_[r.digest()] = r;
            evidence_.push_back(r);
            return {Outcome::Fork, "this record builds on a different history"};
        }
        auto res = apply(r);
        if (res.outcome == Outcome::Applied) { if (r.type() == "admin-rotate") evidence_.clear(); drain(); }
        return res;
    }
    if (buffered_.size() >= MaxBuffered) return no("too many records waiting for a gap to fill");
    if (r.signedPart.dump().size() > 64 * 1024 || r.signedPart.value("net", "") != pinned_) return no("cannot buffer this record");
    buffered_.emplace(seq, r);
    return {Outcome::Buffered, ""};
}

Result Replica::offerEnrollment(const Enrollment& e, int64_t now, bool requireFresh) {
    if (e.net != pinned_) return no("enrollment belongs to a different network");
    if (e.admissionId.empty() || e.admissionId.size() > 256 || !hexKey(e.device) || e.nonce.size() > 64) return no("malformed enrollment");
    auto rule = rules_.find(e.admissionId);
    if (rule == rules_.end() || rule->second.revoked) return no("no valid admission rule");
    if (now < rule->second.from || now >= rule->second.to) return no("the admission rule is not valid now");
    if (requireFresh && !checkpointFresh(now)) return no("waiting for a fresh owner-signed policy");
    if (!verifyDetached(e.device, enrollmentBytes(e), e.sig)) return no("the device did not prove it holds its key");
    if (denied_.count(e.device)) return no("this device was removed");
    auto key = e.admissionId + "/" + e.device;
    if (enrolled_.count(key)) return {Outcome::Duplicate, ""};
    if (enrolled_.size() >= MaxEnrollments) return no("enrollment limit reached");
    enrolled_[key] = e;
    lastSeen_ = std::max(lastSeen_, now);
    return {Outcome::Applied, ""};
}

bool Replica::checkpointFresh(int64_t now) const {
    if (!checkpoint_ || checkpoint_->epoch != epoch_) return false;
    if (now >= checkpoint_->expires) return false;
    return now + ClockSlack >= lastSeen_;                              // a clock that went backwards is treated as stale
}
bool Replica::isMember(const std::string& d) const {
    auto g = deviceMember_.find(d);
    if (g != deviceMember_.end() && !denied_.count(d)) return true;
    for (auto& [k, e] : enrolled_) if (e.device == d && !denied_.count(d)) { auto r = rules_.find(e.admissionId); if (r != rules_.end() && !r->second.revoked) return true; }
    return false;
}
bool Replica::publicAccess(const std::string& d, int64_t now) const {
    if (denied_.count(d)) return false;
    if (deviceMember_.count(d)) return true;
    for (auto& [k, e] : enrolled_) {
        if (e.device != d) continue;
        auto r = rules_.find(e.admissionId);
        if (r != rules_.end() && !r->second.revoked && now < r->second.to) return true;     // a revoked or expired rule ends access on sync
    }
    return false;
}
bool Replica::privateAccess(const std::string& d, int64_t now) const {
    return deviceMember_.count(d) && !denied_.count(d) && !suspended() && checkpointFresh(now);
}
int64_t Replica::sessionExpiry(int64_t now, int64_t deviceExp) const {
    int64_t cp = checkpoint_ ? checkpoint_->expires : now;
    return std::min({now + SessionSeconds, cp, deviceExp});
}

size_t Replica::sync(Replica& a, Replica& b, int64_t now) {
    size_t changed = 0;
    auto ha = a.heads(), hb = b.heads();
    auto push = [&](Replica& from, Replica& to) {
        // send everything: the receiver verifies each record, ignores duplicates and keeps evidence of conflicts
        for (auto& rec : from.range(0, (int64_t)from.chain_.size())) if (to.offer(rec).outcome == Outcome::Applied) ++changed;
        for (auto& [id, alt] : from.alternatives_) to.offer(alt);
        for (auto& e : from.enrollments()) if (to.offerEnrollment(e, now, false).outcome == Outcome::Applied) ++changed;
    };
    if (ha.head == hb.head && a.enrolled_.size() == b.enrolled_.size() && ha.suspended == hb.suspended && !ha.suspended) return 0;
    push(a, b);
    push(b, a);
    return changed;
}

json Replica::save() const {
    json chain = json::array(), enr = json::array(), alts = json::array();
    for (auto& r : chain_) chain.push_back(r.toJson());
    for (auto& [k, e] : enrolled_) enr.push_back(e.toJson());
    for (auto& [k, r] : alternatives_) alts.push_back(r.toJson());
    return {{"net", pinned_}, {"chain", chain}, {"enrollments", enr}, {"alternatives", alts}};
}
std::optional<Replica> Replica::load(const std::string& pinned, const json& saved, int64_t now) {
    if (!saved.is_object() || saved.value("net", "") != pinned) return std::nullopt;
    Replica r(pinned);
    try {
        for (auto& rec : saved.value("chain", json::array())) if (r.offer(Record::fromJson(rec)).outcome != Outcome::Applied) return std::nullopt;   // nothing is trusted because it was on disk
        for (auto& rec : saved.value("alternatives", json::array())) r.offer(Record::fromJson(rec));
        for (auto& e : saved.value("enrollments", json::array())) r.offerEnrollment(Enrollment::fromJson(e), now, false);
    } catch (const std::exception&) { return std::nullopt; }
    return r;
}

// ---- Issuer --------------------------------------------------------------------------------
JoinEnvelope JoinEnvelope::make(const std::string& inviteId, const std::string& secret, const KeyPair& device, const std::string& requestId) {
    JoinEnvelope e{requestId, inviteId, device.pub(), "", ""};
    auto verifier = tuf::sha256Hex(secret);
    e.proof = tuf::sha256Hex(verifier + requestId + e.device);
    e.sig = signDetached(device, canon({{"request", requestId}, {"invite", inviteId}, {"device", e.device}}));
    return e;
}

Issuer::Issuer(Admin& admin, const Replica& replica, std::function<void(const json&)> persist) : admin_(admin), replica_(replica), persist_(std::move(persist)), epoch_(admin.epoch()) {}
json Issuer::ledger() const {
    json inv = json::object(), dec = json::object();
    for (auto& [id, s] : invites_) inv[id] = {{"max", s.maxUses}, {"uses", s.uses}, {"expires", s.expires}, {"epoch", s.epoch}, {"verifier", s.verifier}, {"approval", s.needsApproval}, {"revoked", s.revoked}};
    for (auto& [id, d] : decisions_) dec[id] = {{"state", d.state}, {"reason", d.reason}, {"grant", d.grant ? d.grant->toJson() : json(nullptr)}};
    json waiting=json::object();
    for(auto& [id,e]:pending_) waiting[id]=e.toJson();
    return {{"epoch", epoch_}, {"invites", inv}, {"decisions", dec}, {"pending",waiting},
            {"attempts",perDevice_},{"requests",requestDigests_}};
}
void Issuer::restore(const json& saved) {
    std::lock_guard lock(mutex_);
    if(saved.at("epoch")!=epoch_||!invites_.empty()||!decisions_.empty())
        throw std::runtime_error("Invalid issuer epoch or existing ledger");
    for(auto& [id,s]:saved.at("invites").items()){
        State v{s.at("max"),s.at("expires"),s.at("uses"),s.at("epoch"),s.at("verifier"),s.at("approval"),s.at("revoked")};
        if(v.maxUses<1||v.uses<0||v.uses>v.maxUses||!hexKey(v.verifier))
            throw std::runtime_error("Invalid invitation ledger");
        invites_[id]=v;
    }
    saved.at("attempts").get_to(perDevice_);
    saved.at("requests").get_to(requestDigests_);
    for(auto& [id,d]:saved.at("decisions").items()){
        Decision answer{id,d.at("state"),d.at("reason"),std::nullopt};
        if(!d.at("grant").is_null())answer.grant=Record::fromJson(d.at("grant"));
        decisions_[id]=answer;
    }
    for(auto& [id,r]:saved.at("pending").items()){
        if(decisions_.at(id).state!="pending"||r.at("request")!=id||requestDigests_.at(id)!=tuf::sha256Hex(canon(r)))
            throw std::runtime_error("Invalid pending request");
        pending_[id]={id,r.at("invite"),r.at("device"),r.at("proof"),r.at("sig")};
    }
}
size_t Issuer::uses(const std::string& id) const { std::lock_guard lock(mutex_); auto it = invites_.find(id); return it == invites_.end() ? 0 : (size_t)it->second.uses; }
std::vector<std::string> Issuer::pending() const { std::lock_guard lock(mutex_); std::vector<std::string> out; for (auto& [k, v] : pending_) out.push_back(k); return out; }

Issuer::Invite Issuer::issue(int64_t maxUses, int64_t expires, bool approval, int64_t now) {
    std::lock_guard lock(mutex_);
    Invite inv;
    inv.id = randomHex(8); inv.secret = randomHex(32); inv.maxUses = maxUses; inv.expires = expires; inv.needsApproval = approval;
    inv.record = admin_.inviteRecord(inv.id, maxUses, expires, now);
    invites_[inv.id] = {maxUses, expires, 0, epoch_, tuf::sha256Hex(inv.secret), approval, false};      // only the verifier is kept, never the secret
    if (persist_) persist_(ledger());
    return inv;
}
Decision Issuer::finish(const JoinEnvelope& e, const std::string& state, const std::string& reason, std::optional<Record> grant) {
    Decision d{e.requestId, state, reason, std::move(grant)};
    decisions_[e.requestId] = d;
    if (persist_) persist_(ledger());                                    // durable before anyone sees the answer
    return d;
}
Decision Issuer::redeem(const JoinEnvelope& e, int64_t now) {
    std::lock_guard lock(mutex_);
    if (e.requestId.empty() || e.requestId.size() > 128) return {e.requestId, "denied", "bad request id", std::nullopt};
    auto digest=tuf::sha256Hex(canon(e.toJson()));
    if (auto done = decisions_.find(e.requestId); done != decisions_.end()) {
        if(requestDigests_.at(e.requestId)!=digest)return {e.requestId,"denied","request id reused",std::nullopt};
        return done->second;
    }
    requestDigests_[e.requestId]=digest;
    auto inv = invites_.find(e.inviteId);
    if (inv == invites_.end()) return finish(e, "denied", "unknown invitation");
    auto& s = inv->second;
    if (s.revoked || s.epoch != epoch_ || replica_.invalidInvites().count(e.inviteId)) return finish(e, "denied", "this invitation is no longer valid");
    if (now >= s.expires) return finish(e, "denied", "this invitation expired");
    if (!verifyDetached(e.device, canon({{"request", e.requestId}, {"invite", e.inviteId}, {"device", e.device}}), e.sig)) return finish(e, "denied", "the device did not prove it holds its key");
    if (e.proof != tuf::sha256Hex(s.verifier + e.requestId + e.device)) return finish(e, "denied", "the invitation proof is wrong");
    if (replica_.isMember(e.device)) return finish(e, "denied", "this device is already enrolled");
    if (s.uses >= s.maxUses) return finish(e, "denied", "no uses left");
    if (++perDevice_[e.device] > MaxPerDevice) return finish(e, "denied", "too many attempts from this device");
    if (s.needsApproval) {
        if (pending_.size() >= MaxPending) return finish(e, "denied", "too many requests are waiting");
        pending_[e.requestId] = e;
        Decision d{e.requestId, "pending", "waiting for the owner", std::nullopt};
        decisions_[e.requestId] = d;
        if (persist_) persist_(ledger());
        return d;
    }
    ++s.uses;                                                             // capacity is consumed only by a successful enrollment
    return finish(e, "granted", "", admin_.grant(memberIdOf(e.device), e.device, "member", now));
}
Decision Issuer::decide(const std::string& requestId, bool approve, int64_t now) {
    std::lock_guard lock(mutex_);
    auto it = pending_.find(requestId);
    if (it == pending_.end()) { auto d = decisions_.find(requestId); return d != decisions_.end() ? d->second : Decision{requestId, "denied", "no such request", std::nullopt}; }
    auto e = it->second;
    pending_.erase(it);
    auto& s = invites_.at(e.inviteId);
    if (!approve) return finish(e, "denied", "declined by the owner");
    if (replica_.isMember(e.device)) return finish(e, "denied", "this device is already enrolled");
    if (s.revoked || s.epoch != epoch_ || replica_.invalidInvites().count(e.inviteId)) return finish(e, "denied", "this invitation is no longer valid");
    if (now >= s.expires) return finish(e, "denied", "this invitation expired");
    if (s.uses >= s.maxUses) return finish(e, "denied", "no uses left");
    ++s.uses;
    return finish(e, "granted", "", admin_.grant(memberIdOf(e.device), e.device, "member", now));
}
void Issuer::newEpoch(int64_t epoch) {
    std::lock_guard lock(mutex_);
    epoch_ = epoch;
    for (auto& [id, s] : invites_) s.revoked = true;
    pending_.clear();
    if (persist_) persist_(ledger());
}
}
