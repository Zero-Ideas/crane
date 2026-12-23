#pragma once
// The side that hands out work: one queue for every compile on this computer, shared out between the helpers of its
// network and its own processor. With no network it is still the queue, so a build never starts more than fits.
#include "work.hpp"

namespace bh {
struct Invitation { std::string token, label; int left = 1; int64_t until = 0; };
struct Member { std::string name; int64_t since = 0; bool blocked = false; };
struct Network {                                               // the one this computer is the admin of
    std::string title, secret, passProof; Key admin; bool approval = true, anyMath = false, sendTools = true;
    std::map<std::string, Member> members; std::vector<Invitation> invitations;
    json wire(const std::function<std::string(const std::string&)>& hide) const;
    static Network read(const json& j, const std::function<std::string(const std::string&)>& show);
};

class Boss {
public:
    struct Job {
        enum State { Waiting, Sent, Home, Done } state = Waiting;
        uint64_t id = 0; json head; std::vector<std::pair<std::string, Hash>> files; std::string tool;
        bool homeOnly = false, gpu = false, program = false, cancelled = false; int tries = 0; std::set<std::string> avoid;
        std::string why, helper; json answer; std::string body;   // body: as unpackResult reads it
        Clock::time_point since = Clock::now(), sent; std::condition_variable cv;
    };
    Boss(fs::path home, Files& files);
    ~Boss();
    void network(std::optional<Network> n);                    // starts, changes or closes the network
    std::optional<Network> network();
    std::function<void()> changed;                             // members or invitations: time to save
    void homePlaces(int n);
    void tools(const Toolchain& t);                            // helpers get this compiler
    void warm(const std::string& tool, const std::vector<std::string>& paths);   // ... and these files of the system with it

    std::shared_ptr<Job> add(std::shared_ptr<Job> job);
    // Waits a moment for the job to be done or allowed to run at home. False: neither yet.
    bool wait(Job& j, std::chrono::milliseconds d);
    void drop(Job& j);                                         // nobody waits for it any more
    void homeDone(double seconds);                             // a job that ran at home is over
    void cached();                                             // counts one that was made before

    void approve(const std::string& key); void block(const std::string& key); void forget(const std::string& key);
    json state();
    int suggested();                                           // how many jobs a build should start at once
    json statistics(); void statistics(const json& saved);     // for keeping across restarts
private:
    struct Tool { json list; std::set<std::string> warm; std::string text; bool dirty = true; };
    struct Helper {
        std::unique_ptr<Wire> wire; std::string invite, key, name; json about = json::object(), state = json::object();
        bool said = false, approved = false; int running = 0; std::set<uint64_t> jobs; Clock::time_point since = Clock::now();
        std::map<std::string, int> tools;                      // 1: being fetched from here, 2: from another helper, 3: ready
        std::map<std::string, std::string> from, seed; std::unordered_map<std::string, uint32_t> table; std::deque<Hash> owed; size_t loading = 0; uint64_t sent = 0, received = 0; std::string note;
    };
    void run(); bool visitors(); bool tend(Helper& h); void message(Helper& h, json j, std::string body); void admit(Helper& h, const json& j);
    void welcome(Helper& h); void hand(); void send(Helper& h, std::shared_ptr<Job> j); void offer(Helper& h); void lose(Helper& h); bool fits(const Helper& h, const Job& j) const;
    void finish(std::shared_ptr<Job> j, Job::State s, const std::string& why = {}); Tally& tally(const std::string& key); json& hour();
    fs::path home; Files& files; std::mutex m; std::condition_variable wake; bool stop = false, stirred = false; std::optional<Network> net; std::unique_ptr<Door> door; std::string doorTrouble; bool doorOpen = false;
    std::list<std::shared_ptr<Job>> queue; std::map<uint64_t, std::shared_ptr<Job>> away; std::list<Helper> helpers; std::map<std::string, Tool> tools_;
    int homeSlots = 1, homeBusy = 0; uint64_t nextId = 0; std::map<std::string, std::map<std::string, Tally>> tallies; json hours = json::object();
    struct Loaded { Helper* to; std::string key; Hash h; Bytes data; }; std::mutex loadedMutex; std::vector<Loaded> loaded; std::deque<std::pair<Hash, Bytes>> recent; size_t recentBytes = 0;
    std::unique_ptr<Pool> loaders; std::thread thread;
};
}
