// PR 10 tests: one offer to many recipients, with declines, slow clients, a crash, capacity limits and a sender restart.
#include "hub.hpp"
#include "worker.hpp"
#include <fstream>
#include <iostream>
#include <map>
#include <sodium.h>
using namespace crane;
using RState = Hub::RState;

static int checks = 0;
#define CHECK(cond) do { ++checks; if (!(cond)) throw std::runtime_error(std::string(__FILE__ ":") + std::to_string(__LINE__) + ": " #cond); } while (0)

static fs::path base;
static void write(const fs::path& p, size_t n) {
    fs::create_directories(p.parent_path());
    std::string data(n, 0);
    for (size_t i = 0; i < n; ++i) data[i] = char(i * 131 + (i >> 8));
    std::ofstream(p, std::ios::binary).write(data.data(), (std::streamsize)data.size());
}
static bool anyFile(const fs::path& dir, const std::string& name) {
    std::error_code ec;
    if (!fs::exists(dir, ec)) return false;
    for (auto& e : fs::recursive_directory_iterator(dir, ec)) if (e.path().filename() == name) return true;
    return false;
}

// A recipient is a normal one-to-one Worker with its own profile. Its policy decides what it does with an offer.
enum class Policy { Accept, Decline, Ignore };
struct Recipient {
    std::unique_ptr<Worker> worker;
    Policy policy = Policy::Accept;
    fs::path home;
    void pump() {
        if (!worker) return;
        auto v = worker->get();
        if (v.in.pending) {
            if (policy == Policy::Accept) worker->accept(v.in.items, {});
            if (policy == Policy::Decline) worker->cancel(true, v.in.items);
        }
    }
};
template<class P> static void until(std::vector<Recipient>& rs, P pred, const char* what, int seconds = 60) {
    auto deadline = Clock::now() + std::chrono::seconds(seconds);
    for (;;) {
        for (auto& r : rs) r.pump();
        if (pred()) return;
        require(Clock::now() < deadline, (std::string("timed out: ") + what).c_str());
        std::this_thread::sleep_for(5ms);
    }
}

// Connects `count` recipients to the hub, one session each.
static std::vector<Hub::SessionId> connect(Hub& hub, std::vector<Recipient>& rs, size_t count, const std::string& tag) {
    std::vector<Hub::SessionId> ids;
    for (size_t i = 0; i < count; ++i) {
        Recipient r;
        r.home = base / (tag + "-r" + std::to_string(i));
        r.worker = std::make_unique<Worker>(r.home);
        auto id = hub.open({"Sender", "", "", "127.0.0.1"});
        std::string code;
        auto deadline = Clock::now() + 30s;
        while (code.empty() || hub.view(id).phase != View::Waiting) {
            code = hub.view(id).code;
            require(Clock::now() < deadline, "host never started waiting");
            std::this_thread::sleep_for(2ms);
        }
        r.worker->start({"R" + std::to_string(i), "", "", ""}, code);
        deadline = Clock::now() + 30s;
        while (hub.view(id).phase != View::Approval) { require(Clock::now() < deadline, "no approval request"); std::this_thread::sleep_for(2ms); }
        hub.approve(id);
        while (hub.view(id).phase != View::Online || r.worker->get().phase != View::Online) { require(Clock::now() < deadline, "never online"); std::this_thread::sleep_for(2ms); }
        rs.push_back(std::move(r));
        ids.push_back(id);
    }
    return ids;
}
static bool finished(Hub& hub, const Hub::DeliveryId& d) { return hub.status(d).finished; }

