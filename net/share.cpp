#include "share.hpp"
#include "crane.hpp"
#include "bulk.hpp"
#include "mailbox.hpp"
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <list>
#include <map>
#include <mutex>
#include <thread>

namespace crane {
using json = nlohmann::json;
namespace {
constexpr size_t Secret = 10, Print = 10, Slice = Bulk::PacketBytes - 5, MaxGuests = 16, MaxRequests = 4096;
constexpr uint64_t DiskRead = 1 << 20, Fast = 1 << 20;
const char* const Digits = "0123456789abcdefghjkmnpqrstvwxyz";       // no i, l, o or u
std::atomic<bool> used{false};
std::mutex refusedLock;
struct Sharers { std::string last; std::vector<std::string> refused; };
std::map<std::string, Sharers> sharers;                              // by code: the computers that answered for it

std::string hexOf(const unsigned char* d, size_t n) { std::string s(n * 2 + 1, 0); sodium_bin2hex(s.data(), s.size(), d, n); s.pop_back(); return s; }
std::string bytesOf(const std::string& code) { return codeBytes("pkg", Secret + Print, code); }
struct Keys {
    std::string door;
    unsigned char seal[32];
    explicit Keys(const std::string& code) {
        auto raw = bytesOf(code);
        unsigned char base[32], id[32];
        auto derive = [&](unsigned char* out, const char* purpose) { crypto_generichash(out, 32, (const unsigned char*)purpose, strlen(purpose), base, 32); };
        crypto_generichash(base, 32, (const unsigned char*)raw.data(), Secret, nullptr, 0);
        derive(id, "Crane package code door"); derive(seal, "Crane package code seal");
        door = hexOf(id, 32);
        sodium_memzero(base, 32); sodium_memzero(raw.data(), raw.size());
    }
    ~Keys() { sodium_memzero(seal, 32); }
    std::string lock(const json& message) const {
        auto plain = message.dump();
        std::string out(crypto_secretbox_NONCEBYTES + crypto_secretbox_MACBYTES + plain.size(), 0);
        auto* b = (unsigned char*)out.data(); randombytes_buf(b, crypto_secretbox_NONCEBYTES);
        crypto_secretbox_easy(b + crypto_secretbox_NONCEBYTES, (const unsigned char*)plain.data(), plain.size(), b, seal);
        return out;
    }
    json open(const std::string& sealed) const {                     // discarded when it wasn't made with this code
        constexpr size_t head = crypto_secretbox_NONCEBYTES + crypto_secretbox_MACBYTES;
        if (sealed.size() <= head) return json(json::value_t::discarded);
        std::string plain(sealed.size() - head, 0);
        auto* b = (const unsigned char*)sealed.data();
        if (crypto_secretbox_open_easy((unsigned char*)plain.data(), b + crypto_secretbox_NONCEBYTES, sealed.size() - crypto_secretbox_NONCEBYTES, b, seal) != 0)
            return json(json::value_t::discarded);
        return json::parse(plain, nullptr, false);
    }
};

// A tunnel with Bulk on top, as both sides use it. The derived class gets the messages.
struct Link {
    View v;
    std::unique_ptr<Tunnel> net;
    Bulk bulk;
    bool up = false;
    Clock::time_point heard = Clock::now(), said{};
    virtual ~Link() { bulk.reset(); net.reset(); }
    virtual void message(const json&) = 0;
    virtual void packet(const std::string&) = 0;
    void say(const json& j) { sendPacket(net->channel(), "J" + j.dump()); }
    void process(const std::string& d) {
        if (d == "P") return;
        if (d[0] == 'S') return bulk.receiveNumbered(d, [this](const std::string& p) { packet(p); });
        require(d[0] == 'J', "Unexpected message");
        auto j = json::parse(d.begin() + 1, d.end());
        if (!bulk.handle(j)) message(j);
    }
    bool tick() {                                                    // true when something arrived
        net->tick();
        if (v.phase != View::Online) return false;
        if (!up) {
            up = true; heard = Clock::now();
            bulk.start(net->channel(), shareIce(), net->host(), [this](json j) { say(j); });
        }
        bool moved = false;
        for (int k = 0; k < 128; ++k) {
            auto d = receive(net->channel(), 65536);
            if (d.empty()) break;
            moved = true; process(d);
        }
        if (bulk.tick([this](const std::string& p) { packet(p); }, [this](const std::string& p) { process(p); })) moved = true;
        if (moved) heard = Clock::now();
        if (Clock::now() - said > 5s) { said = Clock::now(); sendPacket(net->channel(), "P"); }
        return moved;
    }
};
std::string numbered(char kind, uint32_t id, const char* data, size_t n) {
    std::string out(5 + n, kind);
    std::memcpy(out.data() + 1, &id, 4);
    if (n) std::memcpy(out.data() + 5, data, n);
    return out;
}
Config config() { Config c; c.name = "Package"; c.ice = shareIce(); return c; }
}

std::string shareIce() { auto* v = std::getenv("CRANE_LOOPBACK_ONLY"); return v && std::string(v) == "1" ? "" : DefaultIce; }
void shareCleanup() { if (used.exchange(false)) rtcCleanup(); }

std::string codeText(const std::string& prefix, const std::string& bytes) {
    std::string out = prefix; unsigned bits = 0, have = 0; int count = 0;
    auto put = [&](unsigned v) { if (count++ % 8 == 0) out += '-'; out += Digits[v & 31]; };
    for (unsigned char b : bytes) { bits = bits << 8 | b; have += 8; while (have >= 5) { have -= 5; put(bits >> have); } }
    if (have) put(bits << (5 - have));
    return out;
}
std::string codeBytes(const std::string& prefix, size_t bytes, const std::string& typed) {
    std::string s;
    for (char c : typed) { c = (char)tolower((unsigned char)c); if (c != '-' && !isspace((unsigned char)c)) s += c; }
    if (!s.starts_with(prefix) || s.size() != prefix.size() + (bytes * 8 + 4) / 5) return {};
    std::string out; unsigned bits = 0, have = 0;
    for (size_t i = prefix.size(); i < s.size(); ++i) {
        char c = s[i] == 'o' ? '0' : s[i] == 'i' || s[i] == 'l' ? '1' : s[i];
        auto* at = c ? std::strchr(Digits, c) : nullptr;
        if (!at) return {};
        bits = bits << 5 | unsigned(at - Digits); have += 5;
        if (have >= 8) { have -= 8; out += char(bits >> have & 255); }
    }
    return out;
}
static std::string printOf(const std::string& root, const std::string& name) {
    if (name.empty()) return root;
    auto text = "Crane package\n" + root + "\n" + name;
    unsigned char h[32]; crypto_generichash(h, sizeof h, (const unsigned char*)text.data(), text.size(), nullptr, 0);
    return hexOf(h, sizeof h);
}
std::string newPackageCode(const std::string& fingerprint, const std::string& name) {
    auto root = printOf(fingerprint, name);
    unsigned char raw[Secret + Print]; size_t n = 0;
    require(root.size() == 64 && sodium_hex2bin(raw + Secret, Print, root.data(), Print * 2, nullptr, &n, nullptr) == 0 && n == Print, "Invalid publisher key");
    randombytes_buf(raw, Secret);
    return codeText("pkg", std::string((char*)raw, sizeof raw));
}
std::string cleanPackageCode(const std::string& typed) {
    auto raw = codeBytes("pkg", Secret + Print, typed);
    return raw.empty() ? raw : codeText("pkg", raw);
}
bool codeMatches(const std::string& code, const std::string& root, const std::string& name) {
    auto raw = bytesOf(code);
    if (raw.size() != Secret + Print || root.size() != 64) return false;
    auto print = hexOf((const unsigned char*)raw.data() + Secret, Print);
    return print == printOf(root, name).substr(0, Print * 2) || print == root.substr(0, Print * 2);
}

// ---- the sharing side ----
struct ShareHost::Impl {
    struct Guest final : Link {
        std::shared_ptr<const Item> item;
        std::string knock, nonce;                                    // answered once the invite exists
        Clock::time_point since = Clock::now();
        struct Request { uint32_t id; std::string path; uint64_t at, left; };
        std::deque<Request> asked;
        std::string ready; size_t readyAt = 0;                       // read from disk, not sent yet
        void message(const json& j) override {
            if (j.value("op", "") != "read") return;
            require(asked.size() < MaxRequests, "Too many requests");
            asked.push_back({j.at("id").get<uint32_t>(), j.at("path").get<std::string>(), j.at("at").get<uint64_t>(), j.at("n").get<uint64_t>()});
            if (j.value("fast", false)) bulk.want();
        }
        void packet(const std::string&) override { throw std::runtime_error("Unexpected data"); }
        bool serve() {
            bool moved = false;
            for (int k = 0; k < 256 && !asked.empty() && bulk.room(); ++k) {
                moved = true;
                auto& r = asked.front();
                if (readyAt == ready.size()) {
                    auto n = std::min(r.left, DiskRead);
                    auto data = n ? item->read(r.path, r.at, n) : std::optional<std::string>("");
                    if (!data || data->empty()) {
                        bulk.send(numbered(data ? 'E' : 'N', r.id, nullptr, 0));
                        asked.pop_front(); continue;
                    }
                    ready = std::move(*data); readyAt = 0; r.at += ready.size(); r.left -= std::min<uint64_t>(r.left, ready.size());
                }
                auto n = std::min(Slice, ready.size() - readyAt);
                bulk.send(numbered('D', r.id, ready.data() + readyAt, n)); readyAt += n;
            }
            return moved;
        }
    };
    struct Door {
        std::shared_ptr<const Item> item;
        std::unique_ptr<Keys> keys;
        std::unique_ptr<Doorway> line; bool open = false;
        std::string me;                                              // tells the computers at one door apart. Means nothing else
        Clock::time_point since{}, retry{};
        int failures = 0;
        std::list<std::unique_ptr<Guest>> guests;
    };
    mutable std::mutex m;
    std::vector<Item> wanted; bool changed = false;
    std::map<std::string, Status> states;
    std::atomic<bool> stop{false};
    std::map<std::string, std::unique_ptr<Door>> doors;              // the thread's own
    std::thread thread;

