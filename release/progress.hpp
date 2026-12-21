#pragma once
// Progress of one install or update: how many bytes it needs, how many are downloaded and verified, how many are
// installed, and a log of what happened. The work thread reports, the UI thread reads a snapshot every frame.
// Deep code (the Stager) reports through `current`, set for the duration of a job with Reporting, so no download
// signature has to change. Header only: the launcher and each module compile their own copy.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace crane::release {

class Progress {
public:
    struct Snapshot {
        uint64_t total = 0, downloaded = 0, installed = 0;
        uint64_t installTotal = 0;   // installed is measured against this: unpacked sizes can differ from downloads
        bool active = false;
        std::string phase;
        std::vector<std::string> lines;
    };
    // Starts a job: clears the counters, keeps the log, and appends it to `file` from now on (if given).
    void begin(const std::string& what, const std::filesystem::path& file = {}) {
        {
            std::lock_guard<std::mutex> l(m_);
            total_ = downloaded_ = installed_ = installTotal_ = 0;
            active_ = true;
            phase_ = what;
            out_.close();
            if (!file.empty()) {
                std::error_code ec;
                std::filesystem::create_directories(file.parent_path(), ec);
                out_.open(file, std::ios::app);
            }
        }
        log("--- " + what);
    }
    void end(const std::string& outcome) {
        log(outcome);
        std::lock_guard<std::mutex> l(m_);
        active_ = false;
        phase_ = outcome;
        out_.close();
    }
    void addTotal(uint64_t n) { total_ += n; }
    void addInstallTotal(uint64_t n) { installTotal_ += n; }
    void downloaded(uint64_t n) { downloaded_ += n; }
    void installed(uint64_t n) { installed_ += n; }
    void phase(const std::string& p) { std::lock_guard<std::mutex> l(m_); phase_ = p; }
    void log(const std::string& text) {
        std::time_t t = std::time(nullptr);
        std::tm tm{};
#ifdef _WIN32
        localtime_s(&tm, &t);
#else
        localtime_r(&t, &tm);
#endif
        char stamp[16];
        std::strftime(stamp, sizeof stamp, "%H:%M:%S", &tm);
        std::string line = std::string(stamp) + "  " + text;
        std::lock_guard<std::mutex> l(m_);
        if (active_) phase_ = text;   // the newest step is what the window shows under the bar
        lines_.push_back(line);
        if (lines_.size() > 2000) lines_.erase(lines_.begin(), lines_.begin() + 500);
        if (out_) {
            char day[16];
            std::strftime(day, sizeof day, "%Y-%m-%d ", &tm);
            out_ << day << line << '\n';
            out_.flush();
        }
    }
    Snapshot snapshot() const {
        std::lock_guard<std::mutex> l(m_);
        auto total = total_.load(), installTotal = installTotal_.load();
        return {total, downloaded_.load(), installed_.load(), installTotal ? installTotal : total, active_, phase_, lines_};
    }
    size_t lineCount() const { std::lock_guard<std::mutex> l(m_); return lines_.size(); }

private:
    std::atomic<uint64_t> total_{0}, downloaded_{0}, installed_{0}, installTotal_{0};
    mutable std::mutex m_;
    bool active_ = false;
    std::string phase_;
    std::vector<std::string> lines_;
    std::ofstream out_;
};

// The job running on this thread, or null. Set with Reporting around the work.
inline thread_local Progress* current = nullptr;
struct Reporting {
    Progress* previous;
    explicit Reporting(Progress* p) : previous(current) { current = p; }
    ~Reporting() { current = previous; }
    Reporting(const Reporting&) = delete;
    Reporting& operator=(const Reporting&) = delete;
};
inline void reportDownloaded(uint64_t n) { if (current) current->downloaded(n); }
inline void reportInstalled(uint64_t n) { if (current) current->installed(n); }
inline void reportTotal(uint64_t n) { if (current) current->addTotal(n); }
inline void reportInstallTotal(uint64_t n) { if (current) current->addInstallTotal(n); }
inline void reportLog(const std::string& s) { if (current) current->log(s); }

inline std::string byteText(uint64_t b) {
    const char* unit[] = {"B", "KB", "MB", "GB"};
    double v = double(b);
    int i = 0;
    while (v >= 1024 && i < 3) { v /= 1024; ++i; }
    char buf[32];
    std::snprintf(buf, sizeof buf, i ? "%.1f %s" : "%.0f %s", v, unit[i]);
    return buf;
}
}
