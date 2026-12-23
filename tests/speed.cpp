// Measures transfer speed. Run it by hand when tuning. "crane_speed check" is the automatic test of losing the fast connection.
//   crane_speed MB                          two real Crane workers on this computer: loop, disk and hashing
//   crane_speed MB RTT_MS LOSS MBIT [FILES] [tunnel|cubic|again]   the same through a simulated line with delay, loss (lost packets
//      per 10,000) and a speed limit. FILES splits the data. "tunnel" turns QUIC off, "cubic" gives it the usual pacing,
//      "again" sends everything a second time with one byte changed.
//   LINE_JITTER=ms adds uneven delay, LINE_STALL=seconds,ms stops the line that long that often, as Wi-Fi does.
//   LINE_SLOW=seconds,ms,mbit makes the line that slow for that long that often; LINE_BURST=seconds,ms,percent loses packets likewise.
//   LINE_HIDDEN=1 gives Crane only the coarse timers Windows 11 leaves a minimized or covered window.
//   LINE_TRACE=1 prints what QUIC is doing twice a second
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include "worker.hpp"
#include "bulk.hpp"
#include "share.hpp"
#include <rtc/rtc.h>
#include <fstream>
#include <iostream>
#include <sstream>
#include <queue>
#include <cmath>
#include <cstring>
#include <cstdlib>
using namespace crane;


static double seconds(Clock::time_point a) { return std::chrono::duration<double>(Clock::now() - a).count(); }
static void await(const std::function<bool()>& ok, const char* what, int limit = 60) {
    for (auto until = Clock::now() + std::chrono::seconds(limit); !ok(); std::this_thread::sleep_for(2ms)) require(Clock::now() < until, what);
}

