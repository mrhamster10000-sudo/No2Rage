#pragma once

#include "mnm/app/monitor_event.hpp"
#include "mnm/app/monitoring_statistics.hpp"
#include "mnm/core/probe.hpp"
#include "mnm/core/target.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <stop_token>
#include <thread>
#include <vector>

namespace mnm {
class LiveTargetCatalog;

// Timing seam for MonitorController. The default implementation uses
// steady_clock and a condition-variable wait that can be woken by stop().
class MonitorClock {
public:
    virtual ~MonitorClock() = default;
    [[nodiscard]] virtual std::chrono::steady_clock::time_point now() const = 0;
    // Waits until deadline or stop is requested. Returns false if stopped.
    virtual bool wait_until(std::chrono::steady_clock::time_point deadline, std::stop_token stop) const = 0;
};

using CycleCallback = std::function<void(const std::vector<TargetProbeOutcome>&)>;

struct MonitorOptions {
    // Delay between completion of one cycle and the start of the next.
    std::chrono::milliseconds interval{1000};
    // Optional; called on the worker thread for each cycle that attempted at
    // least one probe (an interrupted cycle reports only attempted probes).
    CycleCallback on_cycle;
    // Optional; null selects the built-in steady-clock implementation.
    // Must outlive the controller.
    const MonitorClock* clock = nullptr;
    // Optional; receives a CycleEvent for every cycle reported to on_cycle.
    // Must outlive the controller. Returning false or throwing counts as a
    // delivery failure; monitoring continues and scheduling is unaffected.
    CycleEventSink* sink = nullptr;
    // First cycle ID assigned by this controller. Later IDs continue from the
    // controller's own counter (including after stop()/start()). Defaults to 1
    // for the CLI; facades that reuse one SQLite session across controller
    // instances can continue the session's sequence so persistence stays unique.
    CycleId initial_cycle_id = 1;
};

// Runs sequential probe cycles for enabled targets on a single worker thread.
// stop() requests cancellation between probes and during the interval wait,
// then joins the worker; a synchronous probe already in progress (such as
// IcmpSendEcho) cannot be interrupted and stop() returns after it completes.
// The target manager, probe source, callback and clock must outlive the
// controller.
class MonitorController {
public:
    explicit MonitorController(const TargetManager& targets, const ProbeSource& source,
                               MonitorOptions options = {});
    // Live-catalog mode: each cycle snapshots the catalog and drops outcomes
    // whose target revision is no longer current.
    explicit MonitorController(const LiveTargetCatalog& targets, const ProbeSource& source,
                               MonitorOptions options = {});
    ~MonitorController();

    MonitorController(const MonitorController&) = delete;
    MonitorController& operator=(const MonitorController&) = delete;

    // Returns false if already running. May be called again after stop().
    bool start();
    // Requests stop and joins the worker. Idempotent. Called from the cycle
    // callback it only requests cancellation and returns.
    void stop() noexcept;
    [[nodiscard]] bool running() const noexcept;
    // Number of sink deliveries that returned false or threw.
    [[nodiscard]] std::uint64_t sink_failure_count() const noexcept;
    // Thread-safe per-target statistics for the current/latest monitoring
    // session. Reset whenever start() begins a new session.
    [[nodiscard]] const MonitoringStatistics& statistics() const noexcept { return statistics_; }

private:
    void run(std::stop_token stop);

    const TargetManager* targets_ = nullptr;
    const LiveTargetCatalog* live_targets_ = nullptr;
    const ProbeSource& source_;
    MonitorOptions options_;
    mutable std::mutex mutex_;
    std::jthread worker_;
    bool running_ = false;
    CycleId next_cycle_id_ = 0;
    std::atomic<std::uint64_t> sink_failures_{0};
    MonitoringStatistics statistics_;
};
}
