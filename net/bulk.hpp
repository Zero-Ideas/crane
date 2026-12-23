#pragma once
// How file data travels: over a QUIC connection beside the tunnel (quic.hpp) once that is up, and over the tunnel itself
// until then. When QUIC breaks, or the two routers don't allow it at first, the host tries again for as long as data moves,
// soon at first and then less and less often.
//
// Every packet carries a running number: 'S' number(8) packet. The receiver puts them in order, and the sender keeps each
// one until it is confirmed. When QUIC connects or drops in the middle of a transfer, whatever is unconfirmed goes again
// the new way: data stuck behind a slow tunnel must not hold up the fast connection.
#include "json.hpp"
#include "quic.hpp"
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>

namespace crane {
class Bulk {
public:
    static constexpr int Version = 2;                          // both sides must agree on this
    static constexpr size_t PacketBytes = 60000, WindowBytes = 48u << 20;
    static inline std::atomic<bool> allowed{true};             // the benchmark compares with the tunnel alone
    static inline std::atomic<int> dropForTest{0};             // closes a working connection mid-transfer
    using Say = std::function<void(nlohmann::json)>;           // a message to the other side's handle()
    using Deliver = std::function<void(const std::string&)>;   // one packet, in order

    void start(int mainChannel, std::string ice, bool host, Say say);   // once the tunnel is online
    void reset();
    bool agreed() const { return agreed_; }                    // the other side's Crane speaks this version
    std::chrono::steady_clock::time_point since() const { return since_; }
    void want();                                               // a big transfer is coming: connect now. Once is enough; harmless to repeat
    Quic::Stats stats() const { return quic_ ? quic_->stats() : Quic::Stats{}; }
    static inline std::function<void(const Quic::Stats&)> watchForTest;
    bool fast() const { return quic_ && quic_->ready(); }

    bool room() const;                                         // another packet can be taken now
    bool roomNow() const;                                      // ... and would leave at once
    void send(std::string packet);
    void note(nlohmann::json);                                 // a message whose place among the packets doesn't matter
    bool dropped() { return std::exchange(dropped_, false); }  // QUIC was lost, and the last notes with it: say them again
    bool handle(const nlohmann::json& message);                // true when it was meant for this class
    void receiveNumbered(const std::string& frame, const Deliver&);
    size_t tick(const Deliver& ordered, const Deliver& notes); // returns how many frames arrived

private:
    struct Sent { uint64_t number; Quic::Frame frame; };
    using Time = std::chrono::steady_clock::time_point;
    void open();
    void lose(bool tell = true);
    void keepFast();                                           // the host: connects, and again after a break
    void flush();                                              // sends what is queued, as far as there is room
    void transmit(const Quic::Frame&);
    int main_ = -1;
    std::string ice_;
    Say say_;
    bool host_ = false, agreed_ = false, wanted_ = false, described_ = false, ticking_ = false, dropped_ = false, wasFast_ = false;
    bool again_ = false;                                       // the other side's Crane can connect more than three times (0.1.9)
    int attempt_ = 0, failures_ = 0;
    Time broke_{};                                             // when a working connection was lost
    Time opened_{}, fastSince_{}, retry_{}, moved_{};          // moved_: file data last went either way
    std::chrono::steady_clock::time_point since_{};
    std::unique_ptr<Quic> quic_;
    uint64_t next_ = 0, expected_ = 0, acknowledged_ = 0;
    std::deque<Sent> unacknowledged_;
    size_t cursor_ = 0;                                        // the first one not sent the current way
    std::map<uint64_t, std::string> early_;
    size_t earlyBytes_ = 0;
};
}
