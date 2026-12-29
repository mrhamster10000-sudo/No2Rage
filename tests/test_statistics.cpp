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
              !cancelled_only.average_jitter && !cancelled_only.max_jitter && cancelled_only.jitter_samples == 0 &&
              cancelled_only.consecutive_failures == 0,
          "cancelled probe must not count as an attempt");
    check(stats.snapshots().size() == 1, "cancelled-only target must not appear in snapshots");

    stats.record("b", timeout("b"));
    stats.record("b", error("b"));
    const auto b = stats.snapshot("b");
    check(b.attempted == 2 && b.successful == 0 && b.timeouts == 1 && b.errors == 1, "all-failure counts mismatch");
    check_close(b.packet_loss_percent, 100.0, "all-failure packet loss mismatch");
    check(!b.min_latency && !b.average_latency && !b.max_latency, "failed target must have no latency");
    check(b.jitter_samples == 0 && !b.average_jitter && !b.max_jitter, "failed target must have no jitter");
    check(b.consecutive_failures == 2, "all-failure consecutive failures mismatch");

    const auto all = stats.snapshots();
    check(all.size() == 2 && all[0].target_id == "a" && all[1].target_id == "b", "snapshot ordering mismatch");

    stats.reset();
    check(stats.snapshots().empty(), "reset must clear all entries");
    check(stats.snapshot("a").attempted == 0, "reset must clear target statistics");
}

void test_jitter_metrics_and_reset() {
    MonitoringStatistics stats;
    stats.record("a", success("a", 10ms));
    auto a = stats.snapshot("a");
    check(a.jitter_samples == 0 && !a.average_jitter && !a.max_jitter,
          "single successful sample must not produce jitter");

    stats.record("a", timeout("a"));
    stats.record("a", error("a"));
    stats.record("a", cancelled("a"));
    a = stats.snapshot("a");
    check(a.jitter_samples == 0 && !a.average_jitter && !a.max_jitter,
          "timeout, error and cancellation must not produce jitter");

    stats.record("a", success("a", 30ms));
    a = stats.snapshot("a");
    check(a.jitter_samples == 1 && a.average_jitter == 20ms && a.max_jitter == 20ms,
          "jitter across a failure gap mismatch");

    stats.record("a", success("a", 25ms));
    stats.record("a", cancelled("a"));
    a = stats.snapshot("a");
    check(a.jitter_samples == 2 && a.average_jitter == 12500us && a.max_jitter == 20ms,
          "absolute-difference jitter mismatch");
    check(a.attempted == 5 && a.successful == 3, "cancelled probe changed attempted or successful counts");

    stats.reset();
    a = stats.snapshot("a");
    check(a.attempted == 0 && a.jitter_samples == 0 && !a.average_jitter && !a.max_jitter,
          "reset must clear jitter statistics");

    stats.record("a", success("a", 50ms));
    a = stats.snapshot("a");
    check(a.jitter_samples == 0 && !a.average_jitter && !a.max_jitter,
          "reset must clear the previous successful latency baseline");
    stats.record("a", success("a", 40ms));
    a = stats.snapshot("a");
    check(a.jitter_samples == 1 && a.average_jitter == 10ms && a.max_jitter == 10ms,
          "jitter after reset mismatch");
}

