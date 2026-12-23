#pragma once
// The connection between the computer that hands out work and one that helps, and how a helper finds it.
//
// A network has a code: "bh-", ten random bytes that name and encrypt its door at Crane's meeting point, and ten bytes of
// the admin's key print. A longer code also carries an invitation (ten more bytes) that lets computers in by itself.
//
// The admin's computer waits at the door. A helper knocks, gets a one-time invite signed with the admin's key, and
// connects with it directly (Tunnel, and Bulk for speed). It proves its own key inside that connection. Being a member who
// knows the code is therefore not enough to pose as the admin or as another member.
#include "util.hpp"
#include "bulk.hpp"
#include "crane.hpp"
#include "mailbox.hpp"

namespace bh {
struct Key {                                                   // a computer's own, for signing
    std::string pub, sec;
    static Key make();
    std::string sign(const std::string& text) const;
};
bool signedBy(const std::string& pub, const std::string& text, const std::string& sig);

struct Code { std::string secret, print, invitation; };        // raw bytes
std::string codeText(const Code& c);
std::optional<Code> readCode(const std::string& typed);
std::string printOf(const std::string& adminKey);              // what a code holds of the admin's key

// Messages with a body of any size, taking turns so a big one doesn't hold up the small ones.
class Wire {
public:
    Wire(const std::string& invite, bool host);
    ~Wire();
    void send(json head, Bytes body = {}, bool big = false);   // big: only when nothing else waits
    bool tick();                                               // true when something moved. Throws when the connection is over
    bool up() const { return up_; }
    std::string invite() const;                                // the host's, once it exists. Empty until then
    size_t waiting() const { return waiting_; }                // bytes not sent yet
    double rtt() const { return bulk.stats().rttMs; }
    std::function<void(json, std::string)> got;
    uint64_t sent = 0, received = 0;
    size_t limit = 8u << 20;                                   // of one message. Strangers get little room
private:
    struct Out { uint32_t id; std::string head; Bytes body; size_t at = 0; bool begun = false; };
    struct In { json head; std::string body; size_t size = 0; };
    void packet(const std::string& p);
    void process(const std::string& d);
    crane::View v; std::unique_ptr<crane::Tunnel> net; crane::Bulk bulk;
    bool up_ = false; crane::Clock::time_point heard, said{}, begun;
    std::deque<Out> small, large; std::map<uint32_t, In> in; uint32_t next = 0; size_t waiting_ = 0, held = 0;
};

// The admin's side of the door. Everything runs in tick().
class Door {
public:
    Door(const Code& code, const Key& admin);
    ~Door();
    bool tick();
    std::unique_ptr<Wire> next(std::string& invite);           // a visitor whose connection has been made
    bool open() const { return open_; }
    std::string trouble() const { return trouble_; }
private:
    struct Guest { std::unique_ptr<Wire> wire; std::string knock, nonce, invite; crane::Clock::time_point since; };
    std::string seal, id; Key key; std::unique_ptr<crane::Doorway> line; bool open_ = false; std::string trouble_;
    crane::Clock::time_point retry{}, since{}; int failures = 0; std::deque<Guest> guests;
};
// The helper's side: finds the admin and connects. Blocks for up to a minute. Throws with a sentence.
struct Away : std::runtime_error { using std::runtime_error::runtime_error; };   // the admin's computer isn't there now
std::unique_ptr<Wire> visit(const Code& code, std::string& invite, std::string& adminKey, std::atomic<bool>& stop);
}
