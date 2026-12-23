#include "bulk.hpp"
#include "crane.hpp"
#include <cstring>

namespace crane {
using json = nlohmann::json;
namespace {
constexpr size_t MainBuffer = 256 * 1024, FastBuffer = 8 * 1024 * 1024, PerTick = 12 * 1024 * 1024;
constexpr size_t EarlyLimit = Bulk::WindowBytes * 2;
constexpr int Attempts = 3;                                    // per tunnel
}

void Bulk::start(int mainChannel, std::string ice, bool host, Say say) {
    reset();
    main_ = mainChannel; ice_ = std::move(ice); host_ = host; say_ = std::move(say);
    since_ = std::chrono::steady_clock::now();
    say_({{"op", "hello"}, {"id", 1}, {"v", Version}});
}
void Bulk::reset() {
    quic_.reset(); unacknowledged_.clear(); early_.clear();
    main_ = -1; attempt_ = 0;
    agreed_ = wanted_ = described_ = dropped_ = wasFast_ = false; cursor_ = 0;
    next_ = expected_ = acknowledged_ = 0; earlyBytes_ = 0;
}
// The host always makes the first move, so two people sending at once still share one connection.
void Bulk::want() {
    if (!allowed || !agreed_ || quic_ || wanted_) return;
    if (host_) return open();
    wanted_ = true;
    say_({{"op", "fast-want"}, {"id", 1}});
}
void Bulk::open() {
    if (quic_ || attempt_ >= Attempts) return;
    ++attempt_; described_ = false;
    try { quic_ = std::make_unique<Quic>(ice_, true); } catch (const std::exception&) { quic_.reset(); }   // the tunnel carries the files
}
void Bulk::lose() {
    quic_.reset(); wanted_ = false;
    if (!std::exchange(wasFast_, false)) return;
    cursor_ = 0;
    acknowledged_ = UINT64_MAX; dropped_ = true;
}

bool Bulk::roomNow() const { return agreed_ && (fast() ? quic_->unsent() < FastBuffer : rtcGetBufferedAmount(main_) < (int)MainBuffer); }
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
    unacknowledged_.push_back({next_++, std::make_shared<const std::string>(std::move(frame))});
    flush();
}
void Bulk::note(json j) { transmit(std::make_shared<const std::string>("J" + j.dump())); }

bool Bulk::handle(const json& m) {
    auto op = m.value("op", "");
    if (op == "hello") {
        require(m.at("v").get<int>() == Version, "The other person has a different version of Crane. Update both to the newest one.");
        agreed_ = true; return true;
    }
    if (op == "got") {
        auto n = m.at("n").get<uint64_t>();
        require(n <= next_, "Invalid acknowledgement");
        while (!unacknowledged_.empty() && unacknowledged_.front().number < n) { unacknowledged_.pop_front(); if (cursor_) --cursor_; }
        return true;
    }
    if (op == "fast-want") { require(host_, "Unexpected request"); if (allowed) open(); return true; }
    if (op != "fast") return false;
    require(!ticking_, "Unexpected connection details");       // these belong on the tunnel itself
    Quic::Description d{m.at("sdp").get<std::string>(), m.at("cert").get<std::string>()};
    int k = m.at("k").get<int>();
    try {
        if (host_) { if (quic_ && k == attempt_) quic_->setRemote(d); }
        else if (k > attempt_ && k <= Attempts && allowed) { if (quic_) lose(); attempt_ = k; described_ = false; quic_ = std::make_unique<Quic>(ice_, false, d); }
    } catch (const std::exception&) { quic_.reset(); }
    return true;
}

void Bulk::receiveNumbered(const std::string& frame, const Deliver& deliver) {
    require(frame.size() > 9, "Empty numbered packet");
    uint64_t n; std::memcpy(&n, frame.data() + 1, 8);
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
    flush();
    if (acknowledged_ == UINT64_MAX || expected_ - acknowledged_ >= 32 || (expected_ != acknowledged_ && !arrived)) {
        acknowledged_ = expected_;
        note({{"op", "got"}, {"id", 1}, {"n", expected_}});
    }
    return arrived;
}
}
