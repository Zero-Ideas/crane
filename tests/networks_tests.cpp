// PR 11 and PR 12 tests: replication without a hosted service, forks, recovery, admission, invitations and removal.
#include "network.hpp"
#include <iostream>
#include <sodium.h>
#include <thread>
using namespace crane::networks;
namespace tuf = crane::tuf;

static int checks = 0;
#define CHECK(cond) do { ++checks; if (!(cond)) throw std::runtime_error(std::string(__FILE__ ":") + std::to_string(__LINE__) + ": " #cond); } while (0)
#define OUTCOME(o, expr) do { ++checks; auto got = (expr).outcome; if (got != (o)) throw std::runtime_error(std::string(__FILE__ ":") + std::to_string(__LINE__) + ": unexpected outcome for " #expr); } while (0)

static const int64_t NOW = 1800000000, DAY = 86400, HOUR = 3600;

// One owner, one admin device and some member devices. The owner can be "offline": nothing below needs it after setup.
struct World {
    Recovery recovery;
    KeyPair adminKey = KeyPair::generate();
    Record genesis;
    std::string net;
    std::unique_ptr<Admin> admin;
    std::vector<KeyPair> devices;
    std::vector<std::unique_ptr<Replica>> replicas;
    World(size_t n) {
        genesis = recovery.genesis("Workshop", adminKey.pub(), NOW);
        net = Recovery::networkIdOf(genesis);
        admin = std::make_unique<Admin>(net, 1, adminKey, genesis);
        for (size_t i = 0; i < n; ++i) { devices.push_back(KeyPair::generate()); replicas.push_back(std::make_unique<Replica>(net)); OUTCOME(Outcome::Applied, replicas.back()->offer(genesis)); }
    }
    Replica& at(size_t i) { return *replicas[i]; }
    void give(Replica& r, const Record& rec) { auto res = r.offer(rec); ++checks; if (res.outcome != Outcome::Applied) throw std::runtime_error("record " + rec.type() + " seq " + std::to_string(rec.seq()) + " not applied: outcome " + std::to_string((int)res.outcome) + " " + res.reason); }
    void checkpoint(Replica& r, int64_t valid = 7 * DAY, int64_t now = NOW) { give(r, admin->checkpoint(r.heads(), valid, now)); }
};
static bool allEqual(World& w) { for (auto& r : w.replicas) if (r->heads().head != w.replicas[0]->heads().head) return false; return true; }