// A simulated line. Every real port gets a stand-in port here, and each side only ever sees the other's stand-in, so
// all connections share one delay, one loss rate and one speed limit per direction.
struct Line {
    int delayUs, loss, mbit;
    struct Trouble {                                           // "every so many seconds, for so many ms, this much"
        double every = 0; int ms = 0, amount = 0;
        explicit Trouble(const char* name) { if (auto* e = std::getenv(name)) sscanf(e, "%lf,%d,%d", &every, &ms, &amount); }
        bool on(double t) const { return every > 0 && t > every && std::fmod(t, every) * 1000 < ms; }
    } slow{"LINE_SLOW"}, burst{"LINE_BURST"};
    double stallEvery = 0; int stallMs = 0, jitterMs = 0;
    std::atomic<bool> stop{false};
    std::atomic<int> dropped{0};
    std::atomic<uint64_t> large{0}, largeBytes{0}, small{0};
    std::mutex m;
    struct Port { intptr_t s; uint16_t real, mine; };
    std::map<uint16_t, Port> ports;
    std::thread thread;
    Port& standIn(uint16_t real) {
        std::lock_guard l(m);
        if (auto it = ports.find(real); it != ports.end()) return it->second;
        Port p{(intptr_t)socket(AF_INET, SOCK_DGRAM, 0), real, 0};
        int big = 64 << 20;
        setsockopt(p.s, SOL_SOCKET, SO_RCVBUF, (char*)&big, sizeof big); setsockopt(p.s, SOL_SOCKET, SO_SNDBUF, (char*)&big, sizeof big);
        sockaddr_in at{}; at.sin_family = AF_INET; at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        require(bind(p.s, (sockaddr*)&at, sizeof at) == 0, "line socket");
        socklen_t n = sizeof at; getsockname(p.s, (sockaddr*)&at, &n); p.mine = ntohs(at.sin_port);
        return ports.emplace(real, p).first->second;
    }
    Line(int rtt, int lossRate, int megabits) : delayUs(rtt * 500), loss(lossRate), mbit(megabits) {
        if (auto* e = std::getenv("LINE_JITTER")) jitterMs = std::atoi(e);
        if (auto* e = std::getenv("LINE_STALL")) { stallEvery = std::atof(e); if (auto* c = std::strchr(e, ',')) stallMs = std::atoi(c + 1); }
        thread = std::thread([this] { run(); });
    }
    void run() {
        struct Packet { Clock::time_point due; intptr_t from; uint16_t to; std::string bytes; };
        std::deque<Packet> line;
        Clock::time_point free = Clock::now(), nextStall = Clock::now() + std::chrono::milliseconds(int(stallEvery * 1000)), stalledUntil{}, last{};
        char buf[2048];
        auto began = Clock::now();
        while (!stop) {
            bool idle = true;
            std::vector<Port> all;
            { std::lock_guard l(m); for (auto& [r, p] : ports) all.push_back(p); }
            fd_set set; FD_ZERO(&set); intptr_t top = 0; timeval none{0, 0};
            for (auto& p : all) { FD_SET(p.s, &set); top = std::max(top, p.s); }
            if (!all.empty() && select((int)top + 1, &set, nullptr, nullptr, &none) > 0)
                for (auto& p : all) if (FD_ISSET(p.s, &set)) {
                    sockaddr_in src{}; socklen_t sl = sizeof src;
                    auto n = recvfrom(p.s, buf, sizeof buf, 0, (sockaddr*)&src, &sl);
                    if (n <= 0) continue;
                    idle = false;
                    if (n > 600) { ++large; largeBytes += n; } else ++small;
                    if (loss && (int)randombytes_uniform(10000) < loss) continue;
                    auto now = Clock::now();
                    double t = std::chrono::duration<double>(now - began).count();
                    if (burst.on(t) && (int)randombytes_uniform(100) < burst.amount) continue;
                    if (n > 200) {                             // the limit is on data. Both directions share this counter, acknowledgements skip it
                        free = std::max(free, now);
                        if (free - now > 60ms) { ++dropped; continue; }
                        free += std::chrono::nanoseconds(n * 8000 / (slow.on(t) ? slow.amount : mbit));
                    }
                    if (stallMs && now > nextStall) { stalledUntil = now + std::chrono::milliseconds(stallMs); nextStall = now + std::chrono::milliseconds(int(stallEvery * 1000)); }
                    auto due = std::max((n > 200 ? free : now) + std::chrono::microseconds(delayUs), stalledUntil);
                    if (jitterMs) due += std::chrono::microseconds(randombytes_uniform(jitterMs * 1000));
                    due = last = std::max(due, last);          // late, never out of order
                    line.push_back({due, standIn(ntohs(src.sin_port)).s, p.real, std::string(buf, n)});
                }
            while (!line.empty() && line.front().due <= Clock::now()) {
                sockaddr_in to{}; to.sin_family = AF_INET; to.sin_addr.s_addr = htonl(INADDR_LOOPBACK); to.sin_port = htons(line.front().to);
                sendto(line.front().from, line.front().bytes.data(), (int)line.front().bytes.size(), 0, (sockaddr*)&to, sizeof to);
                line.pop_front(); idle = false;
            }
            if (idle) std::this_thread::yield();
        }
    }
    ~Line() { stop = true; thread.join(); }
};
static Line* route = nullptr;
static std::string through(std::string sdp) {
    std::stringstream in(sdp); std::string l, out; bool one = false;
    while (std::getline(in, l)) {
        if (l.rfind("a=candidate:", 0) == 0) {
            auto at = l.find("127.0.0.1 ");
            if (one || at == l.npos) continue;
            one = true; at += 10;
            auto end = l.find(' ', at);
            l = l.substr(0, at) + std::to_string(route->standIn((uint16_t)std::stoi(l.substr(at, end - at))).mine) + l.substr(end);
        }
        out += l + "\n";
    }
    return out;
}

