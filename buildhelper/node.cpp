#include "node.hpp"
#include "pipe.hpp"
#include <sddl.h>
#include <wincrypt.h>

namespace bh {
namespace {
std::string guard(const std::string& s) {                      // so that only this Windows user can read it back
    DATA_BLOB in{(DWORD)s.size(), (BYTE*)s.data()}, out{}; need(CryptProtectData(&in, L"Build Helper", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out), "Windows can't protect the keys: " + systemError());
    std::string r((char*)out.pbData, out.cbData); LocalFree(out.pbData); return hex(r);
}
std::string unguard(const std::string& h) {
    auto s = unhex(h); DATA_BLOB in{(DWORD)s.size(), (BYTE*)s.data()}, out{}; need(!s.empty() && CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out), "The saved keys belong to another Windows user");
    std::string r((char*)out.pbData, out.cbData); LocalFree(out.pbData); return r;
}
std::vector<std::string> strings(const std::string& s) {
    std::vector<std::string> out; for (size_t at = 1; at + 4 <= s.size();) { uint32_t n; std::memcpy(&n, s.data() + at, 4); at += 4; need(n <= s.size() - at, "Damaged request"); out.push_back(s.substr(at, n)); at += n; } return out;
}
std::string doneFrame(uint32_t rc, const std::string& out, const std::string& err) { std::string f = "D"; uint32_t n = (uint32_t)out.size(); f.append((char*)&rc, 4); f.append((char*)&n, 4); return f + out + err; }
std::string leaf(const std::string& p) { auto a = p.find_last_of("\\/"); return a == std::string::npos ? p : p.substr(a + 1); }
}
std::string ask(const fs::path& home, const std::string& frame) {
    Handle p(openPipe(pipeName(home.wstring()), 5000)); std::string r; need(bool(p), "Build Helper isn't running"); need(writeFrame(p.h, frame) && readFrame(p.h, r), "Build Helper stopped answering"); return r;
}
json askJson(const fs::path& home, const json& j) { auto r = json::parse(ask(home, j.dump())); if (r.contains("error")) throw std::runtime_error(r["error"].get<std::string>()); return r; }

