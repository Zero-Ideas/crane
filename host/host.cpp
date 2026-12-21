#include "host.hpp"
#include <algorithm>

namespace crane::host {

json Preferences::toJson() const {
    return {{"on_close", onClose}, {"start_at_login", startAtLogin}, {"presence", presence}, {"incoming", incoming}, {"auto_accept_max_bytes", autoAcceptMaxBytes},
            {"block_on_metered", blockOnMetered}, {"block_on_battery_saver", blockOnBatterySaver}, {"quiet_start", quietStartMinute}, {"quiet_end", quietEndMinute},
            {"storage_quota", storageQuotaBytes}, {"seed", {{"enabled", seeding.enabled}, {"scope", seeding.scope == distribution::Scope::Network ? "network" : "public"}, {"cap", seeding.capBytesPerSecond}, {"until", seeding.until}}}};
}
Preferences Preferences::fromJson(const json& j) {
    Preferences p;                                         // every default is the cautious one, and a value of the wrong type is ignored
    if (!j.is_object()) return p;
    auto flag = [](const json& o, const char* k, bool fallback) { return o.contains(k) && o[k].is_boolean() ? o[k].get<bool>() : fallback; };
    auto whole = [](const json& o, const char* k, int64_t fallback) { return o.contains(k) && o[k].is_number_integer() ? o[k].get<int64_t>() : fallback; };
    auto pick = [&](const char* k, std::initializer_list<const char*> ok, std::string& out) {
        if (j.contains(k) && j[k].is_string()) for (auto* o : ok) if (j[k] == o) out = o;
    };
    pick("on_close", {"quit", "hide", "ask"}, p.onClose);
    pick("incoming", {"ask", "trusted"}, p.incoming);
    p.startAtLogin = flag(j, "start_at_login", false); p.presence = flag(j, "presence", false);
    p.blockOnMetered = flag(j, "block_on_metered", true); p.blockOnBatterySaver = flag(j, "block_on_battery_saver", true);
    auto minute = [&](const char* k) { auto v = whole(j, k, -1); return v >= 0 && v < 1440 ? (int)v : -1; };
    p.quietStartMinute = minute("quiet_start"); p.quietEndMinute = minute("quiet_end");
    if (p.quietStartMinute < 0 || p.quietEndMinute < 0) p.quietStartMinute = p.quietEndMinute = -1;
    auto cap = whole(j, "auto_accept_max_bytes", (int64_t)p.autoAcceptMaxBytes);
    p.autoAcceptMaxBytes = (uint64_t)std::clamp<int64_t>(cap, 0, 1ll << 30);
    auto quota = whole(j, "storage_quota", (int64_t)p.storageQuotaBytes);
    if (quota >= 0) p.storageQuotaBytes = (uint64_t)quota;
    if (j.contains("seed") && j["seed"].is_object()) {
        auto& sd = j["seed"];
        p.seeding.enabled = flag(sd, "enabled", false);
        p.seeding.scope = sd.contains("scope") && sd["scope"] == "network" ? distribution::Scope::Network : distribution::Scope::Public;
        auto rate = whole(sd, "cap", (int64_t)p.seeding.capBytesPerSecond);
        if (rate >= 0) p.seeding.capBytesPerSecond = (uint64_t)rate;
        p.seeding.until = whole(sd, "until", 0);
    }
    return p;
}

Policy::CloseAction Policy::onClose(size_t active) const {
    if (prefs_.onClose == "hide") return CloseAction::Hide;
    if (prefs_.onClose == "ask" || (prefs_.onClose == "quit" && active > 0)) return active > 0 ? CloseAction::Ask : CloseAction::Quit;   // never abandon a transfer silently
    return CloseAction::Quit;
}
Verdict Policy::mayStartAtLogin() const { return prefs_.startAtLogin ? Verdict{true, ""} : Verdict{false, "start at login is off"}; }

bool Policy::inQuietHours(const Environment& env) const {
    if (prefs_.quietStartMinute < 0) return false;
    auto local = ((env.now + env.tzOffsetSeconds) % 86400 + 86400) % 86400;
    int minute = (int)(local / 60);
    int a = prefs_.quietStartMinute, b = prefs_.quietEndMinute;
    return a <= b ? (minute >= a && minute < b) : (minute >= a || minute < b);     // a window may cross midnight
}
Verdict Policy::mayRunBackgroundWork(const Environment& env) const {
    if (prefs_.blockOnMetered && env.metered) return {false, "metered connection"};
    if (prefs_.blockOnBatterySaver && env.batterySaver) return {false, "battery saver is on"};
    if (inQuietHours(env)) return {false, "quiet hours"};
    return {true, ""};
}
Verdict Policy::mayAutoAccept(const Offer& o, const Environment& env) const {
    if (prefs_.incoming != "trusted") return {false, "incoming offers always ask"};
    if (o.firstContact || !o.senderApprovedByHand) return {false, "a first trust needs a person"};
    if (o.privateNetwork) return {false, "private offers need a person"};
    if (o.bytes > prefs_.autoAcceptMaxBytes) return {false, "too large to accept unattended"};
    return mayRunBackgroundWork(env);
}
Verdict Policy::mayAdminister(const Environment& env) const {
    if (!env.hasAdminCredential) return {false, "this device holds no admin credential"};
    if (env.credentialStoreLocked) return {false, "the credential store is locked"};
    return {true, ""};
}
Verdict Policy::reserve(uint64_t bytes) {
    if (bytes > prefs_.storageQuotaBytes || used_ > prefs_.storageQuotaBytes - bytes) return {false, "the storage quota would be exceeded"};
    used_ += bytes;
    return {true, ""};
}
std::string Policy::notification(const std::string& kind, size_t count) {
    if (kind == "received") return std::to_string(count) + (count == 1 ? " item received" : " items received");
    if (kind == "offer") return std::to_string(count) + (count == 1 ? " offer is waiting" : " offers are waiting");
    if (kind == "update") return std::to_string(count) + (count == 1 ? " update is available" : " updates are available");
    return "Crane needs your attention";
}

Engine::Engine(const fs::path& home) {
    try { client_ = std::make_unique<ipc::Client>(home); return; } catch (const std::exception&) {}      // someone already hosts it: join them
    own_ = std::make_unique<crane::Engine>(home);
    try { server_ = std::make_unique<ipc::Server>(*own_, home); } catch (const std::exception&) {
        own_.reset();                                                                                          // lost a race to another starter: attach to the winner
        client_ = std::make_unique<ipc::Client>(home);
    }
}
crane::json Engine::call(const crane::json& request) { return client_ ? client_->call(request) : own_->handle(request); }
}
