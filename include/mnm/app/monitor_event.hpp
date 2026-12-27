#pragma once

#include "mnm/app/probe_runner.hpp"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace mnm {
using CycleId = std::uint64_t;

// One completed monitoring cycle. completed_at is taken from the controller's
// clock (steady_clock by default) when the cycle finishes, before reporting.
// A cycle cancelled between probes contains only the outcomes gathered so far.
struct CycleEvent {
    CycleId cycle_id = 0;
    std::chrono::steady_clock::time_point completed_at{};
    std::vector<TargetProbeOutcome> outcomes;
    // Capture civil time at event creation, not when a sink later writes it.
    std::chrono::system_clock::time_point completed_utc = std::chrono::system_clock::now();
};

// Receives completed monitoring cycles. Returning false or throwing marks the
// delivery as failed: MonitorController counts the failure and keeps running.
class CycleEventSink {
public:
    virtual ~CycleEventSink() = default;
    virtual bool deliver(const CycleEvent& event) = 0;
};

// Thread-safe in-memory sink intended for deterministic tests.
class InMemoryCycleSink final : public CycleEventSink {
public:
    bool deliver(const CycleEvent& event) override {
        {
            std::lock_guard lock(mutex_);
            events_.push_back(event);
        }
        cv_.notify_all();
        return true;
    }

    [[nodiscard]] std::vector<CycleEvent> events() const {
        std::lock_guard lock(mutex_);
        return events_;
    }

    [[nodiscard]] std::size_t size() const {
        std::lock_guard lock(mutex_);
        return events_.size();
    }

    // Blocks on a condition variable until count events are stored or timeout.
    [[nodiscard]] bool wait_for_count(std::size_t count, std::chrono::milliseconds timeout) const {
        std::unique_lock lock(mutex_);
        return cv_.wait_for(lock, timeout, [&] { return events_.size() >= count; });
    }

private:
    mutable std::mutex mutex_;
    mutable std::condition_variable cv_;
    std::vector<CycleEvent> events_;
};
}
