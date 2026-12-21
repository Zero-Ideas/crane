#pragma once
// Versioned command layer over the Worker. Every client (CLI, GUI adapter, tests) uses it.
// Request : {"v":1,"request_id":"..","command":"..","params":{..},"idempotency_key":"..","expected_revision":N}
// Response: {"v":1,"request_id":"..","ok":true,"result":{..}} or {"ok":false,"error":{"code","message","retryable",..}}
#include "worker.hpp"
#include "hub.hpp"
#include "json.hpp"

namespace crane {
using json = nlohmann::json;

class Engine {
    Worker worker_;
    fs::path home_;
    std::unique_ptr<Hub> hub_;
    std::mutex groupMutex_;
    std::function<void(const std::string&)> log_;
    std::mutex mutex;   // serialises idempotency bookkeeping, not the transfers themselves
    json status();
    json dispatch(const std::string& command, const json& params, const json& request);
public:
    static constexpr int protocol = 1;
    static constexpr size_t MaxRequestBytes = 64 * 1024, MaxPaths = 256, MaxString = 4096, MaxList = 200;
    static constexpr int MaxWaitMs = 30000;
    static constexpr int64_t RetryWindowSeconds = 30 * 24 * 3600;

    explicit Engine(fs::path home, std::function<void(const std::string&)> log = {});
    Worker& worker() { return worker_; }
    json handle(const json& request);
    // Same as handle, for raw frames. Never throws.
    std::string handle(const std::string& frame);
    static json redact(json value);
};
}