static void replication() {
    World w(3);
    // a different network's fingerprint is never accepted, and nothing is accepted before genesis
    OUTCOME(Outcome::Rejected, Replica("00" + w.net.substr(2)).offer(w.genesis));
    { Admin scratch = *w.admin; Replica fresh(w.net); OUTCOME(Outcome::Rejected, fresh.offer(scratch.grant("m", w.devices[0].pub(), "member", NOW))); }

    // the owner writes to one device and goes offline. The others learn everything by talking to each other
    auto& A = w.at(0); auto& B = w.at(1); auto& C = w.at(2);
    for (size_t i = 0; i < 3; ++i) w.give(A, w.admin->grant("member-" + std::to_string(i), w.devices[i].pub(), "member", NOW));
    w.give(A, w.admin->admissionRule("public-1", "public", {"announcements", "catalog"}, NOW, NOW + 30 * DAY, 1, NOW));
    w.give(A, w.admin->bind({"publisher-fingerprint", "studio.atlas", "public", {"beta"}, {}, true}, NOW));
    w.give(A, w.admin->post("announcements", 1, "Welcome", NOW));
    w.checkpoint(A);
    CHECK(Replica::sync(A, B, NOW) > 0 && Replica::sync(B, C, NOW) > 0);        // C never talked to A
    CHECK(allEqual(w) && C.heads().seq == A.heads().seq);
    for (size_t i = 0; i < 3; ++i) CHECK(C.privateAccess(w.devices[i].pub(), NOW + HOUR) && C.isMember(w.devices[i].pub()));
    CHECK(C.catalog().size() == 1 && C.posts().size() == 1 && C.rules().count("public-1"));
    CHECK(Replica::sync(A, B, NOW) == 0);                                       // nothing left to say
    std::cout << "Three devices converge with the owner offline OK\n";

    // a checkpoint is how long private work may continue without the owner
    CHECK(C.privateAccess(w.devices[0].pub(), NOW + 6 * DAY));
    CHECK(!C.privateAccess(w.devices[0].pub(), NOW + 8 * DAY));                 // expired: no new private sharing
    CHECK(C.publicAccess(w.devices[0].pub(), NOW + 8 * DAY));                   // but what is public stays
    CHECK(!C.privateAccess(w.devices[0].pub(), NOW - 2 * HOUR));                // a clock that went backwards is treated as stale
    CHECK(C.sessionExpiry(NOW, NOW + DAY) == NOW + 300);                        // a session is five minutes at most
    CHECK(C.sessionExpiry(NOW + 7 * DAY - 60, NOW + 30 * DAY) == NOW + 7 * DAY);   // and never outlives the checkpoint
    CHECK(C.sessionExpiry(NOW, NOW + 60) == NOW + 60);                          // or the device credential
    // the owner returns and refreshes the policy. Devices learn it by gossip
    w.checkpoint(A, 7 * DAY, NOW + 8 * DAY);
    Replica::sync(A, B, NOW + 8 * DAY); Replica::sync(B, C, NOW + 8 * DAY);
    CHECK(C.privateAccess(w.devices[0].pub(), NOW + 9 * DAY));

    // restart: a device comes back from its saved state, and a doctored file is worthless
    auto saved = C.save();
    auto reopened = Replica::load(w.net, saved, NOW);
    CHECK(reopened && reopened->heads().head == C.heads().head && reopened->members().size() == 3);
    auto forged = saved;
    forged["chain"][3]["signed"]["payload"]["role"] = "admin";
    CHECK(!Replica::load(w.net, forged, NOW).has_value());
    auto wrongNet = saved; wrongNet["net"] = "something-else";
    CHECK(!Replica::load(w.net, wrongNet, NOW).has_value());
    std::cout << "Checkpoint expiry, session limits and restart OK\n";

    // order and replay: a gap is buffered, filled and applied in order, duplicates change nothing
    Replica late(w.net);
    auto all = A.range(0, A.heads().seq);
    OUTCOME(Outcome::Applied, late.offer(all[0]));
    for (size_t i = all.size() - 1; i >= 2; --i) OUTCOME(Outcome::Buffered, late.offer(all[i]));
    CHECK(late.heads().seq == 0);
    OUTCOME(Outcome::Applied, late.offer(all[1]));
    CHECK(late.heads().head == A.heads().head);                                 // everything buffered drained in order
    for (auto& r : all) OUTCOME(Outcome::Duplicate, late.offer(r));
    CHECK(late.audit().size() == all.size());
    Replica small(w.net);
    small.offer(all[0]);
    for (int i = 0; i < 300; ++i) { auto copy = all[2]; copy.signedPart["seq"] = 1000 + i; small.offer(copy); }
    CHECK(small.heads().seq == 0);                                              // the waiting area is bounded
    std::cout << "Gaps, replays and bounds OK\n";

    // wrong-network, unauthorized and malformed records
    World other(1);
    auto foreign = other.admin->grant("x", other.devices[0].pub(), "member", NOW);
    OUTCOME(Outcome::Rejected, A.offer(foreign));                               // another network's records, even correctly signed there
    auto member = KeyPair::generate();
    Admin scratch2 = *w.admin;
    Record forgedRec = scratch2.grant("y", member.pub(), "member", NOW);
    forgedRec.sig = signDetached(member, "anything");
    OUTCOME(Outcome::Rejected, A.offer(forgedRec));                             // a member cannot sign for the admin
    Record unknownType;
    unknownType.signedPart = {{"v", 1}, {"net", w.net}, {"epoch", 1}, {"seq", A.heads().seq + 1}, {"parent", A.heads().head}, {"type", "make-me-owner"}, {"time", NOW}, {"payload", json::object()}};
    unknownType.sig = signDetached(w.adminKey, tuf::canonical(tuf::parse(unknownType.signedPart.dump())));
    OUTCOME(Outcome::Rejected, A.offer(unknownType));                           // unknown actions fail closed, even with a valid signature
    std::cout << "Wrong-network, forged and unknown records refused OK\n";
}

