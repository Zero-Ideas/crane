#pragma once
// Owns one Peer on one thread. Callers submit typed operations and read snapshots.
// No SDL or ImGui dependency. Records jobs, receipts and events in the profile journal.
#include "crane.hpp"
#include "journal.hpp"
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <thread>

namespace crane {
using ItemsId = std::shared_ptr<std::vector<View::Job::Item>>;

// A job the Peer is showing right now, with the journal id it was recorded under.
struct LiveJob { std::string id; bool incoming; ItemsId items; };

class Worker {
    using Action = std::function<bool(Peer&)>;   // true when the operation was applied
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<Action> queue;
    View snapshot_;
    bool stopping = false;
    std::string status_;                 // empty while the journal works, otherwise why it is off
    std::unique_ptr<Journal> journal_;
    std::thread thread;
    std::vector<LiveJob> live_;
    std::future<bool> post(Action action);
public:
    explicit Worker(fs::path home);
    ~Worker();
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;

    // Latest published view. Safe from any thread.
    View get();

    // Typed operations. Each is a no-op when the guard no longer matches the live state.
    // Each returns whether the operation was applied. Several callers may race for one decision.
    // The Peer's own state is the arbiter, so exactly one of them gets true. Futures may be ignored.
    std::future<bool> start(Config cfg, std::string invite = {});   // only while Idle
    std::future<bool> close();
    std::future<bool> approve();                                     // only while awaiting approval
    std::future<bool> answer(std::string reply);                     // host: a pasted reply code, only while waiting
    std::future<bool> offer(Paths sources);
    std::future<bool> accept(ItemsId offer, fs::path destination);   // only the matching pending incoming offer
    std::future<bool> cancel(bool incoming, ItemsId job);            // only the matching job
    std::future<bool> decideResume(bool incoming, ItemsId job, bool accept); // accept resumes, otherwise discards
    std::vector<LiveJob> live();                                     // jobs currently on screen

    // Durable history. Transfers keep working when the journal is unavailable.
    std::string journalStatus();                        // empty when healthy
    std::vector<JobRecord> jobs();
    std::vector<EventRecord> events(int64_t after, size_t limit = 256);
    std::vector<RecipientRecord> recipients(const std::string& job);
    std::optional<JobRecord> job(const std::string& id);
    int64_t lastEvent();
    Journal* journal() { return journal_.get(); }   // for the command layer
};
}
