// Command layer and IPC tests: handshake, limits, consent, idempotency, races, cursors, redaction.
#include "ipc.hpp"
#include <fstream>
#include <iostream>
#include <mutex>
using namespace crane;

static int seq = 0;
static json req(const std::string& cmd, json params = json::object(), json extra = json::object()) {
    json r = {{"v", 1}, {"request_id", "r" + std::to_string(++seq)}, {"command", cmd}, {"params", params}};
    for (auto& [k, v] : extra.items()) r[k] = v;
    return r;
}
static json ok(ipc::Client& c, json r) {
    auto reply = c.call(r);
    require(reply["ok"].get<bool>(), ("expected success: " + reply.dump()).c_str());
    return reply["result"];
}
static std::string code(ipc::Client& c, json r) {
    auto reply = c.call(r);
    require(!reply["ok"].get<bool>(), ("expected failure: " + reply.dump()).c_str());
    return reply["error"]["code"];
}
static void until(ipc::Client& c, const std::function<bool(const json&)>& pred, const char* what) {
    auto deadline = Clock::now() + 30s;
    for (;;) {
        auto s = ok(c, req("status"));
        if (pred(s)) return;
        require(Clock::now() < deadline, (std::string("timed out: ") + what + " " + s.dump()).c_str());
        std::this_thread::sleep_for(5ms);
    }
}
static void write(const fs::path& p, size_t n) {
    fs::create_directories(p.parent_path());
    std::string data(n, 'x');
    std::ofstream(p, std::ios::binary).write(data.data(), data.size());
}

