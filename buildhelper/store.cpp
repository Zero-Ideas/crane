#include "store.hpp"
#include <algorithm>

namespace bh {
Blobs::Blobs(fs::path f, uint64_t limit) : folder(std::move(f)) {
    fs::create_directories(folder);
    struct Old { Hash h; uint64_t size; fs::file_time_type time; };
    std::vector<Old> all; std::error_code ec;
    for (auto& d : fs::directory_iterator(folder, ec)) for (auto& e : fs::directory_iterator(d.path(), ec)) {
        auto h = unhex(utf8(e.path().filename()));
        if (h.size() != 32) { fs::remove(e.path(), ec); continue; }   // half written when the computer went off
        all.push_back({h, e.file_size(ec), e.last_write_time(ec)}); total += all.back().size;
    }
    if (total > limit) {
        std::sort(all.begin(), all.end(), [](auto& a, auto& b) { return a.time < b.time; });
        for (auto& o : all) { if (total <= limit * 3 / 4) break; if (fs::remove(at(o.h), ec)) { total -= o.size; o.size = UINT64_MAX; } }
    }
    for (auto& o : all) if (o.size != UINT64_MAX) known[o.h] = o.size;
}
fs::path Blobs::at(const Hash& h) const { auto n = hex(h); return folder / n.substr(0, 2) / n; }
bool Blobs::has(const Hash& h) { std::lock_guard l(m); return known.contains(h); }
uint64_t Blobs::bytes() { std::lock_guard l(m); return total; }
void Blobs::put(const Hash& h, const std::string& data) {
    need(hashOf(data) == h, "A file arrived damaged");
    if (has(h)) return;
    auto p = at(h); fs::create_directories(p.parent_path()); spill(p, data);
    std::lock_guard l(m); if (known.emplace(h, data.size()).second) total += data.size();
}
void Blobs::link(const Hash& h, const fs::path& to) {
    auto from = at(h);
    if (CreateHardLinkW(to.c_str(), from.c_str(), nullptr)) return;
    auto code = GetLastError();
    if (code == ERROR_PATH_NOT_FOUND) { fs::create_directories(to.parent_path()); if (CreateHardLinkW(to.c_str(), from.c_str(), nullptr)) return; code = GetLastError(); }
    if (code == ERROR_TOO_MANY_LINKS && CopyFileW(from.c_str(), to.c_str(), TRUE)) return;   // one content under 1023 names
    if (code == ERROR_FILE_NOT_FOUND) { std::lock_guard l(m); known.erase(h); }              // somebody cleaned up
    throw std::runtime_error("Cannot lay out " + utf8(to.filename()) + ": " + systemError(code));
}
Mirror::Mirror(Blobs& b, fs::path folder) : blobs(b) {
    root_ = folder / ("m" + hex(randomBytes(8))) / "";
    fs::create_directories(root_);
}
size_t Mirror::distance(const std::vector<std::pair<std::string, Hash>>& files) const {
    size_t same = 0; for (auto& [p, h] : files) if (auto it = now_.find(lower(p)); it != now_.end() && it->second == h) ++same;
    return files.size() + now_.size() - 2 * same;
}
void Mirror::show(const std::vector<std::pair<std::string, Hash>>& files) {
    std::unordered_map<std::string, Hash> next; next.reserve(files.size());
    for (auto& [p, h] : files) next[lower(p)] = h;
    auto place = [&](const std::string& p) { return root_ / path(p); };
    for (auto it = now_.begin(); it != now_.end();) {
        auto n = next.find(it->first);
        if (n != next.end() && n->second == it->second) { ++it; continue; }
        if (!DeleteFileW(place(it->first).c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) throw std::runtime_error("Cannot clear a file of the last job: " + systemError());
        it = now_.erase(it);
    }
    for (auto& [p, h] : files) { auto key = lower(p); if (now_.contains(key)) continue; blobs.link(h, place(p)); now_[key] = h; }
}
}
