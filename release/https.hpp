#pragma once
#include "download.hpp"
namespace crane::release {
class Https final : public tuf::Source, public TargetSource {
    std::string base;
    bool github=false;
    tuf::Fetch get(std::string name, uint64_t offset, uint64_t limit, bool range);
public:
    explicit Https(std::string url);
    static std::string asset(const std::string& path);
    tuf::Fetch fetch(const std::string& name, size_t limit) override;
    std::string readRange(const std::string& name, uint64_t offset, uint64_t length) override;
};
}