int main() {
    std::cout << std::unitbuf;
    if (sodium_init() < 0) return 1;
    rtcInitLogger(RTC_LOG_ERROR, nullptr); rtcPreload();
    try {
        auto base = fs::canonical(fs::temp_directory_path()) / ("CraneEngine-" + std::to_string(randombytes_random()));
        fs::create_directory(base);
        write(base / "src" / "small.bin", 50000);
        write(base / "src" / "big.bin", 1);
        fs::resize_file(base / "src" / "big.bin", 512u << 20);   // must still be under way when a busy test machine looks
        std::mutex logLock; std::string logs;
        auto logger = [&](const std::string& l) { std::lock_guard lock(logLock); logs += l + "\n"; };
        Engine ea(base / "a", logger), eb(base / "b", logger);
        ipc::Server sa(ea, base / "a"), sb(eb, base / "b");
        ipc::Client a(base / "a"), b(base / "b");

        // Handshake, framing and limits
        require(a.version() == 1, "negotiated version");
        try { ipc::Server again(ea, base / "a"); require(false, "second server accepted"); } catch (const std::runtime_error& e) {
            require(std::string(e.what()).find("already running") != std::string::npos, "second server message"); }
        auto expectFail = [&](auto make, const char* what) {
            try { make(); } catch (const std::runtime_error& e) { require(std::string(e.what()).find(what) != std::string::npos, e.what()); return; }
            throw std::runtime_error(std::string("handshake accepted: ") + what);
        };
        expectFail([&] { ipc::Client c(base / "a", {2, 3}); }, "UNSUPPORTED_VERSION");
        expectFail([&] { ipc::Client c(base / "a", {1}, ipc::profileId(base / "b")); }, "WRONG_PROFILE");
        { ipc::Client c(base / "a", {2, 1}); require(c.version() == 1, "highest common version"); }
        require(json::parse(a.callRaw("{not json"))["error"]["code"] == "INVALID_REQUEST", "malformed json");
        require(code(a, req("nonsense")) == "UNKNOWN_COMMAND", "unknown command");
        require(a.call({{"v", 9}, {"request_id", "x"}, {"command", "status"}})["error"]["code"] == "UNSUPPORTED_VERSION", "request version");
        require(code(a, req("offer", {{"paths", json::array({"relative.txt"})}})) == "INVALID_REQUEST", "relative path");
        { json many = json::array(); for (int i = 0; i < 300; ++i) many.push_back((base / "x").string());
          require(code(a, req("offer", {{"paths", many}})) == "LIMIT_EXCEEDED", "path limit"); }
        {   // an oversized frame is refused without being read, then the link is dropped
            ipc::Client c(base / "a");
            auto reply = json::parse(c.callRaw(std::string(70 * 1024, ' ')));
            require(reply["error"]["code"] == "LIMIT_EXCEEDED", "frame limit");
        }
        require(ok(a, req("status"))["phase"] == "idle" && ok(a, req("jobs"))["jobs"].empty(), "reads change nothing");
        std::cout << "Handshake, framing and limits OK\n";

        // Connect two engines through commands only
        ok(a, req("host", {{"name", "Alice"}, {"address", "127.0.0.1"}}, {{"idempotency_key", "host-1"}}));
        std::string invite;
        until(a, [&](const json& s) { if (s.contains("code")) invite = s["code"]; return s["phase"] == "waiting" && !invite.empty(); }, "host waiting");
        ok(b, req("join", {{"name", "Bob"}, {"code", invite}}));
        until(a, [](const json& s) { return s["phase"] == "approval"; }, "approval");
        {   // noninteractive consent: no change without confirm, and the review identifies what is approved
            auto reply = a.call(req("approve"));
            require(reply["error"]["code"] == "APPROVAL_REQUIRED" && reply["error"]["review"]["peer"] == "Bob" &&
                    reply["error"]["review"].contains("review_id"), "approval review");
            require(ok(a, req("status"))["phase"] == "approval", "approval changed without confirm");
        }
        ok(a, req("approve", {{"confirm", true}}));
        until(a, [](const json& s) { return s["phase"] == "online"; }, "A online");
        until(b, [](const json& s) { return s["phase"] == "online"; }, "B online");
        require(logs.find(invite) == std::string::npos, "join code leaked into logs");
        require(logs.find("[redacted]") != std::string::npos, "redaction missing");
        std::cout << "Connect, consent review and redacted logs OK\n";

        // Idempotency
        {
            json first = ok(a, req("offer", {{"paths", json::array({(base / "src" / "small.bin").string()})}}, {{"idempotency_key", "offer-1"}}));
            auto replay = a.call(req("offer", {{"paths", json::array({(base / "src" / "small.bin").string()})}}, {{"idempotency_key", "offer-1"}}));
            require(replay["ok"] && replay["replayed"] == true && replay["result"] == first, "replay returns the first result");
            require(code(a, req("offer", {{"paths", json::array({(base / "src" / "big.bin").string()})}}, {{"idempotency_key", "offer-1"}})) == "KEY_REUSED", "key reuse");
            // The offer is answered just before its job is recorded, so wait for the record, then for a second one not to come.
            auto offered = [&] { return ok(a, req("jobs", {{"state", "offered"}}))["jobs"].size(); };
            for (auto end = Clock::now() + 10s; !offered() && Clock::now() < end;) std::this_thread::sleep_for(5ms);
            std::this_thread::sleep_for(100ms);
            auto count = offered();
            require(count == 1, ("expected one job for a repeated submission, found " + std::to_string(count)).c_str());
        }
        // B sees one pending job. Two clients race to accept it.
        json pending;
        until(b, [&](const json& s) { pending = s["incoming"]; return !pending.is_null() && pending["pending"] == true && !pending["id"].get<std::string>().empty(); }, "pending offer");
        std::string job = pending["id"];
        require(code(b, req("accept", {{"job", job}})) == "APPROVAL_REQUIRED", "accept without confirm");
        require(code(b, req("accept", {{"job", job, }, {"confirm", true}}, {{"expected_revision", 999}})) == "STALE_REVISION", "stale revision");
        {
            ipc::Client b2(base / "b");
            std::string r1, r2;
            auto accept = [&](ipc::Client& c, std::string& out) {
                auto reply = c.call(req("accept", {{"job", job}, {"confirm", true}}));
                out = reply["ok"].get<bool>() ? "ok" : reply["error"]["code"].get<std::string>();
            };
            std::thread t1([&] { accept(b, r1); }), t2([&] { accept(b2, r2); });
            t1.join(); t2.join();
            require((r1 == "ok") != (r2 == "ok"), ("exactly one decision must win: " + r1 + "/" + r2).c_str());
            require(r1 == "ok" ? r2 == "CONFLICT" : r1 == "CONFLICT", "loser is told it lost");
        }
        until(a, [](const json& s) { return s["outgoing"].is_null(); }, "delivery finished");
        until(b, [](const json& s) { return s["incoming"].is_null(); }, "delivery received");
        {
            auto done = ok(a, req("jobs", {{"state", "completed"}}))["jobs"];
            require(done.size() == 1 && done[0]["id"] == ok(a, req("job", {{"id", done[0]["id"]}}))["job"]["id"], "completed job");
            require(ok(a, req("job", {{"id", done[0]["id"]}}))["recipients"][0]["outcome"] == "delivered", "recipient outcome");
        }
        std::cout << "Idempotency, stale revision and decision race OK\n";

        // Observer recovery from an event cursor
        {
            ipc::Client watcher(base / "a");
            auto first = ok(watcher, req("events", {{"after", 0}}));
            int64_t cursor = first["cursor"];
            require(first["events"].size() >= 3 && cursor > 0, "initial events");
            for (size_t i = 1; i < first["events"].size(); ++i) require(first["events"][i]["seq"] > first["events"][i - 1]["seq"], "ordered");
        }   // the observer vanishes here
        int64_t cursor = ok(a, req("events", {{"after", 0}}))["cursor"];
        write(base / "src" / "second.bin", 1000);
        ok(a, req("offer", {{"paths", json::array({(base / "src" / "second.bin").string()})}}));
        {
            ipc::Client back(base / "a");   // reconnect from the last seen position
            auto news = ok(back, req("events", {{"after", cursor}, {"wait_ms", 5000}}));
            require(!news["events"].empty() && news["events"][0]["seq"] > cursor, "missed events after reconnect");
            require(code(back, req("events", {{"after", 999999}})) == "CURSOR_EXPIRED", "cursor expiry");
            auto reply = back.call(req("events", {{"after", 999999}}));
            require(reply["error"].contains("snapshot") && reply["error"].contains("cursor"), "snapshot offered on expiry");
        }
        until(b, [](const json& s) { return !s["incoming"].is_null() && s["incoming"]["pending"] == true; }, "second offer");
        ok(b, req("decline", {{"job", ok(b, req("status"))["incoming"]["id"]}}));
        until(a, [](const json& s) { return s["outgoing"].is_null(); }, "second declined");
        std::cout << "Observer cursor recovery OK\n";

        // A client cancels a job the desktop path started
        {
            ea.worker().offer({base / "src" / "big.bin"});                   // what the GUI does
            json p2;
            until(b, [&](const json& s) { p2 = s["incoming"]; return !p2.is_null() && p2["pending"] == true && p2["title"] == "big.bin"; }, "big offered");   // not the one just declined
            auto shown = eb.worker().get();
            require(eb.worker().accept(shown.in.items, {}).get(), ("acceptance refused, B showed " + p2.dump() + " then " + shown.in.title).c_str());   // GUI accepts
            until(a, [](const json& s) { return !s["outgoing"].is_null() && s["outgoing"]["done"].get<uint64_t>() > 0; }, "big in flight");
            std::string id = ok(a, req("status"))["outgoing"]["id"];
            require(!id.empty(), "GUI job has an engine id");
            ok(a, req("cancel", {{"job", id}}));
            until(a, [](const json& s) { return s["outgoing"].is_null(); }, "cancelled");
            auto rec = ok(a, req("job", {{"id", id}}))["job"];
            require(rec["state"] == "cancelled", "cancelled state");
            require(code(a, req("cancel", {{"job", id}})) == "CONFLICT", "cancel after the fact");
        }
        std::cout << "CLI-style cancel of a GUI job OK\n";
        ok(a, req("close"));
        until(a, [](const json& s) { return s["phase"] == "idle"; }, "closed");
        std::error_code ec; fs::remove_all(base, ec);
    } catch (const std::exception& e) {
        std::cerr << "FAILED: " << e.what() << "\n"; return 1;
    }
    return 0;
}
