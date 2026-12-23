#include "wire.hpp"
#include "share.hpp"

namespace bh {
namespace {
constexpr size_t Slice = crane::Bulk::PacketBytes - 5;
constexpr size_t MaxHeld = 1u << 30;
std::string derive(const std::string& secret, const char* purpose) {
    std::string out(32, 0);
    crypto_generichash((unsigned char*)out.data(), 32, (const unsigned char*)purpose, strlen(purpose), (const unsigned char*)hashOf(secret).data(), 32);
    return out;
}
std::string lock(const std::string& key, const json& j) {
    auto plain = j.dump(); std::string out = randomBytes(crypto_secretbox_NONCEBYTES); out.resize(out.size() + crypto_secretbox_MACBYTES + plain.size());
    auto* b = (unsigned char*)out.data();
    crypto_secretbox_easy(b + crypto_secretbox_NONCEBYTES, (const unsigned char*)plain.data(), plain.size(), b, (const unsigned char*)key.data());
    return out;
}
json unlock(const std::string& key, const std::string& s) {
    constexpr size_t head = crypto_secretbox_NONCEBYTES + crypto_secretbox_MACBYTES;
    if (s.size() <= head) return json(json::value_t::discarded);
    std::string plain(s.size() - head, 0); auto* b = (const unsigned char*)s.data();
    if (crypto_secretbox_open_easy((unsigned char*)plain.data(), b + crypto_secretbox_NONCEBYTES, s.size() - crypto_secretbox_NONCEBYTES, b, (const unsigned char*)key.data())) return json(json::value_t::discarded);
    return json::parse(plain, nullptr, false);
}
std::string inviteText(const std::string& nonce, const std::string& invite) { return "Build Helper invite\n" + nonce + "\n" + invite; }
crane::Config config() { crane::Config c; c.name = "Build Helper"; c.ice = crane::shareIce(); return c; }
}

Key Key::make() {
    Key k; k.pub.resize(crypto_sign_PUBLICKEYBYTES); k.sec.resize(crypto_sign_SECRETKEYBYTES);
    crypto_sign_keypair((unsigned char*)k.pub.data(), (unsigned char*)k.sec.data()); return k;
}
std::string Key::sign(const std::string& t) const {
    std::string s(crypto_sign_BYTES, 0); crypto_sign_detached((unsigned char*)s.data(), nullptr, (const unsigned char*)t.data(), t.size(), (const unsigned char*)sec.data()); return s;
}
bool signedBy(const std::string& pub, const std::string& t, const std::string& sig) {
    return pub.size() == crypto_sign_PUBLICKEYBYTES && sig.size() == crypto_sign_BYTES &&
        !crypto_sign_verify_detached((const unsigned char*)sig.data(), (const unsigned char*)t.data(), t.size(), (const unsigned char*)pub.data());
}
std::string printOf(const std::string& k) { return hashOf("Build Helper admin\n" + k).substr(0, 10); }
std::string codeText(const Code& c) { return crane::codeText("bh", c.secret + c.print + c.invitation); }
std::optional<Code> readCode(const std::string& typed) {
    auto raw = crane::codeBytes("bh", 20, typed); if (raw.empty()) raw = crane::codeBytes("bh", 30, typed);
    if (raw.empty()) return {};
    return Code{raw.substr(0, 10), raw.substr(10, 10), raw.substr(20)};
}

// ---- Wire ----
Wire::Wire(const std::string& invite, bool host) : heard(crane::Clock::now()), begun(heard) {
    (void)host; net = std::make_unique<crane::Tunnel>(config(), invite, v);
}
Wire::~Wire() { bulk.reset(); net.reset(); }
std::string Wire::invite() const { return v.phase == crane::View::Waiting && v.automatic ? v.code : ""; }
void Wire::send(json head, Bytes body, bool big) {
    head["n"] = body ? body->size() : 0;
    Out o; o.id = ++next; o.head = head.dump(); o.body = std::move(body);
    need(o.head.size() <= Slice, "A message is too long");
    waiting_ += o.head.size() + (o.body ? o.body->size() : 0);
    (big ? large : small).push_back(std::move(o));
}
void Wire::packet(const std::string& p) {
    need(p.size() >= 5, "Unexpected data");
    uint32_t id; std::memcpy(&id, p.data() + 1, 4); received += p.size();
    if (p[0] == 'H') {
        In i; i.head = json::parse(p.begin() + 5, p.end()); i.size = i.head.at("n").get<size_t>();
        need(i.size <= limit && held + i.size <= MaxHeld && in.size() < 4096, "The other computer sent too much at once");
        held += i.size; i.body.reserve(std::min<size_t>(i.size, 4 << 20));
        auto& at = in[id] = std::move(i);
        if (!at.size) { auto done = std::move(at); in.erase(id); if (got) got(std::move(done.head), {}); }
        return;
    }
    need(p[0] == 'D', "Unexpected data");
    auto it = in.find(id); need(it != in.end() && it->second.body.size() + p.size() - 5 <= it->second.size, "Unexpected data");
    it->second.body.append(p, 5, std::string::npos);
    if (it->second.body.size() == it->second.size) { auto done = std::move(it->second); in.erase(it); held -= done.size; if (got) got(std::move(done.head), std::move(done.body)); }
}
void Wire::process(const std::string& d) {
    if (d == "P") return;
    if (d[0] == 'S') return bulk.receiveNumbered(d, [this](const std::string& p) { packet(p); });
    need(d[0] == 'J', "Unexpected message");
    bulk.handle(json::parse(d.begin() + 1, d.end()));
}
bool Wire::tick() {
    net->tick();
    auto now = crane::Clock::now();
    if (v.phase == crane::View::Approval) net->approve();      // the door already checked the code; the key is checked next
    if (v.phase != crane::View::Online) { need(!up_, "The connection ended"); need(now - begun < 90s, "The other computer never arrived"); return false; }
    if (!up_) {
        up_ = true; heard = now;
        bulk.start(net->channel(), crane::shareIce(), net->host(), [this](json j) { crane::sendPacket(net->channel(), "J" + j.dump()); });
    }
    bool moved = false;
    for (int k = 0; k < 128; ++k) { auto d = crane::receive(net->channel(), 65536); if (d.empty()) break; moved = true; process(d); }
    if (bulk.tick([this](const std::string& p) { packet(p); }, [this](const std::string& p) { process(p); })) moved = true;
    if (bulk.agreed()) bulk.want();
    for (int k = 0; k < 256 && (!small.empty() || !large.empty()) && bulk.room(); ++k) {
        auto& q = small.empty() ? large : small; auto o = std::move(q.front()); q.pop_front(); moved = true;
        std::string p(5, 0); std::memcpy(p.data() + 1, &o.id, 4);
        if (!o.begun) { p[0] = 'H'; p += o.head; o.begun = true; waiting_ -= o.head.size(); }
        else { auto n = std::min(Slice, o.body->size() - o.at); p[0] = 'D'; p.append(*o.body, o.at, n); o.at += n; waiting_ -= n; }
        sent += p.size(); bulk.send(std::move(p));
        if (o.body && o.at < o.body->size()) q.push_back(std::move(o));
    }
    if (moved) heard = now;
    if (now - said > 5s) { said = now; crane::sendPacket(net->channel(), "P"); }
    need(now - heard < 45s, "The other computer stopped answering");
    return moved;
}

// ---- Door ----
Door::Door(const Code& c, const Key& admin) : seal(derive(c.secret, "Build Helper seal")), id(hex(derive(c.secret, "Build Helper door"))), key(admin) {}
Door::~Door() = default;
bool Door::tick() {
    auto now = crane::Clock::now(); bool moved = false;
    auto base = crane::meetingPoint();
    if (base.empty()) { trouble_ = "Crane's meeting point is turned off on this computer"; return false; }
    if (!line && now >= retry) { line = std::make_unique<crane::Doorway>(base, "/v1/door/" + id); since = now; }
    if (line) {
        open_ = line->open();
        if (open_) { trouble_.clear(); if (now - since > 60s) failures = 0; }
        while (auto data = line->next()) {
            moved = true; if (data->size() <= 16) continue;
            auto ask = unlock(seal, data->substr(16));
            if (!ask.is_object() || !ask.contains("n") || !ask["n"].is_string()) continue;   // not somebody with the code
            if (guests.size() >= 32) continue;                  // they knock again
            Guest g; g.knock = data->substr(0, 16); g.nonce = ask["n"]; g.since = now; g.wire = std::make_unique<Wire>("", true);
            guests.push_back(std::move(g));
        }
        if (line->closed()) {
            line.reset(); open_ = false; retry = now + std::chrono::milliseconds(std::min(60000, 1000 << std::min(failures, 6)) + randombytes_uniform(1000)); ++failures;
            if (failures > 1) trouble_ = "Can't reach the meeting point. Trying again";
        }
    }
    for (size_t i = 0; i < guests.size();) {
        auto& g = guests[i];
        try {
            if (g.wire->tick()) moved = true;
            if (g.invite.empty() && !(g.invite = g.wire->invite()).empty() && line)
                line->send(g.knock + lock(seal, {{"n", g.nonce}, {"invite", g.invite}, {"key", hex(key.pub)}, {"sig", hex(key.sign(inviteText(g.nonce, g.invite)))}}));
            ++i;
        } catch (const std::exception&) { guests.erase(guests.begin() + i); }
    }
    return moved;
}
std::unique_ptr<Wire> Door::next(std::string& invite) {
    for (size_t i = 0; i < guests.size(); ++i) if (guests[i].wire->up()) { auto w = std::move(guests[i].wire); invite = guests[i].invite; guests.erase(guests.begin() + i); return w; }
    return nullptr;
}
std::unique_ptr<Wire> visit(const Code& c, std::string& invite, std::string& adminKey, std::atomic<bool>& stop) {
    auto base = crane::meetingPoint(); need(!base.empty(), "Crane's meeting point is turned off on this computer");
    auto seal = derive(c.secret, "Build Helper seal"), nonce = hex(randomBytes(16));
    auto [status, sealed] = crane::knock(base, hex(derive(c.secret, "Build Helper door")), lock(seal, {{"v", 1}, {"n", nonce}}), &stop);
    if (status == 404) throw Away("The admin's computer is not online");
    if (status == 503 || status == 504) throw Away("The admin's computer isn't answering");
    need(status == 200, status ? "The meeting point answered " + std::to_string(status) : "Can't reach the meeting point. Check the internet connection");
    auto r = unlock(seal, sealed);
    need(r.is_object() && r.value("n", "") == nonce, "The answer was not made for this code. Check the code");
    invite = r.at("invite").get<std::string>(); adminKey = unhex(r.at("key").get<std::string>());
    need(printOf(adminKey) == c.print && signedBy(adminKey, inviteText(nonce, invite), unhex(r.at("sig").get<std::string>())), "Somebody other than the network's admin answered");
    auto w = std::make_unique<Wire>(invite, false); w->limit = 600u << 20;
    auto until = crane::Clock::now() + 60s;
    while (!w->up()) {
        need(!stop, "Stopped");
        if (!w->tick()) std::this_thread::sleep_for(5ms);
        need(crane::Clock::now() < until, "Could not connect directly. A strict firewall or router on one side may be in the way");
    }
    return w;
}
}
