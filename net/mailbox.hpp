#pragma once
// The client for Crane's meeting point (rendezvous/src/index.js): a mailbox with two write-once slots, "offer"
// and "answer", that two Crane apps use to swap their sealed connection details. Every call runs on its own
// background thread; the tunnel polls for results from its tick and never blocks. Destroying a Mailbox cancels
// whatever is still running.
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace crane {
// The meeting point Crane uses: CRANE_RENDEZVOUS (a URL, or "off"), else the one built in. Empty: none.
std::string meetingPoint();

// Rooms on the meeting point: short-lived entries that can be replaced, for presence and inboxes. Blocking calls
// for background threads. Each throws std::runtime_error with a sentence when the meeting point cannot be used.
void roomPut(const std::string& base,const std::string& room,const std::string& key,const std::string& data,int ttlSeconds);
std::map<std::string,std::string> roomList(const std::string& base,const std::string& room);
void roomDelete(const std::string& base,const std::string& room,const std::string& key);
// One request, for callers with a thread of their own. Setting `cancel` ends it at once. Status 0: no connection.
struct WebReply { long status=0; std::string body; int64_t version=0; };   // version: the answer's x-version header
WebReply web(const std::string& method,const std::string& url,const std::string* body,long timeoutSeconds,std::atomic<bool>& cancel);
// Knocks at a door and waits for the answer: the status (0 when the meeting point can't be reached) and what came back.
// Several can wait at one door: `except` passes over some of them, and `who` gets the name of the one that answered.
std::pair<long,std::string> knock(const std::string& base,const std::string& door,const std::string& message,std::atomic<bool>* cancel=nullptr,
                                  const std::vector<std::string>& except={},std::string* who=nullptr);

// One idle WebSocket to the meeting point, on its own thread. At a door every message names a knock in its first 16
// characters, and so must the answer. With `text`, messages are JSON text, as hubs and inboxes speak.
class Doorway {
public:
    Doorway(std::string base,std::string path,bool text=false);
    ~Doorway();
    Doorway(const Doorway&)=delete;
    Doorway& operator=(const Doorway&)=delete;
    bool open();                          // waiting there now
    bool closed();                        // it could not connect, or was cut off, for good
    std::optional<std::string> next();
    void send(std::string message);
private:
    struct State;
    std::shared_ptr<State> state;
    std::thread thread;
};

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
    // Forgets the mailbox on the server. Best effort. `wait`: returns once the server has answered (or gave up),
    // for callers that may exit right after.
    void remove(bool wait=false);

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
