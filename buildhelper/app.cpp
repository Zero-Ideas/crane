// Build Helper: the window, the command line, and the start of the background program.
#include "node.hpp"
#include "pipe.hpp"
#include "chrome.hpp"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#include <SDL3/SDL_main.h>
#include <shellapi.h>
#include <shlobj.h>
#include <future>

namespace bh {
namespace ui = ImGui;
namespace {
fs::path self() { std::wstring s(32768, 0); s.resize(GetModuleFileNameW(nullptr, s.data(), 32768)); return s; }
fs::path defaultHome() { PWSTR p = nullptr; need(SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &p)), "Windows has no folder for this user's data"); fs::path r = p; CoTaskMemFree(p); return r / "BuildHelper"; }
constexpr wchar_t RunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", RunName[] = L"Build Helper";
std::wstring startLine(const fs::path& home) {
    std::error_code ec; bool usual = lower(utf8(home)) == lower(utf8(defaultHome()));
    return L"\"" + (home / "bin" / "BuildHelper.exe").wstring() + L"\"" + (usual ? L"" : L" --home \"" + home.wstring() + L"\"") + L" --background";
}
bool autostart(const fs::path& home) { wchar_t b[2048]; DWORD n = sizeof b; return !RegGetValueW(HKEY_CURRENT_USER, RunKey, RunName, RRF_RT_REG_SZ, nullptr, b, &n) && startLine(home) == b; }
void autostart(bool on, const fs::path& home) {
    if (!on && !autostart(home)) return;                       // another Build Helper's
    if (!on) { RegDeleteKeyValueW(HKEY_CURRENT_USER, RunKey, RunName); return; }
    auto line = startLine(home);
    need(!RegSetKeyValueW(HKEY_CURRENT_USER, RunKey, RunName, REG_SZ, line.c_str(), DWORD(line.size() * 2 + 2)), "Windows didn't accept the start entry");
}
bool runs(const fs::path& home) { Handle h(openPipe(pipeName(home.wstring()), 1000)); return bool(h); }
void spawn(const fs::path& exe, const std::wstring& args, const fs::path& folder) {
    auto line = L"\"" + exe.wstring() + L"\" " + args; STARTUPINFOW si{sizeof si}; PROCESS_INFORMATION pi{};
    need(CreateProcessW(exe.c_str(), line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, folder.c_str(), &si, &pi), "Cannot start the background program: " + systemError());
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
}
// The background program runs from the data folder: builds and Windows' start list need a path that updates don't change.
void ensure(const fs::path& home) {
    auto from = self().parent_path(), bin = home / "bin"; fs::create_directories(bin); bool changed = false;
    if (from != bin) for (auto* n : {L"BuildHelper.exe", L"bhcc.exe"}) {
        auto a = slurp(from / n), b = slurp(bin / n); if (!a || (b && *a == *b)) continue;
        if (!changed && runs(home)) { try { askJson(home, {{"op", "quit"}}); } catch (const std::exception&) {} for (int k = 0; k < 100 && runs(home); ++k) Sleep(100); }
        changed = true; std::error_code ec; auto old = bin / (std::wstring(n) + L".old"); fs::remove(old, ec);
        for (int k = 0;; ++k) { try { fs::rename(bin / n, old, ec); spill(bin / n, *a); break; } catch (const std::exception&) { if (k > 50) throw; Sleep(100); } }   // a launcher of a running build may hold it
    }
    if (from != bin) spill(home / "from.txt", utf8(self()));
    if (runs(home)) return;
    auto args = std::wstring(L"--background"); std::error_code ec; if (!fs::equivalent(home, defaultHome(), ec)) args = L"--home \"" + home.wstring() + L"\" " + args;
    spawn(bin / "BuildHelper.exe", args, home);
    for (int k = 0; k < 200; ++k) { if (runs(home)) return; Sleep(100); }
    auto why = slurp(home / "trouble.txt"); throw std::runtime_error(why ? *why : "The background program didn't start");
}
// Crane removed the package: nothing of it should go on running.
bool uninstalled(const fs::path& home) {
    auto t = slurp(home / "from.txt"); if (!t) return false; auto p = path(*t); std::error_code ec;
    if (fs::exists(p, ec) || p.wstring().find(L"\\Crane\\") == std::wstring::npos) return false;
    auto package = p.parent_path().parent_path(); for (int i = 0; i < 2; ++i) { if (!fs::exists(package, ec)) return true; for (auto& e : fs::recursive_directory_iterator(package, ec)) if (e.path().filename() == p.filename()) return false; }
    return true;
}
int background(const fs::path& home) {
    try {
        std::error_code ec; fs::create_directories(home); fs::remove(home / "trouble.txt", ec);
        if (uninstalled(home)) { autostart(false, home); return 0; }
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
        rtcInitLogger(RTC_LOG_ERROR, nullptr); rtcPreload(); { Node n(home); n.leave = [&] { return uninstalled(home); }; n.serve(); }
        if (uninstalled(home)) autostart(false, home);
        crane::shareCleanup(); rtcCleanup(); return 0;
    } catch (const std::exception& e) { try { spill(home / "trouble.txt", e.what()); } catch (...) {} return 1; }
}