Node::Node(fs::path h) : dir(std::move(h)) {
    fs::create_directories(dir); fs::create_directories(dir / "c");
    single = Handle(CreateMutexW(nullptr, TRUE, (L"Local\\" + pipeName(dir.wstring()).substr(9)).c_str())); need(single && GetLastError() != ERROR_ALREADY_EXISTS, "Build Helper is running already");
    boss = std::make_unique<Boss>(dir, files);
    try { work = std::make_unique<Work>(dir); } catch (const std::exception& e) { workTrouble = e.what(); }
    load(); boss->changed = [this] { save(); }; applyHome();
    // Results of old builds: the oldest go when there are too many.
    struct F { fs::path p; uint64_t n; fs::file_time_type t; }; std::vector<F> all; uint64_t total = 0; std::error_code ec;
    for (auto& e : fs::directory_iterator(dir / "c", ec)) { all.push_back({e.path(), e.file_size(ec), e.last_write_time(ec)}); total += all.back().n; }
    if (total > uint64_t(cacheLimit) << 30) { std::sort(all.begin(), all.end(), [](auto& a, auto& b) { return a.t < b.t; }); for (auto& f : all) { if (total <= (uint64_t(cacheLimit) << 30) * 3 / 4) break; if (fs::remove(f.p, ec)) total -= f.n; } }
}
Node::~Node() { quit = true; for (int k = 0; k < 500 && talking; ++k) Sleep(10); saveCounts(); { std::lock_guard l(m); joined.clear(); } boss->changed = nullptr; boss.reset(); work.reset(); }
void Node::applyHome() { boss->homePlaces(std::max(1, machine().threads * homePercent / 100)); }
void Node::load() {
    json j; auto t = slurp(dir / "settings.json"); std::error_code ec; need(t || !fs::exists(dir / "settings.json", ec), "The settings can't be read");
    if (t) { j = json::parse(*t, nullptr, false); need(j.is_object(), "The settings file is damaged: " + utf8(dir / "settings.json")); }
    if (j.is_object() && j.contains("key")) { me.pub = unhex(j["key"]["pub"]); me.sec = unguard(j["key"]["sec"]); } else me = Key::make();
    name = j.is_object() ? j.value("name", computerName()) : computerName();
    if (j.is_object()) {
        homePercent = std::clamp(j.value("homePercent", 75), 1, 200); cacheLimit = std::clamp<int64_t>(j.value("cache", int64_t(10)), 0, 1000);
        if (work && j.contains("share")) work->set(Share::read(j["share"]));
        if (j.contains("network") && j["network"].is_object()) boss->network(Network::read(j["network"], unguard));
        if (j.contains("joined")) for (auto& x : j["joined"]) join(unguard(x.at("code")), x.value("pass", "").empty() ? "" : unguard(x["pass"]), false);
    }
    if (auto s = slurp(dir / "stats.json")) { auto x = json::parse(*s, nullptr, false); if (x.is_object()) { boss->statistics(x.value("boss", json())); if (work && x.contains("mine") && x["mine"].is_object()) for (auto& [d, y] : x["mine"].items()) work->days[d] = Tally::read(y); } }
    if (!t) save();
}
void Node::save() {
    std::lock_guard l(m); json js = json::array(); for (auto& x : joined) js.push_back({{"code", guard(codeText(x.code))}, {"pass", x.pass.empty() ? "" : guard(x.pass)}});
    json j = {{"name", name}, {"key", {{"pub", hex(me.pub)}, {"sec", guard(me.sec)}}}, {"homePercent", homePercent}, {"cache", cacheLimit}, {"joined", js}};
    if (work) j["share"] = work->share().wire(); if (auto n = boss->network()) j["network"] = n->wire(guard);
    spill(dir / "settings.json", j.dump(1));
}
void Node::saveCounts() {
    json mine = json::object(); if (work) { std::lock_guard l(work->talliesMutex); for (auto& [d, t] : work->days) mine[d] = t.wire(); }
    try { spill(dir / "stats.json", json{{"boss", boss->statistics()}, {"mine", mine}}.dump()); } catch (const std::exception&) {}
}
void Node::join(const std::string& typed, const std::string& pass, bool keep) {
    auto c = readCode(typed); need(bool(c), "Check the code. It starts with bh- and has 32 or 48 more characters"); need(bool(work), "This computer can't help: " + workTrouble);
    std::lock_guard l(m);
    if (auto n = boss->network()) need(n->secret != c->secret, "That is your own network. This computer already works for it");
    joined.remove_if([&](auto& x) { return x.code.secret == c->secret; });
    joined.push_back({*c, pass, "", nullptr}); joined.back().hand = std::make_unique<Hand>(*work, me, name, *c, pass); if (keep) save();
}
void Node::note(const std::string& what, const std::string& where, double s, const std::string& why) {
    std::lock_guard l(talked); recent.push_front({{"what", what}, {"where", where}, {"seconds", s}, {"why", why}, {"at", now()}}); if (recent.size() > 200) recent.pop_back();
}

