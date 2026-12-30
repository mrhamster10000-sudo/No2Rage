#include "mnm/app/probe_runner.hpp"

#include "mnm/app/live_target_catalog.hpp"
#include "mnm/app/monitor.hpp"

#include <chrono>
#include <condition_variable>
#include <functional>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

namespace {
using namespace mnm;
using enum ProbeStatus;
using namespace std::chrono_literals;

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

Target make_target(std::string id, std::string ip, bool enabled = true, std::chrono::milliseconds timeout = 500ms) {
    auto name = id + "-name";
    return {std::move(id), std::move(name), std::move(ip), enabled, timeout};
}

class FakeProbeSource final : public ProbeSource {
public:
    explicit FakeProbeSource(std::vector<ProbeResult> results) : results_(std::move(results)) {}

    ProbeResult probe(const ProbeRequest& request, std::stop_token) const override {
        requests.push_back(request);
        if (next >= results_.size()) throw std::runtime_error("unexpected probe request");
        return results_[next++];
    }

    mutable std::vector<ProbeRequest> requests;
    mutable std::size_t next = 0;

private:
    std::vector<ProbeResult> results_;
};

void test_enabled_only_order_and_request_parameters() {
    TargetManager manager;
    manager.add(make_target("disabled-first", "192.0.2.1", false, 100ms));
    manager.add(make_target("t-a", "192.0.2.2", true, 250ms));
    manager.add(make_target("disabled-middle", "192.0.2.3", false, 300ms));
    manager.add(make_target("t-b", "198.51.100.4", true, 750ms));
    manager.add(make_target("t-c", "203.0.113.5", true, 2000ms));
    const FakeProbeSource source({
        ProbeResult{"192.0.2.2", Success, 3ms},
        ProbeResult{"198.51.100.4", Success, 7ms},
        ProbeResult{"203.0.113.5", Success, 11ms},
    });

    const auto outcomes = run_probes(manager, source);
    check(source.requests.size() == 3, "disabled targets must not be probed");
    check(source.requests[0].target == "192.0.2.2" && source.requests[0].timeout == 250ms, "first request mismatch");
    check(source.requests[1].target == "198.51.100.4" && source.requests[1].timeout == 750ms, "second request mismatch");
    check(source.requests[2].target == "203.0.113.5" && source.requests[2].timeout == 2000ms, "third request mismatch");

    check(outcomes.size() == 3, "expected one outcome per enabled target");
    check(outcomes[0].target.id == "t-a" && outcomes[0].target.display_name == "t-a-name" &&
              outcomes[0].target.ipv4 == "192.0.2.2" && outcomes[0].target.timeout == 250ms &&
              outcomes[0].result.status == Success && outcomes[0].result.target == "192.0.2.2" &&
              outcomes[0].result.latency == std::optional<ProbeLatency>{3ms}, "first outcome mismatch");
    check(outcomes[0].target_revision == 0 && outcomes[1].target_revision == 0 &&
              outcomes[2].target_revision == 0,
          "legacy manager outcomes must not carry a live revision");
    check(outcomes[1].target.id == "t-b" && outcomes[1].result.status == Success &&
              outcomes[1].result.latency == std::optional<ProbeLatency>{7ms}, "second outcome mismatch");
    check(outcomes[2].target.id == "t-c" && outcomes[2].result.status == Success &&
              outcomes[2].result.latency == std::optional<ProbeLatency>{11ms}, "third outcome mismatch");
}

void test_failure_isolation() {
    TargetManager manager;
    manager.add(make_target("ok-first", "192.0.2.10", true, 400ms));
    manager.add(make_target("times-out", "192.0.2.11", true, 600ms));
    manager.add(make_target("errors", "192.0.2.12", true, 800ms));
    manager.add(make_target("ok-last", "192.0.2.13", true, 1000ms));
    const auto failure = std::make_error_code(std::errc::io_error);
    const FakeProbeSource source({
        ProbeResult{"192.0.2.10", Success, 2ms},
        ProbeResult{"192.0.2.11", Timeout},
        ProbeResult{"192.0.2.12", Error, {}, failure},
        ProbeResult{"192.0.2.13", Success, 5ms},
    });

    const auto outcomes = run_probes(manager, source);
    check(source.requests.size() == 4, "probing must continue after timeout and error");
    check(outcomes.size() == 4, "expected one outcome per attempted target");
    check(outcomes[0].target.id == "ok-first" && outcomes[0].result.status == Success, "first result mismatch");
    check(outcomes[1].target.id == "times-out" && outcomes[1].result.status == Timeout &&
              !outcomes[1].result.latency && !outcomes[1].result.error, "timeout result mismatch");
    check(outcomes[2].target.id == "errors" && outcomes[2].result.status == Error &&
              outcomes[2].result.error == failure, "error result mismatch");
    check(outcomes[3].target.id == "ok-last" && outcomes[3].result.status == Success &&
              outcomes[3].result.latency == std::optional<ProbeLatency>{5ms}, "last result mismatch");
}

void test_default_targets() {
    const FakeProbeSource source({
        ProbeResult{"4.2.2.4", Success, 4ms},
        ProbeResult{"8.8.8.8", Timeout},
    });
    const auto outcomes = run_probes(TargetManager::with_default_targets(), source);
    check(source.requests.size() == 2, "expected one request per default target");
    check(source.requests[0].target == "4.2.2.4" && source.requests[0].timeout == default_probe_timeout,
          "first default request mismatch");
    check(source.requests[1].target == "8.8.8.8" && source.requests[1].timeout == default_probe_timeout,
          "second default request mismatch");
    check(outcomes.size() == 2 && outcomes[0].target.id == "default-1" && outcomes[0].target.ipv4 == "4.2.2.4" &&
              outcomes[0].target.display_name == "4.2.2.4" && outcomes[0].result.status == Success &&
              outcomes[1].target.id == "default-2" && outcomes[1].target.ipv4 == "8.8.8.8" &&
              outcomes[1].result.status == Timeout, "default outcomes mismatch");
}

void test_no_enabled_targets() {
    const FakeProbeSource empty_source({});
    check(run_probes(TargetManager{}, empty_source).empty(), "empty manager should yield no outcomes");
    check(empty_source.requests.empty(), "empty manager must not probe");

    TargetManager manager;
    manager.add(make_target("disabled-1", "192.0.2.20", false));
    manager.add(make_target("disabled-2", "192.0.2.21", false));
    const FakeProbeSource disabled_source({});
    check(run_probes(manager, disabled_source).empty(), "all-disabled manager should yield no outcomes");
    check(disabled_source.requests.empty(), "disabled targets must not be probed");
}

class LiveProbeSource final : public ProbeSource {
public:
    using Handler = std::function<ProbeResult(const ProbeRequest&)>;
    explicit LiveProbeSource(Handler handler) : handler_(std::move(handler)) {}