// ---- the window ----
std::string text(const json& j, const char* k) { return j.contains(k) && j[k].is_string() ? j[k].get<std::string>() : ""; }
double number(const json& j, const char* k) { return j.contains(k) && j[k].is_number() ? j[k].get<double>() : 0; }
bool yes(const json& j, const char* k) { return j.contains(k) && j[k].is_boolean() && j[k].get<bool>(); }
std::string span(double s) { char b[64]; if (s < 60) snprintf(b, 64, "%.1f s", s); else if (s < 3600) snprintf(b, 64, "%.0f min", s / 60); else snprintf(b, 64, "%.1f h", s / 3600); return b; }
std::string size(double n) { char b[64]; if (n < 1e6) snprintf(b, 64, "%.0f KB", n / 1e3); else if (n < 1e9) snprintf(b, 64, "%.1f MB", n / 1e6); else snprintf(b, 64, "%.2f GB", n / 1e9); return b; }
void note(const std::string& s) { ui::PushStyleColor(ImGuiCol_Text, ui::GetStyleColorVec4(ImGuiCol_TextDisabled)); ui::TextWrapped("%s", s.c_str()); ui::PopStyleColor(); }
void line(const std::string& s) { ui::TextUnformatted(s.c_str()); }
const ImVec4 Good{.45f, .8f, .45f, 1}, Warm{.95f, .75f, .35f, 1}, Bad{.95f, .45f, .4f, 1};
struct Grid { bool on; Grid(const char* id, std::initializer_list<const char*> heads, std::vector<float> wide = {}) { on = ui::BeginTable(id, (int)heads.size(), ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_Resizable); if (on) { size_t i = 0; for (auto* h : heads) { ui::TableSetupColumn(h, wide.empty() ? 0 : ImGuiTableColumnFlags_WidthStretch, wide.empty() ? 0 : wide[i]); ++i; } ui::TableHeadersRow(); } } ~Grid() { if (on) ui::EndTable(); } void cell(const std::string& s) { ui::TableNextColumn(); line(s); } };
void facts(const char* id, std::initializer_list<std::pair<const char*, std::string>> list) {
    if (!ui::BeginTable(id, (int)list.size(), ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchSame)) return;
    for (auto& [n, v] : list) { ui::TableNextColumn(); ui::TextDisabled("%s", n); line(v); } ui::EndTable();
}

struct Window {
    fs::path home; SDL_Window* sdl = nullptr; int page = 0; std::mutex m; json s; std::string trouble, problem; std::atomic<bool> stop{false}; std::thread watch; std::deque<json> asks; std::string made; bool stats = false;
    char title[81] = {}, pass[128] = {}, code[128] = {}, codePass[128] = {}, label[61] = {}, name[61] = {}; bool approval = true, sure = false; int count = 1, days = 7;
    explicit Window(fs::path h) : home(std::move(h)) { watch = std::thread([this] { loop(); }); }
    ~Window() { stop = true; watch.join(); }
    void ask(json j) { std::lock_guard l(m); asks.push_back(std::move(j)); }
    void loop() {
        try { ensure(home); } catch (const std::exception& e) { std::lock_guard l(m); trouble = e.what(); }
        for (int k = 0; !stop; ++k) {
            json a; { std::lock_guard l(m); if (!asks.empty()) { a = asks.front(); asks.pop_front(); } }
            if (!a.is_null()) { try { auto r = askJson(home, a); std::lock_guard l(m); problem.clear(); if (r.contains("code")) made = r["code"]; } catch (const std::exception& e) { std::lock_guard l(m); problem = e.what(); } k = 0; }
            if (k % 10 == 0) { try { auto r = askJson(home, {{"op", "state"}, {"statistics", true}}); std::lock_guard l(m); s = std::move(r); trouble.clear(); } catch (const std::exception& e) { std::lock_guard l(m); if (trouble.empty()) trouble = e.what(); } SDL_Event e{}; e.type = SDL_EVENT_USER; SDL_PushEvent(&e); }
            Sleep(100);
        }
    }
    void copy(const std::string& what, const char* id) { ui::PushID(id); if (ui::Button("Copy")) ui::SetClipboardText(what.c_str()); ui::PopID(); }
    void secret(const std::string& c, const char* id) { ui::PushID(id); static std::map<ImGuiID, bool> shown; auto& on = shown[ui::GetID("s")]; line(on ? c : c.substr(0, 11) + "........"); ui::SameLine(); if (ui::SmallButton(on ? "Hide" : "Show")) on = !on; ui::SameLine(); if (ui::SmallButton("Copy")) ui::SetClipboardText(c.c_str()); ui::PopID(); }
    void field(const char* name_, char* b, size_t n, const char* hint = "", bool hidden = false) { ui::TextDisabled("%s", name_); ui::SetNextItemWidth(std::min(ui::GetContentRegionAvail().x, 28 * ui::GetFontSize())); ui::PushID(name_); ui::InputTextWithHint("##f", hint, b, n, hidden ? ImGuiInputTextFlags_Password : 0); ui::PopID(); }

