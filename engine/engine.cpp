#include "engine.hpp"

namespace crane {
namespace {
struct Fail {
    std::string code, message;
    bool retryable = false;
    json extra;
};
const char* phaseName(View::Phase p) {
    switch (p) {
        case View::Idle: return "idle"; case View::Starting: return "starting"; case View::Waiting: return "waiting";
        case View::Joining: return "joining"; case View::Approval: return "approval"; case View::Connecting: return "connecting";
        case View::Online: return "online";
    }
    return "unknown";
}
std::string hashHex(const std::string& s) {
    unsigned char d[16]; char hex[33];
    crypto_generichash(d, sizeof d, (const unsigned char*)s.data(), s.size(), nullptr, 0);
    sodium_bin2hex(hex, sizeof hex, d, sizeof d);
    return hex;
}
json jobJson(const JobRecord& j) {
    return {{"id", j.id}, {"session", j.session}, {"delivery", j.delivery}, {"direction", j.direction}, {"title", j.title},
            {"entries", j.entries}, {"total", j.total}, {"state", j.state}, {"revision", j.revision},
            {"location", j.location}, {"created", j.created}, {"updated", j.updated}};
}
json eventJson(const EventRecord& e) {
    return {{"seq", e.seq}, {"job", e.job}, {"state", e.state}, {"reason", e.reason}, {"ts", e.ts}};
}
std::string str(const json& p, const char* key, bool required = true) {
    auto it = p.find(key);
    if (it == p.end() || it->is_null()) {
        if (required) throw Fail{"INVALID_REQUEST", std::string("Missing parameter: ") + key};
        return {};
    }
    if (!it->is_string()) throw Fail{"INVALID_REQUEST", std::string("Parameter must be text: ") + key};
    auto v = it->get<std::string>();
    if (v.size() > Engine::MaxString) throw Fail{"LIMIT_EXCEEDED", std::string("Parameter too long: ") + key};
    return v;
}
int64_t integer(const json& p, const char* key, int64_t fallback, int64_t lo, int64_t hi) {
    auto it = p.find(key);
    if (it == p.end() || it->is_null()) return fallback;
    if (!it->is_number_integer()) throw Fail{"INVALID_REQUEST", std::string("Parameter must be a whole number: ") + key};
    auto v = it->get<int64_t>();
    if (v < lo || v > hi) throw Fail{"LIMIT_EXCEEDED", std::string("Parameter out of range: ") + key};
    return v;
}
bool applied(std::future<bool> f) {
    if (f.wait_for(10s) != std::future_status::ready) throw Fail{"BUSY", "The engine did not respond in time", true};
    try { return f.get(); }
    catch (const std::future_error&) { throw Fail{"UNAVAILABLE", "The engine is shutting down", true}; }
    catch (const std::exception& e) { throw Fail{"FAILED", e.what()}; }
}
}

json Engine::redact(json v) {
    if (v.is_object()) {
        for (auto& [k, x] : v.items()) {
            if (k == "code" || k == "reply" || k == "invite" || k == "secret" || k == "token") x = "[redacted]";
            else x = redact(x);
        }
    } else if (v.is_array()) for (auto& x : v) x = redact(x);
    return v;
}

Engine::Engine(fs::path home, std::function<void(const std::string&)> log) : worker_(home), home_(std::move(home)), log_(std::move(log)) {}

json Engine::status() {
    auto v = worker_.get();
    auto live = worker_.live();
    auto describe = [&](const View::Job& j, bool incoming) -> json {
        if (!j) return nullptr;
        std::string id;
        for (auto& l : live) if (l.items == j.items && l.incoming == incoming) id = l.id;
        std::optional<JobRecord> rec = id.empty() ? std::nullopt : worker_.job(id);
        return {{"id", id}, {"revision", rec ? rec->revision : 0}, {"title", j.title}, {"entries", j.entries},
                {"total", j.total}, {"done", j.done}, {"confirmed", j.confirmed}, {"speed", j.speed},
                {"pending", j.pending}, {"resume", j.resume}, {"verifying", j.verifying}, {"reused", j.reused}};
    };
    json out = {{"phase", phaseName(v.phase)}, {"peer", v.peer}, {"route", v.route}, {"endpoint", v.endpoint},
                {"error", v.error}, {"notice", v.notice}, {"incoming", describe(v.in, true)}, {"outgoing", describe(v.out, false)},
                {"received", utf8(v.received)}, {"journal", worker_.journalStatus()}};
    if (v.phase == View::Waiting) out["code"] = v.code;   // the host needs it to share. Logs redact it
    if (!v.reply.empty()) out["reply"] = v.reply;          // the joiner sends it back to the host
    if (!v.via.empty()) out["via"] = v.via;
    if (!v.publicAddress.empty()) out["public_address"] = v.publicAddress;
    return out;
}

json Engine::dispatch(const std::string& command, const json& p, const json& request) {
    auto j = worker_.journal();
    auto requireJournal = [&] { if (!j) throw Fail{"UNAVAILABLE", "Job history is unavailable: " + worker_.journalStatus()}; };
    auto expected = [&](const JobRecord& rec) {
        auto it = request.find("expected_revision");
        if (it != request.end() && !it->is_null()) {
            if (!it->is_number_integer()) throw Fail{"INVALID_REQUEST", "expected_revision must be a whole number"};
            if (it->get<uint64_t>() != rec.revision)
                throw Fail{"STALE_REVISION", "The job changed since it was read", true, {{"revision", rec.revision}, {"state", rec.state}}};
        }
    };
    // Find a job the Peer is showing right now, or explain why it cannot be acted on.
    auto liveJob = [&](const std::string& id, const char* what) {
        requireJournal();
        auto rec = j->job(id);
        if (!rec) throw Fail{"NOT_FOUND", "No such job"};
        expected(*rec);
        for (auto& l : worker_.live()) if (l.id == id) return std::make_pair(*rec, l);
        throw Fail{"CONFLICT", std::string("The job can no longer be ") + what + " (state " + rec->state + ")", false, {{"state", rec->state}, {"revision", rec->revision}}};
    };
    auto needConsent = [&](const char* kind, const json& review) {
        if (p.value("confirm", false)) return;
        json r = review; r["kind"] = kind;
        r["review_id"] = hashHex(r.dump());
        throw Fail{"APPROVAL_REQUIRED", "Review and confirm this action", false, {{"review", r}}};
    };

    if (command == "status") return status();
    if (command == "jobs") {
        requireJournal();
        auto state = str(p, "state", false);
        auto limit = (size_t)integer(p, "limit", 50, 1, MaxList);
        json list = json::array();
        auto all = j->jobs();
        for (auto it = all.rbegin(); it != all.rend() && list.size() < limit; ++it)
            if (state.empty() || it->state == state) list.push_back(jobJson(*it));
        return {{"jobs", list}};
    }
    if (command == "job") {
        requireJournal();
        auto rec = j->job(str(p, "id"));
        if (!rec) throw Fail{"NOT_FOUND", "No such job"};
        json recs = json::array();
        for (auto& r : j->recipients(rec->id)) recs.push_back({{"id", r.id}, {"name", r.name}, {"outcome", r.outcome}, {"receipt", r.receipt}});
        return {{"job", jobJson(*rec)}, {"recipients", recs}};
    }
    if (command == "events") {   // watch: resumable from a cursor, optionally waits for news
        requireJournal();
        int64_t after = integer(p, "after", 0, 0, INT64_MAX);
        auto wait = std::chrono::milliseconds(integer(p, "wait_ms", 0, 0, MaxWaitMs));
        auto limit = (size_t)integer(p, "limit", 100, 1, MaxList);
        if (after > j->lastEvent())
            throw Fail{"CURSOR_EXPIRED", "The cursor is not from this history. Start again from the snapshot", false,
                       {{"snapshot", status()}, {"cursor", j->lastEvent()}}};
        auto deadline = Clock::now() + wait;
        std::vector<EventRecord> ev;
        for (;;) {
            ev = j->events(after, limit);
            if (!ev.empty() || Clock::now() >= deadline) break;
            std::this_thread::sleep_for(25ms);
        }
        json list = json::array();
        for (auto& e : ev) list.push_back(eventJson(e));
        return {{"events", list}, {"cursor", ev.empty() ? after : ev.back().seq}};
    }

    std::unique_lock groupLock(groupMutex_,std::defer_lock);
    if(command.rfind("group-",0)==0){
        groupLock.lock();
        requireJournal();
        if(!hub_ && command=="group-list")return {{"sessions",json::array()}};
        if(!hub_ && command!="group-host")throw Fail{"CONFLICT","No group sessions are open"};
        if(!hub_)hub_=std::make_unique<Hub>(home_,Hub::Limits{},j);
        if(command=="group-host"){
            Config cfg{str(p,"name",false),str(p,"broker",false),str(p,"ice",false),str(p,"address",false)};
            if(cfg.name.empty())cfg.name="Guest";
            return {{"session",hub_->open(cfg)}};
        }
        if(command=="group-list"){
            json sessions=json::array();
            for(auto& id:hub_->sessions()){
                auto v=hub_->view(id);
                json row={{"session",id},{"phase",phaseName(v.phase)},{"peer",v.peer},{"error",v.error}};
                if(v.phase==View::Waiting)row["code"]=v.code;
                sessions.push_back(row);
            }
            return {{"sessions",sessions}};
        }
        if(command=="group-answer"){
            auto code=str(p,"code");
            if(code.empty())throw Fail{"INVALID_REQUEST","A reply code is required"};
            try{hub_->answer(str(p,"session"),code);}
            catch(const std::exception& e){throw Fail{"FAILED",e.what()};}
            return {{"applied",true}};
        }
        if(command=="group-approve"||command=="group-close"){
            auto id=str(p,"session");
            auto v=hub_->view(id);
            if(command=="group-close")hub_->close(id);
            else{
                if(v.phase!=View::Approval)throw Fail{"CONFLICT","No request awaiting approval"};
                needConsent("peer",{{"session",id},{"peer",v.peer}});
                hub_->approve(id);
            }
            return {{"applied",true}};
        }
        if(command=="group-cancel"){
            hub_->cancel(str(p,"delivery"),str(p,"session"));
            return {{"applied",true}};
        }
        if(command=="group-status"){
            auto d=hub_->status(str(p,"delivery"));
            static const char* const names[]={"queued","offered","active","completed","declined","cancelled","failed"};
            json rows=json::array();
            for(auto& r:d.recipients)rows.push_back({{"session",r.session},{"peer",r.peer},{"state",names[int(r.state)]},
                {"done",r.done},{"total",r.total},{"receipt",r.receipt},{"error",r.error}});
            return {{"delivery",d.id},{"finished",d.finished},{"recipients",rows}};
        }
    }

    // Mutating commands
    if (command == "host") {
        Config cfg{str(p, "name", false).empty() ? "Guest" : str(p, "name", false), str(p, "broker", false), str(p, "ice", false), str(p, "address", false)};
        if (!applied(worker_.start(cfg))) throw Fail{"CONFLICT", "A tunnel is already open"};
        return {{"applied", true}};
    }
    if (command == "join") {
        Config cfg{str(p, "name", false).empty() ? "Guest" : str(p, "name", false), str(p, "broker", false), str(p, "ice", false), str(p, "address", false)};
        auto code = str(p, "code");
        if (code.empty()) throw Fail{"INVALID_REQUEST", "A join code is required"};
        if (!applied(worker_.start(cfg, code))) throw Fail{"CONFLICT", "A tunnel is already open"};
        return {{"applied", true}};
    }
    if (command == "answer") {
        auto code = str(p, "code");
        if (code.empty()) throw Fail{"INVALID_REQUEST", "A reply code is required"};
        if (!applied(worker_.answer(code))) throw Fail{"CONFLICT", "The tunnel is not waiting for a reply"};
        return {{"applied", true}};
    }
    if (command == "close") { applied(worker_.close()); return {{"applied", true}}; }
    if (command == "approve") {
        auto v = worker_.get();
        if (v.phase != View::Approval) throw Fail{"CONFLICT", "No one is waiting for approval"};
        needConsent("peer", {{"peer", v.peer}});
        if (!applied(worker_.approve())) throw Fail{"CONFLICT", "The request was already decided"};
        return {{"applied", true}};
    }
    if (command == "offer" || command=="group-offer") {
        auto it = p.find("paths");
        if (it == p.end() || !it->is_array() || it->empty()) throw Fail{"INVALID_REQUEST", "paths must be a non-empty list"};
        if (it->size() > MaxPaths) throw Fail{"LIMIT_EXCEEDED", "Too many paths"};
        Paths paths;
        for (auto& x : *it) {
            if (!x.is_string() || x.get<std::string>().size() > MaxString) throw Fail{"INVALID_REQUEST", "Each path must be text"};
            auto path_ = crane::path(x.get<std::string>());
            if (!path_.is_absolute()) throw Fail{"INVALID_REQUEST", "Paths must be absolute"};
            paths.push_back(std::move(path_));
        }
        if(command=="group-offer"){
            auto ids=p.at("sessions").get<std::vector<std::string>>();
            if(ids.empty()||ids.size()>64)throw Fail{"INVALID_REQUEST","Select 1 to 64 recipients"};
            std::sort(ids.begin(),ids.end());
            if(std::adjacent_find(ids.begin(),ids.end())!=ids.end())throw Fail{"INVALID_REQUEST","Duplicate recipient"};
            for(auto& id:ids)if(hub_->view(id).phase!=View::Online)throw Fail{"CONFLICT","Recipient is offline"};
            return {{"delivery",hub_->offer(ids,std::move(paths),true)}};
        }
        if (worker_.get().phase != View::Online) throw Fail{"CONFLICT", "No peer is connected"};
        applied(worker_.offer(std::move(paths)));
        return {{"applied", true}};
    }
    if (command == "accept" || command == "decline" || command == "cancel" || command == "resume") {
        auto id = str(p, "job");
        if (command == "accept") {
            auto [rec, live] = liveJob(id, "accepted");
            if (!live.incoming || rec.state != "offered") throw Fail{"CONFLICT", "Only a pending incoming offer can be accepted", false, {{"state", rec.state}}};
            needConsent("offer", {{"job", id}, {"revision", rec.revision}, {"title", rec.title}, {"entries", rec.entries}, {"total", rec.total}});
            fs::path dest = str(p, "destination", false).empty() ? fs::path{} : crane::path(str(p, "destination", false));
            if (!applied(worker_.accept(live.items, dest))) throw Fail{"CONFLICT", "Another client decided first"};
        } else if (command == "decline") {
            auto [rec, live] = liveJob(id, "declined");
            if (!live.incoming || rec.state != "offered") throw Fail{"CONFLICT", "Only a pending incoming offer can be declined"};
            if (!applied(worker_.cancel(true, live.items))) throw Fail{"CONFLICT", "Another client decided first"};
        } else if (command == "cancel") {
            auto [rec, live] = liveJob(id, "cancelled");
            if (!applied(worker_.cancel(live.incoming, live.items))) throw Fail{"CONFLICT", "Another client decided first"};
        } else {
            auto [rec, live] = liveJob(id, "resumed");
            auto choice = str(p, "decision");
            if (choice != "accept" && choice != "discard") throw Fail{"INVALID_REQUEST", "decision must be accept or discard"};
            if (rec.state != "resume-pending") throw Fail{"CONFLICT", "The job is not waiting for a resume decision"};
            if (choice == "accept")
                needConsent("resume", {{"job", id}, {"revision", rec.revision}, {"title", rec.title}});
            if (!applied(worker_.decideResume(live.incoming, live.items, choice == "accept"))) throw Fail{"CONFLICT", "Another client decided first"};
        }
        return {{"applied", true}};
    }
    throw Fail{"UNKNOWN_COMMAND", "Unknown command: " + command};
}

json Engine::handle(const json& request) {
    json id = request.is_object() && request.contains("request_id") ? request["request_id"] : json(nullptr);
    auto reply = [&](bool ok, json body, bool replayed = false) {
        json r = {{"v", protocol}, {"request_id", id}, {"ok", ok}};
        r[ok ? "result" : "error"] = std::move(body);
        if (replayed) r["replayed"] = true;
        return r;
    };
    std::string command = "?";
    json out;
    try {
        if (!request.is_object()) throw Fail{"INVALID_REQUEST", "A request must be an object"};
        auto version = request.value("v", 0);
        if (version != protocol) throw Fail{"UNSUPPORTED_VERSION", "Supported protocol version: 1", false, {{"supported", json::array({protocol})}}};
        if (!request.contains("request_id") || !request["request_id"].is_string() || request["request_id"].get<std::string>().size() > 128)
            throw Fail{"INVALID_REQUEST", "request_id is required"};
        command = str(request, "command");
        json params = request.contains("params") ? request["params"] : json::object();
        if (!params.is_object()) throw Fail{"INVALID_REQUEST", "params must be an object"};
        static const char* const reads[] = {"status", "jobs", "job", "events","group-list","group-status"};
        bool mutating = std::none_of(std::begin(reads), std::end(reads), [&](const char* r) { return command == r; });
        auto key = request.contains("idempotency_key") && request["idempotency_key"].is_string() ? request["idempotency_key"].get<std::string>() : std::string();
        if (key.size() > 128) throw Fail{"INVALID_REQUEST", "idempotency_key is too long"};
        if (mutating && !key.empty() && worker_.journal()) {
            // Digest ignores consent and request id, so a retry that adds confirm=true is still the same command.
            json canonical = {{"command", command}, {"params", params}, {"expected_revision", request.value("expected_revision", json(nullptr))}};
            canonical["params"].erase("confirm");
            auto digest = hashHex(canonical.dump());
            std::lock_guard lock(mutex);
            if (auto prior = worker_.journal()->command(key)) {
                if (prior->digest != digest) throw Fail{"KEY_REUSED", "The idempotency key was used for a different request"};
                if (std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count() - prior->created > RetryWindowSeconds)
                    throw Fail{"RETRY_EXPIRED", "The retry window has passed. Read the current state and reconcile"};
                out = reply(true, json::parse(prior->result), true);
            } else {
                auto result = dispatch(command, params, request);
                worker_.journal()->saveCommand(key, digest, result.dump());
                out = reply(true, std::move(result));
            }
        } else {
            out = reply(true, dispatch(command, params, request));
        }
    } catch (const Fail& f) {
        json e = {{"code", f.code}, {"message", f.message}, {"retryable", f.retryable}};
        if (!f.extra.is_null()) for (auto& [k, v] : f.extra.items()) e[k] = v;
        out = reply(false, e);
    } catch (const json::exception& e) {
        out = reply(false, {{"code", "INVALID_REQUEST"}, {"message", e.what()}, {"retryable", false}});
    } catch (const std::exception& e) {
        out = reply(false, {{"code", "FAILED"}, {"message", e.what()}, {"retryable", false}});
    }
    if (log_) {
        std::string line = (id.is_string() ? id.get<std::string>() : std::string("-")) + " " + command + " " +
                           (out["ok"].get<bool>() ? "ok" : out["error"]["code"].get<std::string>());
        if (request.is_object() && request.contains("params")) line += " " + redact(request["params"]).dump();
        log_(line);
    }
    return out;
}

std::string Engine::handle(const std::string& frame) {
    if (frame.size() > MaxRequestBytes)
        return json{{"v", protocol}, {"request_id", nullptr}, {"ok", false}, {"error", {{"code", "LIMIT_EXCEEDED"}, {"message", "Request too large"}, {"retryable", false}}}}.dump();
    json request = json::parse(frame, nullptr, false);
    if (request.is_discarded())
        return json{{"v", protocol}, {"request_id", nullptr}, {"ok", false}, {"error", {{"code", "INVALID_REQUEST"}, {"message", "Not valid JSON"}, {"retryable", false}}}}.dump();
    return handle(request).dump();
}
}