    ProbeResult probe(const ProbeRequest& request, std::stop_token) const override {
        requests.push_back(request);
        return handler_(request);
    }

    mutable std::vector<ProbeRequest> requests;

private:
    Handler handler_;
};

class StoppingProbeSource final : public ProbeSource {
public:
    explicit StoppingProbeSource(std::stop_source& stop) : stop_(stop) {}
    ProbeResult probe(const ProbeRequest& request, std::stop_token) const override {
        requests.push_back(request);
        stop_.request_stop();
        return {request.target, Success, 1ms};
    }
    mutable std::vector<ProbeRequest> requests;

private:
    std::stop_source& stop_;
};

void test_cancellation() {
    TargetManager manager;
    manager.add(make_target("t-a", "192.0.2.2", true, 250ms));
    manager.add(make_target("t-b", "198.51.100.4", true, 750ms));

    std::stop_source pre_stopped;
    pre_stopped.request_stop();
    const FakeProbeSource unused({});
    check(run_probes(manager, unused, pre_stopped.get_token()).empty(), "pre-cancelled run must not report outcomes");
    check(unused.requests.empty(), "pre-cancelled run must not probe");

    std::stop_source mid_cycle;
    const StoppingProbeSource stopping(mid_cycle);
    const auto partial = run_probes(manager, stopping, mid_cycle.get_token());
    check(stopping.requests.size() == 1 && stopping.requests[0].target == "192.0.2.2" &&
              stopping.requests[0].timeout == 250ms, "cancellation must prevent the next probe");
    check(partial.size() == 1 && partial[0].target.id == "t-a" && partial[0].result.status == Success &&
              partial[0].result.latency == std::optional<ProbeLatency>{1ms}, "only the attempted probe should be reported");

    const FakeProbeSource cancelled({ProbeResult{"192.0.2.2", Cancelled}});
    const auto cancelled_outcomes = run_probes(manager, cancelled);
    check(cancelled.requests.size() == 1, "a cancelled probe result must end the cycle");
    check(cancelled_outcomes.size() == 1 && cancelled_outcomes[0].result.status == Cancelled, "cancelled outcome missing");
}

void test_live_catalog_probes_enabled_targets_with_revisions() {
    LiveTargetCatalog catalog;
    const auto rev_a = catalog.add(make_target("t-a", "192.0.2.2", true, 250ms));
    (void)catalog.add(make_target("t-disabled", "192.0.2.3", false, 300ms));
    const auto rev_b = catalog.add(make_target("t-b", "198.51.100.4", true, 750ms));
    const LiveProbeSource source([](const ProbeRequest& request) {
        return ProbeResult{request.target, Success, 3ms};
    });

    const auto outcomes = run_probes(catalog, source);
    check(source.requests.size() == 2 && source.requests[0].target == "192.0.2.2" &&
              source.requests[0].timeout == 250ms && source.requests[1].target == "198.51.100.4" &&
              source.requests[1].timeout == 750ms,
          "live catalog request parameters mismatch");
    check(outcomes.size() == 2, "live catalog expected one outcome per enabled target");
    check(outcomes[0].target.id == "t-a" && outcomes[0].target_revision == rev_a &&
              outcomes[0].result.status == Success && outcomes[0].result.latency == 3ms,
          "first live outcome revision mismatch");
    check(outcomes[1].target.id == "t-b" && outcomes[1].target_revision == rev_b &&
              outcomes[1].result.status == Success,
          "second live outcome revision mismatch");
    check(outcomes[0].target_revision != outcomes[1].target_revision && rev_a < rev_b,
          "live outcomes must carry distinct target revisions");
}

void test_live_catalog_skips_targets_mutated_during_cycle() {
    LiveTargetCatalog catalog;
    (void)catalog.add(make_target("a", "192.0.2.1"));
    (void)catalog.add(make_target("b", "192.0.2.2"));
    (void)catalog.add(make_target("c", "192.0.2.3"));
    const LiveProbeSource source([&](const ProbeRequest& request) {
        if (request.target == "192.0.2.1") {
            // Edit b and remove c after the cycle snapshot but before their probes.
            catalog.edit(make_target("b", "192.0.2.22"));
            (void)catalog.remove("c");
        }
        return ProbeResult{request.target, Success, 4ms};
    });

    const auto outcomes = run_probes(catalog, source);
    check(source.requests.size() == 1 && source.requests[0].target == "192.0.2.1",
          "targets mutated before their probe must be skipped");
    check(outcomes.size() == 1 && outcomes[0].target.id == "a" && outcomes[0].target_revision != 0,
          "only the unchanged target outcome should remain");
    check(catalog.find("b") && catalog.find("b")->ipv4 == "192.0.2.22" && !catalog.contains("c"),
          "concurrent mutations were not applied");
}

void test_identical_live_edit_keeps_inflight_outcome_current() {
    LiveTargetCatalog catalog;
    const auto rev_a = catalog.add(make_target("a", "192.0.2.1"));
    (void)catalog.add(make_target("b", "192.0.2.2"));
    const auto generation = catalog.snapshot().generation;
    std::uint64_t returned_revision = 0;
    const LiveProbeSource source([&](const ProbeRequest& request) {
        if (request.target == "192.0.2.1") {
            const auto unchanged = catalog.find("a");
            check(unchanged.has_value(), "identical live edit fixture missing");
            returned_revision = catalog.edit(*unchanged);
        }
        return ProbeResult{request.target, Success, 4ms};
    });

    const auto outcomes = run_probes(catalog, source);
    check(source.requests.size() == 2 && outcomes.size() == 2 &&
              outcomes[0].target.id == "a" && outcomes[0].target_revision == rev_a &&
              returned_revision == rev_a && catalog.snapshot().generation == generation,
          "identical edit must be a no-op and keep the in-flight outcome current");
}

void test_live_catalog_drops_outcome_when_target_changes_in_flight() {
    {
        LiveTargetCatalog catalog;
        (void)catalog.add(make_target("a", "192.0.2.1"));
        const LiveProbeSource source([&](const ProbeRequest& request) {
            // Disable the probed target while its probe is running.
            catalog.set_enabled("a", false);
            return ProbeResult{request.target, Timeout};
        });
        check(run_probes(catalog, source).empty(),
              "outcome of a target disabled during its probe must be dropped");
    }
    {
        LiveTargetCatalog catalog;
        (void)catalog.add(make_target("a", "192.0.2.1"));
        const LiveProbeSource source([&](const ProbeRequest& request) {
            // Delete and re-add the same ID during the probe. Even though the
            // replacement is enabled, its revision is new.
            (void)catalog.remove("a");
            (void)catalog.add(make_target("a", "192.0.2.1"));
            return ProbeResult{request.target, Success, 5ms};
        });
        check(run_probes(catalog, source).empty(),
              "outcome from a replaced target revision must be dropped");
    }
    {
        LiveTargetCatalog catalog;
        (void)catalog.add(make_target("a", "192.0.2.1"));
        const LiveProbeSource source([&](const ProbeRequest& request) {
            // Edit the target to a new timeout during its probe.
            catalog.edit(make_target("a", "192.0.2.1", true, 999ms));
            return ProbeResult{request.target, Success, 5ms};
        });
        check(run_probes(catalog, source).empty(),
              "outcome of a target edited during its probe must be dropped");
    }
    {
        LiveTargetCatalog catalog;
        (void)catalog.add(make_target("a", "192.0.2.1"));
        (void)catalog.add(make_target("b", "192.0.2.2"));
        const LiveProbeSource source([&](const ProbeRequest& request) {
            // Remove a while b is being probed (a already produced its outcome).
            // The final filter must drop a's earlier outcome too.
            if (request.target == "192.0.2.2") (void)catalog.remove("a");
            return ProbeResult{request.target, Success, 5ms};
        });
        const auto outcomes = run_probes(catalog, source);
        check(outcomes.size() == 1 && outcomes[0].target.id == "b",
              "earlier outcome for a target removed later in the cycle must be dropped");
    }
}

class WorkerObservingClock final : public MonitorClock {
public:
    std::chrono::steady_clock::time_point now() const override { return {}; }

