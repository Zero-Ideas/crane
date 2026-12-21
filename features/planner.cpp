#include "planner.hpp"
#include "json.hpp"
#include <algorithm>
#include <fstream>
#include <sodium.h>

namespace crane::features {
using json = nlohmann::json;

const char* name(Code c) {
    switch (c) {
        case Code::StalePlan: return "STALE_PLAN";
        case Code::NotApproved: return "NOT_APPROVED";
        case Code::Blocked: return "BLOCKED";
        case Code::JobsActive: return "JOBS_ACTIVE";
        case Code::ApplyFailed: return "APPLY_FAILED";
        case Code::Storage: return "STORAGE";
        case Code::InvalidInput: return "INVALID_INPUT";
    }
    return "UNKNOWN";
}

namespace {
std::string hashOf(const std::string& s) {
    unsigned char d[32]; char hex[65];
    crypto_hash_sha256(d, (const unsigned char*)s.data(), s.size());
    sodium_bin2hex(hex, sizeof hex, d, sizeof d);
    return hex;
}
const char* actionName(Action a) {
    switch (a) { case Action::Install: return "install"; case Action::Upgrade: return "upgrade"; case Action::Remove: return "remove";
                 case Action::Disable: return "disable"; case Action::Enable: return "enable"; }
    return "?";
}
template<class T> void unique(std::vector<T>& v) { std::sort(v.begin(), v.end()); v.erase(std::unique(v.begin(), v.end()), v.end()); }

// Dependencies first.
void order(const std::set<std::string>& ids, const ReleaseSet& set, std::vector<std::string>& out, std::set<std::string>& seen, const std::string& id) {
    if (!ids.count(id) || !seen.insert(id).second) return;
    auto it = set.components.find(id);
    if (it != set.components.end()) for (auto& dep : it->second.requires_) order(ids, set, out, seen, dep);
    out.push_back(id);
}
}

std::string ReleaseSet::digest() const {
    json j = {{"platform", platform}, {"core_api", coreApi}, {"components", json::array()}};
    for (auto& [id, c] : components) j["components"].push_back({id, c.version, c.digest, c.requires_, c.conflicts, c.permissions, c.coreApiMin, c.coreApiMax});
    return hashOf(j.dump());
}

Plan plan(const Profile& profile, const ReleaseSet& set, const Change& change, const Leases& leases) {
    Plan p;
    p.profileRevision = profile.revision;
    p.platform = set.platform;
    p.releaseSetDigest = set.digest();
    p.removeData = change.removeData;

    std::set<std::string> requested = profile.requested;
    for (auto& id : change.add) requested.insert(id);
    for (auto& id : change.remove) requested.erase(id);
    std::set<std::string> disabled = profile.disabled;
    for (auto& id : change.disable) disabled.insert(id);
    for (auto& id : change.enable) disabled.erase(id);
    for (auto& id : change.remove) disabled.erase(id);

    // The closure of what was asked for: everything that must also be present.
    std::set<std::string> want;
    std::vector<std::string> pending(requested.begin(), requested.end());
    std::map<std::string, std::string> neededBy;
    while (!pending.empty()) {
        auto id = pending.back(); pending.pop_back();
        if (!want.insert(id).second) continue;
        auto it = set.components.find(id);
        if (it == set.components.end()) {
            p.blockers.push_back(id + " is not part of the compatible release for " + set.platform + ". A newer Crane release is required" +
                                 (neededBy.count(id) ? " (needed by " + neededBy[id] + ")" : ""));
            continue;
        }
        if (set.coreApi < it->second.coreApiMin || set.coreApi > it->second.coreApiMax)
            p.blockers.push_back(id + " does not support Core API " + std::to_string(set.coreApi) + ". A Core upgrade is required");
        for (auto& dep : it->second.requires_) { neededBy.emplace(dep, id); pending.push_back(dep); }
    }
    for (auto& id : want) if (!requested.count(id)) p.required.push_back(id);

    // Something still needed cannot be removed or switched off.
    for (auto& id : change.remove)
        if (want.count(id)) p.blockers.push_back(id + " is still needed by " + (neededBy.count(id) ? neededBy[id] : std::string("another feature")) + ". Remove them together or keep both");
    for (auto& id : disabled)
        for (auto& other : want)
            if (other != id && !disabled.count(other)) {
                auto it = set.components.find(other);
                if (it != set.components.end() && std::find(it->second.requires_.begin(), it->second.requires_.end(), id) != it->second.requires_.end())
                    p.blockers.push_back(id + " cannot be disabled while " + other + " is enabled and needs it");
            }
    auto declares = [&](const std::string& a, const std::string& b) {
        auto it = set.components.find(a);
        return it != set.components.end() && std::find(it->second.conflicts.begin(), it->second.conflicts.end(), b) != it->second.conflicts.end();
    };
    for (auto& a : want)
        for (auto& b : want)
            if (a < b && (declares(a, b) || declares(b, a))) p.blockers.push_back(a + " conflicts with " + b);   // either side may declare it

    std::set<std::string> have;
    for (auto& [id, v] : profile.installed) have.insert(id);
    std::vector<std::string> installOrder, removeOrder;
    {
        std::set<std::string> seen;
        for (auto& id : want) order(want, set, installOrder, seen, id);
        std::set<std::string> gone;
        for (auto& id : have) if (!want.count(id)) gone.insert(id);
        std::set<std::string> seen2;
        std::vector<std::string> deps;
        for (auto& id : gone) order(gone, set, deps, seen2, id);
        removeOrder.assign(deps.rbegin(), deps.rend());      // dependents first
    }
    for (auto& id : removeOrder) p.steps.push_back({Action::Remove, id, profile.installed.at(id), ""});
    for (auto& id : installOrder) {
        auto it = set.components.find(id);
        if (it == set.components.end()) continue;
        auto cur = profile.installed.find(id);
        if (cur == profile.installed.end()) p.steps.push_back({Action::Install, id, it->second.version, it->second.digest});
        else if (cur->second != it->second.version) p.steps.push_back({Action::Upgrade, id, it->second.version, it->second.digest});
    }
    for (auto& id : installOrder) {
        bool nowOff = disabled.count(id) > 0, wasOff = profile.disabled.count(id) > 0;
        auto it = set.components.find(id);
        if (it == set.components.end() || !have.count(id)) continue;
        if (nowOff && !wasOff) p.steps.push_back({Action::Disable, id, profile.installed.at(id), ""});
        if (!nowOff && wasOff) p.steps.push_back({Action::Enable, id, it->second.version, it->second.digest});
    }

    for (auto& s : p.steps) {
        if (s.action == Action::Install || s.action == Action::Upgrade || s.action == Action::Enable) {
            auto it = set.components.find(s.id);
            if (it != set.components.end())
                for (auto& perm : it->second.permissions) if (!profile.granted.count(perm)) p.permissionsAdded.push_back(perm);
        }
        if (s.action != Action::Install && s.action != Action::Enable && leases.count(s.id)) p.drain.push_back(s.id);
    }
    unique(p.permissionsAdded); unique(p.drain); unique(p.required); unique(p.blockers);

    json j = {{"revision", p.profileRevision}, {"platform", p.platform}, {"set", p.releaseSetDigest}, {"remove_data", p.removeData},
              {"permissions", p.permissionsAdded}, {"blockers", p.blockers}, {"steps", json::array()}};
    for (auto& s : p.steps) j["steps"].push_back({actionName(s.action), s.id, s.version, s.digest});
    j["requested"] = requested;
    j["disabled"] = disabled;
    p.digest = hashOf(j.dump());
    return p;
}

Profile Store::load() const {
    Profile p;
    std::error_code ec;
    if (!fs::exists(file_, ec)) return p;
    std::ifstream in(file_, std::ios::binary);
    auto doc = json::parse(in, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) throw Error(Code::Storage, "features.json is unreadable");
    p.revision = doc.value("revision", 0);
    for (auto& v : doc.value("requested", json::array())) if (v.is_string()) p.requested.insert(v.get<std::string>());
    for (auto& v : doc.value("disabled", json::array())) if (v.is_string()) p.disabled.insert(v.get<std::string>());
    for (auto& v : doc.value("granted", json::array())) if (v.is_string()) p.granted.insert(v.get<std::string>());
    json installed = doc.value("installed", json::object());
    for (auto& [k, v] : installed.items()) if (v.is_string()) p.installed[k] = v.get<std::string>();
    return p;
}
void Store::save(const Profile& p) const {
    json doc = {{"revision", p.revision}, {"requested", p.requested}, {"installed", p.installed}, {"disabled", p.disabled}, {"granted", p.granted}};
    std::error_code ec;
    fs::create_directories(file_.parent_path(), ec);
    auto tmp = file_; tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << doc.dump(2);
        out.flush();
        if (!out) throw Error(Code::Storage, "cannot write features.json");
    }
    fs::rename(tmp, file_, ec);
    if (ec) throw Error(Code::Storage, "cannot replace features.json: " + ec.message());
}