// ---- the launcher ----
bool Node::gone(HANDLE p) { DWORD n = 0; return quit || !PeekNamedPipe(p, nullptr, 0, nullptr, &n, nullptr); }
// The launcher does it itself, and holds one of this computer's places until it ends.
void Node::here(HANDLE pipe, std::shared_ptr<Boss::Job> j) {
    auto t = Clock::now(); std::string r = "H";
    if (writeFrame(pipe, r)) readFrame(pipe, r);
    auto s = seconds(Clock::now() - t); boss->homeDone(s); note(j->head.value("what", ""), "", s, j->why);
}
void Node::home(HANDLE pipe, const std::string& why, const std::string& what) {
    auto j = std::make_shared<Boss::Job>(); j->homeOnly = true; j->why = why; j->head = {{"what", what}}; boss->add(j);
    while (!boss->wait(*j, 250ms)) if (gone(pipe)) { boss->drop(*j); return; }
    if (j->state == Boss::Job::Home) here(pipe, j);
}
void Node::compile(HANDLE pipe, const std::string& ask) {
    auto s = strings(ask); need(s.size() >= 7, "Damaged request");
    Request q; q.cwd = s[0]; const char* vars[] = {"INCLUDE", "EXTERNAL_INCLUDE", "CL", "_CL_", "VSLANG"}; for (int i = 0; i < 5; ++i) q.env[vars[i]] = s[1 + i]; q.args.assign(s.begin() + 6, s.end());
    std::string what = leaf(q.args[0]); for (auto& a : q.args) if (!a.empty() && a[0] != '/' && a[0] != '-') what = leaf(a);
    for (auto& a : q.args) if (lower(a.substr(0, 5)) == "/out:") what = leaf(a.substr(5));
    try {
        auto plan = readCommand(q); what = leaf(plan.source); auto tc = toolchain(plan.compiler, files); files.collect(plan);
        boss->tools(*tc);
        auto j = std::make_shared<Boss::Job>(); j->tool = tc->id; j->head = {{"kind", "cc"}, {"plan", plan.wire()}, {"what", what.substr(0, 100)}};
        std::string all = tc->id + mathPrint() + j->head["plan"].dump(); std::vector<std::string> warm; std::vector<std::string> system;
        for (auto* l : {&plan.system, &plan.external}) for (auto d : *l) { for (size_t a; (a = d.find("\\\\")) != std::string::npos;) d.erase(a, 1); system.push_back(lower(d)); }
        for (auto& f : plan.files) {
            all += f.path + f.hash; j->files.push_back({f.path.substr(0, 1) + f.path.substr(2), f.hash}); auto low = lower(f.path); if (f.path.size() > 230) throw Local("a file with a very long path");
            for (auto& d : system) if (low.starts_with(d)) { warm.push_back(f.path); break; }
        }
        boss->warm(tc->id, warm);
        auto kept = dir / "c" / hex(hashOf(all)).substr(0, 40);
        auto finish = [&](const Unpacked& u) { need(u.files.size() == 1, "Damaged result"); spill(path(plan.object), u.files[0].second); writeFrame(pipe, doneFrame(0, u.out, "")); };
        if (cacheLimit) if (auto old = slurp(kept)) { try { finish(unpackResult(*old)); boss->cached(); note(what, "cache", 0); return; } catch (const std::exception&) { std::error_code ec; fs::remove(kept, ec); } }
        // A source the compiler always has a warning for would be done twice every time.
        { std::lock_guard l(talked); auto& n = missed[plan.name]; if (n >= 2 && ++n % 10) { j->homeOnly = true; j->why = "the compiler had a message the last times"; } }
        boss->add(j);
        while (!boss->wait(*j, 250ms)) if (gone(pipe)) { boss->drop(*j); return; }
        if (j->state == Boss::Job::Home) { if (j->why.starts_with("a message:")) { std::lock_guard l(talked); ++missed[plan.name]; } here(pipe, j); return; }
        if (j->state != Boss::Job::Done) return;
        { std::lock_guard l(talked); missed.erase(plan.name); }
        finish(unpackResult(j->body)); note(what, j->helper, j->answer.value("seconds", 0.0));
        if (cacheLimit) try { spill(kept, j->body); } catch (const std::exception&) {}
    } catch (const std::exception& e) { home(pipe, e.what(), what); }
}
void Node::program(HANDLE pipe, const std::string& ask) {
    auto s = strings(ask); need(!s.empty(), "Damaged request"); auto cwd = s[0]; std::vector<std::string> with, outs, args; bool gpu = false; double limit = 900; size_t i = 1;
    for (; i < s.size() && s[i] != "--"; ++i) {
        if (s[i] == "--gpu") gpu = true; else if (i + 1 < s.size() && s[i] == "--with") with.push_back(s[++i]); else if (i + 1 < s.size() && s[i] == "--out") outs.push_back(s[++i]); else if (i + 1 < s.size() && s[i] == "--limit") limit = atof(s[++i].c_str());
    }
    need(++i < s.size(), "Damaged request"); auto exe = path(s[i++]); if (exe.is_relative()) exe = path(cwd) / exe; args.assign(s.begin() + i, s.end()); std::error_code ec; if (!fs::exists(exe, ec)) exe += L".exe"; auto what = utf8(exe.filename());
    try {
        auto j = std::make_shared<Boss::Job>(); j->program = true; j->gpu = gpu;
        auto add = [&](const fs::path& f, const std::string& as) { auto full = utf8(fs::absolute(f).lexically_normal()); auto h = files.hash(full); if (h.empty()) throw Local("there is no " + utf8(f)); j->files.push_back({as, h}); };
        add(exe, what); std::set<std::wstring> dlls; imports(exe, dlls); for (auto& d : dlls) add(exe.parent_path() / d, utf8(d));
        // Files lie beside each other the way they do from the folder the test starts in.
        auto place = [&](const std::string& f) { auto p = path(f); if (p.is_absolute()) p = p.lexically_relative(path(cwd)); auto n = utf8(p.lexically_normal().make_preferred()); if (n.empty() || n.starts_with("..") || path(n).is_absolute()) throw Local("a file outside the test's folder: " + f); return n; };
        for (auto& f : with) { auto n = place(f); auto p = path(cwd) / path(n); if (fs::is_directory(p, ec)) { for (auto& e : fs::recursive_directory_iterator(p)) if (e.is_regular_file()) add(e.path(), utf8(path(n) / e.path().lexically_relative(p))); } else add(p, n); }
        std::vector<std::string> back; for (auto& o : outs) back.push_back(place(o));
        j->head = {{"kind", "run"}, {"program", what}, {"args", args}, {"outs", back}, {"gpu", gpu}, {"limit", limit}, {"what", what.substr(0, 100)}}; boss->add(j);
        while (!boss->wait(*j, 250ms)) if (gone(pipe)) { boss->drop(*j); return; }
        if (j->state == Boss::Job::Home) { here(pipe, j); return; }
        if (j->state != Boss::Job::Done) return;
        auto u = unpackResult(j->body); for (auto& [n, d] : u.files) { need(std::find(back.begin(), back.end(), n) != back.end(), "Damaged result"); auto to = path(cwd) / path(n); fs::create_directories(to.parent_path()); spill(to, d); }
        note(what, j->helper, j->answer.value("seconds", 0.0)); writeFrame(pipe, doneFrame(j->answer.value("rc", 1u), u.out, u.err));
    } catch (const std::exception& e) { home(pipe, e.what(), what); }
}
void Node::talk(HANDLE raw) {
    Handle pipe(raw); std::string f;
    while (!quit && readFrame(pipe.h, f) && !f.empty()) {
        try {
            if (f[0] == 'C') return compile(pipe.h, f);
            if (f[0] == 'R') return program(pipe.h, f);
            if (f[0] == 'J') { writeFrame(pipe.h, std::to_string(boss->suggested())); continue; }
            if (!writeFrame(pipe.h, handle(json::parse(f)).dump(-1, ' ', false, json::error_handler_t::replace))) return;
        } catch (const std::exception& e) { if (!writeFrame(pipe.h, json{{"error", e.what()}}.dump(-1, ' ', false, json::error_handler_t::replace))) return; }
    }
}
void Node::serve() {
    HANDLE token; need(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token), "Cannot identify the user"); Handle t(token); char buf[256]; DWORD n; need(GetTokenInformation(token, TokenUser, buf, sizeof buf, &n), "Cannot identify the user");
    LPWSTR sid; ConvertSidToStringSidW(((TOKEN_USER*)buf)->User.Sid, &sid); auto text = L"D:P(A;;GA;;;" + std::wstring(sid) + L")"; LocalFree(sid);   // this user only
    PSECURITY_DESCRIPTOR sd; need(ConvertStringSecurityDescriptorToSecurityDescriptorW(text.c_str(), SDDL_REVISION_1, &sd, nullptr), "Cannot protect the pipe");
    SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE}; auto name = pipeName(dir.wstring());
    // Several wait at once: a big build starts hundreds of launchers in a moment.
    std::vector<std::thread> doors; std::atomic<bool> first{true};
    for (int i = 0; i < 8; ++i) doors.emplace_back([&] {
        while (!quit) {
            HANDLE p = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, PIPE_UNLIMITED_INSTANCES, 1 << 16, 1 << 16, 0, &sa);
            if (p == INVALID_HANDLE_VALUE) { Sleep(50); continue; }
            if (!ConnectNamedPipe(p, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) { CloseHandle(p); continue; }
            if (quit) { CloseHandle(p); break; }
            ++talking; std::thread([this, p] { try { talk(p); } catch (...) {} --talking; }).detach();
        }
    });
    for (int k = 1; !quit; ++k) { Sleep(200); if (k % 300 == 0) { saveCounts(); if (leave && leave()) quit = true; } }
    for (size_t i = 0; i < doors.size() * 2; ++i) { Handle h(CreateFileW(name.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr)); Sleep(5); }
    for (auto& d : doors) { CancelSynchronousIo(d.native_handle()); } for (auto& d : doors) d.join(); LocalFree(sd);
}