    bool wait_until(std::chrono::steady_clock::time_point, std::stop_token stop) const override {
        std::unique_lock lock(mutex_);
        worker_in_wait_ = controller->worker_thread_id();
        wait_entered_ = true;
        cv_.notify_all();
        cv_.wait(lock, stop, [&] { return released_; });
        return !stop.stop_requested();
    }

    bool wait_entered() const {
        std::unique_lock lock(mutex_);
        return cv_.wait_for(lock, std::chrono::seconds{5}, [&] { return wait_entered_; });
    }

    std::thread::id worker_in_wait() const {
        std::lock_guard lock(mutex_);
        return worker_in_wait_;
    }

    const MonitorController* controller = nullptr;

private:
    mutable std::mutex mutex_;
    mutable std::condition_variable_any cv_;
    mutable bool wait_entered_ = false;
    mutable bool released_ = false;
    mutable std::thread::id worker_in_wait_{};
};

void test_worker_id_covers_probe_and_wait_lifetime() {
    LiveTargetCatalog catalog;
    (void)catalog.add(make_target("a", "192.0.2.1"));
    const MonitorController* controller_ptr = nullptr;
    std::thread::id worker_in_probe;
    const LiveProbeSource source([&](const ProbeRequest& request) {
        worker_in_probe = controller_ptr->worker_thread_id();
        return ProbeResult{request.target, Success, 2ms};
    });
    WorkerObservingClock clock;
    InMemoryCycleSink sink;
    MonitorOptions options;
    options.interval = 250ms;
    options.clock = &clock;
    options.sink = &sink;
    MonitorController controller(catalog, source, options);
    controller_ptr = &controller;
    clock.controller = &controller;
    check(controller.worker_thread_id() == std::thread::id{}, "worker ID must start empty");

    check(controller.start(), "worker-lifetime monitor did not start");
    check(clock.wait_entered(), "worker-lifetime monitor did not reach its interval wait");
    const auto active_worker = controller.worker_thread_id();
    check(worker_in_probe != std::thread::id{} && active_worker == worker_in_probe &&
              clock.worker_in_wait() == active_worker && sink.size() == 1,
          "worker ID was not stable across probing and interval waiting");
    controller.stop();
    check(!controller.running() && controller.worker_thread_id() == std::thread::id{} && sink.size() == 1,
          "worker ID must clear only after the stopped worker has been joined");
}

void test_live_catalog_cancellation_and_empty() {
    LiveTargetCatalog empty;
    const LiveProbeSource no_probes([](const ProbeRequest&) -> ProbeResult {
        throw std::runtime_error("empty catalog must not probe");
    });
    check(run_probes(empty, no_probes).empty() && no_probes.requests.empty(),
          "empty live catalog must not probe");

    LiveTargetCatalog catalog;
    (void)catalog.add(make_target("t-a", "192.0.2.2", true, 250ms));
    (void)catalog.add(make_target("t-b", "198.51.100.4", true, 750ms));
    std::stop_source pre_stopped;
    pre_stopped.request_stop();
    check(run_probes(catalog, no_probes, pre_stopped.get_token()).empty(),
          "pre-cancelled live run must not probe");

    std::stop_source cancelled;
    const LiveProbeSource cancelling([&](const ProbeRequest& request) {
        if (request.target == "192.0.2.2") cancelled.request_stop();
        return ProbeResult{request.target, Cancelled};
    });
    const auto outcomes = run_probes(catalog, cancelling, cancelled.get_token());
    check(cancelling.requests.size() == 1 && outcomes.size() == 1 &&
              outcomes[0].target.id == "t-a" && outcomes[0].result.status == Cancelled &&
              outcomes[0].target_revision != 0,
          "cancelled live probe must stop the cycle and retain its current revision");
}
}

int main() {
    try {
        test_enabled_only_order_and_request_parameters();
        test_failure_isolation();
        test_default_targets();
        test_no_enabled_targets();
        test_cancellation();
        test_live_catalog_probes_enabled_targets_with_revisions();
        test_live_catalog_skips_targets_mutated_during_cycle();
        test_identical_live_edit_keeps_inflight_outcome_current();
        test_live_catalog_drops_outcome_when_target_changes_in_flight();
        test_worker_id_covers_probe_and_wait_lifetime();
        test_live_catalog_cancellation_and_empty();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