    void answer(Door& d, const std::string& knock, json reply) { if (d.line) d.line->send(knock + d.keys->lock(reply)); }
    void knocked(Door& d, const std::string& data) {
        if (data.size() <= 16) return;
        auto ask = d.keys->open(data.substr(16));
        if (!ask.is_object() || !ask.contains("n") || !ask["n"].is_string()) return;   // not somebody with the code
        auto knock = data.substr(0, 16), nonce = ask["n"].get<std::string>();
        size_t all = 0; for (auto& [c, o] : doors) all += o->guests.size();
        if (all >= MaxGuests) return answer(d, knock, {{"n", nonce}, {"error", "Too many people are downloading from there right now. Try again in a few minutes."}});
        auto g = std::make_unique<Guest>();
        g->item = d.item; g->knock = knock; g->nonce = nonce;
        g->net = std::make_unique<Tunnel>(config(), "", g->v);
        d.guests.push_back(std::move(g));
    }
    bool tend(Door& d, Guest& g) {
        bool moved = g.tick();
        if (!g.knock.empty() && g.v.phase == View::Waiting) {
            if (g.v.automatic) answer(d, std::exchange(g.knock, {}), {{"n", g.nonce}, {"invite", g.v.code}, {"details", g.item->details}});
            else throw std::runtime_error("No invite");
        }
        if (g.v.phase == View::Approval) g.net->approve();           // having the code is the permission
        if (!g.up) require(Clock::now() - g.since < 90s, "Never arrived");
        else {
            if (g.serve()) moved = true;
            require(Clock::now() - g.heard < 10min, "Idle");
        }
        return moved;
    }
    void sync() {
        std::vector<Item> now;
        { std::lock_guard l(m); if (!changed) return; changed = false; now = wanted; }
        std::map<std::string, std::unique_ptr<Door>> next;
        for (auto& i : now) {
            auto code = i.code;
            if (next.contains(code)) continue;
            auto it = doors.find(code);
            auto d = it != doors.end() ? std::move(it->second) : std::make_unique<Door>();
            if (!d->keys) {
                d->keys = std::make_unique<Keys>(code);
                unsigned char r[8]; randombytes_buf(r, sizeof r); d->me = hexOf(r, sizeof r);
            }
            if (d->item && d->item->revision != i.revision) if (d->line) d->line->send("at:" + std::to_string(i.revision));   // the door asks the newest copy first
            d->item = std::make_shared<const Item>(std::move(i));
            next[code] = std::move(d);
        }
        std::swap(doors, next);                                      // the ones left behind hang up here
    }
    void run() {
        auto base = meetingPoint();
        FastTimer timer;
        while (!stop) {
            sync();
            bool moved = false, busy = false;
            std::map<std::string, Status> seen;
            for (auto& [code, d] : doors) {
                auto now = Clock::now();
                std::string trouble;
                auto fail = [&] { d->line.reset(); d->open = false; d->retry = now + std::chrono::milliseconds(std::min(60000, 1000 << std::min(d->failures, 6)) + randombytes_uniform(1000)); ++d->failures; };
                if (base.empty()) trouble = "Package codes need Crane's meeting point, which is turned off on this computer.";
                else if (!d->line && now >= d->retry) {
                    d->line = std::make_unique<Doorway>(base, "/v1/door/" + d->keys->door + "?me=" + d->me + "&at=" + std::to_string(d->item->revision)); d->since = now;
                }
                if (d->line) {
                    d->open = d->line->open();
                    if (d->open && now - d->since > 60s) d->failures = 0;
                    try { while (auto data = d->line->next()) { moved = true; knocked(*d, *data); } }
                    catch (const std::exception&) {}                 // that visitor can knock again
                    if (d->line->closed()) fail();
                }
                for (auto it = d->guests.begin(); it != d->guests.end();) {
                    busy = true;
                    try { if (tend(*d, **it)) moved = true; ++it; }
                    catch (const std::exception&) { it = d->guests.erase(it); }   // they left, or it broke off: they reconnect by themselves
                }
                if (trouble.empty() && !d->open && d->failures) trouble = "Can't reach the meeting point. Trying again...";
                seen[code] = {d->open, (int)d->guests.size(), trouble};
            }
            { std::lock_guard l(m); states = std::move(seen); }
            timer.set(busy);
            if (!moved) std::this_thread::sleep_for(busy ? 1ms : 50ms);
        }
        doors.clear();
    }
};
ShareHost::ShareHost() : p(std::make_unique<Impl>()) { used = true; p->thread = std::thread([i = p.get()] { i->run(); }); }
ShareHost::~ShareHost() { p->stop = true; p->thread.join(); }
void ShareHost::set(std::vector<Item> items) {
    for (auto& i : items) require(cleanPackageCode(i.code) == i.code, "Invalid package code");
    std::lock_guard l(p->m); p->wanted = std::move(items); p->changed = true;
}
ShareHost::Status ShareHost::status(const std::string& code) const {
    std::lock_guard l(p->m); auto it = p->states.find(code); return it == p->states.end() ? Status{} : it->second;
}

// ---- the reading side ----
struct ShareGuest::Impl {
    struct Pending { size_t range; std::string held; };
    struct Reading final : Link {
        std::map<uint32_t, Pending> pending;
        std::function<void(uint32_t, char, const char*, size_t)> arrived;
        void message(const json&) override {}                        // nothing yet. A newer Crane may say more
        void packet(const std::string& p) override {
            require(p.size() >= 5 && (p[0] == 'D' || p[0] == 'E' || p[0] == 'N'), "Unexpected data");
            uint32_t id; std::memcpy(&id, p.data() + 1, 4);
            if (arrived) arrived(id, p[0], p.data() + 5, p.size() - 5);
        }
    };
    std::string code; Keys keys; json about;
    std::unique_ptr<Reading> link;
    uint32_t nextId = 0;
    FastTimer timer;
    std::atomic<bool> never{false}, *cancel = &never;
    explicit Impl(std::string c) : code(std::move(c)), keys(code) {}
    void check() { require(!*cancel, "Stopped"); }