static void forksAndRecovery() {
    World w(2);
    auto& A = w.at(0); auto& B = w.at(1);
    w.give(A, w.admin->grant("m0", w.devices[0].pub(), "member", NOW)); w.give(B, A.range(1, 1)[0]);
    w.checkpoint(A); Replica::sync(A, B, NOW);
    CHECK(allEqual(w) && A.privateAccess(w.devices[0].pub(), NOW));
    // an admin (or a copied key) signs two different records at the same position
    Admin twin = *w.admin;
    auto left = w.admin->post("announcements", 1, "history one", NOW + 10);
    auto right = twin.post("announcements", 1, "history two", NOW + 11);
    w.give(A, left); w.give(B, right);
    CHECK(left.seq() == right.seq() && left.digest() != right.digest());
    Replica::sync(A, B, NOW + 20);
    CHECK(A.suspended() && B.suspended() && A.forkEvidence() > 0);
    CHECK(!A.privateAccess(w.devices[0].pub(), NOW + 20) && !B.privateAccess(w.devices[0].pub(), NOW + 20));   // privileged work stops
    CHECK(A.heads().head != B.heads().head);                                     // nobody picks a winner by clock, count or arrival
    // the owner recovers: the root names the head it accepts and moves to a new admin key in a higher epoch
    KeyPair newAdmin = KeyPair::generate();
    auto rotate = w.recovery.rotate(w.net, 2, left.seq() + 1, left.digest(), newAdmin.pub(), NOW + 100);
    OUTCOME(Outcome::Applied, A.offer(rotate));
    OUTCOME(Outcome::Applied, B.offer(rotate));                                  // B drops its branch and follows the one the root accepted
    Replica::sync(A, B, NOW + 100);
    CHECK(A.heads().head == B.heads().head && !A.suspended() && !B.suspended() && A.epoch() == 2 && B.epoch() == 2);
    CHECK(A.posts().size() == 1 && A.posts()[0]["markdown"] == "history one" && B.posts()[0]["markdown"] == "history one");
    // the old admin key can no longer change anything, on any replica
    auto stale = w.admin->post("announcements", 2, "from the old key", NOW + 200);
    OUTCOME(Outcome::Rejected, A.offer(stale));
    OUTCOME(Outcome::Rejected, B.offer(stale));
    // a checkpoint from the new admin restores private operation. Until then it stays paused
    CHECK(!A.privateAccess(w.devices[0].pub(), NOW + 110));
    Admin fresh(w.net, 2, newAdmin, rotate);
    w.give(A, fresh.checkpoint(A.heads(), 7 * DAY, NOW + 120));
    Replica::sync(A, B, NOW + 120);
    CHECK(A.privateAccess(w.devices[0].pub(), NOW + 130) && B.privateAccess(w.devices[0].pub(), NOW + 130));
    // a record signed by anyone but the root cannot rotate keys
    auto impostor = KeyPair::generate();
    Record fakeRotate; fakeRotate.signedPart = {{"v", 1}, {"net", w.net}, {"epoch", 3}, {"seq", A.heads().seq + 1}, {"parent", A.heads().head}, {"type", "admin-rotate"}, {"time", NOW}, {"payload", {{"admin", impostor.pub()}}}};
    fakeRotate.sig = signDetached(newAdmin, tuf::canonical(tuf::parse(fakeRotate.signedPart.dump())));
    OUTCOME(Outcome::Rejected, A.offer(fakeRotate));
    std::cout << "Fork evidence, suspension, root recovery and a replacement admin key OK\n";
}

