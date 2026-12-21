// cranectl: command line client for the Crane engine. Same handlers as the desktop uses.
//   stdout: machine output (--json) or one summary per command    stderr: progress and prompts
//   exit codes: 0 ok, 1 failed, 2 usage, 3 approval required, 4 conflict or stale, 5 engine not running
#include "ipc.hpp"
#include <csignal>
#include <iostream>
#include <sstream>
#ifdef _WIN32
#include <io.h>
#include <shlobj.h>
#include <windows.h>
#define isatty _isatty
#define fileno _fileno
#else
#include <unistd.h>
#endif
using namespace crane;

namespace {
std::atomic<bool> stopRequested{false};
void onSignal(int) { stopRequested = true; }

fs::path defaultProfile() {
    if (auto* e = std::getenv("CRANE_PROFILE"); e && *e) return path(e);
#ifdef _WIN32
    PWSTR dir = nullptr;
    require(SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &dir)), "Cannot find LocalAppData");
    auto result = fs::path(dir) / "Crane";
    CoTaskMemFree(dir);
    return result;
#elif defined(__APPLE__)
    return fs::path(std::getenv("HOME") ? std::getenv("HOME") : ".") / "Library/Application Support/Crane";
#else
    if (auto* x = std::getenv("XDG_DATA_HOME"); x && *x) return fs::path(x) / "Crane";
    return fs::path(std::getenv("HOME") ? std::getenv("HOME") : ".") / ".local/share/Crane";
#endif
}
std::string randomKey() {
    unsigned char b[12]; char hex[25];
    randombytes_buf(b, sizeof b); sodium_bin2hex(hex, sizeof hex, b, sizeof b);
    return hex;
}
int exitFor(const std::string& code) {
    if (code == "APPROVAL_REQUIRED") return 3;
    if (code == "STALE_REVISION" || code == "CONFLICT" || code == "KEY_REUSED" || code == "CURSOR_EXPIRED" || code == "RETRY_EXPIRED") return 4;
    if (code == "ENGINE_NOT_RUNNING") return 5;
    if (code == "INVALID_REQUEST" || code == "UNKNOWN_COMMAND" || code == "LIMIT_EXCEEDED" || code == "USAGE") return 2;
    return 1;
}
void usage() {
    std::cerr <<
        "usage: cranectl [--profile DIR] [--json] [--yes] [--no-input] <command> [args]\n"
        "  status | jobs [--state S] | job ID | events [--after N] [--wait MS] [--follow]\n"
        "  host [--name N] | join [--name N]   (join code is read from standard input)\n"
        "  answer   the joiner's reply code, read from standard input, completes a direct invitation\n"
        "  approve | offer PATH... | accept ID [--dest DIR] | decline ID | cancel ID\n"
        "  resume ID accept|discard | close | serve\n"
        "  group-host [--name N] | group-list | group-approve SESSION | group-answer SESSION | group-close SESSION\n"
        "  group-offer SESSION[,SESSION...] PATH... | group-status DELIVERY | group-cancel DELIVERY SESSION\n"
        "  --rev N       fail with STALE_REVISION unless the job is still at revision N\n"
        "  --key K       idempotency key. A retry with the same key returns the first result\n"
        "  --ice URI     STUN or TURN server for host, group-host and join. --no-ice disables it\n"
        "  --address IP  IPv4 address for the host's same-network listener\n";
}
struct Options { fs::path profile; bool json = false, yes = false, noInput = false; std::string key; std::optional<uint64_t> rev; std::string ice = DefaultIce; };
}