void test_intermittent_loss_detection_and_reset() {
    MonitoringStatistics stats;
    auto a = stats.snapshot("a");
    check(a.current_timeout_streak == 0 && a.longest_timeout_streak == 0 &&
              a.intermittent_loss_events == 0 && a.isolated_timeouts == 0 && a.timeout_bursts == 0 &&
              a.recoveries == 0,
          "initial loss detection state must be zero");

    stats.record("a", success("a", 10ms));
    a = stats.snapshot("a");
    check(a.intermittent_loss_events == 0 && a.recoveries == 0, "success alone must not detect loss");

    stats.record("a", timeout("a"));
    a = stats.snapshot("a");
    check(a.current_timeout_streak == 1 && a.longest_timeout_streak == 1 &&
              a.intermittent_loss_events == 1 && a.isolated_timeouts == 1 && a.timeout_bursts == 0 &&
              a.recoveries == 0,
          "isolated timeout detection mismatch");

    stats.record("a", cancelled("a"));
    a = stats.snapshot("a");
    check(a.current_timeout_streak == 1 && a.intermittent_loss_events == 1 && a.isolated_timeouts == 1 &&
              a.attempted == 2,
          "cancelled probe must not change timeout detection");

    stats.record("a", success("a", 10ms));
    a = stats.snapshot("a");
    check(a.current_timeout_streak == 0 && a.longest_timeout_streak == 1 &&
              a.intermittent_loss_events == 1 && a.isolated_timeouts == 1 && a.timeout_bursts == 0 &&
              a.recoveries == 1,
          "recovery after isolated timeout mismatch");

    stats.record("a", timeout("a"));
    stats.record("a", timeout("a"));
    stats.record("a", timeout("a"));
    a = stats.snapshot("a");
    check(a.current_timeout_streak == 3 && a.longest_timeout_streak == 3 &&
              a.intermittent_loss_events == 2 && a.isolated_timeouts == 1 && a.timeout_bursts == 1 &&
              a.recoveries == 1,
          "timeout burst detection mismatch");
    stats.record("a", success("a", 10ms));
    a = stats.snapshot("a");
    check(a.current_timeout_streak == 0 && a.longest_timeout_streak == 3 &&
              a.intermittent_loss_events == 2 && a.isolated_timeouts == 1 && a.timeout_bursts == 1 &&
              a.recoveries == 2,
          "recovery after timeout burst mismatch");

    stats.record("a", timeout("a"));
    stats.record("a", error("a"));
    a = stats.snapshot("a");
    check(a.current_timeout_streak == 0 && a.longest_timeout_streak == 3 &&
              a.intermittent_loss_events == 3 && a.isolated_timeouts == 2 && a.timeout_bursts == 1 &&
              a.recoveries == 2 && a.timeouts == 5 && a.errors == 1,
          "probe error must break timeout streak without recovery or packet loss");
    stats.record("a", cancelled("a"));
    a = stats.snapshot("a");
    check(a.current_timeout_streak == 0 && a.intermittent_loss_events == 3 && a.errors == 1,
          "cancelled probe must not change detection after error");
    stats.record("a", success("a", 10ms));
    a = stats.snapshot("a");
    check(a.recoveries == 2 && a.intermittent_loss_events == 3 && a.isolated_timeouts == 2 &&
              a.timeout_bursts == 1,
          "success after error must not count as timeout recovery");

    stats.record("a", timeout("a"));
    a = stats.snapshot("a");
    check(a.current_timeout_streak == 1 && a.intermittent_loss_events == 4 && a.isolated_timeouts == 3,
          "new loss episode after recovery mismatch");
    stats.reset();
    a = stats.snapshot("a");
    check(a.current_timeout_streak == 0 && a.longest_timeout_streak == 0 &&
              a.intermittent_loss_events == 0 && a.isolated_timeouts == 0 && a.timeout_bursts == 0 &&
              a.recoveries == 0,
          "reset must clear loss detection state");
    stats.record("a", success("a", 10ms));
    a = stats.snapshot("a");
    check(a.recoveries == 0 && a.intermittent_loss_events == 0,
          "success after reset must not count as recovery");
    stats.record("a", timeout("a"));
    a = stats.snapshot("a");
    check(a.current_timeout_streak == 1 && a.longest_timeout_streak == 1 &&
              a.intermittent_loss_events == 1 && a.isolated_timeouts == 1 && a.timeout_bursts == 0 &&
              a.recoveries == 0,
          "loss detection after reset mismatch");
}

