#pragma once
// Many sessions, one thread (PR 10). One Peer per connected recipient. A delivery is one offer made to several
// recipients, each with its own queue position, approval, progress and receipt. The old one-to-one Worker is unchanged.
#include "crane.hpp"
#include "journal.hpp"
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <thread>

namespace crane {

class Hub {
public:
    using SessionId = std::string;
    using DeliveryId = std::string;
    struct Limits {
        size_t maxSessions = 64;
        size_t maxActive = 8;          // transfers moving bytes at once
        size_t reserveInteractive = 1; // of those, kept free for a person's own send
        std::chrono::milliseconds offerTimeout{30000};   // an unanswered offer is withdrawn and re-queued behind the others
    };
    enum class RState { Queued, Offered, Active, Completed, Declined, Cancelled, Failed };
    struct RStatus {
        SessionId session;
        std::string peer;
        RState state = RState::Queued;
        uint64_t done = 0, total = 0;
        std::string receipt, error;
    };
    struct DStatus {
        DeliveryId id;
        std::string title;
        std::vector<RStatus> recipients;
        bool finished = false;
    };

    // The journal is optional and must outlive the hub.
    Hub(fs::path home, Limits limits = {}, Journal* journal = nullptr);
    ~Hub();
    Hub(const Hub&) = delete;
    Hub& operator=(const Hub&) = delete;

    // Opens a session. With no invite it hosts and waits. Throws when the session limit is reached.
    SessionId open(Config cfg, std::string invite = {});
    std::vector<SessionId> sessions();
    View view(const SessionId& id);
    void approve(const SessionId& id);
    void answer(const SessionId& id, const std::string& reply);   // the recipient's reply code
    void close(const SessionId& id);

    // Offers the same sources to every listed recipient. Nothing is sent to a recipient until it accepts.
    DeliveryId offer(const std::vector<SessionId>& recipients, Paths sources, bool interactive = false);
    void cancel(const DeliveryId& delivery, const SessionId& recipient);
    DStatus status(const DeliveryId& delivery);
    size_t activeTransfers();

private:
    struct Session { SessionId id; std::unique_ptr<Peer> peer; };
    struct Rec {
        SessionId session;
        RState state = RState::Queued;
        std::shared_ptr<std::vector<View::Job::Item>> items;
        bool wasPending = false;
        std::string receipt, error, peer;
        uint64_t done = 0, total = 0;
        Clock::time_point offeredAt{}, notBefore{};
        int deferrals = 0;
    };
    struct Delivery {
        DeliveryId id;
        Paths sources;
        std::string title, jobId;
        bool interactive = false;
        std::vector<Rec> recs;
    };
    fs::path home_;
    Limits limits_;
    Journal* journal_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> queue_;
    bool stopping_ = false;
    std::vector<Session> sessions_;
    std::vector<Delivery> deliveries_;
    std::string journalSession_;
    uint64_t serial_ = 0;
    std::thread thread_;

    template<class F> auto run(F f) -> decltype(f());
    void loop();
    bool step();   // true when data moved
    Session* find(const SessionId& id);
    size_t activeCount() const;   // moving bytes
    size_t laneCount() const;     // offered or moving. A lane is held from offer to completion
    void finishRecipient(Delivery& d, Rec& r, Session* s);
};
}
