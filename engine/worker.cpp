#include "worker.hpp"

namespace crane {
namespace {
// Observes the Peer view after each tick and mirrors job lifecycle into the journal.
// The transfer layer stays authoritative: a job is "completed" only once it published a receipt.
struct Recorder {
    Journal& j;
    std::string session, sessionPeer;
    struct Track { ItemsId items; std::string id, state, title, ref; uint64_t rev = 0; bool wasPending = false; };
    Track track[2];                      // 0 incoming, 1 outgoing
    std::string lastReceipt[2];
    uint64_t serial = 0;
    explicit Recorder(Journal& journal) : j(journal) {}
    std::vector<LiveJob> live() const {
        std::vector<LiveJob> out;
        for (int d = 0; d < 2; ++d) if (track[d].id.size()) out.push_back({track[d].id, d == 0, track[d].items});
        return out;
    }

    void ensureSession(const View& v) {
        if (session.empty()) { session = j.beginSession(v.peer); sessionPeer = v.peer; }
    }
    static const char* stateOf(const View::Job& job) {
        return job.resume ? "resume-pending" : job.pending ? "offered" : job.checking ? "verifying-saved" : "active";
    }
    void finish(const View& v, int d) {
        auto& t = track[d];
        const auto& receipt = d ? v.sentReceipt : v.receivedReceipt;
        bool done = !receipt.empty() && receipt == t.title;   // the Peer clears receipts when a job starts
        // A resumable transfer that stops because the tunnel went away is paused, not discarded.
        bool paused = !done && v.phase != View::Online && !t.ref.empty();
        const char* outcome = done ? "delivered" : paused ? "interrupted" : t.wasPending ? "declined" : "cancelled";
        j.recipient(t.id, "peer", sessionPeer, outcome, done ? receipt : "");
        j.transition(t.id, t.rev, done ? "completed" : paused ? "interrupted" : "cancelled",
                     done ? "verified" : paused ? "tunnel closed" : (v.error.empty() ? "closed" : v.error),
                     done && d == 0 ? utf8(v.received) : "");
        if (done) lastReceipt[d] = receipt;
        t = {};
    }
    void observe(const View& v) {
        for (int d = 0; d < 2; ++d) {
            const auto& job = d ? v.out : v.in;
            auto& t = track[d];
            if (t.id.size() && (!job || t.items != job.items)) finish(v, d);
            if (job && t.id.empty()) {
                ensureSession(v);
                JobRecord seed;
                seed.session = session; seed.direction = d ? "out" : "in"; seed.title = job.title;
                seed.entries = job.entries; seed.total = job.total; seed.state = stateOf(job);
                std::string id; uint64_t rev = 1; std::string state = seed.state;
                auto previous = job.ref.empty() ? std::nullopt : j.interruptedByRef(job.ref);
                if (previous && previous->direction == seed.direction && j.transition(previous->id, previous->revision, state, "resumed")) {
                    id = previous->id; rev = previous->revision + 1;     // the same delivery continues
                } else {
                    auto key = session + "/" + seed.direction + "/" + std::to_string(++serial);
                    id = j.begin(key, seed.direction + "|" + seed.title + "|" + std::to_string(job.entries) + "|" + std::to_string(job.total), seed).id;
                }
                t.items = job.items; t.id = id; t.state = state; t.title = job.title; t.rev = rev;
                t.ref = job.ref; if (!t.ref.empty()) j.resumeRef(id, t.ref);
                t.wasPending = job.pending;
                lastReceipt[d].clear();
            }
            if (job && !t.id.empty()) {
                t.wasPending = t.wasPending || job.pending;
                if (!job.ref.empty() && job.ref != t.ref) { j.resumeRef(t.id, job.ref); t.ref = job.ref; }
                std::string state = stateOf(job);
                if (state != t.state && j.transition(t.id, t.rev, state)) { t.state = state; ++t.rev; }
            }
            // A transfer that finished between two observations still gets its receipt recorded.
            if (!job && t.id.empty()) {
                const auto& receipt = d ? v.sentReceipt : v.receivedReceipt;
                if (!receipt.empty() && receipt != lastReceipt[d]) {
                    ensureSession(v);
                    JobRecord seed;
                    seed.session = session; seed.direction = d ? "out" : "in"; seed.title = receipt; seed.state = "active";
                    auto b = j.begin(session + "/" + seed.direction + "/" + std::to_string(++serial), "late|" + receipt, seed);
                    j.recipient(b.id, "peer", sessionPeer, "delivered", receipt);
                    j.transition(b.id, 1, "completed", "verified", d == 0 ? utf8(v.received) : "");
                    lastReceipt[d] = receipt;
                }
            }
        }
        if (!session.empty() && v.phase != View::Online && !v.in && !v.out) { j.endSession(session); session.clear(); }
    }
    void shutdown(const View& v) {
        for (int d = 0; d < 2; ++d) if (track[d].id.size()) finish(v, d);
        if (!session.empty()) { j.endSession(session); session.clear(); }
    }
};

std::unique_ptr<Journal> openJournal(const fs::path& home, std::string& status) {
    try {
        auto j = std::make_unique<Journal>(home / "journal.db");
        j->reconcile();
        return j;
    } catch (const std::exception& e) { status = e.what(); return nullptr; }
}
}

Worker::Worker(fs::path home) : journal_(openJournal(home, status_)), thread([this, home]() {
    Peer peer(home);
    std::unique_ptr<Recorder> recorder;
    if (journal_) recorder = std::make_unique<Recorder>(*journal_);
    auto record = [&](bool last) {
        if (!recorder) return;
        try {
            if (last) recorder->shutdown(peer.view); else recorder->observe(peer.view);
            auto now = recorder->live();
            std::lock_guard lock(mutex); live_ = std::move(now);
        }
        catch (const std::exception& e) {   // never let bookkeeping interrupt a transfer
            std::lock_guard lock(mutex); status_ = e.what(); recorder.reset();
        }
    };
    FastTimer timer;
    bool again = false;                    // data moved: go straight on instead of waiting
    for (;;) {
        std::deque<Action> work;
        {
            std::unique_lock lock(mutex);
            auto& s = peer.view;
            snapshot_ = s;
            auto interval = s.phase == View::Idle ? 500ms : s.in || s.out ? 1ms : s.phase == View::Online ? 12ms : 20ms;
            timer.set(s.in || s.out);
            if (!again) cv.wait_for(lock, interval, [&] { return !queue.empty() || stopping; });
            if (stopping) break;
            work.swap(queue);
        }
        for (auto& action : work) {
            try { peer.view.error.clear(); action(peer); }
            catch (const std::exception& e) { peer.view.error = e.what(); }
        }
        again = peer.tick();
        record(false);
    }
    peer.close();
    record(true);
}) {}

Worker::~Worker() {
    { std::lock_guard lock(mutex); stopping = true; }
    cv.notify_one();
    thread.join();
}

std::future<bool> Worker::post(Action action) {
    auto promise = std::make_shared<std::promise<bool>>();
    auto result = promise->get_future();
    {
        std::lock_guard lock(mutex);
        queue.push_back([action = std::move(action), promise](Peer& p) {
            try { promise->set_value(action(p)); }
            catch (...) { promise->set_exception(std::current_exception()); throw; }
            return true;
        });
    }
    cv.notify_one();
    return result;
}
std::vector<LiveJob> Worker::live() { std::lock_guard lock(mutex); return live_; }

View Worker::get() { std::lock_guard lock(mutex); return snapshot_; }
std::string Worker::journalStatus() { std::lock_guard lock(mutex); return status_; }
std::vector<JobRecord> Worker::jobs() { return journal_ ? journal_->jobs() : std::vector<JobRecord>{}; }
std::vector<EventRecord> Worker::events(int64_t after, size_t limit) { return journal_ ? journal_->events(after, limit) : std::vector<EventRecord>{}; }
std::vector<RecipientRecord> Worker::recipients(const std::string& job) { return journal_ ? journal_->recipients(job) : std::vector<RecipientRecord>{}; }

std::optional<JobRecord> Worker::job(const std::string& id) { return journal_ ? journal_->job(id) : std::nullopt; }
int64_t Worker::lastEvent() { return journal_ ? journal_->lastEvent() : 0; }

std::future<bool> Worker::start(Config cfg, std::string invite) {
    return post([cfg = std::move(cfg), invite = std::move(invite)](Peer& p) {
        if (p.view.phase != View::Idle) return false;
        p.start(cfg, invite); return true;
    });
}
std::future<bool> Worker::close() { return post([](Peer& p) { p.close(); return true; }); }
std::future<bool> Worker::approve() {
    return post([](Peer& p) { if (p.view.phase != View::Approval) return false; p.approve(); return true; });
}
std::future<bool> Worker::answer(std::string reply) {
    return post([reply = std::move(reply)](Peer& p) mutable {
        if (p.view.phase != View::Waiting) return false;
        p.answer(reply); sodium_memzero(reply.data(), reply.size()); return true;
    });
}
std::future<bool> Worker::offer(Paths sources) { return post([items = std::move(sources)](Peer& p) { p.offer(items); return true; }); }
std::future<bool> Worker::accept(ItemsId id, fs::path dest) {
    return post([id = std::move(id), dest = std::move(dest)](Peer& p) {
        if (p.view.in.items != id || !p.view.in.pending) return false;
        p.accept(dest); return true;
    });
}
std::future<bool> Worker::cancel(bool incoming, ItemsId id) {
    return post([incoming, id = std::move(id)](Peer& p) {
        if ((incoming ? p.view.in : p.view.out).items != id) return false;
        p.cancel(incoming); return true;
    });
}
std::future<bool> Worker::decideResume(bool incoming, ItemsId id, bool accept) {
    return post([incoming, id = std::move(id), accept](Peer& p) {
        const auto& current = incoming ? p.view.in : p.view.out;
        if (current.items != id || !current.resume) return false;
        if (accept) p.resume(incoming); else p.cancel(incoming);
        return true;
    });
}
}
