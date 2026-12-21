#pragma once
// Device-wide payload budget and weighted fair turns (decisions.md 17, "Scheduler"). Four active peer payload sessions
// per device, one of them kept free for interactive work, and weighted round-robin across manual transfers (weight 4),
// foreground installs (2) and background updates (1), rotating the jobs inside a class. Header-only so the transfer
// engine can adopt the same budget object later without a new build target.
#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

namespace crane::distribution {

enum class WorkClass { Manual, Foreground, Background };

class PayloadBudget {
    int capacity_, reservedInteractive_, active_ = 0;
    bool interactiveQueued_ = false;
public:
    PayloadBudget(int sessions = 4, int reservedInteractive = 1) : capacity_(sessions), reservedInteractive_(reservedInteractive) {}
    void setInteractiveQueued(bool queued) { interactiveQueued_ = queued; }   // an interactive job is waiting for a slot
    bool interactiveQueued() const { return interactiveQueued_; }
    int capacity() const { return capacity_; }
    int active() const { return active_; }
    // False means wait. Interactive work may take any slot including the reserved one; background work may not.
    bool tryAcquire(WorkClass c) {
        if (active_ >= capacity_) return false;
        if (c == WorkClass::Background && interactiveQueued_ && active_ >= capacity_ - reservedInteractive_) return false;
        ++active_;
        return true;
    }
    void release() { if (active_ > 0) --active_; }
};

// One Work owns the budget and hands out turns. acquire() is a non-blocking question — is this my turn, and is a payload
// slot free — so a caller that must wait fails closed instead of blocking.
class Work {
public:
    using Ticket = int;
    Work(int sessions = 4, int reservedInteractive = 1) : budget_(sessions, reservedInteractive) {}
    PayloadBudget& budget() { return budget_; }
    static int weight(WorkClass c) { return c == WorkClass::Manual ? 4 : c == WorkClass::Foreground ? 2 : 1; }
    Ticket add(WorkClass c) { lanes_[laneOf(c)].tickets.push_back(nextTicket_); return nextTicket_++; }
    void done(Ticket t) {
        auto& lane = lanes_[laneOf(classOf(t))];
        auto it = std::find(lane.tickets.begin(), lane.tickets.end(), t);
        if (it != lane.tickets.end()) lane.tickets.erase(it);
    }
    WorkClass classOf(Ticket t) const {
        for (int l = 0; l < 3; ++l)
            if (std::find(lanes_[l].tickets.begin(), lanes_[l].tickets.end(), t) != lanes_[l].tickets.end()) return (WorkClass)l;
        return WorkClass::Background;   // an unknown ticket turns last
    }
    // The next ticket that earned a turn, or nullopt when no job is registered.
    std::optional<Ticket> next() { return settle() ? std::optional<Ticket>(take()) : std::nullopt; }
    // True when the cursor offers `t` this turn and the budget grants its class a payload slot.
    bool acquire(Ticket t) {
        if (!settle()) return false;
        auto& lane = lanes_[visit_];
        if (lane.tickets[lane.pos % lane.tickets.size()] != t) return false;
        (void)take();
        return budget_.tryAcquire(classOf(t));
    }
    void release(Ticket) { budget_.release(); }   // the turn itself is instantaneous; only the slot is held
private:
    struct Lane { std::vector<Ticket> tickets; size_t pos = 0; };
    static int laneOf(WorkClass c) { return c == WorkClass::Manual ? 0 : c == WorkClass::Foreground ? 1 : 2; }
    Lane lanes_[3];
    int nextTicket_ = 1, visit_ = 0, remaining_ = 0;
    bool settle() {   // land the cursor on a lane that still has jobs, skipping emptied ones
        for (int guard = 0; guard < 6; ++guard) {
            if (remaining_ == 0) {
                if (lanes_[visit_].tickets.empty()) { visit_ = (visit_ + 1) % 3; continue; }
                remaining_ = weight((WorkClass)visit_);
                continue;
            }
            if (lanes_[visit_].tickets.empty()) { remaining_ = 0; visit_ = (visit_ + 1) % 3; continue; }
            return true;
        }
        return false;
    }
    Ticket take() {   // only call after settle()
        auto& lane = lanes_[visit_];
        Ticket t = lane.tickets[lane.pos % lane.tickets.size()];
        lane.pos = (lane.pos + 1) % lane.tickets.size();
        if (--remaining_ == 0) visit_ = (visit_ + 1) % 3;
        return t;
    }
};
}
