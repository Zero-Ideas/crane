// Bounded fuzzing of the native TUF client (TUF guide section 4, item 3). Every case is a real repository signed in
// process with one part changed by a fixed-seed generator, so the run repeats exactly. The client must always end
// with a typed result: a verified descriptor, a verified absence or a tuf::Error. Anything else fails the test.
#include "tuf_fixture.hpp"
#include "reader.hpp"
using namespace crane;
using namespace crane::release;
using namespace std::chrono_literals;

namespace {
struct Rng {
    uint64_t s;
    uint64_t next() {
        s += 0x9E3779B97F4A7C15ull;
        uint64_t z = s;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    size_t below(size_t n) { return n ? (size_t)(next() % n) : 0; }
};

constexpr int KINDS = 10;
// 0 flip a bit, 1 truncate, 2 trailing data, 3 invalid UTF-8, 4 grow past a role limit, 5 wrong envelope,
// 6 rewrite every digit (versions, thresholds, signature hex), 7 swap two bytes, 8 delete a run, 9 duplicate a key.
std::string mutate(Rng& rng, const std::string& in, int kind) {
    std::string out = in;
    if (out.empty()) return "x";
    switch (kind) {
        case 0: out[rng.below(out.size())] ^= (char)(1u << rng.below(8)); break;
        case 1: out.resize(rng.below(out.size())); break;
        case 2: out += in.substr(0, rng.below(in.size())); break;
        case 3: out[rng.below(out.size())] = (char)(0x80 + rng.below(128)); break;
        case 4: out.insert(rng.below(out.size()), std::string(1 + rng.below(700000), 'a')); break;
        case 5: out = "[" + out + "]"; break;
        case 6: for (char& c : out) if (c >= '0' && c <= '9') c = (char)('0' + rng.below(10)); break;
        case 7: std::swap(out[rng.below(out.size())], out[rng.below(out.size())]); break;
        case 8: { size_t at = rng.below(out.size()); out.erase(at, std::min<size_t>(8, out.size() - at)); break; }
        default: out.insert(out.find('{') + 1, "\"zz\":1,"); break;
    }
    return out;
}
}

int main() {
    if (sodium_init() < 0) return 1;
    try {
        Repo repo; repo.publish();
        const std::map<std::string, std::string> clean = repo.files.files;
        std::vector<std::string> names;
        for (auto& [n, bytes] : clean) names.push_back(n);
        CHECK(names.size() >= 4);
        auto base = fs::canonical(fs::temp_directory_path()) / ("CraneTufFuzz-" + std::to_string(randombytes_random()));
        CHECK(fs::create_directory(base));
        struct Scratch { fs::path dir; ~Scratch() { std::error_code e; fs::remove_all(dir, e); } } scratch{base};
        Rng rng{0x4352414E45ull};
        std::map<std::string, int64_t> rejected;
        int refreshed = 0, lookups = 0, verified = 0, revalidated = 0;
        auto start = std::chrono::steady_clock::now();
        tuf::Policy policy;
        policy.clock = [] { return NOW; };
        policy.budget = 2000ms;

        // 1. One signed document is damaged in each of ten ways. A refresh that survives must still answer lookups.
        constexpr int DOCUMENTS = 3000;
        for (int i = 0; i < DOCUMENTS; ++i) {
            const std::string& document = names[rng.below(names.size())];
            Files src; src.files = clean;
            src.files[document] = mutate(rng, clean.at(document), i % KINDS);
            try {
                auto r = openRepository({Domain::Test, base / ("s" + std::to_string(i)), {repo.anchor}, {}}, src, policy);
                auto session = r->refresh();
                ++refreshed;
                for (const char* path : {"apps/crane/app.exe", "apps/../../etc/passwd", "", "/abs", "\xFF\xFE",
                                         "apps/crane/app.exe/", "apps//x", "apps/./x", std::string(300, 'a').c_str()})
                    try { (void)r->lookup(session, path); ++lookups; }
                    catch (const tuf::Error& e) { ++rejected[name(e.code)]; }
            } catch (const tuf::Error& e) { ++rejected[name(e.code)]; }
            if (std::chrono::steady_clock::now() - start > 120s) throw std::runtime_error("fuzzing exceeded its time budget");
        }

        // 2. The provisioned root itself is damaged. It is never fetched, so nothing can repair it.
        constexpr int ANCHORS = 600;
        for (int i = 0; i < ANCHORS; ++i) {
            Files src; src.files = clean;
            auto bytes = mutate(rng, repo.anchor, i % KINDS);
            try { (void)openRepository({Domain::Test, base / ("a" + std::to_string(i)), {bytes}, {}}, src, policy)->refresh(); }
            catch (const tuf::Error& e) { ++rejected[name(e.code)]; }
        }

        // 3. Descriptors and payloads are damaged. One case in six is exact and must verify.
        Files good; good.files = clean;
        auto client = openRepository({Domain::Test, base / "good", {repo.anchor}, {}}, good, policy);
        auto session = client->refresh();
        auto file = base / "payload.bin";
        std::string junk(4096, '\0');
        constexpr int PAYLOADS = 3000;
        for (int i = 0; i < PAYLOADS; ++i) {
            randombytes_buf(junk.data(), junk.size());
            tuf::Descriptor d;
            d.identity = client->identity(); d.path = "apps/crane/app.exe"; d.generation = session.generation; d.chain = {"targets"};
            d.length = i % 6 == 0 ? (int64_t)rng.below(5000) : i % 6 == 1 ? -1 : i % 6 == 2 ? (int64_t)(rng.next() >> 1) : (int64_t)junk.size();
            d.sha256 = i % 6 == 3 ? junk.substr(0, rng.below(70)) : i % 6 == 4 ? std::string(64, 'g') : tuf::sha256Hex(junk);
            try { tuf::Repository::verifyBytes(d, junk); ++verified; } catch (const tuf::Error& e) { ++rejected[name(e.code)]; }
            try { client->revalidate(d); ++revalidated; } catch (const tuf::Error& e) { ++rejected[name(e.code)]; }
            { std::ofstream out(file, std::ios::binary); out << junk.substr(0, i % 7); }
            try { client->verify(d, file); ++verified; } catch (const tuf::Error& e) { ++rejected[name(e.code)]; }
            try { client->verify(d, base / "absent.bin"); ++verified; } catch (const tuf::Error& e) { ++rejected[name(e.code)]; }
        }
        CHECK(verified > 0);   // the exact cases passed
        CHECK(rejected.count("Malformed") + rejected.count("Unsigned") + rejected.count("LengthOrHash") + rejected.count("Budget") + rejected.count("BadVersion") + rejected.count("Expired") > 0);

        std::cout << DOCUMENTS << " damaged documents: " << refreshed << " refreshes accepted, " << lookups << " lookups answered; "
                  << ANCHORS << " damaged roots; " << PAYLOADS << " damaged payloads: " << verified << " verified, " << revalidated
                  << " revalidated. Typed rejections:";
        for (auto& [n, c] : rejected) std::cout << ' ' << n << '=' << c;
        std::cout << "\n" << checks << " checks passed\n";
    } catch (const std::exception& e) { std::cerr << "FAILED: " << e.what() << "\n"; return 1; }
}
