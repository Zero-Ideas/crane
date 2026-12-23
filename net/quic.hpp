#pragma once
// A QUIC connection between the two ends of a tunnel, for moving files fast. It crosses routers the way the tunnel does
// (ICE, through libjuice) and paces itself with BBR, which measures the line instead of slowing down for every lost packet.
//
// Both sides describe themselves in local(): addresses, and the fingerprint of a certificate made for this one connection.
// The tunnel's authenticated channel carries that to the other side, so nobody else can be at the other end.
//
// The connection runs on its own thread. Frames arrive whole and in the order they were sent.
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace crane {
// Rewrites the other side's addresses. Only the speed benchmark sets it, to put a simulated line in between.
extern std::string (*routeForTest)(std::string sdp);

class Quic {
public:
    using Frame = std::shared_ptr<const std::string>;
    struct Stats { double rttMs = 0, minRttMs = 0; uint64_t window = 0, inFlight = 0, packets = 0, lost = 0; };
    struct Description { std::string sdp, certificate; };
    static constexpr size_t MaxFrame = 70000;
    static inline std::atomic<bool> bbr{true};                 // the benchmark compares with CUBIC

    Quic(const std::string& ice, bool client);
    // The answering side is given the first side's description from the start.
    Quic(const std::string& ice, bool client, const Description& remote);
    ~Quic();
    Quic(const Quic&) = delete;
    Quic& operator=(const Quic&) = delete;

    bool described() const;                                    // local() is complete
    Description local() const;
    void setRemote(const Description&);

    bool ready() const;                                        // frames can be sent
    bool dead() const;                                         // it failed or closed, for good
    std::string why() const;
    Stats stats() const;
    void send(Frame);
    size_t unsent() const;                                     // bytes accepted by send() that haven't left yet
    std::vector<std::string> take(size_t bytes);               // arrived frames, about this much at most
    void fail(const std::string& why);

private:
    struct Impl;
    std::unique_ptr<Impl> p;
};
}
