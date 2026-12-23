#pragma once
// The background program: settings, the queue, the helping, and the pipe the launcher and the window talk through.
#include "boss.hpp"

namespace bh {
struct Joined { Code code; std::string pass, title; std::unique_ptr<Hand> hand; };
class Node {
public:
    explicit Node(fs::path home);                              // throws when one runs already
    ~Node();
    void serve();                                              // until quit
    std::function<bool()> leave;                               // asked once a minute: true ends it
    json handle(const json& ask);                              // what the window and the command line ask. Throws with a sentence
private:
    void talk(HANDLE pipe); void compile(HANDLE pipe, const std::string& ask); void program(HANDLE pipe, const std::string& ask);
    bool gone(HANDLE pipe); void here(HANDLE pipe, std::shared_ptr<Boss::Job> j); void home(HANDLE pipe, const std::string& why, const std::string& what);
    void save(); void load(); void join(const std::string& code, const std::string& pass, bool keep); void applyHome(); void saveCounts();
    fs::path dir; Handle single; Files files; std::unique_ptr<Boss> boss; std::unique_ptr<Work> work; std::string workTrouble;
    std::recursive_mutex m; Key me; std::string name; int homePercent = 75; int64_t cacheLimit = 10; std::list<Joined> joined; std::atomic<bool> quit{false};
    std::mutex talked; std::map<std::string, int> missed; std::deque<json> recent; std::atomic<int> talking{0};
    void note(const std::string& what, const std::string& where, double s, const std::string& why = {});
};
std::string ask(const fs::path& home, const std::string& frame);   // one question to the background program. Throws when there is none
json askJson(const fs::path& home, const json& j);
}
