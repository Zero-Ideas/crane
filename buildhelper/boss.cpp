#include "boss.hpp"
#include <algorithm>

namespace bh {
namespace {
void put(std::string& s, uint32_t n) { s.append((const char*)&n, 4); }
void put(std::string& s, const std::string& t) { put(s, (uint32_t)t.size()); s += t; }
constexpr int FromHere = 3, FromEach = 3, Seeds = 8;           // downloads of a compiler at once: from this computer, from a helper; helpers that pass it on
std::string cut(const json& j, const char* k, size_t n) { return j.contains(k) && j[k].is_string() ? j[k].get<std::string>().substr(0, n) : ""; }
}
json Network::wire(const std::function<std::string(const std::string&)>& hide) const {
    json ms = json::object(), is = json::array();
    for (auto& [k, x] : members) ms[k] = {{"name", x.name}, {"since", x.since}, {"blocked", x.blocked}};
    for (auto& i : invitations) is.push_back({{"token", hide(i.token)}, {"label", i.label}, {"left", i.left}, {"until", i.until}});
    return {{"title", title}, {"secret", hide(secret)}, {"pass", passProof.empty() ? "" : hide(passProof)}, {"pub", hex(admin.pub)}, {"sec", hide(admin.sec)}, {"approval", approval}, {"anyMath", anyMath}, {"sendTools", sendTools}, {"members", ms}, {"invitations", is}};
}
Network Network::read(const json& j, const std::function<std::string(const std::string&)>& show) {
    Network n; n.title = j.at("title"); n.secret = show(j.at("secret")); auto p = j.value("pass", ""); if (!p.empty()) n.passProof = show(p);
    n.admin.pub = unhex(j.at("pub")); n.admin.sec = show(j.at("sec")); n.approval = j.value("approval", true); n.anyMath = j.value("anyMath", false); n.sendTools = j.value("sendTools", true);
    for (auto& [k, x] : j.at("members").items()) n.members[k] = {x.value("name", ""), x.value("since", int64_t(0)), x.value("blocked", false)};
    for (auto& x : j.at("invitations")) n.invitations.push_back({show(x.at("token")), x.value("label", ""), x.value("left", 0), x.value("until", int64_t(0))});
    need(n.secret.size() == 10 && n.admin.sec.size() == 64, "The saved network is damaged"); return n;
}

Boss::Boss(fs::path h, Files& f) : home(std::move(h)), files(f), loaders(std::make_unique<Pool>(3)) {
    if (auto t = slurp(home / "warm.json")) { auto j = json::parse(*t, nullptr, false); if (j.is_object()) for (auto& [k, v] : j.items()) if (v.is_array()) for (auto& p : v) if (p.is_string()) tools_[k].warm.insert(p.get<std::string>()); }
    thread = std::thread([this] { run(); });
}
Boss::~Boss() {
    { std::lock_guard l(m); stop = true; for (auto* list : {&queue}) for (auto& j : *list) { j->cancelled = true; j->cv.notify_all(); } }
    wake.notify_all(); thread.join(); loaders.reset();
    json j = json::object(); for (auto& [k, t] : tools_) j[k] = t.warm; try { spill(home / "warm.json", j.dump()); } catch (...) {}
}
void Boss::network(std::optional<Network> n) {
    std::lock_guard l(m); bool same = net && n && net->secret == n->secret && net->admin.pub == n->admin.pub;
    net = std::move(n); if (!same) { door.reset(); doorOpen = false; for (auto& h : helpers) h.note = "closed"; } stirred = true; wake.notify_all();
}
std::optional<Network> Boss::network() { std::lock_guard l(m); return net; }
void Boss::homePlaces(int n) { std::lock_guard l(m); homeSlots = std::max(1, n); stirred = true; wake.notify_all(); }
void Boss::tools(const Toolchain& t) { std::lock_guard l(m); auto& x = tools_[t.id]; if (x.list.is_null()) { x.list = t.wire(); x.dirty = true; for (auto& f : t.files) files.remember(f.hash, t.folder + "\\" + f.name); } }

void Boss::warm(const std::string& id, const std::vector<std::string>& paths) { std::lock_guard l(m); auto& t = tools_[id]; for (auto& p : paths) if (t.warm.size() < 5000 && t.warm.insert(p).second) t.dirty = true; }

std::shared_ptr<Boss::Job> Boss::add(std::shared_ptr<Job> j) { std::lock_guard l(m); j->id = ++nextId; j->since = Clock::now(); queue.push_back(j); stirred = true; wake.notify_all(); return j; }
bool Boss::wait(Job& j, std::chrono::milliseconds d) { std::unique_lock l(m); return j.cv.wait_for(l, d, [&] { return j.state >= Job::Home || j.cancelled; }) && (j.state >= Job::Home || j.cancelled); }
void Boss::drop(Job& j) { std::lock_guard l(m); j.cancelled = true; if (j.state == Job::Home) --homeBusy; stirred = true; wake.notify_all(); }
void Boss::homeDone(double s) { std::lock_guard l(m); --homeBusy; auto& h = hour(); h["home"] = h.value("home", 0) + 1; h["homeSeconds"] = h.value("homeSeconds", 0.0) + s; stirred = true; wake.notify_all(); }
void Boss::cached() { std::lock_guard l(m); auto& h = hour(); h["cached"] = h.value("cached", 0) + 1; }
Tally& Boss::tally(const std::string& k) { return tallies[k][today()]; }
json& Boss::hour() { auto& h = hours[std::to_string(now() / 3600)]; if (h.is_null()) { h = json::object(); while (hours.size() > 24 * 14) hours.erase(hours.begin()); } return h; }

void Boss::finish(std::shared_ptr<Job> j, Job::State s, const std::string& why) {
    j->state = s; j->why = why; auto& h = hour(); auto w = seconds((s == Job::Done ? j->sent : Clock::now()) - j->since);
    h["waited"] = h.value("waited", 0.0) + w; h["count"] = h.value("count", 0) + 1; j->cv.notify_all();
}
bool Boss::fits(const Helper& h, const Job& j) const {
    if (!h.approved || j.avoid.contains(h.key)) return false;
    int places = h.state.value("places", 0);
    // A little more than it can run, so it never waits for the next one to cross the line.
    if (h.running >= (j.program ? places : places + (places + 5) / 6)) return false;
    if (places == 0) return false;
    if (j.program) return h.state.value("programs", false) && (!j.gpu || h.state.value("gpu", false));
    auto t = h.tools.find(j.tool); return t != h.tools.end() && t->second == 3 && (net->anyMath || h.about.value("math", "") == mathPrint());
}
void Boss::send(Helper& h, std::shared_ptr<Job> j) {
    auto head = j->head; head["op"] = "job"; head["job"] = j->id; head["tool"] = j->tool;
    need(head.dump().size() < 50000, "its command is too long");
    std::string fresh, ids; uint32_t count = 0; auto first = (uint32_t)h.table.size();
    for (auto& [p, hash] : j->files) {
        auto [it, added] = h.table.emplace(p + '\0' + hash, first + count);
        if (added) { ++count; put(fresh, p); put(fresh, hash); }
        put(ids, it->second);
    }
    std::string body; put(body, count); body += fresh; put(body, (uint32_t)j->files.size()); body += ids;
    h.wire->send(head, std::make_shared<const std::string>(squeeze(body)));
    ++h.running; h.jobs.insert(j->id); j->state = Job::Sent; j->sent = Clock::now(); j->helper = h.name; away[j->id] = j;
}
// Gives out what can be given out. Other computers come first: this one has the build itself, and the linking, to do.
void Boss::hand() {
    bool full = false;
    for (auto it = queue.begin(); it != queue.end();) {
        auto j = *it;
        if (j->cancelled) { it = queue.erase(it); continue; }
        Helper* best = nullptr; double most = -1;
        if (!j->homeOnly && !(full && !j->program) && net) for (auto& h : helpers) if (fits(h, *j)) {
            double free = 1 - double(h.running) / std::max(1, h.state.value("places", 1)); if (free > most) { most = free; best = &h; }
        }
        if (best) {
            try { send(*best, j); it = queue.erase(it); continue; } catch (const std::exception& e) { j->homeOnly = true; j->why = e.what(); }
        } else if (!j->program && !j->homeOnly) full = true;    // the next compile finds no place either
        if (homeBusy < homeSlots) { ++homeBusy; auto why = j->why; finish(j, Job::Home, why); it = queue.erase(it); continue; }
        if (full && homeBusy >= homeSlots) { ++it; if (!j->program) break; continue; }
        ++it;
    }
}
void Boss::offer(Helper& h) {
    if (!h.approved || !net->sendTools) return;
    for (auto& [id, t] : tools_) {
        if (t.list.is_null() || h.tools[id] || !(net->anyMath || h.about.value("math", "") == mathPrint())) continue;
        int here = 0, seeds = 0; Helper* from = nullptr; int least = FromEach;
        for (auto& o : helpers) { auto s = o.tools.find(id); if (s != o.tools.end() && s->second == 1) ++here; if (o.seed.contains(id)) ++seeds; }
        for (auto& o : helpers) if (o.seed.contains(id) && !o.seed[id].empty()) { int n = 0; for (auto& x : helpers) if (x.tools[id] == 2 && x.from[id] == o.key) ++n; if (n < least) { least = n; from = &o; } }
        if (!from && here >= FromHere) continue;
        if (t.dirty) {                                         // the list, with the system's headers this compiler was seen to read
            auto list = t.list; auto warm = json::array();
            for (auto& p : t.warm) { try { auto x = files.hash(p); std::error_code ec; auto n = fs::file_size(path(p), ec); if (!x.empty() && !ec) warm.push_back({"", hex(x), n}); } catch (const std::exception&) {} }
            list["warm"] = warm; t.text = squeeze(list.dump()); t.dirty = false;
        }
        json j = {{"op", "tool"}, {"seed", seeds < Seeds}}; if (from) { j["from"] = from->seed[id]; h.from[id] = from->key; }
        h.wire->send(j, std::make_shared<const std::string>(t.text)); h.tools[id] = from ? 2 : 1;
    }
}
void Boss::welcome(Helper& h) { h.approved = true; h.wire->limit = 700u << 20; h.wire->send({{"op", "welcome"}, {"title", net->title}}); }
void Boss::admit(Helper& h, const json& j) {
    auto no = [&](const std::string& why) { h.wire->send({{"op", "no"}, {"why", why}}); h.note = "refused"; h.since = Clock::now(); };
    auto key = unhex(cut(j, "key", 64));
    if (h.said || !signedBy(key, "Build Helper hello\n" + h.invite, unhex(cut(j, "sig", 128)))) throw std::runtime_error("Not signed");
    h.said = true; h.key = hex(key); h.name = cut(j, "name", 60); for (auto& c : h.name) if ((unsigned char)c < 32) c = ' '; if (h.name.empty()) h.name = "Computer";
    for (auto* k : {"math", "processor", "windows", "gpu", "cuda", "gpuKind"}) h.about[k] = cut(j, k, 100);
    for (auto* k : {"threads", "memory", "gpuMemory"}) h.about[k] = j.contains(k) && j[k].is_number() ? j[k] : json(0);
    if (j.value("v", 0) != 1) return no("This computer and the admin's have different versions of Build Helper");
    auto it = net->members.find(h.key);
    if (it != net->members.end() && it->second.blocked) return no("The admin removed this computer");
    for (auto& o : helpers) if (&o != &h && o.key == h.key) o.note = "closed";    // it came back before the old connection ended
    if (it == net->members.end()) {
        if (!net->passProof.empty() && cut(j, "pass", 64) != hex(passAnswer(net->passProof, h.invite))) return no("The passphrase is missing or wrong");
        bool in = !net->approval; auto token = unhex(cut(j, "invitation", 20));
        if (!token.empty()) for (auto& i : net->invitations) if (i.token == token && i.left > 0 && (!i.until || i.until > now())) { --i.left; in = true; break; }
        if (!in) { h.wire->send({{"op", "wait"}, {"title", net->title}}); return; }
        net->members[h.key] = {h.name, now(), false}; if (changed) loaders->add(changed);
    } else if (it->second.name != h.name) { it->second.name = h.name; if (changed) loaders->add(changed); }
    welcome(h);
}
void Boss::message(Helper& h, json j, std::string body) {
    auto op = j.value("op", "");
    if (op == "hello") return admit(h, j);
    if (!h.approved) return;
    if (op == "state") {
        h.state = {{"places", std::clamp(j.value("places", 0), 0, 1024)}, {"busy", j.value("busy", 0)}, {"use", j.value("use", 0.0)}, {"pause", cut(j, "pause", 100)}, {"programs", j.value("programs", false)}, {"gpu", j.value("gpu", false)}}; return;
    }
    if (op == "need") { need(body.size() % 32 == 0 && h.owed.size() < 200000, "Unexpected data"); for (size_t i = 0; i < body.size(); i += 32) h.owed.push_back(body.substr(i, 32)); return; }
    if (op == "have") { auto id = cut(j, "tool", 32); if (tools_.contains(id)) { h.tools[id] = 3; h.from.erase(id); if (auto s = cut(j, "seed", 60); !s.empty()) h.seed[id] = s; } return; }
    if (op == "done") {
        auto id = j.at("job").get<uint64_t>(); if (!h.jobs.erase(id)) return;
        --h.running; auto it = away.find(id); if (it == away.end()) return;
        auto job = it->second; away.erase(it); if (job->cancelled) return;
        auto& t = tally(h.key); auto& hr = hour(); double cpu = std::clamp(j.value("cpu", 0.0), 0.0, 1e6);
        if (j.value("ok", false)) {
            t.jobs++; t.cpu += cpu; hr["remote"] = hr.value("remote", 0) + 1; hr["remoteSeconds"] = hr.value("remoteSeconds", 0.0) + cpu;
            job->answer = std::move(j); job->body = std::move(body); finish(job, Job::Done); return;
        }
        job->why = cut(j, "why", 400);
        if (j.value("fault", false)) { t.failed++; job->avoid.insert(h.key); if (++job->tries >= 3) job->homeOnly = true; }
        else job->homeOnly = true;                             // the compiler has something to say: it says it at home
        job->state = Job::Waiting; queue.push_front(job);
    }
}
void Boss::lose(Helper& h) {
    for (auto id : h.jobs) if (auto it = away.find(id); it != away.end()) { auto j = it->second; away.erase(it); if (j->cancelled) continue; if (++j->tries >= 3) j->homeOnly = true; j->state = Job::Waiting; j->why = h.name + " went away"; queue.push_front(j); }
    // Whoever was fetching a compiler from it asks this computer by itself; count it that way.
    for (auto& o : helpers) for (auto& [id, k] : o.from) if (k == h.key && o.tools[id] == 2) o.tools[id] = 1;
}
bool Boss::tend(Helper& h) {
    need(h.note != "closed", "Closed"); need(h.note != "refused" || Clock::now() - h.since < 5s, "Refused"); need(h.said || Clock::now() - h.since < 30s, "It never said who it is");
    bool moved = h.wire->tick();
    for (auto it = h.jobs.begin(); it != h.jobs.end();) {     // jobs nobody waits for any more
        auto a = away.find(*it); if (a != away.end() && a->second->cancelled) { h.wire->send({{"op", "cancel"}, {"job", *it}}); away.erase(a); } ++it;
    }
    while (!h.owed.empty() && h.loading < 24 && h.wire->waiting() < (12u << 20)) {
        auto x = h.owed.front(); h.owed.pop_front(); moved = true;
        Bytes had; for (auto& r : recent) if (r.first == x) { had = r.second; break; }
        if (had) { h.wire->send({{"op", "blob"}, {"h", hex(x)}}, had); continue; }
        ++h.loading;
        loaders->add([this, to = &h, key = h.key, x] {
            Bytes data; auto p = files.pathOf(x);
            if (!p.empty()) if (auto t = slurp(path(p)); t && hashOf(*t) == x) data = std::make_shared<const std::string>(squeeze(*t));
            { std::lock_guard l(loadedMutex); loaded.push_back({to, key, x, data}); } wake.notify_all();
        });
    }
    auto s = h.wire->sent, r = h.wire->received; if (h.approved && (s != h.sent || r != h.received)) { auto& t = tally(h.key); t.sent += s - h.sent; t.received += r - h.received; h.sent = s; h.received = r; }
    return moved;
}
bool Boss::visitors() {
    if (!net) return false;
    if (!door) door = std::make_unique<Door>(Code{net->secret, printOf(net->admin.pub), ""}, net->admin);
    bool moved = door->tick(); doorOpen = door->open(); doorTrouble = door->trouble();
    std::string invite;
    while (auto w = door->next(invite)) {
        moved = true; size_t strangers = 0; for (auto& h : helpers) strangers += !h.approved;
        if (strangers >= 64 || helpers.size() >= 300) continue;
        helpers.emplace_back(); auto& h = helpers.back(); h.wire = std::move(w); h.invite = invite;
        h.wire->got = [this, &h](json j, std::string b) { message(h, std::move(j), std::move(b)); };
    }
    return moved;
}
void Boss::run() {
    crane::FastTimer timer;
    std::unique_lock l(m);
    while (!stop) {
        bool moved = std::exchange(stirred, false);
        try { if (visitors()) moved = true; } catch (const std::exception& e) { doorTrouble = e.what(); }
        { std::vector<Loaded> list; { std::lock_guard g(loadedMutex); list.swap(loaded); }
          for (auto& x : list) for (auto& h : helpers) if (&h == x.to && h.key == x.key) {
              moved = true; if (h.loading) --h.loading; if (!x.data) { h.wire->send({{"op", "gone"}, {"h", hex(x.h)}}); continue; }
              h.wire->send({{"op", "blob"}, {"h", hex(x.h)}}, x.data, x.data->size() > (1u << 20));
              if (x.data->size() < (4u << 20)) { recentBytes += x.data->size(); recent.push_back({x.h, x.data}); while (recentBytes > (64u << 20)) { recentBytes -= recent.front().second->size(); recent.pop_front(); } }
          } }
        for (auto it = helpers.begin(); it != helpers.end();) {
            try { if (tend(*it)) moved = true; if (it->approved) offer(*it); ++it; }
            catch (const std::exception&) { lose(*it); it = helpers.erase(it); moved = true; }
        }
        hand();
        bool busy = !queue.empty() || !away.empty(); for (auto& h : helpers) if (h.loading || h.wire->waiting()) busy = true;
        timer.set(busy);
        if (!moved) wake.wait_for(l, helpers.empty() && !door ? 200ms : busy ? 1ms : 15ms); else { l.unlock(); std::this_thread::yield(); l.lock(); }
    }
    helpers.clear(); door.reset();
}
void Boss::approve(const std::string& k) { { std::lock_guard l(m); if (!net) return; for (auto& h : helpers) if (h.key == k && h.said && !h.approved) { net->members[k] = {h.name, now(), false}; welcome(h); } if (auto it = net->members.find(k); it != net->members.end()) it->second.blocked = false; stirred = true; } if (changed) changed(); }
void Boss::block(const std::string& k) { { std::lock_guard l(m); if (!net) return; auto& x = net->members[k]; x.blocked = true; for (auto& h : helpers) if (h.key == k) { if (x.name.empty()) x.name = h.name; h.wire->send({{"op", "no"}, {"why", "The admin removed this computer"}}); h.note = "refused"; h.since = Clock::now(); h.approved = false; } stirred = true; } if (changed) changed(); }
void Boss::forget(const std::string& k) { { std::lock_guard l(m); if (!net) return; net->members.erase(k); for (auto& h : helpers) if (h.key == k) h.note = "closed"; } if (changed) changed(); }
int Boss::suggested() {
    std::lock_guard l(m); int n = homeSlots; if (net) for (auto& h : helpers) if (h.approved) { int p = h.state.value("places", 0); n += p + (p + 5) / 6; } return std::min(n + 2, 1000);
}
json Boss::state() {
    std::lock_guard l(m); json out = {{"waiting", queue.size()}, {"away", away.size()}, {"homeBusy", homeBusy}, {"homePlaces", homeSlots}};
    if (!net) return out;
    out["open"] = doorOpen; out["trouble"] = doorTrouble; json list = json::array(); std::set<std::string> here;
    for (auto& h : helpers) if (h.said && h.note.empty()) {
        here.insert(h.key); json j = h.about; j["key"] = h.key; j["name"] = h.name; j["online"] = true; j["approved"] = h.approved; j["state"] = h.state; j["running"] = h.running; j["rtt"] = h.wire->rtt();
        bool same = h.about.value("math", "") == mathPrint(); j["sameMath"] = same; int ready = 0, fetching = 0; for (auto& [i, t] : h.tools) (t == 3 ? ready : fetching) += t != 0; j["tools"] = ready; j["fetching"] = fetching; list.push_back(j);
    }
    for (auto& [k, x] : net->members) if (!here.contains(k)) list.push_back({{"key", k}, {"name", x.name}, {"online", false}, {"approved", !x.blocked}, {"blocked", x.blocked}});
    for (auto& j : list) { Tally all, day; auto& t = tallies[j["key"]]; for (auto& [d, x] : t) { all.add(x); if (d == today()) day = x; } j["today"] = day.wire(); j["total"] = all.wire(); }
    out["helpers"] = list; return out;
}
json Boss::statistics() {
    std::lock_guard l(m); json t = json::object(); for (auto& [k, days] : tallies) for (auto& [d, x] : days) if (x.jobs || x.failed || x.sent) t[k][d] = x.wire(); return {{"hours", hours}, {"helpers", t}};
}
void Boss::statistics(const json& j) {
    std::lock_guard l(m); if (!j.is_object()) return; if (j.contains("hours") && j["hours"].is_object()) hours = j["hours"];
    if (j.contains("helpers") && j["helpers"].is_object()) for (auto& [k, days] : j["helpers"].items()) for (auto& [d, x] : days.items()) tallies[k][d] = Tally::read(x);
}
}
