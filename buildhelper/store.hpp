#pragma once
// What a helper keeps on disk: every file it was ever sent, once, by content, and folders that show those files under the
// names a job needs (hard links, so nothing is copied). The box can read all of it and change none of it.
#include "sandbox.hpp"

namespace bh {
class Blobs {
public:
    Blobs(fs::path folder, uint64_t limit);                    // drops the oldest files above the limit
    bool has(const Hash& h);
    void put(const Hash& h, const std::string& data);          // throws when the content isn't what the name says
    fs::path at(const Hash& h) const;
    void link(const Hash& h, const fs::path& to);              // makes the folders on the way
    uint64_t bytes();
private:
    fs::path folder; std::mutex m; std::unordered_map<Hash, uint64_t> known; uint64_t total = 0;
};
// A tree that is changed from one job's files to the next one's. One job uses it at a time.
class Mirror {
public:
    Mirror(Blobs& b, fs::path folder);
    const fs::path& root() const { return root_; }
    size_t distance(const std::vector<std::pair<std::string, Hash>>& files) const;   // how many changes it would take
    void show(const std::vector<std::pair<std::string, Hash>>& files);               // paths as underRoot() gives them, without the root
    std::atomic<bool> used{false};
private:
    Blobs& blobs; fs::path root_; std::unordered_map<std::string, Hash> now_;
};
}