// ---- the window and the command line ----
json Node::handle(const json& a) {
    auto op = a.value("op", ""); std::lock_guard l(m);
    auto mine = [&] { auto n = boss->network(); need(bool(n), "This computer has no network of its own"); return *n; };
    auto key = [&] { auto k = a.value("key", ""); need(unhex(k).size() == 32, "Which computer?"); return k; };
    if (op == "state") {
        auto& x = machine(); json out = {{"name", name}, {"key", hex(me.pub)}, {"homePercent", homePercent}, {"cache", cacheLimit}, {"pid", GetCurrentProcessId()}};
        out["machine"] = {{"threads", x.threads}, {"memory", x.memory}, {"processor", x.processor}, {"gpu", x.gpu}, {"gpuMemory", x.gpuMemory}, {"cuda", x.gpuDriver}}; out["use"] = processorUse(); out["boss"] = boss->state(); out["jobs"] = boss->suggested();
        if (auto n = boss->network()) {
            json is = json::array(); for (auto& i : n->invitations) if (i.left > 0 && (!i.until || i.until > now())) is.push_back({{"code", codeText({n->secret, printOf(n->admin.pub), i.token})}, {"label", i.label}, {"left", i.left}, {"until", i.until}});
            out["network"] = {{"title", n->title}, {"code", codeText({n->secret, printOf(n->admin.pub), ""})}, {"approval", n->approval}, {"pass", !n->passProof.empty()}, {"anyMath", n->anyMath}, {"sendTools", n->sendTools}, {"invitations", is}};
        }
        json js = json::array(); for (auto& j : joined) { auto s = j.hand->state(); js.push_back({{"title", s.title}, {"status", s.status}, {"why", s.why}, {"online", s.online}, {"approved", s.approved}, {"id", codeText({j.code.secret, j.code.print, ""})}}); } out["joined"] = js;
        if (work) { out["share"] = work->share().wire(); out["places"] = work->places(); out["busy"] = work->busy(); out["pause"] = work->pause(); out["running"] = work->running(); out["disk"] = work->blobs.bytes(); std::lock_guard g(work->talliesMutex); json d = json::object(); for (auto& [k, t] : work->days) d[k] = t.wire(); out["mine"] = d; }
        else out["trouble"] = workTrouble;
        { std::lock_guard g(talked); out["recent"] = json(std::vector<json>(recent.begin(), recent.begin() + std::min<size_t>(recent.size(), 60))); }
        if (a.value("statistics", false)) out["statistics"] = boss->statistics();
        return out;
    }
    if (op == "create") {
        need(!boss->network(), "This computer already has a network"); auto t = a.value("title", ""); need(!t.empty() && t.size() <= 80, "Give the network a name"); Network n; n.title = t; n.secret = randomBytes(10); n.admin = Key::make(); n.approval = a.value("approval", true);
        if (auto p = a.value("pass", ""); !p.empty()) n.passProof = passProof(p, n.admin.pub); boss->network(n); save(); return handle({{"op", "state"}});
    }
    if (op == "network") {
        auto n = mine(); if (a.contains("title")) { auto t = a["title"].get<std::string>(); need(!t.empty() && t.size() <= 80, "Give the network a name"); n.title = t; }
        n.approval = a.value("approval", n.approval); n.anyMath = a.value("anyMath", n.anyMath); n.sendTools = a.value("sendTools", n.sendTools); if (a.contains("pass")) { auto p = a["pass"].get<std::string>(); n.passProof = p.empty() ? "" : passProof(p, n.admin.pub); }
        boss->network(n); save(); return json::object();
    }
    if (op == "close") { mine(); boss->network({}); save(); return json::object(); }
    if (op == "invite") {
        auto n = mine(); Invitation i; i.token = randomBytes(10); i.label = a.value("label", "").substr(0, 60); i.left = std::clamp(a.value("count", 1), 1, 1000); auto days = std::clamp(a.value("days", 7), 0, 365); i.until = days ? now() + days * 86400ll : 0;
        n.invitations.push_back(i); boss->network(n); save(); return {{"code", codeText({n.secret, printOf(n.admin.pub), i.token})}};
    }
    if (op == "uninvite") { auto n = mine(); auto c = readCode(a.value("code", "")); need(bool(c), "Which invitation?"); std::erase_if(n.invitations, [&](auto& i) { return i.token == c->invitation; }); boss->network(n); save(); return json::object(); }
    if (op == "approve") { boss->approve(key()); return json::object(); }
    if (op == "block") { boss->block(key()); return json::object(); }
    if (op == "forget") { boss->forget(key()); return json::object(); }
    if (op == "join") { join(a.value("code", ""), a.value("pass", ""), true); return json::object(); }
    if (op == "leave") { auto c = readCode(a.value("code", "")); need(bool(c), "Which network?"); joined.remove_if([&](auto& x) { return x.code.secret == c->secret; }); save(); return json::object(); }
    if (op == "set") {
        if (a.contains("name")) { auto n = a["name"].get<std::string>(); need(!n.empty() && n.size() <= 60, "Give this computer a name"); name = n; }
        if (a.contains("homePercent")) { homePercent = std::clamp(a["homePercent"].get<int>(), 1, 200); applyHome(); } if (a.contains("cache")) cacheLimit = std::clamp<int64_t>(a["cache"].get<int64_t>(), 0, 1000);
        if (a.contains("share")) { need(bool(work), workTrouble); auto s = work->share().wire(); s.update(a["share"]); work->set(Share::read(s)); } save(); return json::object();
    }
    if (op == "quit") { quit = true; return json::object(); }
    throw std::runtime_error("Unknown request " + op);
}
}
