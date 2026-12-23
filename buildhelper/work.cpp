#include "work.hpp"
#include <algorithm>

namespace bh {
namespace {
void put(std::string& s, uint32_t n) { s.append((const char*)&n, 4); }
void put(std::string& s, const std::string& t) { put(s, (uint32_t)t.size()); s += t; }
struct Reader {
    const std::string& s; size_t at = 0;
    uint32_t number() { need(at + 4 <= s.size(), "Damaged data"); uint32_t n; std::memcpy(&n, s.data() + at, 4); at += 4; return n; }
    std::string text() { auto n = number(); need(n <= s.size() - at, "Damaged data"); auto t = s.substr(at, n); at += n; return t; }
};
std::wstring registry(const wchar_t* key, const wchar_t* value) {
    wchar_t buf[256]; DWORD n = sizeof buf;
    return RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_SZ, nullptr, buf, &n) ? L"" : std::wstring(buf);
}
// A file name of a job that stays in its folder.
bool inside(const std::string& p) {
    if (p.empty() || p.size() > 200 || p.find_first_of(":*?\"<>|/") != std::string::npos || p[0] == '\\') return false;
    for (auto& part : fs::path(path(p))) if (part == ".." || part == "." || part.wstring().back() == L'.' || part.wstring().back() == L' ') return false;
    return true;
}
}
std::string today() { time_t t = time(nullptr); tm x; localtime_s(&x, &t); char b[16]; strftime(b, sizeof b, "%Y-%m-%d", &x); return b; }
Share Share::read(const json& j) {
    Share s; if (!j.is_object()) return s;
    s.mode = j.value("mode", s.mode); if (s.mode != "idle" && s.mode != "off") s.mode = "always";
    s.percent = std::clamp(j.value("percent", s.percent), 5, 100); s.gpu = j.value("gpu", s.gpu); s.programs = j.value("programs", s.programs); s.battery = j.value("battery", s.battery); return s;
}
json Tally::wire() const { return {{"jobs", jobs}, {"failed", failed}, {"cpu", cpu}, {"sent", sent}, {"received", received}}; }
Tally Tally::read(const json& j) { Tally t; if (!j.is_object()) return t; t.jobs = j.value("jobs", 0ull); t.failed = j.value("failed", 0ull); t.sent = j.value("sent", 0ull); t.received = j.value("received", 0ull); t.cpu = j.value("cpu", 0.0); return t; }
void Tally::add(const Tally& t) { jobs += t.jobs; failed += t.failed; cpu += t.cpu; sent += t.sent; received += t.received; }

