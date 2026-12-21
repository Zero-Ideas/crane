// Headless Worker tests: typed operations, guards, error propagation, shutdown ordering.
#include "worker.hpp"
#include <fstream>
#include <iostream>
#include <thread>
#include <map>
using namespace crane;

static fs::path base;
static bool lenient = false;   // a peer may report a disconnect error while the other closes
static std::string expected;   // deliberate error text still in a snapshot until the next action
static void wait(Worker& a, Worker& b, const std::function<bool(const View&, const View&)>& pred, const char* what) {
    auto deadline = Clock::now() + 30s;
    for (;;) {
        auto va = a.get(), vb = b.get();
        if (pred(va, vb)) return;
        require(va.error.empty() || va.error == expected || lenient, ("A error: " + va.error).c_str());
        require(vb.error.empty() || vb.error == expected || lenient, ("B error: " + vb.error).c_str());
        require(Clock::now() < deadline, (std::string("timed out: ") + what).c_str());
        std::this_thread::sleep_for(2ms);
    }
}
static void connect(Worker& a, Worker& b) {
    a.start({"Alice", "", "", "127.0.0.1"});
    std::string code;
    wait(a, b, [&](auto& x, auto&) { code = x.code; return x.phase == View::Waiting && !code.empty(); }, "host waiting");
    b.start({"Bob", "", "", ""}, code);
    wait(a, b, [](auto& x, auto&) { return x.phase == View::Approval; }, "approval");
    b.approve();                                   // guard: wrong phase on the guest, must be a no-op
    a.approve();
    wait(a, b, [](auto& x, auto& y) { return x.phase == View::Online && y.phase == View::Online; }, "online");
}
static void write(const fs::path& p, size_t n) {
    fs::create_directories(p.parent_path());
    std::string data(n, 0);
    for (size_t i = 0; i < n; ++i) data[i] = char(i * 131 + (i >> 8));
    std::ofstream(p, std::ios::binary).write(data.data(), data.size());
}
static void idle(Worker& a, Worker& b) {
    wait(a, b, [](auto& x, auto& y) { return !x.in && !x.out && !y.in && !y.out; }, "transfers drained");
}

int main() {
    if (sodium_init() < 0) return 1;
    rtcInitLogger(RTC_LOG_ERROR, nullptr); rtcPreload();
    try {
        base = fs::canonical(fs::temp_directory_path()) / ("CraneWorker-" + std::to_string(randombytes_random()));
        fs::create_directory(base);
        auto small = base / "src" / "small.bin", big = base / "src" / "big.bin";
        write(small, 100000); write(big, 48u << 20);
        {
            Worker a(base / "a"), b(base / "b");
            wait(a, b, [](auto& x, auto& y) { return x.phase == View::Idle && y.phase == View::Idle; }, "initial idle");
            // Guards: stale or mismatched operations do nothing and raise no error.
            a.accept(std::make_shared<std::vector<View::Job::Item>>(), {});
            a.cancel(true, nullptr); a.approve(); a.decideResume(true, nullptr, true);
            // Error propagation: the exception text reaches the snapshot.
            a.offer({base / "missing.txt"});
            wait(a, b, [](auto& x, auto&) { if (x.error.empty()) return false; expected = x.error; return true; }, "error propagation");
            std::cout << "Guards and error propagation OK\n";

            connect(a, b);
            a.offer({small});
            wait(a, b, [](auto&, auto& y) { return y.in.pending; }, "pending offer");
            require(!fs::exists(base / "b" / "Cache" / "Received" / "small.bin"), "write before accept");
            b.accept(b.get().in.items, {});
            idle(a, b);
            wait(a, b, [](auto& x, auto& y) { return !x.sentReceipt.empty() && !y.receivedReceipt.empty(); }, "receipts");
            auto got = b.get().received / "small.bin";
            require(fs::exists(got) && fs::file_size(got) == 100000, "delivered file");
            std::cout << "Send, accept, verify OK\n";

            // Receiver decline: nothing is written.
            a.offer({small});
            wait(a, b, [](auto&, auto& y) { return y.in.pending; }, "second offer");
            auto before = b.get().received;
            b.cancel(true, b.get().in.items);
            idle(a, b);
            require(b.get().received == before, "decline created a delivery");
            std::cout << "Decline OK\n";

            // Simultaneous send and receive.
            a.offer({base / "src" / "small.bin"}); b.offer({base / "src" / "small.bin"});
            wait(a, b, [](auto& x, auto& y) { return x.in.pending && y.in.pending; }, "both pending");
            a.accept(a.get().in.items, {}); b.accept(b.get().in.items, {});
            idle(a, b);
            std::cout << "Simultaneous send and receive OK\n";

            // Close during send, then a fresh tunnel on the same workers.
            a.offer({big});
            wait(a, b, [](auto&, auto& y) { return y.in.pending; }, "big pending");
            b.accept(b.get().in.items, {});
            wait(a, b, [](auto& x, auto&) { return x.out.done > 0; }, "big in flight");
            lenient = true;
            a.close();
            wait(a, b, [](auto& x, auto& y) { return x.phase == View::Idle && y.phase == View::Idle; }, "both idle after close");
            connect(a, b);
            lenient = false;
            std::cout << "Close during send and fresh tunnel OK\n";
        }   // destruction joins both threads with a tunnel open
        std::cout << "Shutdown with open tunnel OK\n";
        {   // Durable history: one job per transfer, one receipt per verified delivery, nothing left active.
            auto summarize = [](const fs::path& home) {
                Journal j(home / "journal.db");
                std::map<std::string, int> n;
                for (auto& job : j.jobs()) {
                    require(!(job.state == "active" || job.state == "offered" || job.state == "resume-pending"), "job left active after shutdown");
                    ++n[job.direction + ":" + job.state];
                    auto r = j.recipients(job.id);
                    require(r.size() == 1, "one outcome per recipient");
                    require((job.state == "completed") == (r[0].outcome == "delivered" && !r[0].receipt.empty()), "receipt only for verified delivery");
                }
                return n;
            };
            auto a1 = summarize(base / "a"), b1 = summarize(base / "b");
            require(a1["out:completed"] == 2 && a1["out:cancelled"] == 1 && a1["out:interrupted"] == 1 && a1["in:completed"] == 1 && a1.size() == 4, "sender history");
            require(b1["in:completed"] == 2 && b1["in:cancelled"] == 1 && b1["in:interrupted"] == 1 && b1["out:completed"] == 1 && b1.size() == 4, "receiver history");
            { Worker again(base / "a"); std::this_thread::sleep_for(100ms); }   // restart must not add or alter jobs
            { Worker again(base / "b"); std::this_thread::sleep_for(100ms); }
            require(summarize(base / "a") == a1 && summarize(base / "b") == b1, "restart changed history");
            std::cout << "Journal history and restart OK\n";
        }
        std::error_code ec; fs::remove_all(base, ec);
    } catch (const std::exception& e) {
        std::cerr << "FAILED: " << e.what() << "\n"; return 1;
    }
    rtcCleanup();
    return 0;
}
