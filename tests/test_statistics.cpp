#include "mnm/app/monitor.hpp"
#include "mnm/app/monitoring_statistics.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace {
using namespace mnm;
using namespace std::chrono_literals;

constexpr auto wait_limit = std::chrono::seconds{5};
constexpr auto base = std::chrono::steady_clock::time_point{std::chrono::hours{1}};

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

ProbeResult success(std::string id, std::chrono::milliseconds latency) {
    return ProbeResult{std::move(id), ProbeStatus::Success, latency};
}

ProbeResult timeout(std::string id) {
    return ProbeResult{std::move(id), ProbeStatus::Timeout};
}

ProbeResult error(std::string id) {
    return ProbeResult{std::move(id), ProbeStatus::Error, {}, std::make_error_code(std::errc::io_error)};
}

ProbeResult cancelled(std::string id) {
    return ProbeResult{std::move(id), ProbeStatus::Cancelled};
}

void check_close(double actual, double expected, const char* why) {
    check(actual > expected - 0.001 && actual < expected + 0.001, why);
}

class ManualClock final : public MonitorClock {
public:
    explicit ManualClock(std::chrono::steady_clock::time_point start) : now_(start) {}

    std::chrono::steady_clock::time_point now() const override {
        std::lock_guard lock(mutex_);
        return now_;
    }

    bool wait_until(std::chrono::steady_clock::time_point deadline, std::stop_token stop) const override {
        std::unique_lock lock(mutex_);
        const std::size_t index = deadlines_.size();
        deadlines_.push_back(deadline);
        cv_.notify_all();
        cv_.wait(lock, stop, [&] { return released_ > index; });
        return !stop.stop_requested();
    }

    bool wait_for_deadline_count(std::size_t count) const {
        std::unique_lock lock(mutex_);
        return cv_.wait_for(lock, wait_limit, [&] { return deadlines_.size() >= count; });
    }

    void release_wait(std::size_t index) {
        std::lock_guard lock(mutex_);
        released_ = index + 1;
        cv_.notify_all();
    }

private:
    mutable std::mutex mutex_;
    mutable std::condition_variable_any cv_;
    std::chrono::steady_clock::time_point now_;
    mutable std::vector<std::chrono::steady_clock::time_point> deadlines_;
    std::size_t released_ = 0;
};

class FakeProbeSource final : public ProbeSource {
public:
    using Handler = std::function<ProbeResult(const ProbeRequest&, std::stop_token)>;
    explicit FakeProbeSource(Handler handler) : handler_(std::move(handler)) {}
    ProbeResult probe(const ProbeRequest& request, std::stop_token stop) const override {
        return handler_(request, stop);
    }

private:
    Handler handler_;
};

void test_aggregation_metrics_and_cancellation() {
    MonitoringStatistics stats;
    stats.record("a", success("a", 10ms));
    stats.record("a", success("a", 20ms));
    stats.record("a", timeout("a"));
    stats.record("a", error("a"));
    stats.record("a", cancelled("a"));

    auto a = stats.snapshot("a");
    check(a.target_id == "a", "target id mismatch");
    check(a.attempted == 4 && a.successful == 2 && a.timeouts == 1 && a.errors == 1, "counts mismatch");
    check_close(a.packet_loss_percent, 50.0, "packet loss mismatch");
    check(a.min_latency == 10ms && a.average_latency == 15ms && a.max_latency == 20ms, "latency mismatch");
    check(a.consecutive_failures == 2, "consecutive failures mismatch");

    stats.record("a", success("a", 30ms));
    a = stats.snapshot("a");
    check(a.attempted == 5 && a.successful == 3 && a.timeouts == 1 && a.errors == 1, "counts after success mismatch");
    check_close(a.packet_loss_percent, 40.0, "packet loss after success mismatch");
    check(a.min_latency == 10ms && a.average_latency == 20ms && a.max_latency == 30ms, "latency after success mismatch");
    check(a.consecutive_failures == 0, "success must reset consecutive failures");

    stats.record("cancelled-only", cancelled("cancelled-only"));
    const auto cancelled_only = stats.snapshot("cancelled-only");
    check(cancelled_only.attempted == 0 && cancelled_only.successful == 0 && cancelled_only.timeouts == 0 &&
              cancelled_only.errors == 0 && cancelled_only.packet_loss_percent == 0.0 &&
              !cancelled_only.min_latency && !cancelled_only.average_latency && !cancelled_only.max_latency &&
              cancelled_only.consecutive_failures == 0,
          "cancelled probe must not count as an attempt");
    check(stats.snapshots().size() == 1, "cancelled-only target must not appear in snapshots");

    stats.record("b", timeout("b"));
    stats.record("b", error("b"));
    const auto b = stats.snapshot("b");
    check(b.attempted == 2 && b.successful == 0 && b.timeouts == 1 && b.errors == 1, "all-failure counts mismatch");
    check_close(b.packet_loss_percent, 100.0, "all-failure packet loss mismatch");
    check(!b.min_latency && !b.average_latency && !b.max_latency, "failed target must have no latency");
    check(b.consecutive_failures == 2, "all-failure consecutive failures mismatch");

    const auto all = stats.snapshots();
    check(all.size() == 2 && all[0].target_id == "a" && all[1].target_id == "b", "snapshot ordering mismatch");

    stats.reset();
    check(stats.snapshots().empty(), "reset must clear all entries");
    check(stats.snapshot("a").attempted == 0, "reset must clear target statistics");
}