    std::string host;                                                // who answered
    std::vector<std::string> failed;                                 // couldn't be reached just now. Asked again when nobody else is there

    void connect() {
        std::string why;
        for (int tries = 0;; ++tries) {
            bool nobody = false;
            try { return reach(tries ? 60s : 30s, nobody); }
            catch (const std::exception& e) {
                bool known = !host.empty();
                link.reset();
                if (*cancel) throw;
                if (nobody) {
                    if (!failed.empty() && tries < 4) { failed.clear(); continue; }
                    if (!why.empty()) throw std::runtime_error(why);
                    throw;
                }
                why = e.what();
                if (!known || tries >= 4) throw;                     // the meeting point itself, or enough tried
                failed.push_back(host);
            }
        }
    }
    void reach(std::chrono::seconds patience, bool& nobody) {
        link.reset(); used = true; host.clear();
        auto base = meetingPoint();
        require(!base.empty(), "Package codes need Crane's meeting point, which is turned off on this computer.");
        auto except = failed; bool others = false;
        { std::lock_guard l(refusedLock); for (auto& r : sharers[code].refused) { except.push_back(r); others = true; } }
        unsigned char r[16]; randombytes_buf(r, sizeof r); auto nonce = hexOf(r, sizeof r);
        auto [status, sealed] = knock(base, keys.door, keys.lock({{"v", 1}, {"n", nonce}}), cancel, except, &host);
        check();
        nobody = status == 404;
        { std::lock_guard l(refusedLock); sharers[code].last = host; }
        if (nobody && others) throw NobodyElse("Nobody else is sharing this package right now.");
        require(status != 404, "Nobody is sharing this package right now. Its publisher, or somebody else who shares their copy, needs to have Crane open. If they do, check the code.");
        require(status == 200, status == 504 || status == 503 ? "The computer that shares this package isn't answering. Try again in a moment." : "Could not reach the meeting point. Check your internet connection.");
        auto reply = keys.open(sealed);
        require(reply.is_object() && reply.value("n", "") == nonce, "The answer was not made for this code. Check the code.");
        if (reply.contains("error")) throw std::runtime_error(reply["error"].get<std::string>());
        about = reply.value("details", json::object());
        link = std::make_unique<Reading>();
        link->net = std::make_unique<Tunnel>(config(), reply.at("invite").get<std::string>(), link->v);
        auto until = Clock::now() + patience;
        while (!link->up || !link->bulk.agreed()) {
            check();
            if (!link->tick()) std::this_thread::sleep_for(5ms);
            require(Clock::now() < until, "Could not connect to the computer that shares this package. A strict firewall or router may be in the way.");
        }
    }
    bool read(const std::string& path, const std::vector<Range>& ranges, uint64_t piece, const Got& got) {
        piece = std::max<uint64_t>(piece, 1);
        std::vector<uint64_t> done(ranges.size(), 0); std::vector<bool> over(ranges.size(), false);
        uint64_t total = 0; for (auto& r : ranges) total += r.length;
        struct Awake { FastTimer& t; explicit Awake(FastTimer& x) : t(x) { t.set(true); } ~Awake() { t.set(false); } } awake(timer);
        for (int failures = 0;;) {
            bool missing = false, stopping = false, progress = false;
            try {
                if (!link) connect();
                size_t left = 0;
                link->pending.clear();
                link->arrived = [&](uint32_t id, char kind, const char* data, size_t n) {
                    auto it = link->pending.find(id);
                    if (it == link->pending.end()) return;
                    auto i = it->second.range; auto& held = it->second.held;
                    auto hand = [&](std::string bytes) {
                        auto at = done[i]; done[i] += bytes.size(); progress = true;
                        stopping = true; got(i, at, std::move(bytes)); stopping = false;
                    };
                    if (kind == 'N') { missing = true; left = 0; return; }
                    if (kind == 'D') {
                        require(done[i] + held.size() + n <= ranges[i].length, "More data than asked for");
                        held.append(data, n);
                        while (held.size() >= piece) { auto rest = held.substr(size_t(piece)); held.resize(size_t(piece)); hand(std::exchange(held, std::move(rest))); }
                        return;
                    }
                    if (!held.empty()) hand(std::exchange(held, {}));
                    over[i] = true; link->pending.erase(it); --left;
                };
                size_t next = 0;
                for (size_t i = 0; i < ranges.size(); ++i) if (!over[i]) ++left;
                auto heard = Clock::now();
                while (left) {
                    check();
                    // A bounded number at a time, so a long list never piles up at the other end.
                    for (; next < ranges.size() && link->pending.size() < 512; ++next) {
                        if (over[next]) continue;
                        link->pending[++nextId] = {next, {}};
                        link->say({{"op", "read"}, {"id", nextId}, {"path", ranges[next].path.empty() ? path : ranges[next].path}, {"at", ranges[next].offset + done[next]}, {"n", ranges[next].length - done[next]}, {"fast", total >= Fast}});
                    }
                    if (link->tick()) heard = Clock::now(); else std::this_thread::sleep_for(1ms);
                    require(Clock::now() - heard < 45s, "The other computer stopped answering");
                }
                link->arrived = nullptr;
                return !missing;
            } catch (const std::exception&) {
                bool had = bool(link);
                link.reset();
                if (had && !host.empty()) failed.push_back(host);               // another one can carry on from here
                if (stopping || *cancel) throw;                                 // the caller's own reason, not the connection's
                failures = progress ? 1 : failures + 1;
                if (failures >= 4 || (!had && failures >= 2)) throw;
                std::this_thread::sleep_for(500ms * failures);
            }
        }
    }
};
ShareGuest::ShareGuest(std::string typed, std::atomic<bool>* cancel) {
    auto code = cleanPackageCode(typed);
    require(!code.empty(), "Check the package code. It starts with pkg- and has 32 more characters.");
    p = std::make_unique<Impl>(code); if (cancel) p->cancel = cancel; p->connect();
}
ShareGuest::~ShareGuest() = default;
bool ShareGuest::refuse(const std::string& code) {
    std::lock_guard l(refusedLock);
    auto it = sharers.find(code);
    if (it == sharers.end() || it->second.last.empty() || it->second.refused.size() >= 8) return false;
    it->second.refused.push_back(std::exchange(it->second.last, {}));
    return true;
}
void ShareGuest::forgive(const std::string& code) { std::lock_guard l(refusedLock); sharers.erase(code); }
json ShareGuest::details() const { return p->about; }
bool ShareGuest::read(const std::string& path, const std::vector<Range>& ranges, uint64_t piece, const Got& got) { return p->read(path, ranges, piece, got); }
}