std::string computerName() { wchar_t b[256]; DWORD n = 256; return GetComputerNameExW(ComputerNamePhysicalDnsHostname, b, &n) ? utf8(std::wstring(b, n)) : "Computer"; }
std::string gpuInfo() {
    json out = json::object();
    auto lib = LoadLibraryExW(L"nvcuda.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32); if (!lib) return out.dump();
    auto f = [&](const char* n) { return (void*)GetProcAddress(lib, n); };
    auto init = (int (*)(unsigned))f("cuInit"); auto count = (int (*)(int*))f("cuDeviceGetCount"); auto name = (int (*)(char*, int, int))f("cuDeviceGetName");
    auto mem = (int (*)(size_t*, int))f("cuDeviceTotalMem_v2"); auto version = (int (*)(int*))f("cuDriverGetVersion"); auto attr = (int (*)(int*, int, int))f("cuDeviceGetAttribute");
    int n = 0; if (!init || !count || !name || init(0) || count(&n) || n < 1) return out.dump();
    char b[256] = {}; name(b, 255, 0); size_t bytes = 0; if (mem) mem(&bytes, 0); int v = 0, major = 0, minor = 0; if (version) version(&v); if (attr) { attr(&major, 75, 0); attr(&minor, 76, 0); }
    return json{{"name", b}, {"memory", bytes >> 20}, {"cuda", std::to_string(v / 1000) + "." + std::to_string(v % 1000 / 10)}, {"kind", std::to_string(major) + "." + std::to_string(minor)}, {"count", n}}.dump();
}
const Machine& machine() {
    static const Machine it = [] {
        Machine x; x.threads = (int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        MEMORYSTATUSEX ms{sizeof ms}; GlobalMemoryStatusEx(&ms); x.memory = double(ms.ullTotalPhys) / (1ull << 30);
        x.processor = utf8(registry(L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString"));
        while (!x.processor.empty() && x.processor.back() == ' ') x.processor.pop_back();
        x.windows = utf8(registry(L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"CurrentBuildNumber"));
        if (!GetEnvironmentVariableW(L"BUILD_HELPER_NO_GPU", nullptr, 0) && (fs::exists(L"C:\\Windows\\System32\\nvcuda.dll") || SearchPathW(nullptr, L"nvcuda.dll", nullptr, 0, nullptr, nullptr))) {
            wchar_t self[MAX_PATH]; GetModuleFileNameW(nullptr, self, MAX_PATH);
            HANDLE r, w; SECURITY_ATTRIBUTES a{sizeof a, nullptr, TRUE}; CreatePipe(&r, &w, &a, 0); SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0);
            STARTUPINFOW si{sizeof si}; si.dwFlags = STARTF_USESTDHANDLES; si.hStdOutput = w; PROCESS_INFORMATION pi{};
            std::wstring line = L"\"" + std::wstring(self) + L"\" --gpu-info"; std::string text;
            bool ok = CreateProcessW(self, line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi); CloseHandle(w);
            if (ok) {
                if (WaitForSingleObject(pi.hProcess, 15000)) TerminateProcess(pi.hProcess, 1);
                char b[2048]; DWORD n; while (ReadFile(r, b, sizeof b, &n, nullptr) && n) text.append(b, n);
                CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
            }
            CloseHandle(r);
            auto j = json::parse(text, nullptr, false);
            if (j.is_object() && j.contains("name")) { x.gpu = j["name"]; x.gpuMemory = j.value("memory", 0); x.gpuDriver = j.value("cuda", ""); x.gpuKind = j.value("kind", ""); }
        }
        return x;
    }();
    return it;
}
double processorUse() {
    static std::mutex m; static uint64_t idle0 = 0, all0 = 0; static double last = 0; std::lock_guard l(m);
    FILETIME i, k, u; if (!GetSystemTimes(&i, &k, &u)) return last;
    auto n = [](FILETIME f) { return uint64_t(f.dwHighDateTime) << 32 | f.dwLowDateTime; };
    uint64_t idle = n(i), all = n(k) + n(u); if (all - all0 < 5000000) return last;
    last = all0 ? 1 - double(idle - idle0) / double(all - all0) : 0; idle0 = idle; all0 = all; return last;
}
std::string passProof(const std::string& p, const std::string& admin) {
    std::string out(32, 0), salt = hashOf("Build Helper passphrase\n" + admin).substr(0, crypto_pwhash_SALTBYTES);
    need(!crypto_pwhash((unsigned char*)out.data(), 32, p.data(), p.size(), (const unsigned char*)salt.data(), crypto_pwhash_OPSLIMIT_INTERACTIVE, crypto_pwhash_MEMLIMIT_INTERACTIVE, crypto_pwhash_ALG_DEFAULT), "Not enough memory");
    return out;
}
std::string passAnswer(const std::string& proof, const std::string& invite) {
    std::string out(32, 0); crypto_generichash((unsigned char*)out.data(), 32, (const unsigned char*)invite.data(), invite.size(), (const unsigned char*)proof.data(), proof.size()); return out;
}
std::string packResult(const std::string& out, const std::string& err, const std::vector<std::pair<std::string, std::string>>& files) {
    std::string s; put(s, out); put(s, err); put(s, (uint32_t)files.size()); for (auto& [n, d] : files) { put(s, n); put(s, d); } return squeeze(s);
}
Unpacked unpackResult(const std::string& z) {
    auto s = expand(z, 1u << 30); Reader r{s}; Unpacked u; u.out = r.text(); u.err = r.text(); auto n = r.number(); need(n < 1000, "Damaged data");
    while (n--) { auto name = r.text(); u.files.push_back({name, r.text()}); } return u;
}

// ---- Work ----
Work::Work(fs::path h) : blobs((fs::create_directories(h), h / "b"), 12ull << 30), home(std::move(h)) {
    std::error_code ec;
    for (auto* d : {"m", "j", "r"}) fs::remove_all(home / d, ec);   // only links and scratch of the last run
    for (auto* d : {"t", "m", "j", "r"}) fs::create_directories(home / d);
    for (auto* d : {"b", "t", "m"}) box.allow(home / d, false);
    box.allow(home / "j", true); tests.allow(home / "r", true);
    wchar_t system[MAX_PATH]; GetSystemDirectoryW(system, MAX_PATH);
    Sandbox::Run r; r.program = fs::path(system) / "cmd.exe"; r.folder = r.temp = home / "j"; r.args = {"/c", "exit", "7"};
    need(box.run(r).code == 7, "programs don't start in a locked box here");   // better known now than with the first job
    pool = std::make_unique<Pool>(std::max(2, machine().threads));
}
Work::~Work() { { std::lock_guard l(m); for (auto& [j, x] : now_) j->stop = true; } pool.reset(); { std::lock_guard l(shareMutex); host.reset(); } std::error_code ec; fs::remove_all(home / "m", ec); fs::remove_all(home / "j", ec); fs::remove_all(home / "r", ec); }
void Work::set(const Share& s) { { std::lock_guard l(m); share_ = s; } room.notify_all(); }
Share Work::share() { std::lock_guard l(m); return share_; }
std::string Work::pause() {
    auto s = share();
    if (s.mode == "off") return "Turned off here";
    SYSTEM_POWER_STATUS p; if (!s.battery && GetSystemPowerStatus(&p) && p.ACLineStatus == 0) return "Running on battery";
    if (s.mode == "idle") { LASTINPUTINFO i{sizeof i}; if (GetLastInputInfo(&i) && GetTickCount() - i.dwTime < 5 * 60 * 1000) return "Somebody is using this computer"; }
    return {};
}
int Work::places() {
    if (!pause().empty()) return 0;
    auto s = share(); auto& x = machine();
    return std::max(1, std::min(x.threads * s.percent / 100, int(x.memory / 1.2)));   // a big C++ file can take a gigabyte
}
void Work::count(const Tally& t) { std::lock_guard l(talliesMutex); days[today()].add(t); }
json Work::running() {
    std::lock_guard l(m); json out = json::array(); for (auto& [j, x] : now_) out.push_back({{"what", x.first}, {"seconds", seconds(Clock::now() - x.second)}, {"net", j->net}}); return out;
}
void Work::start(std::shared_ptr<Job> job, std::function<void(Done)> done) {
    pool->add([this, job, done] {
        bool gpu = job->head.value("gpu", false);
        {
            std::unique_lock l(m);
            // Paused after the job came: it finishes what it has, one place is always left for that.
            while (!job->stop) { int free; { l.unlock(); free = std::max(1, places()) - busy_; l.lock(); } if (free > 0 && !(gpu && gpuBusy)) break; room.wait_for(l, 500ms); }
            if (!job->stop) { ++busy_; gpuBusy += gpu; now_[job.get()] = {job->head.value("what", ""), Clock::now()}; }
        }
        Done d; d.head = {{"op", "done"}, {"job", job->head.at("job")}, {"ok", false}, {"why", "stopped"}, {"fault", true}};
        if (!job->stop) {
            try { d = job->head.value("kind", "") == "cc" ? compileJob(*job) : programJob(*job); }
            catch (const std::exception& e) { d.head["why"] = e.what(); }
            { std::lock_guard l(m); --busy_; gpuBusy -= gpu; now_.erase(job.get()); } room.notify_all();
        }
        Tally t; t.jobs = d.head.value("ok", false); t.failed = d.head.value("fault", false) && !job->stop; t.cpu = d.head.value("cpu", 0.0); count(t);
        done(std::move(d));
    });
}
namespace { struct Scratch { fs::path p; explicit Scratch(fs::path x) : p(std::move(x)) { std::error_code ec; fs::remove_all(p, ec); fs::create_directories(p); } ~Scratch() { std::error_code ec; for (int k = 0; k < 5; ++k) { fs::remove_all(p, ec); if (!ec) return; Sleep(50); } } }; }
Work::Done Work::compileJob(Job& j) {
    auto plan = j.head.at("plan"); auto name = plan.at("name").get<std::string>(); auto id = j.head.at("tool").get<std::string>();
    need(name.size() == 32 && !unhex(name).empty() && id.size() == 32 && !unhex(id).empty(), "Damaged job");
    auto cwd = plan.at("cwd").get<std::string>(); need(cwd.size() > 2 && cwd[1] == ':' && cwd[2] == '\\' && cwd.find("..") == std::string::npos && cwd.find_first_of(":*?\"<>|/", 2) == std::string::npos, "Damaged job");
    Mirror* mirror = nullptr;
    {
        std::lock_guard l(m); size_t best = SIZE_MAX;
        for (auto& x : mirrors) if (!x->used) { auto d = x->distance(j.files); if (d < best) { best = d; mirror = x.get(); } }
        if (!mirror) { mirrors.push_back(std::make_unique<Mirror>(blobs, home / "m")); mirror = mirrors.back().get(); }
        mirror->used = true;
    }
    struct Free { Mirror* m; ~Free() { m->used = false; } } free{mirror};
    mirror->show(j.files);
    // The folder's name goes into the names of what has none of its own, so it belongs to the object and not to the job.
    Scratch work(home / "j" / name);
    auto r = compile(box, plan, tool(id), mirror->root(), work.p, true, &j.stop);
    Done d; d.head = {{"op", "done"}, {"job", j.head.at("job")}, {"ok", r.ok}, {"why", r.why}, {"fault", false}, {"seconds", r.seconds}, {"cpu", r.cpu}};
    if (r.ok) d.body = std::make_shared<const std::string>(packResult(r.out, "", {{"", std::move(r.object)}}));
    return d;
}
Work::Done Work::programJob(Job& j) {
    need(share().programs, "This computer only takes compiles");
    Scratch work(home / "r" / hex(randomBytes(8)));
    auto exe = j.head.at("program").get<std::string>(); need(inside(exe), "Damaged job");
    for (auto& [p, h] : j.files) { need(inside(p), "Damaged job"); auto to = work.p / path(p); fs::create_directories(to.parent_path()); need(CopyFileW(blobs.at(h).c_str(), to.c_str(), TRUE), "Cannot lay out " + p + ": " + systemError()); }   // copies: this box can't read the store
    Sandbox::Run r; r.program = work.p / path(exe); r.folder = work.p; r.temp = work.p; r.args = j.head.at("args").get<std::vector<std::string>>(); r.stop = &j.stop;
    r.limit = std::clamp(j.head.value("limit", 900.0), 1.0, 7200.0); r.memory = uint64_t(std::max(2.0, machine().memory / 2) * (1ull << 30));
    auto x = tests.run(r);
    std::vector<std::pair<std::string, std::string>> outs; size_t total = 0;
    for (auto& o : j.head.at("outs")) { auto p = o.get<std::string>(); need(inside(p), "Damaged job"); std::error_code ec; auto size = fs::file_size(work.p / path(p), ec); if (ec || size > (256u << 20)) continue; total += size; need(total < (256u << 20), "The files it wrote are too large to send back"); if (auto t = slurpInside(work.p, work.p / path(p))) outs.push_back({p, *t}); }
    Done d; d.head = {{"op", "done"}, {"job", j.head.at("job")}, {"ok", !x.stopped}, {"why", x.stopped ? "stopped" : x.late ? "it took too long" : ""}, {"fault", x.stopped}, {"rc", x.late ? 124 : x.code}, {"seconds", x.wall}, {"cpu", x.cpu}};
    d.body = std::make_shared<const std::string>(packResult(x.out, x.err, outs)); return d;
}
bool Work::lay(const json& t) {
    auto id = t.at("id").get<std::string>(); need(id.size() == 32 && !unhex(id).empty(), "Damaged compiler list");
    std::string all; for (auto& f : t.at("files")) { auto h = unhex(f[1]); if (!blobs.has(h)) return false; all += f[0].get<std::string>() + h; }
    need(hex(hashOf(all)).substr(0, 32) == id, "Damaged compiler list");
    for (auto& f : t.at("files")) {
        auto n = f[0].get<std::string>(); need(inside(n), "Damaged compiler list"); auto to = tool(id) / path(n);
        std::lock_guard l(shareMutex); std::error_code ec; if (!fs::exists(to, ec)) blobs.link(unhex(f[1]), to);
    }
    return true;
}
std::string Work::share(const std::string& tool, const std::vector<Hash>& files) {
    std::lock_guard l(shareMutex);
    auto& code = codes[tool]; if (code.empty()) code = crane::newPackageCode(hex(hashOf(tool)));
    auto set = std::make_shared<std::unordered_set<std::string>>(); for (auto& f : files) set->insert(hex(f));
    crane::ShareHost::Item i; i.code = code; i.details = json::object();
    i.read = [this, set](const std::string& p, uint64_t at, uint64_t n) -> std::optional<std::string> {
        if (!set->contains(p)) return {};
        Handle f(CreateFileW(blobs.at(unhex(p)).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr)); if (!f) return {};
        LARGE_INTEGER to; to.QuadPart = (LONGLONG)at; std::string out((size_t)std::min<uint64_t>(n, 1 << 20), 0); DWORD got = 0;
        if (!SetFilePointerEx(f.h, to, nullptr, FILE_BEGIN) || !ReadFile(f.h, out.data(), (DWORD)out.size(), &got, nullptr)) return {};
        out.resize(got); return out;
    };
    std::erase_if(shared, [&](auto& x) { return x.code == i.code; }); shared.push_back(std::move(i));
    if (!host) host = std::make_unique<crane::ShareHost>();
    host->set(shared); return code;
}

// ---- Hand ----
Hand::Hand(Work& w, Key k, std::string n, Code c, std::string p) : work(w), me(std::move(k)), name(std::move(n)), code(std::move(c)), pass(std::move(p)) { state_.status = "Connecting"; thread = std::thread([this] { run(); }); }
Hand::~Hand() { stop = true; thread.join(); }
Hand::State Hand::state() { std::lock_guard l(m); return state_; }
void Hand::run() {
    int failures = 0;
    while (!stop) {
        auto begun = Clock::now(); std::string why; bool refused = false;
        try {
            { std::lock_guard l(m); state_.status = "Connecting"; }
            std::string invite, admin; auto w = visit(code, invite, admin, stop);
            session(*w, invite, admin);
        } catch (const Local& e) { why = e.what(); refused = true; }   // the admin said no
        catch (const std::exception& e) { why = e.what(); }
        { std::lock_guard l(m); if (state_.online) failures = 0; state_.online = false; state_.status = refused ? "Not let in" : "Waiting for the admin"; state_.why = why; }
        // Up to five minutes apart, and never all computers of a room at once.
        double wait = refused ? 600 : std::min(300.0, 3.0 * double(1 << std::min(failures, 7))); ++failures;
        wait *= 0.6 + randombytes_uniform(800) / 1000.0;
        for (auto until = Clock::now() + std::chrono::duration<double>(wait); !stop && Clock::now() < until;) std::this_thread::sleep_for(100ms);
        (void)begun;
    }
}
void Hand::session(Wire& w, const std::string& invite, const std::string& admin) {
    auto& x = machine();
    json hello = {{"op", "hello"}, {"v", 1}, {"key", hex(me.pub)}, {"sig", hex(me.sign("Build Helper hello\n" + invite))}, {"name", name.substr(0, 60)}, {"math", mathPrint()},
        {"threads", x.threads}, {"memory", x.memory}, {"processor", x.processor}, {"windows", x.windows}, {"gpu", x.gpu}, {"gpuMemory", x.gpuMemory}, {"cuda", x.gpuDriver}, {"gpuKind", x.gpuKind}};
    if (!code.invitation.empty()) hello["invitation"] = hex(code.invitation);
    if (!pass.empty()) hello["pass"] = hex(passAnswer(passProof(pass, admin), invite));
    w.send(hello);

    // All of this lives on this thread. Other threads hand things in through `mail`.
    struct Mail { std::mutex m; std::vector<std::function<void()>> list; void add(std::function<void()> f) { std::lock_guard l(m); list.push_back(std::move(f)); } };
    auto mail = std::make_shared<Mail>();
    struct Waiting { std::shared_ptr<Work::Job> job; size_t missing = 0; };
    std::map<uint64_t, std::shared_ptr<Work::Job>> jobs;
    std::unordered_map<Hash, std::vector<std::shared_ptr<Waiting>>> wanted; std::unordered_set<Hash> askedFor;
    std::vector<std::pair<std::string, Hash>> table;           // files the admin's computer named before, by number
    struct Tool { json list; std::vector<Hash> all; std::unordered_set<Hash> missing; bool ready = false, seed = false, fetching = false; Clock::time_point heard{}; std::shared_ptr<std::atomic<bool>> give; };
    std::map<std::string, Tool> tools;
    std::vector<std::thread> fetchers; std::atomic<bool> over{false};
    struct Leave { std::vector<std::thread>& t; std::atomic<bool>& o; std::map<std::string, Tool>& k; std::map<uint64_t, std::shared_ptr<Work::Job>>& j; ~Leave() { o = true; for (auto& [i, x] : k) if (x.give) *x.give = true; for (auto& [i, x] : j) x->stop = true; for (auto& x : t) x.join(); } } leave{fetchers, over, tools, jobs};
    uint64_t sentBefore = 0, receivedBefore = 0; json lastState; Clock::time_point lastSaid{};

    auto ask = [&](const std::vector<Hash>& list) {
        std::string body; for (auto& h : list) if (askedFor.insert(h).second) body += h;
        if (!body.empty()) w.send({{"op", "need"}}, std::make_shared<const std::string>(std::move(body)));
    };
    auto run = [&](std::shared_ptr<Work::Job> job) {
        work.start(job, [mail, &w, &jobs](Work::Done d) {
            auto p = std::make_shared<Work::Done>(std::move(d));
            mail->add([p, &w, &jobs] { jobs.erase(p->head.at("job").get<uint64_t>()); w.send(p->head, p->body); });
        });
    };
    auto finishTool = [&](Tool& t) {
        if (t.ready || !t.missing.empty() || !work.lay(t.list)) return;
        t.ready = true; json say = {{"op", "have"}, {"tool", t.list.at("id")}};
        if (t.seed) say["seed"] = work.share(t.list.at("id"), t.all);
        w.send(say);
    };
    auto arrived = [&](const Hash& h, bool ok) {
        askedFor.erase(h);
        if (auto it = wanted.find(h); it != wanted.end()) {
            auto list = std::move(it->second); wanted.erase(it);
            for (auto& x : list) {
                if (!x->job) continue;
                if (ok) { if (--x->missing == 0) run(std::exchange(x->job, nullptr)); continue; }
                auto job = std::exchange(x->job, nullptr); auto id = job->head.at("job").get<uint64_t>(); jobs.erase(id);
                w.send({{"op", "done"}, {"job", id}, {"ok", false}, {"fault", false}, {"why", "a file was changed while it was being sent"}});
            }
        }
        for (auto& [id, t] : tools) if (t.missing.erase(h)) { t.heard = Clock::now(); finishTool(t); }
    };
    w.got = [&](json j, std::string body) {
        auto op = j.value("op", "");
        if (op == "no") throw Local(j.value("why", "The admin refused"));
        if (op == "wait") { std::lock_guard l(m); state_.online = true; state_.approved = false; state_.title = j.value("title", "").substr(0, 80); state_.status = "Waiting for approval"; state_.why.clear(); return; }
        if (op == "welcome") { lastState = nullptr; lastSaid = {}; std::lock_guard l(m); state_.online = state_.approved = true; state_.title = j.value("title", "").substr(0, 80); state_.status = "Connected"; state_.why.clear(); return; }
        { std::lock_guard l(m); if (!state_.approved) return; }
        if (op == "job") {
            auto job = std::make_shared<Work::Job>(); job->head = j; job->net = state().title; auto id = j.at("job").get<uint64_t>();
            auto s = expand(body, 256u << 20); Reader r{s};
            for (auto n = r.number(); n--;) { auto p = r.text(); auto h = r.text(); need(h.size() == 32 && table.size() < 4000000, "Damaged job"); table.push_back({p, h}); }
            for (auto n = r.number(); n--;) { auto k = r.number(); need(k < table.size(), "Damaged job"); job->files.push_back(table[k]); }
            for (auto& [p, h] : job->files) need(!p.empty() && p.find("..") == std::string::npos && p.find_first_of(":*?\"<>|") == std::string::npos && p[0] != '\\', "Damaged job");
            jobs[id] = job;
            auto x2 = std::make_shared<Waiting>(); std::vector<Hash> missing; std::unordered_set<Hash> once;
            for (auto& [p, h] : job->files) if (once.insert(h).second && !work.blobs.has(h)) { missing.push_back(h); wanted[h].push_back(x2); }
            if (missing.empty()) { run(job); return; }
            x2->job = job; x2->missing = missing.size(); ask(missing); return;
        }
        if (op == "blob") {
            auto h = unhex(j.at("h").get<std::string>());
            if (!askedFor.contains(h)) return;
            work.blobs.put(h, expand(body, 600u << 20)); arrived(h, true); return;
        }
        if (op == "gone") { arrived(unhex(j.at("h").get<std::string>()), false); return; }
        if (op == "cancel") { if (auto it = jobs.find(j.at("job").get<uint64_t>()); it != jobs.end()) it->second->stop = true; return; }
        if (op == "tool") {
            auto list = json::parse(expand(body, 64u << 20)); auto id = list.at("id").get<std::string>();
            auto& t = tools[id]; if (t.ready || t.fetching) return;
            t.list = list; t.seed = j.value("seed", false); t.all.clear(); t.missing.clear(); std::vector<std::pair<Hash, uint64_t>> miss;
            for (auto* k : {"files", "warm"}) for (auto& f : list.at(k)) { auto h = unhex(f[1]); need(h.size() == 32, "Damaged compiler list"); t.all.push_back(h); if (!work.blobs.has(h) && t.missing.insert(h).second) miss.push_back({h, f[2].get<uint64_t>()}); }
            if (miss.empty()) { finishTool(t); return; }
            auto from = j.value("from", ""); t.fetching = true;
            if (from.empty()) { std::vector<Hash> l; for (auto& x2 : miss) l.push_back(x2.first); ask(l); return; }
            // From another helper: often one in the same room. What doesn't come from there, the admin's computer sends.
            t.heard = Clock::now(); t.give = std::make_shared<std::atomic<bool>>(false);
            fetchers.emplace_back([this, from, miss, mail, give = t.give, &over, &arrived, &ask, &tools, id] {
                try {
                    crane::ShareGuest g(from, give.get()); std::vector<crane::ShareGuest::Range> ranges; for (auto& [h, n] : miss) ranges.push_back({0, n, hex(h)});
                    std::vector<std::string> data(miss.size());
                    g.read("", ranges, 1 << 20, [&](size_t i, uint64_t, std::string b) {
                        data[i] += b; if (data[i].size() < miss[i].second) return;
                        auto h = miss[i].first; work.blobs.put(h, data[i]); { std::string().swap(data[i]); } mail->add([h, &arrived] { arrived(h, true); });
                    });
                } catch (const std::exception& e) { std::lock_guard l(m); state_.why = std::string("Another helper didn't send the compiler: ") + e.what(); }
                if (!over) mail->add([this, &ask, &tools, id] { tools[id].give = nullptr; std::vector<Hash> l; for (auto& h : tools[id].missing) if (!work.blobs.has(h)) l.push_back(h); if (!l.empty()) ask(l); });
            });
        }
    };
    crane::FastTimer timer;
    while (!stop) {
        bool moved = w.tick();
        std::vector<std::function<void()>> list; { std::lock_guard l(mail->m); list.swap(mail->list); }
        for (auto& f : list) { f(); moved = true; }
        // Computers in one room are often kept from talking to each other. Then the admin's computer sends the compiler.
        for (auto& [id, t] : tools) if (t.give && !*t.give && !t.ready && Clock::now() - t.heard > 12s) *t.give = true;
        if (Clock::now() - lastSaid > 2s) {
            lastSaid = Clock::now(); auto why = work.pause();
            json s = {{"op", "state"}, {"places", work.places()}, {"busy", work.busy()}, {"use", std::round(processorUse() * 20) / 20}, {"pause", why}, {"programs", work.share().programs}, {"gpu", work.share().gpu && !x.gpu.empty()}};
            if (s != lastState) { lastState = s; w.send(s); }
            Tally t; t.sent = w.sent - sentBefore; t.received = w.received - receivedBefore; sentBefore = w.sent; receivedBefore = w.received; if (t.sent + t.received) work.count(t);
        }
        timer.set(!jobs.empty()); if (!moved) std::this_thread::sleep_for(jobs.empty() ? 15ms : 2ms);
    }
}
}