void test_target_id_keying() {
    MonitoringStatistics stats;
    Target target{"alpha", "Alpha", "192.0.2.1", true, 300ms};
    ProbeResult result{"192.0.2.1", ProbeStatus::Success, 5ms};
    stats.record(TargetProbeOutcome{target, result});
    check(stats.snapshot("alpha").attempted == 1 && stats.snapshot("alpha").successful == 1,
          "outcome statistics must be keyed by target id");
    check(stats.snapshot("192.0.2.1").attempted == 0, "result address must not be used as target id");
}

void test_thread_safe_recording() {
    MonitoringStatistics stats;
    std::vector<std::jthread> workers;
    for (int i = 0; i < 4; ++i) {
        workers.emplace_back([&stats] {
            for (int j = 0; j < 1000; ++j) stats.record("parallel", success("parallel", 2ms));
        });
    }
    for (auto& worker : workers) worker.join();
    const auto parallel = stats.snapshot("parallel");
    check(parallel.attempted == 4000 && parallel.successful == 4000, "concurrent counts mismatch");
    check(parallel.packet_loss_percent == 0.0, "concurrent packet loss mismatch");
    check(parallel.min_latency == 2ms && parallel.average_latency == 2ms && parallel.max_latency == 2ms,
          "concurrent latency mismatch");
    check(parallel.consecutive_failures == 0, "concurrent consecutive failures mismatch");
}

void test_controller_tracks_and_resets() {
    TargetManager manager;
    manager.add({"a", "Alpha", "192.0.2.1", true, 100ms});
    manager.add({"b", "Beta", "192.0.2.2", true, 100ms});
    manager.add({"c", "Gamma", "192.0.2.3", true, 100ms});
    std::map<std::string, int> calls;
    FakeProbeSource source([&](const ProbeRequest& request, std::stop_token) {
        const int call = ++calls[request.target];
        if (request.target == "192.0.2.1") {
            return call == 1 ? ProbeResult{request.target, ProbeStatus::Success, 4ms}
                             : error(request.target);
        }
        if (request.target == "192.0.2.2") {
            return call == 1 ? ProbeResult{request.target, ProbeStatus::Timeout}
                             : ProbeResult{request.target, ProbeStatus::Success, 8ms};
        }
        return cancelled(request.target);
    });
    ManualClock clock{base};
    MonitorController controller(manager, source, {.interval = 100ms, .clock = &clock});

    check(controller.start(), "controller start failed");
    check(clock.wait_for_deadline_count(1), "cycle 1 did not complete");
    auto a = controller.statistics().snapshot("a");
    auto b = controller.statistics().snapshot("b");
    auto c = controller.statistics().snapshot("c");
    check(a.attempted == 1 && a.successful == 1 && a.packet_loss_percent == 0.0 && a.min_latency == 4ms &&
              a.average_latency == 4ms && a.max_latency == 4ms && a.consecutive_failures == 0,
          "cycle 1 target a statistics mismatch");
    check(b.attempted == 1 && b.successful == 0 && b.timeouts == 1 && b.errors == 0 &&
              b.packet_loss_percent == 100.0 && !b.min_latency && b.consecutive_failures == 1,
          "cycle 1 target b statistics mismatch");
    check(c.attempted == 0 && c.consecutive_failures == 0, "cycle 1 cancelled target counted");
    check(controller.statistics().snapshots().size() == 2, "cancelled target must not be recorded");

    clock.release_wait(0);
    check(clock.wait_for_deadline_count(2), "cycle 2 did not complete");
    a = controller.statistics().snapshot("a");
    b = controller.statistics().snapshot("b");
    check(a.attempted == 2 && a.successful == 1 && a.errors == 1 && a.timeouts == 0,
          "cycle 2 target a counts mismatch");
    check(a.packet_loss_percent == 50.0 && a.min_latency == 4ms && a.average_latency == 4ms &&
              a.max_latency == 4ms && a.consecutive_failures == 1,
          "cycle 2 target a failure statistics mismatch");
    check(b.attempted == 2 && b.successful == 1 && b.timeouts == 1 && b.errors == 0,
          "cycle 2 target b counts mismatch");
    check(b.packet_loss_percent == 50.0 && b.min_latency == 8ms && b.average_latency == 8ms &&
              b.max_latency == 8ms && b.consecutive_failures == 0,
          "cycle 2 target b statistics mismatch");
    controller.stop();

    manager.set_enabled("a", false);
    manager.set_enabled("b", false);
    manager.set_enabled("c", false);
    check(controller.start(), "controller restart failed");
    check(clock.wait_for_deadline_count(3), "empty session cycle did not complete");
    check(controller.statistics().snapshots().empty(), "statistics must reset when a new session starts");
    check(controller.statistics().snapshot("a").attempted == 0, "target statistics must reset");
    controller.stop();
}
}

int main() {
    try {
        test_aggregation_metrics_and_cancellation();
        test_target_id_keying();
        test_thread_safe_recording();
        test_controller_tracks_and_resets();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
