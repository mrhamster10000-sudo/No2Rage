#include "mnm/app/probe_runner.hpp"

#include <chrono>
#include <iostream>
#include <stdexcept>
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
}

int main() {
    try {
        test_enabled_only_order_and_request_parameters();
        test_failure_isolation();
        test_default_targets();
        test_no_enabled_targets();
        test_cancellation();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