int main(int argc, char** argv) {
    if (sodium_init() < 0 || argc < 2) return 2;
    // The automatic test: a lossy line, many files, and the fast connection lost twice on the way. Crane checks every file's hash.
    bool check = std::string(argv[1]) == "check";
    std::vector<char*> plan;
    if (check) { static char a[][8] = {"", "24", "20", "20", "400", "40"}; for (auto& x : a) plan.push_back(x); argc = 6; argv = plan.data(); }
    auto num = [&](int i, int d) { return argc > i ? std::atoi(argv[i]) : d; };
#ifdef _WIN32
    _putenv_s("CRANE_LOOPBACK_ONLY", "1"); if (argc < 7 || !std::string(argv[6]).starts_with("share")) _putenv_s("CRANE_RENDEZVOUS", "off");
#else
    setenv("CRANE_LOOPBACK_ONLY", "1", 1); if (argc < 7 || !std::string(argv[6]).starts_with("share")) setenv("CRANE_RENDEZVOUS", "off", 1);
#endif
#ifdef _WIN32
    if (std::getenv("LINE_HIDDEN")) {
        FastTimer::offForTest = true;
        auto t = Clock::now(); for (int i = 0; i < 20; ++i) std::this_thread::sleep_for(1ms); printf("a 1 ms wait takes %.1f ms\n", seconds(t) * 50);
    }
#endif
    try {
        rtcInitLogger(RTC_LOG_NONE, nullptr); rtcPreload();
        size_t mb = num(1, 100), files = std::max(1, num(5, 1));
        std::optional<Line> line;
        if (argc > 4) { line.emplace(num(2, 0), num(3, 0), num(4, 1000)); route = &*line; routeForTest = through; }
        if (argc > 6) { if (std::string(argv[6]) == "cubic") Quic::bbr = false; else if (std::string(argv[6]) == "tunnel") Bulk::allowed = false; }
        if (std::getenv("LINE_TRACE")) Bulk::watchForTest = [last = Clock::now(), before = Quic::Stats{}](const Quic::Stats& q) mutable {
            if (Clock::now() - last < 500ms) return;
            printf("  %6.1f MB/s sent  rtt %5.1f (min %5.1f) ms  window %6.0f KB  in flight %6.0f KB  lost %llu\n", (q.packets - before.packets) * 1400 / 1e6 / seconds(last), q.rttMs, q.minRttMs,
                   q.window / 1e3, q.inFlight / 1e3, (unsigned long long)(q.lost - before.lost));
            last = Clock::now(); before = q;
        };
        // "share": one long file from a ShareHost to a ShareGuest, as friends' files and packages travel. The fast connection
        // breaks once after five seconds and has to come back by itself. Needs CRANE_RENDEZVOUS, see tests/share_speed.py.
        if (argc > 6 && std::string(argv[6]).starts_with("share")) {
            auto code = newPackageCode(std::string(64, 'a'));
            std::string block(1 << 20, 0); randombytes_buf(block.data(), block.size());
            uint64_t size = uint64_t(mb) << 20;
            ShareHost host;
            host.set({{code, nlohmann::json::object(), [&](const std::string&, uint64_t at, uint64_t n) -> std::optional<std::string> {
                if (at >= size) return std::string();
                std::string out(size_t(std::min(n, size - at)), 0);
                for (size_t i = 0; i < out.size();) { auto o = size_t((at + i) & (block.size() - 1)), k = std::min(out.size() - i, block.size() - o); std::memcpy(out.data() + i, block.data() + o, k); i += k; }
                return out;
            }, 0}});
            await([&] { return host.status(code).ready; }, "not shared");
            std::atomic<bool> stop{false};
            ShareGuest guest(code, &stop);
            auto t = Clock::now(), mark = t; uint64_t got = 0, before = 0, last = 0; bool broke = std::string(argv[6]) != "share-break"; double lastSpeed = 0;
            try {
                guest.read("f/0", {{0, size, {}}}, 256 << 10, [&](size_t, uint64_t at, std::string b) {
                    require(at == got && std::memcmp(b.data(), block.data() + (at & (block.size() - 1)), b.size()) == 0, "wrong bytes");
                    got += b.size();
                    if (!broke && seconds(t) > 5) { broke = true; ++Bulk::dropForTest; }
                    if (seconds(mark) >= 1) {
                        lastSpeed = (got - before) / 1048576.0 / seconds(mark);
                        auto l = line->large.exchange(0), lb = line->largeBytes.exchange(0), sm = line->small.exchange(0);
                        printf("  %4.1f s %6.1f MB/s   %4.0f bytes a packet, %.2f small ones each\n", seconds(t), lastSpeed, l ? double(lb) / l : 0, l ? double(sm) / l : 0); fflush(stdout);
                        before = got; mark = Clock::now(); last = got;
                    }
                    if (seconds(t) > 12) { stop = true; throw std::runtime_error("enough"); }
                });
            } catch (const std::exception& e) { require(stop, e.what()); }
            printf("%.1f MB/s overall, %.1f at the end\n", got / 1048576.0 / seconds(t), lastSpeed);
            return 0;
        }
        auto base = fs::temp_directory_path() / ("crane-speed-" + std::to_string(randombytes_random()));
        fs::create_directories(base / "send");
        struct Clean { fs::path p; ~Clean() { std::error_code e; fs::remove_all(p, e); } } clean{base};
        std::string block((mb << 20) / files, 0);
        for (size_t i = 0; i < files; ++i) { randombytes_buf(block.data(), block.size()); std::ofstream(base / "send" / (std::to_string(i) + ".bin"), std::ios::binary) << block; }
        Worker a(base / "a"), b(base / "b");
        Config host{"A"}, join{"B"};
        host.address = "127.0.0.1";
        a.start(host).get();
        await([&] { return a.get().phase == View::Waiting; }, "no invite");
        b.start(join, a.get().code).get();
        await([&] { return a.get().phase == View::Approval; }, "no approval");
        a.approve().get();
        await([&] { return a.get().phase == View::Online && b.get().phase == View::Online; }, "not connected");
        a.offer({base / "send"}).get();
        await([&] { return b.get().in.pending; }, "no offer");
        auto t = Clock::now();
        b.accept(b.get().in.items, fs::path()).get();
        bool fast = false; int dropped = 0; uint64_t got = 0; bool done = false;
        while (!done && seconds(t) < 20) {
            auto va = a.get(), vb = b.get();
            require(va.error.empty(), va.error.c_str()); require(vb.error.empty(), vb.error.c_str());
            fast |= va.fast; if (vb.in) got = vb.in.done;
            done = !vb.received.empty();
            if (check && dropped < 2 && va.fast && got > (uint64_t)(dropped + 1) << 22) { ++dropped; ++Bulk::dropForTest; }
            std::this_thread::sleep_for(3ms);
        }
        if (done) {
            got = (uint64_t)block.size() * files;
            size_t n = 0; for (auto& e : fs::recursive_directory_iterator(b.get().received)) n += e.is_regular_file();
            require(n == files, "files are missing");
        }
        printf("%zu MB in %zu file(s), %s, %s: %.1f MB/s%s\n", mb, files, line ? (std::to_string(num(4, 0)) + " Mbit, " + argv[2] + " ms, " + std::to_string(num(3, 0) / 100.0).substr(0, 4) + "% loss").c_str() : "no limits",
               fast ? Quic::bbr ? "QUIC with BBR" : "QUIC with CUBIC" : "tunnel only", got / 1048576.0 / seconds(t), done ? "" : " (stopped at 20 s)");
        if (check) require(done && dropped == 2, "the transfer did not survive losing its fast connection");
        if (check || (argc > 6 && std::string(argv[6]) == "again")) {
            auto changed = base / "send" / "0.bin";
            { std::fstream f(changed, std::ios::binary | std::ios::in | std::ios::out); f.seekp((std::streamoff)block.size() / 2); f.put('!'); }
            auto first = b.get().received;
            await([&] { return !a.get().out; }, "first send not confirmed");
            a.offer({base / "send"}).get();
            await([&] { return b.get().in.pending; }, "no second offer");
            t = Clock::now();
            b.accept(b.get().in.items, fs::path()).get();
            uint64_t kept = 0;
            while (b.get().received == first && seconds(t) < 40) {
                auto va = a.get(), vb = b.get();
                require(va.error.empty(), va.error.c_str()); require(vb.error.empty(), vb.error.c_str());
                kept = std::max(kept, va.out.reused); std::this_thread::sleep_for(1ms);
            }
            require(b.get().received != first, "the second send did not finish");
            auto same = [](const fs::path& x, const fs::path& y) {
                std::ifstream i(x, std::ios::binary), j(y, std::ios::binary);
                return std::string(std::istreambuf_iterator<char>(i), {}) == std::string(std::istreambuf_iterator<char>(j), {});
            };
            for (size_t i = 0; i < files; ++i) { auto n = std::to_string(i) + ".bin"; require(same(base / "send" / n, b.get().received / "send" / n), "a file differs after the second send"); }
            printf("again with one byte changed: %.1f s, %.1f of %zu MB not sent\n", seconds(t), kept / 1048576.0, mb);
            if (check) require(kept > (mb << 20) / 4, "nothing was reused");
        }
        return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << std::endl; return 1; }
}
