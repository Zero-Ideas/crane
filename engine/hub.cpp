#include "hub.hpp"
#include <algorithm>

namespace crane {
namespace {
bool terminal(Hub::RState s) {
    return s == Hub::RState::Completed || s == Hub::RState::Declined || s == Hub::RState::Cancelled || s == Hub::RState::Failed;
}
const char* outcome(Hub::RState s) {
    switch (s) {
        case Hub::RState::Completed: return "delivered";
        case Hub::RState::Declined: return "declined";
        case Hub::RState::Cancelled: return "cancelled";
        case Hub::RState::Failed: return "failed";
        default: return "interrupted";
    }
}
}

Hub::Hub(fs::path home, Limits limits, Journal* journal) : home_(std::move(home)), limits_(limits), journal_(journal) {
    if (limits_.maxActive == 0) limits_.maxActive = 1;
    if (limits_.reserveInteractive >= limits_.maxActive) limits_.reserveInteractive = limits_.maxActive - 1;   // a fan-out always keeps one lane
    if (journal_) journalSession_ = journal_->beginSession("hub");
    thread_ = std::thread([this] { loop(); });
}

Hub::~Hub() {
    { std::lock_guard lock(mutex_); stopping_ = true; }
    cv_.notify_all();
    thread_.join();
    if (journal_) {
        try {   // whatever was still moving is interrupted, not lost
            for (auto& d : deliveries_) {
                bool open = false;
                for (auto& r : d.recs) {
                    if (!terminal(r.state)) { journal_->recipient(d.jobId, r.session, r.peer, "interrupted"); open = true; }
                }
                if (open) {
                    auto rec = journal_->job(d.jobId);
                    if (rec) journal_->transition(d.jobId, rec->revision, "interrupted", "hub stopped");
                }
            }
            journal_->endSession(journalSession_);
        } catch (...) {}
    }
    sessions_.clear();
}

template<class F> auto Hub::run(F f) -> decltype(f()) {
    using R = decltype(f());
    auto task = std::make_shared<std::packaged_task<R()>>(std::move(f));
    auto result = task->get_future();
    { std::lock_guard lock(mutex_); queue_.push_back([task] { (*task)(); }); }
    cv_.notify_all();
    return result.get();
}

Hub::Session* Hub::find(const SessionId& id) {
    for (auto& s : sessions_) if (s.id == id) return &s;
    return nullptr;
}

Hub::SessionId Hub::open(Config cfg, std::string invite) {
    return run([&, cfg = std::move(cfg), invite = std::move(invite)]() mutable {
        if (sessions_.size() >= limits_.maxSessions) throw std::runtime_error("Too many open sessions");
        Session s{"s-" + journalSession_ + "-" + std::to_string(++serial_), std::make_unique<Peer>(home_)};
        s.peer->start(cfg, invite);
        auto id = s.id;
        sessions_.push_back(std::move(s));
        return id;
    });
}
std::vector<Hub::SessionId> Hub::sessions() {
    return run([&] { std::vector<SessionId> out; for (auto& s : sessions_) out.push_back(s.id); return out; });
}
View Hub::view(const SessionId& id) {
    return run([&] { auto* s = find(id); if (!s) throw std::runtime_error("No such session"); return s->peer->view; });
}
void Hub::approve(const SessionId& id) {
    run([&] { auto* s = find(id); if (s && s->peer->view.phase == View::Approval) s->peer->approve(); return 0; });
}
void Hub::answer(const SessionId& id, const std::string& reply) {
    run([&] {
        auto* s = find(id);
        if (!s) throw std::runtime_error("No such session");
        if (s->peer->view.phase != View::Waiting) throw std::runtime_error("This session is not waiting for a reply");
        s->peer->answer(reply); return 0;
    });
}
void Hub::close(const SessionId& id) {
    run([&] {
        auto* s = find(id);
        if (s) { s->peer->close(); }
        sessions_.erase(std::remove_if(sessions_.begin(), sessions_.end(), [&](auto& x) { return x.id == id; }), sessions_.end());
        return 0;
    });
}

Hub::DeliveryId Hub::offer(const std::vector<SessionId>& recipients, Paths sources, bool interactive) {
    return run([&, sources = std::move(sources)]() mutable {
        if (recipients.empty()) throw std::runtime_error("No recipients");
        Delivery d;
        d.id = "d-" + journalSession_ + "-" + std::to_string(++serial_);
        d.interactive = interactive;
        d.sources = std::move(sources);
        d.title = d.sources.empty() ? "" : path(utf8(d.sources.front())).filename().string();
        for (auto& id : recipients) {
            auto* s = find(id);
            if (!s) throw std::runtime_error("No such session: " + id);
            Rec r; r.session = id; r.peer = s->peer->view.peer;
            d.recs.push_back(std::move(r));
        }
        if (journal_) {
            JobRecord seed; seed.session = journalSession_; seed.direction = "out"; seed.title = d.title; seed.state = "offered";
            d.jobId = journal_->begin(journalSession_ + "/" + d.id, d.title + "|" + std::to_string(recipients.size()), seed).id;
            for (auto& r : d.recs) journal_->recipient(d.jobId, r.session, r.peer, "queued");
        }
        auto id = d.id;
        deliveries_.push_back(std::move(d));
        return id;
    });
}

void Hub::cancel(const DeliveryId& delivery, const SessionId& recipient) {
    run([&] {
        for (auto& d : deliveries_) {
            if (d.id != delivery) continue;
            for (auto& r : d.recs) {
                if (r.session != recipient || terminal(r.state)) continue;
                auto* s = find(r.session);
                if (r.state == RState::Queued || !s) { r.state = RState::Cancelled; finishRecipient(d, r, s); }
                else if (s->peer->view.out.items == r.items) s->peer->cancel(false);   // the next step records the outcome
            }
        }
        return 0;
    });
}

Hub::DStatus Hub::status(const DeliveryId& delivery) {
    return run([&] {
        for (auto& d : deliveries_) {
            if (d.id != delivery) continue;
            DStatus out{d.id, d.title, {}, true};
            for (auto& r : d.recs) {
                out.recipients.push_back({r.session, r.peer, r.state, r.done, r.total, r.receipt, r.error});
                out.finished = out.finished && terminal(r.state);
            }
            return out;
        }
        throw std::runtime_error("No such delivery");
    });
}

size_t Hub::activeCount() const {
    size_t n = 0;
    for (auto& d : deliveries_) for (auto& r : d.recs) n += r.state == RState::Active;
    return n;
}
size_t Hub::laneCount() const {
    size_t n = 0;
    for (auto& d : deliveries_) for (auto& r : d.recs) n += r.state == RState::Active || r.state == RState::Offered;
    return n;
}
size_t Hub::activeTransfers() { return run([&] { return activeCount(); }); }

void Hub::finishRecipient(Delivery& d, Rec& r, Session*) {
    if (!journal_) return;
    try {
        journal_->recipient(d.jobId, r.session, r.peer, outcome(r.state), r.state == RState::Completed ? r.receipt : "");
        bool all = std::all_of(d.recs.begin(), d.recs.end(), [](auto& x) { return terminal(x.state); });
        if (all) {
            bool any = std::any_of(d.recs.begin(), d.recs.end(), [](auto& x) { return x.state == RState::Completed; });
            auto rec = journal_->job(d.jobId);
            if (rec) journal_->transition(d.jobId, rec->revision, any ? "completed" : "cancelled", any ? "verified" : "no recipient received it");
        }
    } catch (...) {}   // bookkeeping never interrupts a transfer
}

bool Hub::step() {
    bool moved = false;
    for (auto& s : sessions_) moved |= s.peer->tick();
    for (auto& d : deliveries_) {
        for (auto& r : d.recs) {
            if (terminal(r.state)) continue;
            auto* s = find(r.session);
            if (!s) { r.state = RState::Failed; r.error = "session closed"; finishRecipient(d, r, nullptr); continue; }
            auto& v = s->peer->view;
            if (r.state == RState::Queued) {
                if (v.phase == View::Idle) { r.state = RState::Failed; r.error = v.error.empty() ? "session ended" : v.error; finishRecipient(d, r, s); continue; }   // it ended before the offer could be made
                if (v.phase != View::Online || v.out || Clock::now() < r.notBefore) continue;   // busy, not connected, or waiting its turn again
                size_t cap = limits_.maxActive - (d.interactive ? 0 : limits_.reserveInteractive);
                if (laneCount() >= cap) continue;
                try {
                    s->peer->offer(d.sources);
                    r.items = v.out.items; r.wasPending = v.out.pending; r.total = v.out.total;
                    r.peer = v.peer;
                    r.state = RState::Offered;
                    r.offeredAt = Clock::now();
                } catch (const std::exception& e) { r.state = RState::Failed; r.error = e.what(); finishRecipient(d, r, s); }
                continue;
            }
            if (v.out && v.out.items == r.items) {
                r.wasPending = r.wasPending || v.out.pending;
                if (v.out.pending && Clock::now() - r.offeredAt > limits_.offerTimeout) {   // nobody answered: free the lane for someone who will
                    s->peer->cancel(false);
                    r.state = RState::Queued; r.items = nullptr; r.wasPending = false; ++r.deferrals;
                    r.notBefore = Clock::now() + limits_.offerTimeout;
                    continue;
                }
                r.state = v.out.pending ? RState::Offered : RState::Active;
                r.done = v.out.confirmed; r.total = v.out.total;
                continue;
            }
            // The job left the session's outgoing slot: decide how it ended.
            if (!v.sentReceipt.empty() && v.sentReceipt == d.title && r.items) { r.state = RState::Completed; r.receipt = v.sentReceipt; r.done = r.total; }
            else if (v.phase != View::Online || !v.error.empty()) { r.state = RState::Failed; r.error = v.error.empty() ? "connection lost" : v.error; }
            else r.state = r.wasPending && r.done == 0 ? RState::Declined : RState::Cancelled;
            finishRecipient(d, r, s);
        }
    }
    return moved;
}

void Hub::loop() {
    FastTimer timer;
    bool again = false;
    auto lastMoved = Clock::now() - 1h;
    for (;;) {
        std::deque<std::function<void()>> work;
        {
            std::unique_lock lock(mutex_);
            if (again) lastMoved = Clock::now();
            timer.set(Clock::now() - lastMoved < 2s);
            if (!again) cv_.wait_for(lock, 2ms, [&] { return !queue_.empty() || stopping_; });
            if (stopping_) break;
            work.swap(queue_);
        }
        for (auto& w : work) w();
        again = step();
    }
    for (auto& s : sessions_) s.peer->close();
}
}