static void admission() {
    World w(3);
    auto& A = w.at(0); auto& B = w.at(1); auto& C = w.at(2);
    w.give(A, w.admin->admissionRule("public-1", "public", {"announcements"}, NOW, NOW + 10 * DAY, 1, NOW));
    w.checkpoint(A);
    Replica::sync(A, B, NOW); Replica::sync(B, C, NOW);
    // the owner is gone. A stranger enrolls through whichever replica is reachable
    auto stranger = KeyPair::generate();
    auto enrol = Enrollment::make(w.net, "public-1", stranger);
    OUTCOME(Outcome::Applied, B.offerEnrollment(enrol, NOW + HOUR));
    OUTCOME(Outcome::Duplicate, B.offerEnrollment(enrol, NOW + HOUR));           // deduplicated by admission and device
    CHECK(B.publicAccess(stranger.pub(), NOW + HOUR) && !B.privateAccess(stranger.pub(), NOW + HOUR));   // no public code grants private rights
    CHECK(!C.publicAccess(stranger.pub(), NOW + HOUR));
    Replica::sync(B, C, NOW + HOUR);
    CHECK(C.publicAccess(stranger.pub(), NOW + HOUR));                           // merged when replicas meet
    CHECK(C.members().empty() || C.members().count(stranger.pub()) == 0);        // and the device is no member, so it cannot do member things
    // bad enrollments
    OUTCOME(Outcome::Rejected, B.offerEnrollment(Enrollment::make(w.net, "no-such-rule", KeyPair::generate()), NOW));
    OUTCOME(Outcome::Rejected, B.offerEnrollment(Enrollment::make("another-network", "public-1", KeyPair::generate()), NOW));
    auto forged = Enrollment::make(w.net, "public-1", KeyPair::generate());
    forged.device = KeyPair::generate().pub();                                   // someone else's key, no proof of holding it
    OUTCOME(Outcome::Rejected, B.offerEnrollment(forged, NOW));
    OUTCOME(Outcome::Rejected, B.offerEnrollment(Enrollment::make(w.net, "public-1", KeyPair::generate()), NOW + 11 * DAY));   // the rule expired
    // a stale policy waits for a fresh owner-signed copy instead of guessing
    OUTCOME(Outcome::Rejected, B.offerEnrollment(Enrollment::make(w.net, "public-1", KeyPair::generate()), NOW + 8 * DAY));
    CHECK(!B.publicAccess(stranger.pub(), NOW + 11 * DAY));                      // access ends with the rule's window
    std::cout << "Public admission with the owner offline OK\n";

    // closing a rule across a partition: the side that has not heard still admits, and loses it on reconnect
    World p(2);
    auto& left = p.at(0); auto& right = p.at(1);
    p.give(left, p.admin->admissionRule("public-1", "public", {"announcements"}, NOW, NOW + 10 * DAY, 1, NOW)); p.checkpoint(left);
    Replica::sync(left, right, NOW);
    auto early = KeyPair::generate(), late = KeyPair::generate();
    OUTCOME(Outcome::Applied, left.offerEnrollment(Enrollment::make(p.net, "public-1", early), NOW + 10));
    Replica::sync(left, right, NOW + 10);
    p.give(left, p.admin->revokeAdmission("public-1", NOW + 20));                // the owner closes the rule on one side only
    OUTCOME(Outcome::Rejected, left.offerEnrollment(Enrollment::make(p.net, "public-1", KeyPair::generate()), NOW + 30));
    OUTCOME(Outcome::Applied, right.offerEnrollment(Enrollment::make(p.net, "public-1", late), NOW + 30));   // right has not heard
    CHECK(right.publicAccess(late.pub(), NOW + 30));                              // a disconnected peer can keep accepting the old rule
    Replica::sync(left, right, NOW + 40);
    CHECK(!right.publicAccess(late.pub(), NOW + 50) && !left.publicAccess(late.pub(), NOW + 50) && !right.publicAccess(early.pub(), NOW + 50));
    // a revoked rule id cannot come back
    OUTCOME(Outcome::Rejected, left.offer(p.admin->admissionRule("public-1", "public", {}, NOW, NOW + DAY, 5, NOW + 60)));
    std::cout << "Revoked rule across a partition OK\n";
}

