#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>

// HTTP publishes a complete value. Each worker refreshes its copy on change.
struct RuntimeSettings {
    float conf = .55f, nms = .25f;
    int crossClass = 5;
    int moveDelay = 5;
    int initialMoveCount = 2;
    int initialMoveMultiplier = 3;
    float moveFactor = .618f; // Group 1 value, also used by the manual move test.
    int lockFreq = 100, delayFreq = 200;
    int crossBind[4]{}, triggerKey[4]{};
    int shotInterval = 80, adsTime = 350;
    float triggerRange = .66f;
    bool threadMove = false, aimContinuous = true, autoShot = false;
    bool crossTrigger = false, centerTrigger = false;
    bool type[10]{}, team1[10]{}, team2[10]{};
};

class RuntimeSettingsStore {
public:
    // Per-worker cache. A writer publishes a complete value under the mutex.
    class Reader {
    public:
        explicit Reader(const RuntimeSettingsStore& store) : store_(store) {}
        const RuntimeSettings& get() {
            if (revision_ != store_.revision_.load(std::memory_order_acquire)) {
                std::lock_guard lock(store_.mutex_);
                value_ = store_.value_;
                revision_ = store_.revision_.load(std::memory_order_relaxed);
            }
            return value_;
        }
    private:
        const RuntimeSettingsStore& store_;
        RuntimeSettings value_;
        std::uint64_t revision_ = 0;
    };

    RuntimeSettings snapshot() const {
        std::lock_guard lock(mutex_);
        return value_;
    }
    void replace(const RuntimeSettings& value) {
        bool featureEnabled;
        {
            std::lock_guard lock(mutex_);
            featureEnabled = (!value_.autoShot && value.autoShot) || (!value_.threadMove && value.threadMove);
            value_ = value;
            revision_.fetch_add(1, std::memory_order_release);
        }
        if (featureEnabled) enabled_.notify_all();
    }
    bool waitUntilEnabled(bool RuntimeSettings::*feature) {
        std::unique_lock lock(mutex_);
        enabled_.wait(lock, [&] { return stopped_ || value_.*feature; });
        return !stopped_;
    }
    void stopWaiters() {
        {
            std::lock_guard lock(mutex_);
            stopped_ = true;
        }
        enabled_.notify_all();
    }
private:
    mutable std::mutex mutex_;
    std::condition_variable enabled_;
    std::atomic<std::uint64_t> revision_{1};
    RuntimeSettings value_;
    bool stopped_ = false;
};
