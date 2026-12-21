#pragma once
// Optional background host (PR 14). Tray and headless operation reuse the profile engine. Nothing here runs unless the
// person turned it on, and no setting here can approve a first trust or a private join without a person present.
#include "ipc.hpp"
#include "swarm.hpp"

namespace crane::host {
namespace fs = std::filesystem;

// Each of these is its own choice. Closing a window is not quitting, and neither implies starting at login.
struct Preferences {
    std::string onClose = "quit";            // quit, hide (keep running in the tray) or ask
    bool startAtLogin = false;
    bool presence = false;                   // announce this device to networks it belongs to
    std::string incoming = "ask";            // ask, or "trusted": auto-accept small public offers from senders already approved by hand
    uint64_t autoAcceptMaxBytes = 64u << 20;
    bool blockOnMetered = true, blockOnBatterySaver = true;
    int quietStartMinute = -1, quietEndMinute = -1;    // minutes after local midnight. -1 means no quiet hours
    uint64_t storageQuotaBytes = 2ull << 30;           // for background cache and seeding together
    distribution::SeedConsent seeding;                 // off by default
    json toJson() const;
    static Preferences fromJson(const json& j);        // unknown or out-of-range values fall back to the safe default
};
struct Environment {
    int64_t now = 0;
    int64_t tzOffsetSeconds = 0;
    bool metered = false, batterySaver = false;
    bool credentialStoreLocked = false, hasAdminCredential = false;
};
struct Verdict { bool allowed; std::string reason; };

class Policy {
    Preferences prefs_;
    uint64_t used_ = 0;
public:
    explicit Policy(Preferences p) : prefs_(std::move(p)) {}
    const Preferences& prefs() const { return prefs_; }
    void set(Preferences p) { prefs_ = std::move(p); }

    enum class CloseAction { Quit, Hide, Ask };
    CloseAction onClose(size_t activeTransfers) const;      // closing the window. Quitting is a separate, explicit act that always stops everything
    Verdict mayStartAtLogin() const;
    bool inQuietHours(const Environment& env) const;
    // May background work (scheduled syncs, seeding, presence) run right now?
    Verdict mayRunBackgroundWork(const Environment& env) const;
    // Unattended acceptance. First contact, private networks and anything over the cap always need a person.
    struct Offer { bool senderApprovedByHand = false, firstContact = false, privateNetwork = false; uint64_t bytes = 0; };
    Verdict mayAutoAccept(const Offer& o, const Environment& env) const;
    Verdict mayApproveJoin() const { return {false, "joining a network needs a person to approve it"}; }   // never unattended
    // Administration needs the right credential, unlocked, in the hands of a person. A host without it can only serve.
    Verdict mayAdminister(const Environment& env) const;
    // Storage accounting shared by cache and seeding.
    Verdict reserve(uint64_t bytes);
    void release(uint64_t bytes) { used_ = bytes > used_ ? 0 : used_ - bytes; }
    uint64_t used() const { return used_; }
    // Text safe to show on a locked screen: counts and states, never names, peers or file titles.
    static std::string notification(const std::string& kind, size_t count);
    // After sleep, a clock jump means connections died. Returns true when sessions should be re-established.
    static bool wokeFromSleep(int64_t lastTick, int64_t now, int64_t expectedInterval = 60) { return now - lastTick > expectedInterval * 3; }
    distribution::Seeder makeSeeder(std::function<bool(const std::string&, const std::string&)> member) const { return distribution::Seeder(prefs_.seeding, std::move(member)); }
};

// The first process to start owns the engine. Later ones attach to it, so a GUI opening or restarting never forks a second
// copy of jobs, and removing the host returns everything to the portable behavior.
class Engine {
    std::unique_ptr<crane::Engine> own_;
    std::unique_ptr<ipc::Server> server_;
    std::unique_ptr<ipc::Client> client_;
public:
    explicit Engine(const fs::path& home);
    bool attached() const { return client_ != nullptr; }
    crane::json call(const crane::json& request);
};
}