static void invitations() {
    World w(1);
    auto& A = w.at(0);
    w.checkpoint(A);
    std::string saved;
    Issuer issuer(*w.admin, A, [&](const json& ledger) { saved = ledger.dump(); });
    auto invite = issuer.issue(1, NOW + DAY, false, NOW);
    w.give(A, invite.record);
    CHECK(saved.find(invite.secret) == std::string::npos);                        // the bearer secret is never stored by the issuer
    // 100 people race for the single use
    std::vector<KeyPair> people;
    for (int i = 0; i < 100; ++i) people.push_back(KeyPair::generate());
    std::vector<Decision> results(100);
    std::vector<std::thread> threads;
    for (int i = 0; i < 100; ++i) threads.emplace_back([&, i] { results[i] = issuer.redeem(JoinEnvelope::make(invite.id, invite.secret, people[i], "req-" + std::to_string(i)), NOW + 60); });
    for (auto& t : threads) t.join();
    int granted = 0;
    std::string winner;
    for (int i = 0; i < 100; ++i) if (results[i].state == "granted") { ++granted; winner = results[i].requestId; w.give(A, *results[i].grant); }
    CHECK(granted == 1 && issuer.uses(invite.id) == 1);
    // a retry gets the committed decision, not a second grant
    auto idx = std::stoi(winner.substr(4));
    auto again = issuer.redeem(JoinEnvelope::make(invite.id, invite.secret, people[idx], winner), NOW + 90);
    CHECK(again.state == "granted" && again.grant && again.grant->digest() == results[idx].grant->digest() && issuer.uses(invite.id) == 1);
    CHECK(A.privateAccess(people[idx].pub(), NOW + 100));                         // the winner is a real member
    // wrong secret, wrong device, reuse of a request id for another device
    auto wrongSecret = issuer.issue(5, NOW + DAY, false, NOW);
    w.give(A, wrongSecret.record);
    auto probe = KeyPair::generate();
    CHECK(issuer.redeem(JoinEnvelope::make(wrongSecret.id, "not-the-secret", probe, "r-1"), NOW).state == "denied");
    auto envelope = JoinEnvelope::make(wrongSecret.id, wrongSecret.secret, probe, "r-2");
    envelope.device = KeyPair::generate().pub();                                   // proof of possession fails for another key
    CHECK(issuer.redeem(envelope, NOW).state == "denied");
    CHECK(issuer.redeem(JoinEnvelope::make("no-such-invite", "x", probe, "r-3"), NOW).state == "denied");
    CHECK(issuer.redeem(JoinEnvelope::make(wrongSecret.id, wrongSecret.secret, probe, "r-4"), NOW + 2 * DAY).state == "denied");   // expired
    // approval required: capacity is spent only by a successful enrollment
    auto approval = issuer.issue(1, NOW + DAY, true, NOW);
    w.give(A, approval.record);
    auto d1 = KeyPair::generate(), d2 = KeyPair::generate();
    CHECK(issuer.redeem(JoinEnvelope::make(approval.id, approval.secret, d1, "p-1"), NOW).state == "pending");
    CHECK(issuer.redeem(JoinEnvelope::make(approval.id, approval.secret, d2, "p-2"), NOW).state == "pending");
    CHECK(issuer.uses(approval.id) == 0 && issuer.pending().size() == 2 && !A.isMember(d1.pub()));   // pending applicants are nothing yet
    auto yes = issuer.decide("p-1", true, NOW + 10);
    CHECK(yes.state == "granted" && yes.grant);
    w.give(A, *yes.grant);
    CHECK(issuer.decide("p-2", true, NOW + 11).state == "denied");                // the last use is gone
    CHECK(issuer.decide("p-1", false, NOW + 12).state == "granted");              // and a repeated answer is the committed one
    // revoking an invitation, and an applicant who tries too often
    auto revoked = issuer.issue(3, NOW + DAY, false, NOW);
    w.give(A, revoked.record);
    w.give(A, w.admin->revokeInvite(revoked.id, NOW + 1));
    CHECK(issuer.redeem(JoinEnvelope::make(revoked.id, revoked.secret, KeyPair::generate(), "rv-1"), NOW + 2).state == "denied");
    auto spammer = KeyPair::generate();
    auto open = issuer.issue(50, NOW + DAY, false, NOW);
    w.give(A, open.record);
    int accepted = 0;
    for (int i = 0; i < 6; ++i) accepted += issuer.redeem(JoinEnvelope::make(open.id, "bad", spammer, "sp-" + std::to_string(i)), NOW).state != "denied";
    CHECK(accepted == 0);
    // recovery changes the epoch: every outstanding code dies, nothing is resurrected from an old ledger
    KeyPair newAdmin = KeyPair::generate();
    auto rotate = w.recovery.rotate(w.net, 2, A.heads().seq + 1, A.heads().head, newAdmin.pub(), NOW + 200);
    w.give(A, rotate);
    issuer.newEpoch(2);
    CHECK(issuer.redeem(JoinEnvelope::make(open.id, open.secret, KeyPair::generate(), "late-1"), NOW + 210).state == "denied");
    Admin admin2(w.net, 2, newAdmin, rotate);
    Issuer issuer2(admin2, A);
    CHECK(issuer2.redeem(JoinEnvelope::make(open.id, open.secret, KeyPair::generate(), "late-2"), NOW + 210).state == "denied");   // a fresh issuer has never heard of it
    for (auto& id : {invite.id, wrongSecret.id, approval.id, open.id}) CHECK(A.invalidInvites().count(id) == 1);
    std::cout << "Limited invitations: 100-way race, approvals, retries, revocation, epoch change OK\n";
}

