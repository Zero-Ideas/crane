#pragma once
#include "download.hpp"
#include <memory>
namespace crane::release {
class Https final : public tuf::Source, public TargetSource {
    std::string base;
    bool github=false;
    struct Connections;                       // kept open between requests
    std::unique_ptr<Connections> open;
    std::string urlOf(const std::string& name) const;
    tuf::Fetch get(std::string name, uint64_t offset, uint64_t limit, bool range);
public:
    explicit Https(std::string url);
    ~Https() override;
    static std::string asset(const std::string& path);
    tuf::Fetch fetch(const std::string& name, size_t limit) override;
    std::string readRange(const std::string& name, uint64_t offset, uint64_t length) override;
    // Several ranges at once, each on its own connection. One that breaks off carries on where it stopped.
    void readRanges(const std::string& name, const std::vector<Range>& ranges, uint64_t piece,
                    const std::function<void(uint64_t, std::string)>& got) override;
    static constexpr int Parallel = 8;
};
}
