#pragma once
#include <rtc/rtc.h>
#include <sodium.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace crane {
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Paths = std::vector<fs::path>;
inline void require(bool ok, const char* msg) { if(!ok) throw std::runtime_error(msg); }
inline std::string utf8(const fs::path& p) { auto u=p.u8string(); return {(const char*)u.data(),u.size()}; }
inline fs::path path(const std::string& s) { return fs::path(std::u8string((const char8_t*)s.data(),s.size())); }

// The ICE server used when nothing else is configured. It only tells Crane its own public address;
// no file data passes through it. Clear the Settings box or pass --no-ice to disable.
inline constexpr char DefaultIce[] = "stun:stun.cloudflare.com:3478";
struct Config { std::string name="Guest", broker, ice, address; };
struct View {
    enum Phase { Idle, Starting, Waiting, Joining, Approval, Connecting, Online } phase=Idle;
    std::string code, endpoint, peer, route, error, notice;
    std::string reply;   // a joiner's reply code for the host, when no local path delivered it
    bool automatic=false;   // the code is short and the reply travels by itself through the meeting point
    std::string via;     // how the invitation travels: "direct" (codes only) or "broker"
    bool fast=false;    // files travel over QUIC right now (net/bulk.hpp)
    std::string publicAddress;   // the address the STUN server reported for this side, if any
    std::string resumeSession;
    std::string sentReceipt, receivedReceipt;
    struct Job {
        std::string title;
        size_t entries=0, current=0;
        uint64_t total=0, done=0, confirmed=0;
        bool reports=false, verifying=false;
        double speed=0;
        bool pending=false, resume=false, checking=false;
        uint64_t reused=0;
        std::string ref;   // opaque one-way id of the resume record. Never the ticket itself
        struct Item { std::string path; uint64_t bytes; bool folder; };
        std::shared_ptr<std::vector<Item>> items;
        explicit operator bool() const { return entries!=0; }
    } in,out;
    fs::path received;
};
class Listener {
    int id=-1;
public:
    Listener(uint16_t port, const char* bind);
    ~Listener();
    int port() const;
    int accept();
};
std::string localIP();
std::string receive(int socket, size_t limit);
void sendPacket(int socket,const std::string& bytes);
class Tunnel {
    struct Impl;
    std::unique_ptr<Impl> p;
public:
    Tunnel(Config cfg, std::string invite, View& v);
    ~Tunnel();
    void approve();
    void answer(const std::string& reply);   // host: the joiner's reply code, pasted from another app
    void tick();
    int channel() const;
    bool host() const;
};
bool safePath(const std::string& p);
void markInternet(const fs::path& file);   // so the system warns before running something that was received
class Peer {
    struct Impl;
public:
    View view;
private:
    std::unique_ptr<Impl> p;
public:
    explicit Peer(fs::path home);
    ~Peer();
    void start(Config cfg, std::string invite={});
    void close();
    void approve();
    void answer(const std::string& reply);
    void offer(Paths sources);
    void accept(fs::path destination={});
    void resume(bool incoming);
    void cancel(bool incoming);
    // True when data moved, so the caller should come back at once instead of resting.
    bool tick();
};
// While one exists, short waits are short: Windows otherwise rounds a 1 ms wait up to about 15 ms.
class FastTimer { bool on=false; public: static inline bool offForTest=false; void set(bool want); ~FastTimer(){set(false);} };
}