static void removalAndAdmin() {
    World w(3);
    auto& A = w.at(0); auto& B = w.at(1);
    // a member with two linked devices, and one other member
    w.give(A, w.admin->grant("alex", w.devices[0].pub(), "member", NOW));
    w.give(A, w.admin->grant("alex", w.devices[1].pub(), "member", NOW));       // device linking: the same member id, authorized by the admin
    w.give(A, w.admin->grant("sam", w.devices[2].pub(), "member", NOW));
    w.checkpoint(A); Replica::sync(A, B, NOW);
    CHECK(A.members().at("alex").devices.size() == 2 && B.privateAccess(w.devices[1].pub(), NOW + 1));
    w.give(A, w.admin->tombstone("alex", NOW + 10));
    Replica::sync(A, B, NOW + 10);
    w.checkpoint(A, 7 * DAY, NOW + 15); Replica::sync(A, B, NOW + 15);
    for (auto* r : {&A, &B}) CHECK(!r->isMember(w.devices[0].pub()) && !r->isMember(w.devices[1].pub()) && r->privateAccess(w.devices[2].pub(), NOW + 20));   // both of alex's devices are gone, sam is untouched
    OUTCOME(Outcome::Rejected, A.offerEnrollment(Enrollment::make(w.net, "public-x", w.devices[0]), NOW + 20));
    w.give(A, w.admin->grant("alex", w.devices[0].pub(), "member", NOW + 30));  // coming back needs a fresh explicit grant
    w.checkpoint(A, 7 * DAY, NOW + 31);
    CHECK(A.privateAccess(w.devices[0].pub(), NOW + 40) && !A.privateAccess(w.devices[1].pub(), NOW + 40));
    // the log is its own audit trail, in order, with what changed
    auto& audit = A.audit();
    CHECK(audit.front().type == "genesis" && audit.size() >= 8);
    bool tomb = false; for (auto& e : audit) tomb = tomb || (e.type == "member-tombstone" && e.summary.find("2 device") != std::string::npos);
    CHECK(tomb);
    for (size_t i = 1; i < audit.size(); ++i) CHECK(audit[i].seq == audit[i - 1].seq + 1);
    // a post is bounded and a member cannot publish one
    OUTCOME(Outcome::Rejected, A.offer(w.admin->post("announcements", 1, std::string(Replica::MaxPostBytes + 1, 'x'), NOW + 50)));
    std::cout << "Removal covers every device, rejoin needs a fresh grant, the audit trail is ordered OK\n";
}

int main() {
    if (sodium_init() < 0) return 1;
    try {
        replication();
        forksAndRecovery();
        admission();
        invitations();
        removalAndAdmin();
        std::cout << checks << " checks passed\n";
    } catch (const std::exception& e) { std::cerr << "FAILED: " << e.what() << "\n"; return 1; }
    return 0;
}