void test_controller_jitter_and_restart() {
    TargetManager manager;
    manager.add({"a", "Alpha", "192.0.2.1", true, 100ms});
    int calls = 0;
    FakeProbeSource source([&](const ProbeRequest& request, std::stop_token) {
        switch (++calls) {
        case 1: return success(request.target, 10ms);
        case 2: return timeout(request.target);
        case 3: return success(request.target, 30ms);
        case 4: return error(request.target);
        case 5: return success(request.target, 50ms);
        case 6: return cancelled(request.target);
        case 7: return success(request.target, 70ms);
        case 8: return success(request.target, 90ms);
        default: return success(request.target, 70ms);
        }
    });
    ManualClock clock{base};
    MonitorController controller(manager, source, {.interval = 100ms, .clock = &clock});
    check(controller.start(), "controller start failed");

    check(clock.wait_for_deadline_count(1), "cycle 1 did not complete");
    clock.release_wait(0);
    check(clock.wait_for_deadline_count(2), "cycle 2 did not complete");
    clock.release_wait(1);
    check(clock.wait_for_deadline_count(3), "cycle 3 did not complete");
    auto snapshot = controller.statistics().snapshot("a");
    check(snapshot.jitter_samples == 1 && snapshot.average_jitter == 20ms && snapshot.max_jitter == 20ms,
          "jitter did not survive timeout");
    check(snapshot.current_timeout_streak == 0 && snapshot.longest_timeout_streak == 1 &&
              snapshot.intermittent_loss_events == 1 && snapshot.isolated_timeouts == 1 &&
              snapshot.timeout_bursts == 0 && snapshot.recoveries == 1,
          "isolated timeout recovery detection mismatch");
    clock.release_wait(2);
    check(clock.wait_for_deadline_count(4), "cycle 4 did not complete");
    clock.release_wait(3);
    check(clock.wait_for_deadline_count(5), "cycle 5 did not complete");
    snapshot = controller.statistics().snapshot("a");
    check(snapshot.jitter_samples == 2 && snapshot.average_jitter == 20ms && snapshot.max_jitter == 20ms,
          "jitter did not survive error");
    check(snapshot.attempted == 5 && snapshot.successful == 3 && snapshot.timeouts == 1 && snapshot.errors == 1,
          "counts before cancellation mismatch");
    clock.release_wait(4);
    check(clock.wait_for_deadline_count(6), "cycle 6 did not complete");
    snapshot = controller.statistics().snapshot("a");
    check(snapshot.attempted == 5 && snapshot.jitter_samples == 2 && snapshot.average_jitter == 20ms &&
              snapshot.max_jitter == 20ms,
          "cancelled probe changed jitter or attempts");
    clock.release_wait(5);
    check(clock.wait_for_deadline_count(7), "cycle 7 did not complete");
    snapshot = controller.statistics().snapshot("a");
    check(snapshot.jitter_samples == 3 && snapshot.average_jitter == 20ms && snapshot.max_jitter == 20ms,
          "jitter after cancellation mismatch");
    controller.stop();

    check(controller.start(), "controller restart failed");
    check(clock.wait_for_deadline_count(8), "cycle 8 did not complete");
    snapshot = controller.statistics().snapshot("a");
    check(snapshot.attempted == 1 && snapshot.successful == 1 && snapshot.jitter_samples == 0 &&
              !snapshot.average_jitter && !snapshot.max_jitter && snapshot.average_latency == 90ms,
          "restart must clear jitter and its latency baseline");
    check(snapshot.current_timeout_streak == 0 && snapshot.longest_timeout_streak == 0 &&
              snapshot.intermittent_loss_events == 0 && snapshot.isolated_timeouts == 0 &&
              snapshot.timeout_bursts == 0 && snapshot.recoveries == 0,
          "restart must clear loss detection state");
    clock.release_wait(7);
    check(clock.wait_for_deadline_count(9), "cycle 9 did not complete");
    snapshot = controller.statistics().snapshot("a");
    check(snapshot.attempted == 2 && snapshot.jitter_samples == 1 && snapshot.average_jitter == 20ms &&
              snapshot.max_jitter == 20ms && snapshot.min_latency == 70ms && snapshot.average_latency == 80ms &&
              snapshot.max_latency == 90ms,
          "jitter after restart mismatch");
    controller.stop();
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

void test_forget_removes_only_named_target() {
    MonitoringStatistics stats;
    stats.record("alpha", success("alpha", 5ms));
    stats.record("alpha", success("alpha", 7ms));
    stats.record("beta", success("beta", 3ms));
    check(stats.snapshots().size() == 2, "two targets expected before forget");
    stats.forget("alpha");
    const auto alpha = stats.snapshot("alpha");
    check(alpha.attempted == 0 && alpha.successful == 0 && !alpha.min_latency && !alpha.average_jitter &&
              alpha.packet_loss_percent == 0.0 && alpha.consecutive_failures == 0 &&
              alpha.current_timeout_streak == 0,
          "forgotten target must return zeroed statistics");
    const auto beta = stats.snapshot("beta");
    check(beta.attempted == 1 && beta.successful == 1 && beta.min_latency == 3ms,
          "forget must not affect other targets");
    check(stats.snapshots().size() == 1 && stats.snapshots()[0].target_id == "beta",
          "forget must drop only the named snapshot");
    stats.record("alpha", success("alpha", 9ms));
    check(stats.snapshot("alpha").attempted == 1 && stats.snapshot("alpha").min_latency == 9ms,
          "re-recorded target must start fresh after forget");
    stats.forget("missing");
    check(stats.snapshots().size() == 2, "forgetting a missing target changed statistics");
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
        test_jitter_metrics_and_reset();
        test_intermittent_loss_detection_and_reset();
        test_controller_jitter_and_restart();
        test_target_id_keying();
        test_forget_removes_only_named_target();
        test_thread_safe_recording();
        test_controller_tracks_and_resets();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
