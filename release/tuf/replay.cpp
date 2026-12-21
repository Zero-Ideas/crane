// crane_tuf_replay <export-directory> [--now UNIX_SECONDS]
// Replays the python-tuf reference export (tests/tuf/reference.py --export) against the native client.
// Reads only the inputs of each case. Expected results are never given to the client under test.
#include "updater.hpp"
#include "json.hpp"
#include <fstream>
#include <iostream>
#include <sodium.h>
using namespace crane::tuf;
namespace fs = std::filesystem;
using json = nlohmann::json;

static std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) throw std::runtime_error("cannot read " + p.string());
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

struct MapSource : Source {
    std::map<std::string, std::string> files;   // logical request name -> bytes
    Fetch fetch(const std::string& name, size_t) override {
        auto it = files.find(name);
        if (it == files.end()) return {Fetch::Missing, {}};
        return {Fetch::Ok, it->second};
    }
};

int main(int argc, char** argv) {
    if (argc < 2) { std::cerr << "usage: crane_tuf_replay <export-directory> [--now UNIX_SECONDS]\n"; return 2; }
    if (sodium_init() < 0) return 1;
    fs::path dir = argv[1];
    Policy policy;
    if (argc == 4 && std::string(argv[2]) == "--now") { int64_t now = std::stoll(argv[3]); policy.clock = [now] { return now; }; }
    auto cases = json::parse(slurp(dir / "cases.json"));
    auto temp = fs::temp_directory_path() / ("crane-tuf-replay-" + std::to_string(randombytes_random()));
    std::map<std::string, bool> seen;
    json out = json::array();
    for (auto& c : cases) {
        auto profile = c["profile"].get<std::string>();
        MapSource source;
        for (auto& [logical, file] : c["files"].items()) source.files[logical] = slurp(dir / file.get<std::string>());
        std::string stage = "refresh", decision;
        std::map<std::string, int64_t> versions;
        std::vector<std::string> requests;
        try {
            Repository repo(Anchor{slurp(dir / "1.root.json")}, temp / profile, source, policy);
            try {
                auto session = repo.refresh();
                stage = "lookup";
                auto found = repo.lookup(session, c["path"].get<std::string>());
                decision = "absent";
                if (found.found) {
                    stage = "verify";
                    auto staged = temp / (profile + ".staged");
                    { std::ofstream f(staged, std::ios::binary); auto bytes = slurp(dir / c["payload"].get<std::string>()); f.write(bytes.data(), (std::streamsize)bytes.size()); }
                    repo.verify(found.descriptor, staged);
                    decision = "accepted";
                }
            } catch (const Error& e) { decision = name(e.code); }
            versions = repo.storedVersions();
            requests = repo.requests();
        } catch (const Error& e) { decision = name(e.code); }
        json v = json::object();
        for (auto& [k, n] : versions) v[k] = n;
        out.push_back({{"case", c["case"]}, {"profile", profile}, {"bootstrap", !seen[profile]}, {"result", decision}, {"stage", stage}, {"versions", v}, {"requests", requests}});
        seen[profile] = true;
    }
    std::error_code ec; fs::remove_all(temp, ec);
    std::cout << out.dump(2) << std::endl;
}
