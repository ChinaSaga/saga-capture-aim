#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

// One consumer per instance. Arm before checking for work, so an update
// during processing prevents the next sleep. Multiple updates coalesce.
class WorkerWake {
    std::atomic<bool> armed_{false};
    std::mutex mutex_;
    std::condition_variable ready_;
    bool stopped_ = false;
public:
    void arm() { armed_ = true; }
    void cancel() { armed_ = false; }
    void notify() {
        if (!armed_.load()) return;
        {
            std::lock_guard lock(mutex_);
            if (!armed_.exchange(false)) return;
        }
        ready_.notify_one();
    }
    void stop() {
        {
            std::lock_guard lock(mutex_);
            stopped_ = true;
        }
        ready_.notify_one();
    }
    bool wait(int ms, bool throttled = false) {
        if (throttled) cancel();
        std::unique_lock lock(mutex_);
        const bool signalled = ready_.wait_for(lock, std::chrono::milliseconds(ms),
            [this, throttled] { return stopped_ || (!throttled && !armed_.load()); });
        cancel();
        return signalled;
    }
};
