#pragma once
// Durable trust state for one repository: the root chain, role bytes and a committed generation.
// One writer at a time (process lock). Every write is atomic and synced before it is relied on.
#include "codec.hpp"
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>

namespace crane::tuf {

class Store {
    std::filesystem::path dir_;
    struct Lock;
    std::unique_ptr<Lock> lock_;
public:
    // Test hook, called with "root-written", "invalidation-pending" and "invalidation-done"
    // around the key-rotation commit. Throwing simulates a crash at that point.
    static inline std::function<void(const char*)> failpoint;

    explicit Store(std::filesystem::path dir);
    ~Store();
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;

    const std::filesystem::path& dir() const { return dir_; }
    void lock();                       // throws Storage when another writer holds the store
    void unlock();                     // callers hold the lock only while they refresh or read, never for the object's lifetime
    std::optional<std::string> read(const std::string& file);   // nullopt when absent. Storage error when unreadable
    void write(const std::string& file, const std::string& bytes);
    void erase(const std::string& file);
    // Persists a root and, in the same recoverable step, the deletion of cached roles whose keys changed.
    void commitRoot(const std::string& bytes, int64_t version, const std::vector<std::string>& invalidate);
    // Finishes an interrupted commitRoot. Called before any refresh.
    void recover();
    int64_t generation();
    int64_t bumpGeneration();
    std::optional<std::string> identity();
    void setIdentity(const std::string& id);
    static bool validFileName(const std::string& file);
};
}