int main() {
    if (sodium_init() < 0) return 1;
    rtcInitLogger(RTC_LOG_ERROR, nullptr); rtcPreload();
    try {
        base = fs::canonical(fs::temp_directory_path()) / ("CraneHub-" + std::to_string(randombytes_random()));
        fs::create_directories(base);
        write(base / "src" / "small.bin", 200000);
        write(base / "src" / "big.bin", 24u << 20);
        write(base / "src" / "chat.txt", 100);

        {   // 20 recipients: a decline, a slow client, a crash, and 17 ordinary deliveries
            Journal journal(base / "sender" / "journal.db");
            Hub hub(base / "sender", {64, 8, 1, 1500ms}, &journal);
            std::vector<Recipient> rs;
            auto ids = connect(hub, rs, 20, "fan");
            CHECK(hub.sessions().size() == 20);
            rs[1].policy = Policy::Decline;
            rs[2].policy = Policy::Ignore;                                   // slow: answers much later
            rs[3].policy = Policy::Ignore;                                   // will crash before answering
            auto d = hub.offer(ids, {base / "src" / "small.bin"});
            until(rs, [&] { auto s = hub.status(d); return s.recipients[0].state == RState::Completed && s.recipients[1].state == RState::Declined; }, "first answers");
            auto mid = hub.status(d);
            CHECK((mid.recipients[2].state == RState::Offered || mid.recipients[2].state == RState::Queued) && !mid.finished);   // the slow one does not hold anyone up
            rs[3].worker.reset();                                                     // crash
            until(rs, [&] { return hub.status(d).recipients[3].state == RState::Failed; }, "crash noticed");
            until(rs, [&] { auto s = hub.status(d); int done = 0; for (size_t i = 4; i < s.recipients.size(); ++i) done += s.recipients[i].state == RState::Completed; return done == 16; }, "the rest complete");
            CHECK(hub.status(d).recipients[2].state != RState::Completed);
            rs[2].policy = Policy::Accept;                                            // it finally answers
            until(rs, [&] { return finished(hub, d); }, "slow client completes");
            auto s = hub.status(d);
            int completed = 0, declined = 0, failed = 0;
            for (auto& r : s.recipients) { completed += r.state == RState::Completed; declined += r.state == RState::Declined; failed += r.state == RState::Failed; }
            CHECK(completed == 18 && declined == 1 && failed == 1);
            CHECK(!anyFile(rs[1].home / "Cache", "small.bin"));                        // no payload reached the one who declined
            CHECK(anyFile(rs[0].home / "Cache", "small.bin") && anyFile(rs[2].home / "Cache", "small.bin") && anyFile(rs[19].home / "Cache", "small.bin"));
            for (size_t i = 0; i < 20; ++i) if (s.recipients[i].state == RState::Completed) CHECK(!s.recipients[i].receipt.empty());
            std::cout << "20 recipients: decline, slow client, crash and 18 verified deliveries OK\n";

            // sessions stay usable: a follow-up goes only to the survivors
            std::vector<Hub::SessionId> rest;
            for (size_t i = 0; i < 20; ++i) if (i != 3) rest.push_back(ids[i]);
            rs[1].policy = Policy::Accept;
            auto again = hub.offer(rest, {base / "src" / "chat.txt"});
            until(rs, [&] { return finished(hub, again); }, "follow-up");
            for (auto& r : hub.status(again).recipients) CHECK(r.state == RState::Completed);
            std::cout << "Follow-up delivery to the surviving sessions OK\n";
        }
        {   // the journal holds one job per delivery and one outcome per recipient. Reopening changes nothing
            Journal j(base / "sender" / "journal.db");
            auto jobs = j.jobs();
            CHECK(jobs.size() == 2);
            for (auto& job : jobs) CHECK(job.state == "completed" && j.recipients(job.id).size() == (job.title == "small.bin" ? 20u : 19u));
            auto fanJob = std::find_if(jobs.begin(), jobs.end(), [](auto& x) { return x.title == "small.bin"; });   // jobs created in the same second have no fixed order
            CHECK(fanJob != jobs.end());
            std::map<std::string, int> outcomes;
            for (auto& r : j.recipients(fanJob->id)) ++outcomes[r.outcome];
            if (!(outcomes["delivered"] == 18 && outcomes["declined"] == 1 && outcomes["failed"] == 1)) {
                std::string seen; for (auto& [k, n] : outcomes) seen += k + "=" + std::to_string(n) + " ";
                throw std::runtime_error("unexpected recipient outcomes: " + seen);
            }
            for (auto& r : j.recipients(fanJob->id)) CHECK((r.outcome == "delivered") == !r.receipt.empty());   // a receipt only for a verified delivery
            { Hub again(base / "sender", {}, &j); }
            CHECK(j.jobs().size() == 2);
            std::cout << "Journal: one job per delivery, one outcome per recipient OK\n";
        }
        {   // capacity: a fan-out never uses the lane reserved for a person's own send
            Journal journal(base / "cap" / "journal.db");
            Hub hub(base / "cap", {16, 2, 1}, &journal);
            std::vector<Recipient> rs;
            auto ids = connect(hub, rs, 5, "cap");
            auto fan = hub.offer({ids.begin(), ids.begin() + 4}, {base / "src" / "big.bin"});
            size_t peak = 0;
            bool interactiveDone = false;
            Hub::DeliveryId chat;
            until(rs, [&] {
                peak = std::max(peak, hub.activeTransfers());
                if (chat.empty() && hub.activeTransfers() >= 1) chat = hub.offer({ids[4]}, {base / "src" / "chat.txt"}, true);
                if (!chat.empty() && hub.status(chat).finished) interactiveDone = true;
                return finished(hub, fan) && interactiveDone;
            }, "capacity run", 120);
            CHECK(peak <= 2);
            auto s = hub.status(fan);
            for (auto& r : s.recipients) CHECK(r.state == RState::Completed);
            CHECK(hub.status(chat).recipients[0].state == RState::Completed);
            std::cout << "Capacity limit and interactive reserve OK (peak " << peak << " active)\n";
        }
        {   // session limit
            Hub hub(base / "limit", {2, 2, 0});
            hub.open({"S", "", "", "127.0.0.1"});
            hub.open({"S", "", "", "127.0.0.1"});
            bool refused = false;
            try { hub.open({"S", "", "", "127.0.0.1"}); } catch (const std::exception&) { refused = true; }
            CHECK(refused && hub.sessions().size() == 2);
        }
        {   // the sender restarts with work in flight: it is interrupted in the journal, never half-published, never duplicated
            const uint64_t bigSize = 24u << 20;
            fs::path receivedDirs[3];
            {
                std::vector<Recipient> rs;                          // declared first, so the hub is destroyed while they are still alive
                Journal journal(base / "restart" / "journal.db");
                Hub hub(base / "restart", {16, 8, 1}, &journal);
                auto ids = connect(hub, rs, 3, "rs");
                rs[0].policy = Policy::Ignore;                      // this one has not answered when the sender stops
                auto d = hub.offer(ids, {base / "src" / "big.bin"});
                until(rs, [&] { return hub.status(d).recipients[0].state == RState::Offered; }, "offer pending", 90);
                for (size_t i = 0; i < 3; ++i) receivedDirs[i] = rs[i].home / "Cache";
            }   // hub destroyed here
            Journal j(base / "restart" / "journal.db");
            auto jobs = j.jobs();
            CHECK(jobs.size() == 1 && (jobs[0].state == "interrupted" || jobs[0].state == "completed"));
            std::map<std::string, std::string> outcome;
            for (auto& r : j.recipients(jobs[0].id)) outcome[r.id] = r.outcome;
            CHECK(outcome.size() == 3);
            int interrupted = 0;
            for (auto& r : j.recipients(jobs[0].id)) {
                CHECK(r.outcome == "interrupted" || r.outcome == "delivered");
                CHECK((r.outcome == "delivered") == !r.receipt.empty());          // a receipt only for a verified delivery
                interrupted += r.outcome == "interrupted";
            }
            CHECK(interrupted >= 1);                                               // the unanswered offer, at least
            for (auto& d : receivedDirs) {                                         // anything that was published is whole
                std::error_code ec;
                if (!fs::exists(d / "Received", ec)) continue;
                for (auto& e : fs::recursive_directory_iterator(d / "Received", ec))
                    if (e.path().filename() == "big.bin") CHECK(fs::file_size(e.path()) == bigSize);
            }
            { Hub again(base / "restart", {}, &j); }
            CHECK(j.jobs().size() == 1);                                           // restarting adds nothing
            std::cout << "Sender restart: interrupted, whole-or-absent files, no duplicates OK\n";
        }
        std::error_code ec; fs::remove_all(base, ec);
        std::cout << checks << " checks passed\n";
    } catch (const std::exception& e) { std::cerr << "FAILED: " << e.what() << "\n"; return 1; }
    return 0;
}