int main(int argc, char** argv) {
    if (sodium_init() < 0) return 1;
    Options o;
    std::vector<std::string> args;
    std::map<std::string, std::string> flags;
    try {
        o.profile = defaultProfile();
        for (int i = 1; i < argc; ++i) {
            std::string a = argv[i];
            auto value = [&]() { if (i + 1 >= argc) throw std::runtime_error("USAGE: " + a + " needs a value"); return std::string(argv[++i]); };
            if (a == "--json") o.json = true;
            else if (a == "--yes") o.yes = true;
            else if (a == "--no-input") o.noInput = true;
            else if (a == "--profile") o.profile = path(value());
            else if (a == "--key") o.key = value();
            else if (a == "--rev") o.rev = std::stoull(value());
            else if (a == "--ice") o.ice = value();
            else if (a == "--no-ice") o.ice.clear();
            else if (a == "--follow") flags["follow"] = "1";
            else if (a == "--state" || a == "--after" || a == "--wait" || a == "--name" || a == "--dest" || a == "--address") flags[a.substr(2)] = value();
            else if (a == "--help" || a == "-h") { usage(); return 0; }
            else args.push_back(a);
        }
        if (args.empty()) { usage(); return 2; }
    } catch (const std::exception& e) { std::cerr << e.what() << "\n"; return 2; }

    auto emit = [&](const json& reply) {
        if (o.json) { std::cout << reply.dump() << std::endl; return; }
        if (reply["ok"].get<bool>()) std::cout << reply["result"].dump(2) << std::endl;
        else std::cerr << reply["error"].value("code", "FAILED") << ": " << reply["error"].value("message", "") << "\n";
    };
    const std::string cmd = args[0];
    try {
        if (cmd == "serve" || cmd == "--login") {   // --login: what a bootstrap passes at sign-in, as for the launcher
            std::signal(SIGINT, onSignal); std::signal(SIGTERM, onSignal);
            rtcInitLogger(RTC_LOG_ERROR, nullptr); rtcPreload();
            fs::create_directories(o.profile);
            Engine engine(o.profile, [](const std::string& line) { std::cerr << line << std::endl; });   // lines are already redacted
            ipc::Server server(engine, o.profile);
            std::cout << json{{"serving", true}, {"profile", ipc::profileId(o.profile)}}.dump() << std::endl;
            while (!stopRequested) std::this_thread::sleep_for(100ms);
            return 0;
        }
        json params = json::object();
        std::string command = cmd;
        auto need = [&](size_t n) { if (args.size() < n + 1) throw std::runtime_error("USAGE: missing argument"); };
        if (cmd == "jobs" && flags.count("state")) params["state"] = flags["state"];
        else if (cmd == "job") { need(1); params["id"] = args[1]; }
        else if (cmd == "events" || cmd == "watch") {
            command = "events";
            if (flags.count("after")) params["after"] = std::stoll(flags["after"]);
            if (flags.count("wait")) params["wait_ms"] = std::stoll(flags["wait"]);
        } else if (cmd == "host" || cmd=="group-host") {
            if (flags.count("name")) params["name"] = flags["name"];
            if (flags.count("address")) params["address"] = flags["address"];
            params["ice"] = o.ice;
        }
        else if(cmd=="group-list"){}
        else if(cmd=="group-approve"||cmd=="group-close"){need(1);params["session"]=args[1];}
        else if(cmd=="group-status"||cmd=="group-cancel"){
            need(cmd=="group-status"?1:2);params["delivery"]=args[1];
            if(cmd=="group-cancel")params["session"]=args[2];
        }
        else if (cmd == "join" || cmd == "answer" || cmd == "group-answer") {
            if (cmd == "group-answer") { need(1); params["session"] = args[1]; }
            if (cmd == "join") { if (flags.count("name")) params["name"] = flags["name"]; params["ice"] = o.ice; }
            std::string code;
            if (isatty(fileno(stdin))) std::cerr << (cmd == "join" ? "Paste the join code and press Enter: " : "Paste the reply code and press Enter: ");
            std::getline(std::cin, code);
            while (!code.empty() && (code.back() == '\r' || code.back() == ' ')) code.pop_back();
            params["code"] = code;
        } else if (cmd == "offer"||cmd=="group-offer") {
            need(cmd=="offer"?1:2);
            if(cmd=="group-offer"){
                std::istringstream input(args[1]);std::string id;
                while(std::getline(input,id,','))params["sessions"].push_back(id);
            }
            json list = json::array();
            for (size_t i = cmd=="offer"?1:2; i < args.size(); ++i) list.push_back(utf8(fs::absolute(path(args[i])).lexically_normal()));
            params["paths"] = list;
        } else if (cmd == "accept" || cmd == "decline" || cmd == "cancel") {
            need(1); params["job"] = args[1];
            if (flags.count("dest")) params["destination"] = utf8(fs::absolute(path(flags["dest"])));
        } else if (cmd == "resume") { need(2); params["job"] = args[1]; params["decision"] = args[2]; }
        else if (cmd != "status" && cmd != "jobs" && cmd != "approve" && cmd != "close") throw std::runtime_error("USAGE: unknown command " + cmd);
        if (o.yes) params["confirm"] = true;

        static const char* const reads[] = {"status", "jobs", "job", "events","group-list","group-status"};
        bool mutating = std::none_of(std::begin(reads), std::end(reads), [&](const char* r) { return command == r; });
        json req = {{"v", Engine::protocol}, {"request_id", randomKey()}, {"command", command}, {"params", params}};
        if (mutating) req["idempotency_key"] = o.key.empty() ? randomKey() : o.key;
        if (o.rev) req["expected_revision"] = *o.rev;

        std::unique_ptr<ipc::Client> client;
        auto connect = [&] { client = std::make_unique<ipc::Client>(o.profile); };
        connect();
        bool follow = flags.count("follow");
        for (;;) {
            auto reply = client->call(req);
            if (!reply["ok"].get<bool>() && reply["error"].value("code", "") == "APPROVAL_REQUIRED" && !o.noInput &&
                isatty(fileno(stdin)) && !o.yes) {
                std::cerr << "Review required:\n" << reply["error"]["review"].dump(2) << "\nProceed? [y/N] ";
                std::string answer; std::getline(std::cin, answer);
                if (!answer.empty() && (answer[0] == 'y' || answer[0] == 'Y')) { req["params"]["confirm"] = true; req["request_id"] = randomKey(); continue; }
            }
            if (!follow) {
                emit(reply);
                return reply["ok"].get<bool>() ? 0 : exitFor(reply["error"].value("code", ""));
            }
            if (!reply["ok"].get<bool>()) { emit(reply); return exitFor(reply["error"].value("code", "")); }
            for (auto& e : reply["result"]["events"]) {
                std::cout << e.dump() << std::endl;
                if (!o.json) std::cerr << e.value("job", "") << " -> " << e.value("state", "") << "\n";
            }
            req["params"]["after"] = reply["result"]["cursor"];
            req["params"]["wait_ms"] = 10000;
            req["request_id"] = randomKey();
            if (stopRequested) return 0;
        }
    } catch (const std::exception& e) {
        std::string m = e.what();
        std::string code = m.rfind("USAGE", 0) == 0 ? "USAGE" : m.rfind("ENGINE_NOT_RUNNING", 0) == 0 ? "ENGINE_NOT_RUNNING" : "FAILED";
        if (code == "USAGE") { std::cerr << m << "\n"; usage(); return 2; }
        json reply = {{"v", Engine::protocol}, {"request_id", nullptr}, {"ok", false},
                      {"error", {{"code", code}, {"message", code == "ENGINE_NOT_RUNNING" ? "No engine is running for this profile. Start Crane or run 'cranectl serve'" : m}, {"retryable", false}}}};
        emit(reply);
        return exitFor(code);
    }
}
