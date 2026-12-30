#include "mnm/app/monitor.hpp"

#include "mnm/app/live_target_catalog.hpp"

#include <condition_variable>
#include <stdexcept>
#include <utility>

namespace mnm {
namespace {
class SteadyMonitorClock final : public MonitorClock {
public:
    std::chrono::steady_clock::time_point now() const override {
        return std::chrono::steady_clock::now();
    }

    bool wait_until(std::chrono::steady_clock::time_point deadline, std::stop_token stop) const override {
        if (stop.stop_requested()) return false;
        std::mutex mutex;
        std::condition_variable_any cv;
        std::unique_lock lock(mutex);
        cv.wait_until(lock, stop, deadline, [] { return false; });
        return !stop.stop_requested();
    }
};

const MonitorClock& default_clock() {
    static const SteadyMonitorClock clock;
    return clock;
}
}

MonitorController::MonitorController(const TargetManager& targets, const ProbeSource& source,
                                     MonitorOptions options)
    : targets_(&targets), source_(source), options_(std::move(options)) {
    if (options_.interval <= std::chrono::milliseconds::zero())
        throw std::invalid_argument("monitor interval must be positive");
    if (options_.initial_cycle_id == 0)
        throw std::invalid_argument("initial cycle id must be positive");
    next_cycle_id_ = options_.initial_cycle_id - 1;
}

MonitorController::MonitorController(const LiveTargetCatalog& targets, const ProbeSource& source,
                                     MonitorOptions options)
    : live_targets_(&targets), source_(source), options_(std::move(options)) {
    if (options_.interval <= std::chrono::milliseconds::zero())
        throw std::invalid_argument("monitor interval must be positive");
    if (options_.initial_cycle_id == 0)
        throw std::invalid_argument("initial cycle id must be positive");
    next_cycle_id_ = options_.initial_cycle_id - 1;
}

MonitorController::~MonitorController() {
    stop();
}

bool MonitorController::start() {
    std::lock_guard lock(mutex_);
    if (running_) return false;
    statistics_.reset();
    worker_thread_id_.store(std::thread::id{}, std::memory_order_release);
    if (options_.worker_thread_id_out) {
        options_.worker_thread_id_out->store(std::thread::id{}, std::memory_order_release);
    }
    running_ = true;
    try {
        worker_ = std::jthread([this](std::stop_token stop) { run(stop); });
    } catch (...) {
        running_ = false;
        throw;
    }
    return true;
}

void MonitorController::stop() noexcept {
    std::jthread worker;
    {
        std::lock_guard lock(mutex_);
        if (!worker_.joinable()) return;
        worker_.request_stop();
        if (worker_.get_id() == std::this_thread::get_id()) return;
        worker = std::move(worker_);
    }
    if (worker.joinable()) worker.join();
}

bool MonitorController::running() const noexcept {
    std::lock_guard lock(mutex_);
    return running_;
}

std::uint64_t MonitorController::sink_failure_count() const noexcept {
    return sink_failures_.load(std::memory_order_relaxed);
}

void MonitorController::run(std::stop_token stop) {
    const auto id = std::this_thread::get_id();
    worker_thread_id_.store(id, std::memory_order_release);
    if (options_.worker_thread_id_out) {
        options_.worker_thread_id_out->store(id, std::memory_order_release);
    }
    struct WorkerIdentityScope {
        MonitorController& controller;
        ~WorkerIdentityScope() {
            controller.worker_thread_id_.store(std::thread::id{}, std::memory_order_release);
            if (controller.options_.worker_thread_id_out) {
                controller.options_.worker_thread_id_out->store(std::thread::id{},
                                                              std::memory_order_release);
            }
        }
    } worker_identity{*this};
    (void)worker_identity;

    const MonitorClock& clock = options_.clock ? *options_.clock : default_clock();
    while (!stop.stop_requested()) {
        auto outcomes = live_targets_ ? run_probes(*live_targets_, source_, stop)
                                      : run_probes(*targets_, source_, stop);
        if (live_targets_ && !outcomes.empty()) {
            std::vector<TargetProbeOutcome> current;
            current.reserve(outcomes.size());
            for (auto& outcome : outcomes) {
                if (live_targets_->is_current(outcome.target.id, outcome.target_revision)) {
                    current.push_back(std::move(outcome));
                }
            }
            outcomes.swap(current);
        }
        if (!outcomes.empty()) {
            CycleEvent event{++next_cycle_id_, clock.now(), std::move(outcomes)};
            for (const auto& outcome : event.outcomes) statistics_.record(outcome);
            if (options_.on_cycle) options_.on_cycle(event.outcomes);
            if (options_.sink) {
                bool delivered = false;
                try {
                    delivered = options_.sink->deliver(event);
                } catch (...) {
                    delivered = false;
                }
                if (!delivered) sink_failures_.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (stop.stop_requested()) break;
        const auto deadline = clock.now() + options_.interval;
        if (!clock.wait_until(deadline, stop)) break;
    }
    std::lock_guard lock(mutex_);
    running_ = false;
}
}
