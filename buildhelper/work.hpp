#pragma once
// The helping side: takes jobs for the networks this computer joined and runs them in the box, as many at once as its
// owner allows. One Work for the program, one Hand for every network joined.
#include "compile.hpp"
#include "store.hpp"
#include "wire.hpp"
#include "share.hpp"

namespace bh {
struct Share {                                                 // what the owner of this computer allows
    std::string mode = "always";                               // "always", "idle" (nobody has touched it for five minutes) or "off"
    int percent = 75;                                          // of its processor threads
    bool gpu = true, programs = false, battery = false;        // programs: tests and other programs, not only compiles
    json wire() const { return {{"mode", mode}, {"percent", percent}, {"gpu", gpu}, {"programs", programs}, {"battery", battery}}; }
    static Share read(const json& j);
};
struct Machine { int threads = 1; double memory = 0; std::string processor, windows, gpu; int gpuMemory = 0; std::string gpuDriver, gpuKind; };
const Machine& machine();                                      // looks once
std::string gpuInfo();                                         // JSON. For a child process: the driver stays out of this one
double processorUse();                                         // 0 to 1, since the last call
std::string computerName();

// A list of files that goes to a helper: ones it was told before are only a number.
struct Sheet { std::string body; };

struct Tally { uint64_t jobs = 0, failed = 0, sent = 0, received = 0; double cpu = 0; json wire() const; static Tally read(const json& j); void add(const Tally& t); };

class Work {
public:
    explicit Work(fs::path home);                              // throws when this computer can't run jobs in a box
    ~Work();
    void set(const Share& s);
    Share share();
    int places();                                              // how many it runs at once now. 0: paused
    std::string pause();                                       // why it is paused, or empty
    int busy() const { return busy_; }
    struct Job { json head; std::vector<std::pair<std::string, Hash>> files; std::atomic<bool> stop{false}; std::string net; };
    struct Done { json head; Bytes body; };
    void start(std::shared_ptr<Job> job, std::function<void(Done)> done);   // done is called on another thread
    Blobs blobs;
    std::string share(const std::string& tool, const std::vector<Hash>& files);   // a code other helpers can fetch these files with
    fs::path tool(const std::string& id) const { return home / "t" / id; }
    bool lay(const json& tool);                                // links a compiler's files in place. False when some are missing
    std::mutex talliesMutex; std::map<std::string, Tally> days;     // per day, of all networks. Saved by the owner of this object
    void count(const Tally& t);
    json running();                                            // for the window
private:
    Done compileJob(Job& j); Done programJob(Job& j);
    fs::path home; Sandbox box{L"Crane.BuildHelper"}, tests{L"Crane.BuildHelper.Tests"};   // apart: a test can't get at what is being compiled
    std::mutex m; Share share_; std::atomic<int> busy_{0}; int gpuBusy = 0;
    std::vector<std::unique_ptr<Mirror>> mirrors; std::map<Job*, std::pair<std::string, Clock::time_point>> now_;
    std::unique_ptr<Pool> pool; std::mutex shareMutex; std::unique_ptr<crane::ShareHost> host; std::vector<crane::ShareHost::Item> shared; std::map<std::string, std::string> codes;
    std::condition_variable room;
};

class Hand {
public:
    struct State { std::string status, title, why; bool online = false, approved = false; Tally tally; };
    Hand(Work& w, Key me, std::string name, Code code, std::string passphrase);
    ~Hand();
    State state();
private:
    void run(); void session(Wire& w, const std::string& invite, const std::string& admin);
    Work& work; Key me; std::string name; Code code; std::string pass; std::atomic<bool> stop{false};
    std::mutex m; State state_; std::thread thread;
};
std::string passProof(const std::string& passphrase, const std::string& adminKey);       // slow on purpose
std::string passAnswer(const std::string& proof, const std::string& invite);
std::string packResult(const std::string& out, const std::string& err, const std::vector<std::pair<std::string, std::string>>& files);
struct Unpacked { std::string out, err; std::vector<std::pair<std::string, std::string>> files; };
Unpacked unpackResult(const std::string& squeezed);
std::string today();
}
