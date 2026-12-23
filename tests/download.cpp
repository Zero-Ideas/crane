// Downloads one file from a test server in the parts a package has, and checks every byte. Run by tests/test_download.py.
//   crane_download URL NAME BYTES [serial]     serial: one part at a time, each on a new connection
#include "https.hpp"
#include <chrono>
#include <iostream>
using namespace crane;
int main(int argc, char** argv) {
    if (argc < 4) return 2;
    struct Serial : release::TargetSource {
        std::string url;
        std::string readRange(const std::string& n, uint64_t at, uint64_t size) override { return release::Https(url).readRange(n, at, size); }
    } serial;
    try {
        serial.url = argv[1];
        release::Https https(argv[1]);
        release::TargetSource& source = argc > 4 ? static_cast<release::TargetSource&>(serial) : https;
        uint64_t size = std::stoull(argv[3]), piece = 256 * 1024, together = 4u << 20, got = 0;
        std::vector<release::TargetSource::Range> ranges;
        for (uint64_t at = 0; at < size; at += together) ranges.push_back({at, std::min(together, size - at)});
        std::vector<char> seen(size_t((size + piece - 1) / piece));
        auto t = std::chrono::steady_clock::now();
        source.readRanges(argv[2], ranges, piece, [&](uint64_t at, std::string bytes) {
            if (at % piece || seen.at(size_t(at / piece))++ || bytes.size() != std::min(piece, size - at)) throw std::runtime_error("wrong piece");
            for (size_t i = 0; i < bytes.size(); ++i) if ((unsigned char)bytes[i] != (unsigned char)(((at + i) * 7 + ((at + i) >> 8)) & 255)) throw std::runtime_error("wrong bytes");
            got += bytes.size();
        });
        if (got != size) throw std::runtime_error("incomplete");
        std::cout << got / 1e6 / std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count() << std::endl;
        return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << std::endl; return 1; }
}
