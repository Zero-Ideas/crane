#pragma once
// The client for Crane's meeting point (rendezvous/src/index.js): a mailbox with two write-once slots, "offer"
// and "answer", that two Crane apps use to swap their sealed connection details. Every call runs on its own
// background thread; the tunnel polls for results from its tick and never blocks. Destroying a Mailbox cancels
// whatever is still running.
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace crane {
// The meeting point Crane uses: CRANE_RENDEZVOUS (a URL, or "off"), else the one built in. Empty: none.
std::string meetingPoint();

class Mailbox {
public:
    Mailbox(std::string base,std::string box);
    ~Mailbox();
    Mailbox(const Mailbox&)=delete;
    Mailbox& operator=(const Mailbox&)=delete;

    // Stores `data` in `slot`. posted() turns true once it is stored; failure() explains a failure, and
    // conflict() is true when the slot was already written (the code was used by someone else).
    void put(const std::string& slot,std::string data);
    // Waits for `slot` until it arrives, giving up after `seconds`. received() hands it over once.
    void watch(const std::string& slot,int seconds);
    // Forgets the mailbox on the server. Best effort.
    void remove();

    bool posted();
    bool conflict();
    std::optional<std::string> received();
    std::string failure();   // empty while nothing failed

private:
    struct State {
        std::mutex m;
        bool posted=false,conflict=false;
        std::optional<std::string> got;
        std::string failure;
        std::atomic<bool> cancel{false};
    };
    std::string base,box;
    std::shared_ptr<State> state=std::make_shared<State>();
    std::vector<std::thread> threads;
};
}