Applied apply(const Plan& reviewed, const std::string& approved, const Change& change, Store& store, const ReleaseSet& set,
              const Leases& leases, ModuleOps& ops, bool whenIdle) {
    auto profile = store.load();
    auto now = plan(profile, set, change, leases);
    if (now.digest != reviewed.digest || now.profileRevision != reviewed.profileRevision)
        throw Error(Code::StalePlan, "Things changed since you reviewed this plan. Review it again");
    if (approved != reviewed.digest) throw Error(Code::NotApproved, "Approve the exact plan that was shown");
    if (!now.blockers.empty()) throw Error(Code::Blocked, "This change cannot be applied", now.blockers);
    if (!now.drain.empty()) {
        if (whenIdle) return Applied::Deferred;                                       // the caller applies it once the work ends
        throw Error(Code::JobsActive, "Running work uses these features. Wait for it, or choose Apply when idle", now.drain);
    }
    std::vector<Step> done;
    try {
        for (auto& s : now.steps) {
            switch (s.action) {
                case Action::Install: case Action::Upgrade: ops.install(s); done.push_back(s); ops.activate(s); break;
                case Action::Enable: ops.activate(s); done.push_back(s); break;
                case Action::Disable: ops.deactivate(s.id); done.push_back(s); break;
                case Action::Remove: ops.deactivate(s.id); done.push_back(s); ops.remove(s.id, now.removeData); break;
            }
        }
        auto next = profile;
        ++next.revision;
        next.requested = profile.requested;
        for (auto& id : change.add) next.requested.insert(id);
        for (auto& id : change.remove) next.requested.erase(id);
        for (auto& s : now.steps) {
            if (s.action == Action::Install || s.action == Action::Upgrade) next.installed[s.id] = s.version;
            if (s.action == Action::Remove) { next.installed.erase(s.id); next.disabled.erase(s.id); }
            if (s.action == Action::Disable) next.disabled.insert(s.id);
            if (s.action == Action::Enable) next.disabled.erase(s.id);
        }
        for (auto& perm : now.permissionsAdded) next.granted.insert(perm);
        store.save(next);                                                              // the profile changes only after every step worked
    } catch (const std::exception& e) {
        std::string original = e.what();
        for (auto it = done.rbegin(); it != done.rend(); ++it) { try { ops.undo(*it); } catch (...) {} }   // best effort, newest first
        throw Error(Code::ApplyFailed, "The change failed and was undone: " + original);
    }
    return Applied::Done;
}
}