    void overview() {
        auto& b = s["boss"]; double places = 0, busy = 0; int online = 0; if (b.contains("helpers")) for (auto& h : b["helpers"]) if (yes(h, "online") && yes(h, "approved")) { ++online; places += number(h["state"], "places"); busy += number(h, "running"); }
        facts("now", {{"Helpers online", std::to_string(online)}, {"Jobs on helpers", std::to_string((int)busy) + " of " + std::to_string((int)places)}, {"Jobs here", std::to_string((int)number(b, "homeBusy")) + " of " + std::to_string((int)number(b, "homePlaces"))}, {"Waiting", std::to_string((int)number(b, "waiting"))}});
        ui::Spacing();
        if (s.contains("network")) {
            auto& hours = s["statistics"]["hours"]; int64_t h1 = now() / 3600; std::vector<float> away(48), here(48); double remote = 0, home_ = 0, cached = 0, rs = 0, waited = 0, n = 0;
            for (int i = 0; i < 48; ++i) { auto k = std::to_string(h1 - 47 + i); if (!hours.contains(k)) continue; auto& x = hours[k]; away[i] = (float)number(x, "remote"); here[i] = (float)number(x, "home"); if (i >= 24) { remote += number(x, "remote"); home_ += number(x, "home"); cached += number(x, "cached"); rs += number(x, "remoteSeconds"); waited += number(x, "waited"); n += number(x, "count"); } }
            ui::SeparatorText("Whole network, last 24 hours");
            facts("day", {{"Done by helpers", std::to_string((int)remote)}, {"Done here", std::to_string((int)home_)}, {"Made before", std::to_string((int)cached)}, {"Processor time given", span(rs)}, {"Average wait", n ? span(waited / n) : "-"}});
            ui::Spacing(); float w = ui::GetContentRegionAvail().x, hgt = 5 * ui::GetFontSize();
            ui::TextDisabled("Jobs an hour on helpers, last two days"); ui::PlotHistogram("##away", away.data(), 48, 0, nullptr, 0, FLT_MAX, {w, hgt}); ui::TextDisabled("Jobs an hour on this computer"); ui::PlotHistogram("##here", here.data(), 48, 0, nullptr, 0, FLT_MAX, {w, hgt});
        } else { note("Create a network to let other computers compile for this one, or join one to help somebody else."); if (ui::Button("Create a network")) page = 1; ui::SameLine(); if (ui::Button("Join a network")) page = 3; }
        ui::SeparatorText("Latest jobs"); Grid g("recent", {"What", "Where", "Time", "Why here"}, {4, 3, 1.5f, 6});
        if (g.on) for (auto& r : s["recent"]) { auto w = text(r, "where"); g.cell(text(r, "what")); g.cell(w.empty() ? "This computer" : w == "cache" ? "Made before" : w); g.cell(w == "cache" ? "-" : span(number(r, "seconds"))); auto why = w.empty() ? text(r, "why") : ""; if (why.starts_with("a message: ")) why.erase(0, 11); g.cell(why.substr(0, why.find_first_of("\r\n"))); if (!why.empty() && ui::IsItemHovered()) ui::SetTooltip("%s", why.c_str()); }
    }
    void network() {
        if (!s.contains("network")) {
            ui::TextWrapped("A network is a group of computers that compile for this one. You are its admin: you decide who gets in, and only this computer hands out work."); ui::Spacing();
            field("Name", title, sizeof title, "My build network"); field("Passphrase (optional)", pass, sizeof pass, "Asked of every new computer", true); ui::Checkbox("I approve every new computer myself", &approval); ui::Spacing();
            ui::BeginDisabled(!title[0]); if (ui::Button("Create the network")) { ask({{"op", "create"}, {"title", title}, {"pass", pass}, {"approval", approval}}); pass[0] = 0; } ui::EndDisabled(); return;
        }
        auto& n = s["network"]; auto& b = s["boss"]; line(text(n, "title")); ui::SameLine(); if (yes(b, "open")) ui::TextColored(Good, "Open for helpers"); else ui::TextColored(Warm, "%s", text(b, "trouble").empty() ? "Connecting..." : text(b, "trouble").c_str());
        ui::TextDisabled("Join code"); secret(text(n, "code"), "code");
        note(std::string("On the other computer: open Build Helper, choose Networks I help, and enter this code. ") + (yes(n, "approval") ? "Then approve it here." : "It is let in by itself."));
        bool asking = false; for (auto& h : b["helpers"]) if (yes(h, "online") && !yes(h, "approved")) {
            if (!asking) ui::SeparatorText("Asking to help"); asking = true; ui::PushID(text(h, "key").c_str()); line(text(h, "name")); ui::SameLine(); ui::TextDisabled("%s, %d threads%s", text(h, "processor").c_str(), (int)number(h, "threads"), text(h, "gpu").empty() ? "" : (", " + text(h, "gpu")).c_str());
            if (ui::Button("Approve")) ask({{"op", "approve"}, {"key", text(h, "key")}}); ui::SameLine(); if (ui::Button("Decline")) ask({{"op", "block"}, {"key", text(h, "key")}}); ui::PopID();
        }
        ui::SeparatorText("Computers");
        { Grid g("helpers", {"Computer", "Now", "Hardware", "Today", "All time", ""});
          if (g.on) for (auto& h : b["helpers"]) if (yes(h, "approved") || yes(h, "blocked")) {
              ui::PushID(text(h, "key").c_str()); g.cell(text(h, "name")); ui::TableNextColumn(); auto& st = h["state"];
              if (yes(h, "blocked")) ui::TextColored(Bad, "Removed"); else if (!yes(h, "online")) ui::TextDisabled("Offline");
              else if (!yes(h, "sameMath") && !yes(n, "anyMath")) { ui::TextColored(Warm, "Not used"); if (ui::IsItemHovered()) ui::SetTooltip("Its Windows gives slightly different answers for sin, pow and the like,\nand the compiler works out constants with them.\nYou can allow this under Rules."); }
              else if (!text(st, "pause").empty()) { ui::TextColored(Warm, "Paused"); if (ui::IsItemHovered()) ui::SetTooltip("%s", text(st, "pause").c_str()); }
              else if (number(h, "fetching") > 0 && !number(h, "tools")) ui::TextColored(Warm, "Getting the compiler");
              else ui::TextColored(Good, "%d of %d", (int)number(h, "running"), (int)number(st, "places"));
              if (yes(h, "online")) ui::TextDisabled("Processor %d%%, %.0f ms away", int(number(st, "use") * 100), number(h, "rtt"));
              ui::TableNextColumn(); if (yes(h, "online")) { ui::Text("%d threads, %.0f GB", (int)number(h, "threads"), number(h, "memory")); if (!text(h, "gpu").empty()) ui::TextDisabled("%s%s", text(h, "gpu").c_str(), yes(st, "gpu") && yes(st, "programs") ? ", takes GPU tests" : ""); }
              for (auto* k : {"today", "total"}) { auto& t = h[k]; ui::TableNextColumn(); ui::Text("%d jobs, %s", (int)number(t, "jobs"), span(number(t, "cpu")).c_str()); if (number(t, "failed") > 0) ui::TextColored(Warm, "%d failed", (int)number(t, "failed")); else ui::TextDisabled("%s sent", size(number(t, "sent")).c_str()); }
              ui::TableNextColumn(); if (yes(h, "blocked")) { if (ui::SmallButton("Let back in")) ask({{"op", "approve"}, {"key", text(h, "key")}}); } else if (ui::SmallButton("Remove")) ask({{"op", "block"}, {"key", text(h, "key")}}); if (!yes(h, "online")) { ui::SameLine(); if (ui::SmallButton("Forget")) ask({{"op", "forget"}, {"key", text(h, "key")}}); } ui::PopID();
          } }
        ui::SeparatorText("Invitations for many computers"); note("A code that lets a number of computers in without asking you one by one, for a computer room for example. Anybody who gets it can use it until it runs out.");
        for (auto& i : n["invitations"]) { auto c = text(i, "code"); ui::PushID(c.c_str()); line((text(i, "label").empty() ? "Invitation" : text(i, "label")) + ": " + std::to_string((int)number(i, "left")) + " left"); if (number(i, "until") > 0) { ui::SameLine(); ui::TextDisabled("for %s", span(number(i, "until") - now()).c_str()); } secret(c, "c"); ui::SameLine(); if (ui::SmallButton("Withdraw")) ask({{"op", "uninvite"}, {"code", c}}); ui::PopID(); }
        field("What it is for", label, sizeof label, "Room 204"); ui::SetNextItemWidth(8 * ui::GetFontSize()); ui::InputInt("computers", &count); ui::SetNextItemWidth(8 * ui::GetFontSize()); ui::InputInt("days", &days); count = std::clamp(count, 1, 1000); days = std::clamp(days, 1, 365);
        if (ui::Button("Make an invitation")) { ask({{"op", "invite"}, {"label", label}, {"count", count}, {"days", days}}); label[0] = 0; }
        ui::SeparatorText("Rules"); bool a = yes(n, "approval"), t = yes(n, "sendTools"), x = yes(n, "anyMath");
        if (ui::Checkbox("I approve every new computer myself", &a)) ask({{"op", "network"}, {"approval", a}});
        if (ui::Checkbox("Send my compiler to helpers", &t)) ask({{"op", "network"}, {"sendTools", t}}); note("Helpers need the exact same compiler as this computer. Only turn this on for computers your compiler's licence covers.");
        if (ui::Checkbox("Use computers whose Windows calculates slightly differently", &x)) ask({{"op", "network"}, {"anyMath", x}}); note("Some constants, such as sin(0.7) written in the source, can then differ in the last digit depending on where a file was compiled.");
        field(yes(n, "pass") ? "New passphrase (empty: none)" : "Add a passphrase", pass, sizeof pass, "", true); if (ui::Button("Change passphrase")) { ask({{"op", "network"}, {"pass", pass}}); pass[0] = 0; }
        ui::Spacing(); if (!sure) { if (ui::Button("Close this network")) sure = true; } else { ui::TextColored(Warm, "All helpers are cut off, and the code stops working."); if (ui::Button("Close it")) { ask({{"op", "close"}}); sure = false; } ui::SameLine(); if (ui::Button("Keep it")) sure = false; }
    }
    void computer() {
        auto& x = s["machine"]; ui::Text("%s: %s, %d threads, %.0f GB", text(s, "name").c_str(), text(x, "processor").c_str(), (int)number(x, "threads"), number(x, "memory")); line(text(x, "gpu").empty() ? "No NVIDIA GPU: it compiles, and can run tests that need none" : text(x, "gpu") + ", " + std::to_string(int(number(x, "gpuMemory") / 1024 + .5)) + " GB, CUDA " + text(x, "cuda"));
        if (s.contains("trouble")) { ui::TextColored(Bad, "This computer can't help: %s", text(s, "trouble").c_str()); return; }
        Tally day, all; for (auto& [d, t] : s["mine"].items()) { auto v = Tally::read(t); all.add(v); if (d == today()) day = v; }
        ui::SeparatorText("What this computer has done for others");
        for (auto [n, t] : {std::pair{"Today", day}, {"All time", all}}) { ui::TextDisabled("%s", n); facts(n, {{"Jobs", std::to_string(t.jobs)}, {"Failed", std::to_string(t.failed)}, {"Processor time", span(t.cpu)}, {"Sent", size((double)t.sent)}, {"Received", size((double)t.received)}}); }
        ui::SeparatorText("Now"); auto p = text(s, "pause"); if (p.empty()) ui::TextColored(Good, "%d of %d places in use", (int)number(s, "busy"), (int)number(s, "places")); else ui::TextColored(Warm, "Paused: %s", p.c_str()); ui::SameLine(); ui::TextDisabled("processor %d%%", int(number(s, "use") * 100));
        for (auto& r : s["running"]) ui::BulletText("%s for %s, %s", text(r, "what").c_str(), text(r, "net").c_str(), span(number(r, "seconds")).c_str());
        ui::SeparatorText("When it helps"); auto h = s["share"]; int mode = text(h, "mode") == "off" ? 2 : text(h, "mode") == "idle" ? 1 : 0; const char* modes[] = {"Always", "When nobody is using it", "Never"}; ui::SetNextItemWidth(16 * ui::GetFontSize());
        if (ui::Combo("##mode", &mode, modes, 3)) ask({{"op", "set"}, {"share", {{"mode", mode == 2 ? "off" : mode ? "idle" : "always"}}}});
        static int percent = 0, homes = 0; static bool drag1 = false, drag2 = false; if (!drag1) percent = (int)number(h, "percent"); ui::SetNextItemWidth(16 * ui::GetFontSize()); ui::SliderInt("of the processor for others", &percent, 5, 100, "%d%%"); drag1 = ui::IsItemActive(); if (ui::IsItemDeactivatedAfterEdit()) ask({{"op", "set"}, {"share", {{"percent", percent}}}});
        bool b = yes(h, "battery"), pr = yes(h, "programs"), g = yes(h, "gpu"); if (ui::Checkbox("Also on battery", &b)) ask({{"op", "set"}, {"share", {{"battery", b}}}});
        if (ui::Checkbox("Let networks I help run their tests here", &pr)) ask({{"op", "set"}, {"share", {{"programs", pr}}}}); note("Their programs run in a locked box: no network, none of your files. Turn it on only for people you trust.");
        if (!text(x, "gpu").empty()) { ui::BeginDisabled(!pr); if (ui::Checkbox("Including tests that use the NVIDIA GPU", &g)) ask({{"op", "set"}, {"share", {{"gpu", g}}}}); ui::EndDisabled(); }
        ui::SeparatorText("Its own builds"); if (!drag2) homes = (int)number(s, "homePercent"); ui::SetNextItemWidth(16 * ui::GetFontSize()); ui::SliderInt("of the processor for jobs here", &homes, 5, 100, "%d%%"); drag2 = ui::IsItemActive(); if (ui::IsItemDeactivatedAfterEdit()) ask({{"op", "set"}, {"homePercent", homes}});
        ui::SeparatorText("General"); bool as = autostart(home); if (ui::Checkbox("Start with Windows", &as)) try { autostart(as, home); } catch (const std::exception& e) { std::string w = e.what(); problem = w; }
        note("Closing this window doesn't stop Build Helper. It keeps " + size(number(s, "disk")) + " of files from jobs, 12 GB at most."); field("Name others see", name, sizeof name, text(s, "name").c_str()); ui::BeginDisabled(!name[0]); if (ui::Button("Rename")) { ask({{"op", "set"}, {"name", name}}); name[0] = 0; } ui::EndDisabled(); ui::SameLine();
        if (ui::Button("Stop Build Helper")) { ask({{"op", "quit"}}); }
    }
    void joined() {
        for (auto& j : s["joined"]) { ui::PushID(text(j, "id").c_str()); line(text(j, "title").empty() ? "Network " + text(j, "id").substr(0, 11) : text(j, "title")); ui::SameLine(); ui::TextColored(yes(j, "approved") ? Good : Warm, "%s", text(j, "status").c_str()); if (!text(j, "why").empty()) note(text(j, "why")); if (ui::SmallButton("Leave")) ask({{"op", "leave"}, {"code", text(j, "id")}}); ui::PopID(); ui::Spacing(); }
        ui::SeparatorText("Help a network"); field("Join code", code, sizeof code, "bh-..."); field("Passphrase, if it has one", codePass, sizeof codePass, "", true);
        ui::BeginDisabled(!code[0]); if (ui::Button("Join")) { ask({{"op", "join"}, {"code", code}, {"pass", codePass}}); code[0] = codePass[0] = 0; } ui::EndDisabled();
        note("Its admin can then use this computer to compile, within the limits you set under This computer. You connect to each other directly, so the admin can see this computer's internet address, name and hardware. Compiles run in a locked box without access to your files or the network.");
    }
    void builds() {
        auto bin = home / "bin" / "bhcc.exe"; auto p = utf8(bin); for (auto& c : p) if (c == '\\') c = '/';
        ui::TextWrapped("Put the launcher in front of the compiler and start more jobs at once than this computer could run itself."); ui::SeparatorText("CMake with Ninja");
        auto cm = "cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER_LAUNCHER=\"" + p + "\" -DCMAKE_CXX_COMPILER_LAUNCHER=\"" + p + "\" -DCMAKE_CUDA_COMPILER_LAUNCHER=\"" + p + "\" -DCMAKE_C_LINKER_LAUNCHER=\"" + p + "\" -DCMAKE_CXX_LINKER_LAUNCHER=\"" + p + "\" -S . -B build"; ui::TextWrapped("%s", cm.c_str()); copy(cm, "cm");
        auto nj = "ninja -C build -j " + std::to_string((int)number(s, "jobs")); line(nj); ui::SameLine(); copy(nj, "nj"); note("The number fits the helpers that are online now. bhcc --jobs prints it for scripts.");
        ui::SeparatorText("Tests"); auto t = "\"" + p + "\" run -- test.exe --option"; line(t); ui::SameLine(); copy(t, "t"); note("Goes to a helper that allows tests. Add --gpu for one with an NVIDIA GPU, --with FILE for files it reads and --out FILE for files it writes.");
        ui::SeparatorText("What goes to helpers"); note("C and C++ compiles with Microsoft's compiler (cl.exe), without precompiled headers or debug information (/Zi, /Z7). Everything else, such as nvcc and links, runs here and waits its turn.");
    }
    void draw() {
        std::lock_guard l(m); auto* v = ui::GetMainViewport(); ui::SetNextWindowPos(v->WorkPos); ui::SetNextWindowSize(v->WorkSize); ui::Begin("Build Helper", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);
        float em = ui::GetFontSize(); ui::BeginChild("side", {12 * em, 0}, ImGuiChildFlags_Borders); const char* pages[] = {"Overview", "My network", "This computer", "Networks I help", "Set up builds"}; int asking = 0; if (s.contains("boss") && s["boss"].contains("helpers")) for (auto& h : s["boss"]["helpers"]) asking += yes(h, "online") && !yes(h, "approved");
        for (int i = 0; i < 5; ++i) { auto n = std::string(pages[i]) + (i == 1 && asking ? " (" + std::to_string(asking) + ")" : "") + "##" + std::to_string(i); if (ui::Selectable(n.c_str(), page == i)) { page = i; sure = false; } } ui::EndChild(); ui::SameLine(); ui::BeginChild("page", {0, 0}, ImGuiChildFlags_Borders);
        if (!problem.empty()) { ui::PushStyleColor(ImGuiCol_Text, Bad); ui::TextWrapped("%s", problem.c_str()); ui::PopStyleColor(); if (ui::SmallButton("OK")) problem.clear(); ui::Separator(); }
        if (!trouble.empty() && s.is_null()) ui::TextWrapped("%s", trouble.c_str()); else if (s.is_null()) line("Starting...");
        else { if (!trouble.empty()) { ui::TextColored(Warm, "%s", trouble.c_str()); ui::SameLine(); if (ui::SmallButton("Start it again")) { trouble.clear(); auto h = home; std::thread([h] { try { ensure(h); } catch (...) {} }).detach(); } }
            try { switch (page) { case 0: overview(); break; case 1: network(); break; case 2: computer(); break; case 3: joined(); break; default: builds(); } } catch (const json::exception&) {} }
        ui::EndChild(); ui::End();
    }
};
int window(const fs::path& home, const std::string& shot, int page) {
    need(SDL_Init(SDL_INIT_VIDEO), SDL_GetError()); float scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay()); if (scale <= 0) scale = 1;
    auto* w = SDL_CreateWindow("Build Helper", int(980 * scale), int(660 * scale), SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN); need(w, SDL_GetError()); SDL_SetWindowMinimumSize(w, 650, 420);
    crane::chrome::Frame frame; frame.attach(w); auto* r = SDL_CreateRenderer(w, nullptr); need(r, SDL_GetError()); SDL_SetRenderVSync(r, 1); IMGUI_CHECKVERSION(); ui::CreateContext(); auto& io = ui::GetIO(); io.IniFilename = nullptr; io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    need(ImGui_ImplSDL3_InitForSDLRenderer(w, r) && ImGui_ImplSDLRenderer3_Init(r), "Cannot start the window"); if (shot.empty()) SDL_ShowWindow(w);
    {
        Window app(home); app.page = page; bool over = false; auto begun = Clock::now(); int ready = 0;
        while (!over) {
            SDL_Event e; while (SDL_PollEvent(&e)) { ImGui_ImplSDL3_ProcessEvent(&e); if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) over = true; }
            if (frame.closeRequested) over = true; if (SDL_GetWindowFlags(w) & SDL_WINDOW_MINIMIZED) { SDL_WaitEventTimeout(nullptr, 500); continue; }
            ImGui_ImplSDLRenderer3_NewFrame(); ImGui_ImplSDL3_NewFrame(); ui::GetStyle().FontScaleDpi = std::max(1.f, SDL_GetWindowDisplayScale(w) / io.DisplayFramebufferScale.y); ui::NewFrame(); frame.draw("Build Helper"); app.draw(); ui::Render();
            SDL_SetRenderScale(r, io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y); SDL_SetRenderDrawColor(r, 0, 0, 0, 255); SDL_RenderClear(r); ImGui_ImplSDLRenderer3_RenderDrawData(ui::GetDrawData(), r);
            if (!shot.empty()) { bool have; { std::lock_guard l(app.m); have = !app.s.is_null(); } if (have && ++ready > 5) { auto* px = SDL_RenderReadPixels(r, nullptr); need(px && SDL_SaveBMP(px, shot.c_str()), SDL_GetError()); SDL_DestroySurface(px); over = true; } need(Clock::now() - begun < 60s, "No picture"); }
            SDL_RenderPresent(r); SDL_WaitEventTimeout(nullptr, ui::IsAnyItemActive() ? 8 : shot.empty() ? 120 : 20);
        }
    }
    ImGui_ImplSDLRenderer3_Shutdown(); ImGui_ImplSDL3_Shutdown(); ui::DestroyContext(); SDL_DestroyRenderer(r); SDL_DestroyWindow(w); SDL_Quit(); return 0;
}
constexpr char Usage[] =
    "Build Helper\n"
    "  BuildHelper                              the window\n"
    "  BuildHelper create NAME [--pass P]       makes a network and prints its code\n"
    "  BuildHelper invite N [--days D]          a code that lets N computers in by itself\n"
    "  BuildHelper join CODE [--pass P] [--name N] [--idle] [--percent N] [--tests] [--autostart]\n"
    "  BuildHelper approve | status | stop | ask JSON\n"
    "  --home FOLDER                            keep everything in this folder\n";
}
}
int main(int argc, char** argv) {
    using namespace bh; std::vector<std::string> a; int n = 0; auto** w = CommandLineToArgvW(GetCommandLineW(), &n); for (int i = 1; i < n; ++i) a.push_back(utf8(std::wstring(w[i]))); (void)argc; (void)argv;
    auto take = [&](const std::string& k, bool value = true) -> std::optional<std::string> { for (size_t i = 0; i < a.size(); ++i) if (a[i] == k) { std::string v; if (value && i + 1 < a.size()) { v = a[i + 1]; a.erase(a.begin() + i + 1); } a.erase(a.begin() + i); return v; } return {}; };
    bool talks = false;
    try {
        need(sodium_init() >= 0, "Cannot start the encryption library");
        if (!a.empty() && a[0] == "--gpu-info") { auto t = gpuInfo(); DWORD k; WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), t.data(), (DWORD)t.size(), &k, nullptr); return 0; }
        auto h = take("--home"); auto home = h ? fs::absolute(path(*h)) : defaultHome(); if (take("--background", false)) return background(home);
        auto shot = take("--screenshot"); auto page = take("--page"); if (a.empty()) return window(home, shot.value_or(""), page ? atoi(page->c_str()) : 0);
        talks = true; auto kind = GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)); if (kind == FILE_TYPE_UNKNOWN && AttachConsole(ATTACH_PARENT_PROCESS)) { FILE* f; freopen_s(&f, "CONOUT$", "w", stdout); freopen_s(&f, "CONOUT$", "w", stderr); }
        auto cmd = a[0]; auto pass = take("--pass"), name = take("--name"), percent = take("--percent"), days = take("--days"); bool idle = bool(take("--idle", false)), tests = bool(take("--tests", false)), start = bool(take("--autostart", false)); auto arg = [&] { need(a.size() > 1, Usage); return a[1]; };
        if (cmd == "stop") { askJson(home, {{"op", "quit"}}); return 0; }
        ensure(home);
        if (cmd == "create") { auto r = askJson(home, {{"op", "create"}, {"title", arg()}, {"pass", pass.value_or("")}}); puts(r["network"]["code"].get<std::string>().c_str()); }
        else if (cmd == "invite") { puts(askJson(home, {{"op", "invite"}, {"count", atoi(arg().c_str())}, {"days", days ? atoi(days->c_str()) : 7}})["code"].get<std::string>().c_str()); }
        else if (cmd == "join") {
            json share = json::object(); if (idle) share["mode"] = "idle"; if (percent) share["percent"] = atoi(percent->c_str()); if (tests) share["programs"] = true; json set = {{"op", "set"}, {"share", share}}; if (name) set["name"] = *name; askJson(home, set); askJson(home, {{"op", "join"}, {"code", arg()}, {"pass", pass.value_or("")}}); if (start) autostart(true, home); puts("Joining. BuildHelper status shows how it goes.");
        } else if (cmd == "approve") { int k = 0; for (auto& x : askJson(home, {{"op", "state"}})["boss"].value("helpers", json::array())) if (yes(x, "online") && !yes(x, "approved")) { askJson(home, {{"op", "approve"}, {"key", x["key"]}}); printf("Approved %s\n", text(x, "name").c_str()); ++k; } if (!k) puts("Nobody is asking"); }
        else if (cmd == "status") {
            auto s = askJson(home, {{"op", "state"}}); auto& b = s["boss"]; if (s.contains("network")) { printf("Network %s: %s\n", text(s["network"], "title").c_str(), yes(b, "open") ? "open" : "connecting"); for (auto& x : b["helpers"]) printf("  %-24s %-9s %3d of %3d  %s\n", text(x, "name").c_str(), !yes(x, "online") ? "offline" : yes(x, "approved") ? "online" : "asking", (int)number(x, "running"), x.contains("state") ? (int)number(x["state"], "places") : 0, x.contains("state") ? text(x["state"], "pause").c_str() : ""); }
            for (auto& j : s["joined"]) printf("Helps %s: %s %s\n", text(j, "title").c_str(), text(j, "status").c_str(), text(j, "why").c_str()); printf("Here: %d of %d, waiting %d, suggested jobs %d\n", (int)number(b, "homeBusy"), (int)number(b, "homePlaces"), (int)number(b, "waiting"), (int)number(s, "jobs"));
        } else if (cmd == "ask") puts(askJson(home, json::parse(arg())).dump(1).c_str());
        else { fputs(Usage, stderr); return 2; }
        return 0;
    } catch (const std::exception& e) { if (talks) fprintf(stderr, "%s\n", e.what()); else SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Build Helper", e.what(), nullptr); return 1; }
}
