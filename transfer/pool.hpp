#pragma once
// A few threads for work on many small files, where opening, checking and closing each one costs far more than its data.
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace crane {
class Pool {
    std::mutex m;
    std::condition_variable work, idle;
    std::deque<std::pair<size_t, std::function<void()>>> queue;
    std::vector<std::thread> threads;
    size_t limit, active = 0, bytes = 0;
    std::exception_ptr failed;
    bool stop = false;
    void run() {
        std::unique_lock l(m);
        for (;;) {
            work.wait(l, [&] { return stop || !queue.empty(); });
            if (stop) return;
            auto [size, task] = std::move(queue.front()); queue.pop_front(); ++active;
            l.unlock();
            std::exception_ptr e;
            try { task(); } catch (...) { e = std::current_exception(); }
            task = nullptr;
            l.lock();
            if (e && !failed) failed = e;
            --active; bytes -= size;
            idle.notify_all();
        }
    }
public:
    explicit Pool(size_t threadLimit) : limit(threadLimit) {}
    ~Pool() { { std::lock_guard l(m); stop = true; } work.notify_all(); for (auto& t : threads) t.join(); }
    // Waits while more than `most` bytes are in hand, so a fast sender can't fill the memory.
    void add(size_t size, size_t most, std::function<void()> task) {
        std::unique_lock l(m);
        idle.wait(l, [&] { return bytes <= most || failed; });
        if (threads.size() < limit && active + queue.size() >= threads.size()) threads.emplace_back([this] { run(); });
        bytes += size; queue.emplace_back(size, std::move(task));
        work.notify_one();
    }
    // Throws what a task threw, once.
    void check() { std::lock_guard l(m); if (failed) std::rethrow_exception(std::exchange(failed, nullptr)); }
    bool done() { std::lock_guard l(m); return queue.empty() && !active; }
    // Forgets what hasn't started, and returns when nothing is running.
    void cancel() {
        std::unique_lock l(m);
        for (auto& q : queue) bytes -= q.first;
        queue.clear();
        idle.wait(l, [&] { return !active; });
        failed = nullptr;
    }
};
}
