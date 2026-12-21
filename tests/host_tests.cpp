// PR 14 tests: background host policy, unattended limits, headless operation and attaching to a running engine.
#include "host.hpp"
#include <iostream>
#include <sodium.h>
using namespace crane;
using namespace crane::host;

static int checks = 0;
#define CHECK(cond) do { ++checks; if (!(cond)) throw std::runtime_error(std::string(__FILE__ ":") + std::to_string(__LINE__) + ": " #cond); } while (0)

int main() {
    if (sodium_init() < 0) return 1;
    try {
        // defaults are the cautious ones, and bad stored values fall back to them
        Preferences d;
        CHECK(d.onClose == "quit" && !d.startAtLogin && !d.presence && d.incoming == "ask" && !d.seeding.enabled && d.blockOnMetered && d.blockOnBatterySaver);
        auto junk = Preferences::fromJson({{"on_close", "explode"}, {"incoming", "everything"}, {"quiet_start", 5000}, {"quiet_end", 10}, {"auto_accept_max_bytes", 1ull << 50}, {"seed", {{"enabled", "yes"}}}});
        CHECK(junk.onClose == "quit" && junk.incoming == "ask" && junk.quietStartMinute == -1 && junk.autoAcceptMaxBytes <= (1ull << 30));
        auto roundTrip = Preferences::fromJson(Preferences{}.toJson());
        CHECK(roundTrip.toJson() == Preferences{}.toJson());
        Preferences p; p.onClose = "hide"; p.startAtLogin = true; p.seeding = {true, distribution::Scope::Network, 12345, 99};
        CHECK(Preferences::fromJson(p.toJson()).toJson() == p.toJson());

        // close, quit and login are separate choices
        Policy quitting(d), hiding(p);
        CHECK(quitting.onClose(0) == Policy::CloseAction::Quit && quitting.onClose(2) == Policy::CloseAction::Ask);   // never abandons a transfer silently
        CHECK(hiding.onClose(2) == Policy::CloseAction::Hide && hiding.mayStartAtLogin().allowed && !quitting.mayStartAtLogin().allowed);
        std::cout << "Preferences and separate close, quit and login choices OK\n";

        // quiet hours (including across midnight and a time zone), metering and battery
        Preferences q; q.quietStartMinute = 22 * 60; q.quietEndMinute = 7 * 60;
        Policy night(q);
        Environment env; env.tzOffsetSeconds = 2 * 3600;
        auto at = [&](int hour, int minute) { Environment e = env; e.now = 1800000000 - (1800000000 % 86400) + hour * 3600 - env.tzOffsetSeconds + minute * 60; return e; };   // local time h:m
        CHECK(night.inQuietHours(at(23, 0)) && night.inQuietHours(at(3, 30)) && !night.inQuietHours(at(7, 0)) && !night.inQuietHours(at(12, 0)) && night.inQuietHours(at(22, 0)));
        CHECK(!night.mayRunBackgroundWork(at(23, 0)).allowed && night.mayRunBackgroundWork(at(12, 0)).allowed);
        Environment metered = at(12, 0); metered.metered = true;
        Environment saver = at(12, 0); saver.batterySaver = true;
        CHECK(!night.mayRunBackgroundWork(metered).allowed && !night.mayRunBackgroundWork(saver).allowed);
        q.blockOnMetered = false;
        CHECK(Policy(q).mayRunBackgroundWork(metered).allowed);                          // the person's choice wins
        std::cout << "Quiet hours, metering and battery OK\n";

        // nothing unattended can establish trust or approve a join
        Preferences t; t.incoming = "trusted";
        Policy trusting(t);
        Environment now = at(12, 0);
        CHECK(trusting.mayAutoAccept({true, false, false, 1000}, now).allowed);
        CHECK(!trusting.mayAutoAccept({false, true, false, 1000}, now).allowed);          // first contact
        CHECK(!trusting.mayAutoAccept({false, false, false, 1000}, now).allowed);         // never approved by hand
        CHECK(!trusting.mayAutoAccept({true, false, true, 1000}, now).allowed);           // private network
        CHECK(!trusting.mayAutoAccept({true, false, false, 1ull << 31}, now).allowed);    // too big
        CHECK(!trusting.mayAutoAccept({true, false, false, 1000}, metered).allowed);      // and every background condition still applies
        CHECK(!Policy(d).mayAutoAccept({true, false, false, 1}, now).allowed);            // the default asks for everything
        CHECK(!trusting.mayApproveJoin().allowed && !hiding.mayApproveJoin().allowed);
        Environment noCred = now;
        CHECK(!trusting.mayAdminister(noCred).allowed);                                    // a headless node holds no admin credential
        noCred.hasAdminCredential = true; noCred.credentialStoreLocked = true;
        CHECK(!trusting.mayAdminister(noCred).allowed);                                    // and a locked store is not a key
        noCred.credentialStoreLocked = false;
        CHECK(trusting.mayAdminister(noCred).allowed);
        std::cout << "Unattended trust, joins and administration refused OK\n";

        // notifications reveal no names, and storage never passes its quota
        auto text = Policy::notification("received", 3);
        CHECK(text == "3 items received" && Policy::notification("offer", 1) == "1 offer is waiting" && Policy::notification("anything-else", 0) == "Crane needs your attention");
        Preferences small; small.storageQuotaBytes = 1000;
        Policy store(small);
        CHECK(store.reserve(600).allowed && !store.reserve(500).allowed && store.reserve(400).allowed && !store.reserve(1).allowed);
        store.release(600);
        CHECK(store.reserve(600).allowed && store.used() == 1000);
        CHECK(Policy::wokeFromSleep(1000, 1000 + 600) && !Policy::wokeFromSleep(1000, 1000 + 61));
        std::cout << "Redacted notifications, storage quota, sleep detection OK\n";

        // a volunteer seed serves only what it was configured to, and stops the moment that changes
        Preferences seed; seed.seeding = {true, distribution::Scope::Public, 5000, 0};
        Policy volunteer(seed);
        auto seeder = volunteer.makeSeeder([](const std::string&, const std::string&) { return false; });
        distribution::SeedRequest pub; pub.requester = "x"; pub.bytes = 1000;
        distribution::SeedRequest priv = pub; priv.audience = "private"; priv.network = "workshop";
        CHECK(seeder.allow(pub, 10, {}, false).empty() && !seeder.allow(priv, 10, {}, false).empty());   // public only, and no admin rights are needed to serve
        CHECK(!Policy(Preferences{}).makeSeeder({}).allow(pub, 10, {}, false).empty());                    // a host with defaults serves nothing
        std::cout << "Volunteer seed configuration OK\n";

        // a GUI joins the engine that is already running, and a second host never forks the jobs
        auto base = fs::canonical(fs::temp_directory_path()) / ("CraneHost-" + std::to_string(randombytes_random()));
        fs::create_directories(base);
        {
            host::Engine headless(base);                                                    // the background host starts first
            CHECK(!headless.attached());
            json req = {{"v", 1}, {"request_id", "a"}, {"command", "status"}, {"params", json::object()}};
            CHECK(headless.call(req)["ok"] == true);
            host::Engine gui(base);                                                         // a GUI opens (or restarts) later
            host::Engine second(base);
            CHECK(gui.attached() && second.attached());
            auto s = gui.call(req);
            CHECK(s["ok"] == true && s["result"]["phase"] == "idle");
            CHECK(gui.call({{"v", 1}, {"request_id", "b"}, {"command", "host"}, {"params", {{"name", "Host"}, {"address", "127.0.0.1"}}}})["ok"] == true);
            for (int i = 0; i < 200 && second.call(req)["result"]["phase"] != "waiting"; ++i) std::this_thread::sleep_for(10ms);
            CHECK(second.call(req)["result"]["phase"] == "waiting");                        // both see the one session the first GUI started
        }
        {   // the host is gone: the next process simply owns its own engine, exactly like the portable app
            host::Engine alone(base);
            CHECK(!alone.attached() && alone.call({{"v", 1}, {"request_id", "c"}, {"command", "status"}, {"params", json::object()}})["result"]["phase"] == "idle");
        }
        std::cout << "GUI attaches to the running engine; removing the host restores portable behavior OK\n";
        std::error_code ec; fs::remove_all(base, ec);
        std::cout << checks << " checks passed\n";
    } catch (const std::exception& e) { std::cerr << "FAILED: " << e.what() << "\n"; return 1; }
    return 0;
}
