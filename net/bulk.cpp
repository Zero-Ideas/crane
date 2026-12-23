#include "bulk.hpp"
#include "crane.hpp"
#include <cstring>

namespace crane {
using json = nlohmann::json;
namespace {
constexpr size_t MainBuffer = 256 * 1024, FastBuffer = 8 * 1024 * 1024, PerTick = 12 * 1024 * 1024;
constexpr size_t EarlyLimit = Bulk::WindowBytes * 2;
constexpr int OldAttempts = 3;                                 // all that Crane up to 0.1.8 accepts per tunnel
constexpr auto Patience = std::chrono::seconds(40), Settled = std::chrono::seconds(60), Active = std::chrono::seconds(15), Pause = std::chrono::seconds(3);
}

void Bulk::start(int mainChannel, std::string ice, bool host, Say say) {
    reset();
    main_ = mainChannel; ice_ = std::move(ice); host_ = host; say_ = std::move(say);
    since_ = std::chrono::steady_clock::now();
    say_({{"op", "hello"}, {"id", 1}, {"v", Version}, {"again", true}});
}
void Bulk::reset() {
    quic_.reset(); unacknowledged_.clear(); early_.clear();
    main_ = -1; attempt_ = failures_ = 0; opened_ = fastSince_ = retry_ = moved_ = broke_ = {};
    agreed_ = again_ = wanted_ = described_ = dropped_ = wasFast_ = false; cursor_ = 0;
    next_ = expected_ = acknowledged_ = 0; earlyBytes_ = 0;
}
// The host always makes the first move, so two people sending at once still share one connection.
void Bulk::want() {
    if (!allowed || !agreed_ || wanted_) return;
    wanted_ = true; moved_ = std::chrono::steady_clock::now();
    if (host_) keepFast(); else say_({{"op", "fast-want"}, {"id", 1}});
}
void Bulk::keepFast() {
    auto now = std::chrono::steady_clock::now();
    if (quic_) {
        if (fast()) { if (fastSince_ == Time{}) fastSince_ = now; }
        else if (now - opened_ > Patience) lose();             // the other side never got there
        return;
    }
    if (host_ && wanted_ && allowed && now >= retry_ && now - moved_ < Active) open();
}
void Bulk::open() {
    if (quic_ || (!again_ && attempt_ >= OldAttempts)) return;
    ++attempt_; described_ = false; opened_ = std::chrono::steady_clock::now(); fastSince_ = {};
    try { quic_ = std::make_unique<Quic>(ice_, true); } catch (const std::exception&) { lose(false); }   // the tunnel carries the files
}
void Bulk::lose(bool tell) {
    auto now = std::chrono::steady_clock::now();
    if (fastSince_ != Time{} && now - fastSince_ > Settled) failures_ = 0;   // it worked for a good while
    retry_ = now + std::chrono::seconds(failures_ ? std::min(120, 2 << std::min(2 * failures_ - 2, 6)) : 0);   // 0, 2, 8, 32, 120 s
    ++failures_; fastSince_ = {};
    if (wasFast_ && again_) broke_ = now;
    quic_.reset();
    if (tell && again_) say_({{"op", "fast-lost"}, {"id", 1}, {"k", attempt_}});   // or they would wait for a timeout
    if (!std::exchange(wasFast_, false)) return;
    cursor_ = 0;
    acknowledged_ = UINT64_MAX; dropped_ = true;
}

bool Bulk::roomNow() const {
    if (!agreed_) return false;
    if (fast()) return quic_->unsent() < FastBuffer;
    // Right after a break the tunnel is kept free for connecting again. Full of data, it would hold that up for seconds.
    return std::chrono::steady_clock::now() - broke_ > Pause && rtcGetBufferedAmount(main_) < (int)MainBuffer;
}
bool Bulk::room() const { return cursor_ == unacknowledged_.size() && roomNow(); }
void Bulk::flush() {
    if (fast() != wasFast_) { wasFast_ = !wasFast_; cursor_ = 0; }   // the receiver skips what it already has
    while (cursor_ < unacknowledged_.size() && roomNow()) transmit(unacknowledged_[cursor_++].frame);
}
void Bulk::transmit(const Quic::Frame& f) { if (fast()) quic_->send(f); else sendPacket(main_, *f); }
void Bulk::send(std::string packet) {
    std::string frame(9, 0);
    frame[0] = 'S';
    std::memcpy(frame.data() + 1, &next_, 8);
    frame += packet;
    moved_ = std::chrono::steady_clock::now();
    unacknowledged_.push_back({next_++, std::make_shared<const std::string>(std::move(frame))});
    flush();
}
void Bulk::note(json j) { transmit(std::make_shared<const std::string>("J" + j.dump())); }

bool Bulk::handle(const json& m) {
    auto op = m.value("op", "");
    if (op == "hello") {
        require(m.at("v").get<int>() == Version, "The other person has a different version of Crane. Update both to the newest one.");
        again_ = m.value("again", false);
        agreed_ = true; return true;
    }
    if (op == "got") {
        auto n = m.at("n").get<uint64_t>();
        require(n <= next_, "Invalid acknowledgement");
        while (!unacknowledged_.empty() && unacknowledged_.front().number < n) { unacknowledged_.pop_front(); if (cursor_) --cursor_; }
        return true;
    }
    if (op == "fast-want") { require(host_, "Unexpected request"); want(); return true; }
    if (op == "fast-lost") { if (quic_ && m.at("k").get<int>() == attempt_) lose(false); return true; }
    if (op != "fast") return false;
    require(!ticking_, "Unexpected connection details");       // these belong on the tunnel itself
    Quic::Description d{m.at("sdp").get<std::string>(), m.at("cert").get<std::string>()};
    int k = m.at("k").get<int>();
    try {
        if (host_) { if (quic_ && k == attempt_) quic_->setRemote(d); }
        else if (k > attempt_ && allowed) { if (quic_) lose(false); attempt_ = k; described_ = false; opened_ = std::chrono::steady_clock::now(); quic_ = std::make_unique<Quic>(ice_, false, d); }
    } catch (const std::exception&) { quic_.reset(); }
    return true;
}

void Bulk::receiveNumbered(const std::string& frame, const Deliver& deliver) {
    require(frame.size() > 9, "Empty numbered packet");
    uint64_t n; std::memcpy(&n, frame.data() + 1, 8);
    moved_ = std::chrono::steady_clock::now();
    if (n < expected_ || early_.contains(n)) return;           // sent twice because the connection dropped
    if (n != expected_) {
        earlyBytes_ += frame.size();
        require(earlyBytes_ <= EarlyLimit, "Too much data out of order");
        early_.emplace(n, frame.substr(9));
        return;
    }
    ++expected_;
    deliver(frame.substr(9));
    for (auto it = early_.begin(); it != early_.end() && it->first == expected_; it = early_.erase(it)) {
        ++expected_;
        earlyBytes_ -= it->second.size() + 9;
        deliver(it->second);
    }
}

size_t Bulk::tick(const Deliver& ordered, const Deliver& notes) {
    if (main_ < 0) return 0;
    size_t arrived = 0;
    struct Ticking { bool& on; explicit Ticking(bool& b) : on(b) { on = true; } ~Ticking() { on = false; } } ticking(ticking_);
    if (quic_) {
        if (!described_ && quic_->described()) {
            described_ = true;
            auto d = quic_->local();
            say_({{"op", "fast"}, {"id", 1}, {"k", attempt_}, {"sdp", d.sdp}, {"cert", d.certificate}});
        }
        if (quic_->ready() && dropForTest > 0) { --dropForTest; quic_->fail("Dropped for a test"); }
        if (watchForTest && host_) watchForTest(quic_->stats());
        bool over = quic_->dead();                             // asked first: what arrived before the end still counts
        for (auto& f : quic_->take(over ? SIZE_MAX : PerTick)) {
            ++arrived;
            if (f[0] == 'S') receiveNumbered(f, ordered);
            else { require(f[0] == 'J', "Unexpected data on the fast connection"); notes(f); }
        }
        if (over) lose();
    }
    keepFast();
    flush();
    if (acknowledged_ == UINT64_MAX || expected_ - acknowledged_ >= 32 || (expected_ != acknowledged_ && !arrived)) {
        acknowledged_ = expected_;
        note({{"op", "got"}, {"id", 1}, {"n", expected_}});
    }
    return arrived;
}
}
