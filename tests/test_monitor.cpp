#include "mnm/app/monitor.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace mnm;
using namespace std::chrono_literals;

constexpr auto wait_limit = std::chrono::seconds{5};
constexpr auto base = std::chrono::steady_clock::time_point{std::chrono::hours{1}};

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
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

    std::size_t deadline_count() const {
        std::lock_guard lock(mutex_);
        return deadlines_.size();
    }

    std::vector<std::chrono::steady_clock::time_point> deadlines() const {
        std::lock_guard lock(mutex_);
        return deadlines_;
    }

    void release_wait(std::size_t index) {
        std::lock_guard lock(mutex_);
        released_ = index + 1;
        cv_.notify_all();
    }

    void advance_to(std::chrono::steady_clock::time_point time) {
        std::lock_guard lock(mutex_);
        now_ = time;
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

class FlakySink final : public CycleEventSink {
public:
    bool deliver(const CycleEvent& event) override {
        memory.deliver(event);
        const int call = ++calls;
        if (call == 1) return false;
        if (call == 2) throw std::runtime_error("sink unavailable");
        if (call == 3) throw 42;
        return true;
    }
    InMemoryCycleSink memory;
    int calls = 0;
};

void test_default_interval_and_stop_while_waiting() {
    check(MonitorOptions{}.interval == 1000ms, "default interval must be 1000 ms");

    TargetManager manager;
    manager.add({"t1", "One", "192.0.2.1", true, 300ms});
    std::mutex mutex;
    std::condition_variable cv;
    int probes = 0;
    FakeProbeSource source([&](const ProbeRequest& request, std::stop_token) {
        check(request.target == "192.0.2.1" && request.timeout == 300ms, "request parameters mismatch");
        std::lock_guard lock(mutex);
        ++probes;
        cv.notify_all();
        return ProbeResult{request.target, ProbeStatus::Success, 4ms};
    });
    ManualClock clock{base};
    MonitorController controller(manager, source, {.clock = &clock});

    check(!controller.running(), "controller must not run before start");
    check(controller.start(), "start failed");
    check(controller.running(), "controller must be running after start");
    check(!controller.start(), "second start while running must be rejected");
    {
        std::unique_lock lock(mutex);
        check(cv.wait_for(lock, wait_limit, [&] { return probes == 1; }), "first probe did not run");
    }
    check(clock.wait_for_deadline_count(1), "no interval wait was scheduled after the cycle");
    const auto deadlines = clock.deadlines();
    check(deadlines.size() == 1 && deadlines[0] == base + 1000ms, "default interval deadline mismatch");

    controller.stop();
    check(!controller.running(), "controller must stop cleanly");
    check(probes == 1 && clock.deadline_count() == 1, "stop while waiting must prevent further cycles");
    controller.stop();
    check(!controller.running(), "repeated stop must be safe");
}

void test_repeated_cycles_and_failure_continuation() {
    TargetManager manager;
    manager.add({"a", "Alpha", "192.0.2.1", true, 200ms});
    manager.add({"disabled", "Off", "192.0.2.2", false, 150ms});
    manager.add({"b", "Beta", "192.0.2.3", true, 450ms});
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<ProbeRequest> requests;
    std::vector<std::vector<TargetProbeOutcome>> cycles;
    FakeProbeSource source([&](const ProbeRequest& request, std::stop_token) {
        std::lock_guard lock(mutex);
        requests.push_back(request);
        const std::size_t count = requests.size();
        cv.notify_all();
        switch (count) {
        case 1: return ProbeResult{request.target, ProbeStatus::Success, 3ms};
        case 2: return ProbeResult{request.target, ProbeStatus::Timeout};
        case 3: return ProbeResult{request.target, ProbeStatus::Error, {}, std::make_error_code(std::errc::io_error)};
        default: return ProbeResult{request.target, ProbeStatus::Success, 9ms};
        }
    });
    ManualClock clock{base};
    MonitorController controller(manager, source, {
        .interval = 250ms,
        .on_cycle = [&](const std::vector<TargetProbeOutcome>& outcomes) {
            std::lock_guard lock(mutex);
            cycles.push_back(outcomes);
            cv.notify_all();
        },
        .clock = &clock,
    });

    check(controller.start(), "start failed");
    {
        std::unique_lock lock(mutex);
        check(cv.wait_for(lock, wait_limit, [&] { return cycles.size() == 1; }), "first cycle missing");
    }
    check(clock.wait_for_deadline_count(1), "no interval wait after cycle 1");
    check(clock.deadlines()[0] == base + 250ms, "configured interval mismatch after cycle 1");

    clock.release_wait(0);
    {
        std::unique_lock lock(mutex);
        check(cv.wait_for(lock, wait_limit, [&] { return cycles.size() == 2; }),
              "monitoring must continue after timeout and error");
    }
    check(clock.wait_for_deadline_count(2), "no interval wait after cycle 2");
    check(clock.deadlines()[1] == base + 250ms, "configured interval mismatch after cycle 2");

    controller.stop();
    check(!controller.running(), "controller must stop cleanly");
    check(cycles.size() == 2, "unexpected extra cycles");
    check(requests.size() == 4, "expected two probes per cycle");
    check(requests[0].target == "192.0.2.1" && requests[0].timeout == 200ms &&
              requests[1].target == "192.0.2.3" && requests[1].timeout == 450ms &&
              requests[2].target == "192.0.2.1" && requests[2].timeout == 200ms &&
              requests[3].target == "192.0.2.3" && requests[3].timeout == 450ms,
          "probe order or per-target request parameters mismatch");
    check(cycles[0].size() == 2 && cycles[0][0].target.id == "a" && cycles[0][0].result.status == ProbeStatus::Success &&
              cycles[0][1].target.id == "b" && cycles[0][1].result.status == ProbeStatus::Timeout,
          "cycle 1 outcomes mismatch");
    check(cycles[1].size() == 2 && cycles[1][0].target.id == "a" && cycles[1][0].result.status == ProbeStatus::Error &&
              cycles[1][1].target.id == "b" && cycles[1][1].result.status == ProbeStatus::Success,
          "cycle 2 outcomes mismatch");
}

void test_no_overlapping_cycles() {
    TargetManager manager;
    manager.add({"a", "Alpha", "192.0.2.1", true, 500ms});
    std::mutex mutex;
    std::condition_variable cv;
    bool entered = false;
    bool release = false;
    int active = 0;
    int max_active = 0;
    int calls = 0;
    int cycles = 0;
    FakeProbeSource source([&](const ProbeRequest& request, std::stop_token) {
        std::unique_lock lock(mutex);
        ++calls;
        ++active;
        max_active = std::max(max_active, active);
        entered = true;
        cv.notify_all();
        cv.wait(lock, [&] { return release; });
        --active;
        cv.notify_all();
        return ProbeResult{request.target, ProbeStatus::Success, 2ms};
    });
    ManualClock clock{base};
    MonitorController controller(manager, source, {
        .interval = 400ms,
        .on_cycle = [&](const std::vector<TargetProbeOutcome>&) {
            std::lock_guard lock(mutex);
            ++cycles;
            cv.notify_all();
        },
        .clock = &clock,
    });

    check(controller.start(), "start failed");
    {
        std::unique_lock lock(mutex);
        check(cv.wait_for(lock, wait_limit, [&] { return entered; }), "probe did not start");
        check(active == 1 && max_active == 1 && calls == 1, "expected exactly one active probe");
    }
    check(!controller.start(), "start during a running cycle must be rejected");
    check(controller.running(), "controller must still be running");
    check(clock.deadline_count() == 0, "interval wait must not start before the cycle completes");
    {
        std::lock_guard lock(mutex);
        release = true;
        cv.notify_all();
    }
    {
        std::unique_lock lock(mutex);
        check(cv.wait_for(lock, wait_limit, [&] { return cycles == 1; }), "first cycle did not complete");
        check(calls == 1 && active == 0 && max_active == 1, "overlapping probe during first cycle");
    }
    check(clock.wait_for_deadline_count(1), "no interval wait after cycle 1");
    check(clock.deadlines()[0] == base + 400ms, "interval deadline mismatch");

    clock.release_wait(0);
    {
        std::unique_lock lock(mutex);
        check(cv.wait_for(lock, wait_limit, [&] { return cycles == 2; }), "second cycle did not complete");
    }
    check(clock.wait_for_deadline_count(2), "no interval wait after cycle 2");
    controller.stop();
    check(!controller.running(), "controller must stop cleanly");
    {
        std::lock_guard lock(mutex);
        check(calls == 2 && max_active == 1 && active == 0, "cycles must never overlap");
    }
}

void test_cancellation_between_probes() {
    TargetManager manager;
    manager.add({"a", "Alpha", "192.0.2.1", true, 300ms});
    manager.add({"b", "Beta", "192.0.2.2", true, 300ms});
    manager.add({"c", "Gamma", "192.0.2.3", true, 300ms});
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<std::string> probed;
    std::vector<std::vector<TargetProbeOutcome>> cycles;
    ManualClock clock{base};
    InMemoryCycleSink sink;
    MonitorController* controller_ptr = nullptr;
    FakeProbeSource source([&](const ProbeRequest& request, std::stop_token) {
        std::lock_guard lock(mutex);
        probed.push_back(request.target);
        cv.notify_all();
        controller_ptr->stop(); // request cancellation while the first probe is in flight
        return ProbeResult{request.target, ProbeStatus::Success, 1ms};
    });
    MonitorController controller(manager, source, {
        .interval = 500ms,
        .on_cycle = [&](const std::vector<TargetProbeOutcome>& outcomes) {
            std::lock_guard lock(mutex);
            cycles.push_back(outcomes);
            cv.notify_all();
        },
        .clock = &clock,
        .sink = &sink,
    });
    controller_ptr = &controller;

    check(controller.start(), "start failed");
    {
        std::unique_lock lock(mutex);
        check(cv.wait_for(lock, wait_limit, [&] { return !cycles.empty(); }), "interrupted cycle was not reported");
    }
    controller.stop();
    check(!controller.running(), "controller must stop cleanly");
    check(probed.size() == 1 && probed[0] == "192.0.2.1", "cancellation must prevent the next probe in the cycle");
    check(clock.deadline_count() == 0, "cancelled cycle must not schedule an interval wait");
    check(cycles.size() == 1 && cycles[0].size() == 1 && cycles[0][0].target.id == "a" &&
              cycles[0][0].result.status == ProbeStatus::Success,
          "only the attempted probe should be reported");
    const auto events = sink.events();
    check(events.size() == 1 && events[0].cycle_id == 1 && events[0].completed_at == base &&
              events[0].outcomes.size() == 1 && events[0].outcomes[0].target.id == "a" &&
              events[0].outcomes[0].result.status == ProbeStatus::Success,
          "cancelled cycle should emit the partial event");
}

void test_event_delivery_order_and_timestamps() {
    TargetManager manager;
    manager.add({"a", "Alpha", "192.0.2.1", true, 200ms});
    manager.add({"disabled", "Off", "192.0.2.2", false, 150ms});
    manager.add({"b", "Beta", "192.0.2.3", true, 450ms});
    std::mutex mutex;
    std::vector<ProbeRequest> requests;
    FakeProbeSource source([&](const ProbeRequest& request, std::stop_token) {
        std::lock_guard lock(mutex);
        requests.push_back(request);
        const std::size_t count = requests.size();
        switch (count) {
        case 1: return ProbeResult{request.target, ProbeStatus::Success, 3ms};
        case 2: return ProbeResult{request.target, ProbeStatus::Timeout};
        case 3: return ProbeResult{request.target, ProbeStatus::Error, {}, std::make_error_code(std::errc::io_error)};
        case 4: return ProbeResult{request.target, ProbeStatus::Success, 9ms};
        default: return ProbeResult{request.target, ProbeStatus::Success, 6ms};
        }
    });
    ManualClock clock{base};
    InMemoryCycleSink sink;
    MonitorController controller(manager, source, {
        .interval = 250ms,
        .clock = &clock,
        .sink = &sink,
    });

    check(sink.size() == 0, "sink should start empty");
    check(controller.sink_failure_count() == 0, "no sink failures initially");
    check(controller.start(), "start failed");

    check(sink.wait_for_count(1, wait_limit), "event 1 not delivered");
    check(clock.wait_for_deadline_count(1), "no interval wait after cycle 1");
    {
        const auto events = sink.events();
        check(events.size() == 1 && events[0].cycle_id == 1 && events[0].completed_at == base,
              "event 1 metadata mismatch");
        check(events[0].outcomes.size() == 2 && events[0].outcomes[0].target.id == "a" &&
                  events[0].outcomes[0].target.ipv4 == "192.0.2.1" &&
                  events[0].outcomes[0].result.status == ProbeStatus::Success &&
                  events[0].outcomes[0].result.latency == std::optional<ProbeLatency>{3ms} &&
                  events[0].outcomes[1].target.id == "b" &&
                  events[0].outcomes[1].result.status == ProbeStatus::Timeout,
              "event 1 outcomes mismatch");
    }

    clock.advance_to(base + 250ms);
    clock.release_wait(0);
    check(sink.wait_for_count(2, wait_limit), "event 2 not delivered");
    check(clock.wait_for_deadline_count(2), "no interval wait after cycle 2");
    {
        const auto events = sink.events();
        check(events.size() == 2 && events[1].cycle_id == 2 && events[1].completed_at == base + 250ms,
              "event 2 metadata mismatch");
        check(events[1].outcomes.size() == 2 && events[1].outcomes[0].target.id == "a" &&
                  events[1].outcomes[0].result.status == ProbeStatus::Error &&
                  events[1].outcomes[0].result.error == std::make_error_code(std::errc::io_error) &&
                  events[1].outcomes[1].target.id == "b" && events[1].outcomes[1].result.status == ProbeStatus::Success &&
                  events[1].outcomes[1].result.latency == std::optional<ProbeLatency>{9ms},
              "event 2 outcomes mismatch");
    }

    clock.advance_to(base + 500ms);
    clock.release_wait(1);
    check(sink.wait_for_count(3, wait_limit), "event 3 not delivered");
    check(clock.wait_for_deadline_count(3), "no interval wait after cycle 3");

    controller.stop();
    check(!controller.running(), "controller must stop cleanly");
    check(controller.sink_failure_count() == 0, "successful deliveries must not be counted as failures");
    const auto events = sink.events();
    check(events.size() == 3, "unexpected event count");
    check(events[0].cycle_id == 1 && events[1].cycle_id == 2 && events[2].cycle_id == 3, "cycle ids out of order");
    check(events[0].completed_at == base && events[1].completed_at == base + 250ms &&
              events[2].completed_at == base + 500ms, "completion timestamps mismatch");
    check(events[2].outcomes.size() == 2 && events[2].outcomes[0].result.status == ProbeStatus::Success &&
              events[2].outcomes[1].result.status == ProbeStatus::Success, "event 3 outcomes mismatch");
    {
        std::lock_guard lock(mutex);
        check(requests.size() == 6 && requests[0].target == "192.0.2.1" && requests[1].target == "192.0.2.3" &&
                  requests[2].target == "192.0.2.1" && requests[3].target == "192.0.2.3" &&
                  requests[4].target == "192.0.2.1" && requests[5].target == "192.0.2.3",
              "sink events must follow sequential enabled-target ordering");
    }
}

void test_sink_failure_does_not_stop_monitoring() {
    TargetManager manager;
    manager.add({"a", "Alpha", "192.0.2.1", true, 300ms});
    std::mutex mutex;
    int probes = 0;
    FakeProbeSource source([&](const ProbeRequest& request, std::stop_token) {
        std::lock_guard lock(mutex);
        ++probes;
        return ProbeResult{request.target, ProbeStatus::Success, 5ms};
    });
    ManualClock clock{base};
    FlakySink sink;
    MonitorController controller(manager, source, {
        .interval = 100ms,
        .clock = &clock,
        .sink = &sink,
    });
    check(controller.start(), "start failed");
    check(sink.memory.wait_for_count(1, wait_limit) && clock.wait_for_deadline_count(1), "cycle 1 did not finish");
    check(controller.sink_failure_count() == 1, "returned false must be counted");
    check(controller.running(), "controller must keep running after sink failure");

    clock.advance_to(base + 100ms);
    clock.release_wait(0);
    check(sink.memory.wait_for_count(2, wait_limit) && clock.wait_for_deadline_count(2), "cycle 2 did not finish");
    check(controller.sink_failure_count() == 2, "thrown std::exception must be counted");
    check(controller.running(), "controller must keep running after sink exception");

    clock.advance_to(base + 200ms);
    clock.release_wait(1);
    check(sink.memory.wait_for_count(3, wait_limit) && clock.wait_for_deadline_count(3), "cycle 3 did not finish");
    check(controller.sink_failure_count() == 3, "non-std exception must be counted");
    check(controller.running(), "controller must keep running after any sink exception");

    clock.advance_to(base + 300ms);
    clock.release_wait(2);
    check(sink.memory.wait_for_count(4, wait_limit) && clock.wait_for_deadline_count(4), "cycle 4 did not finish");
    check(controller.sink_failure_count() == 3, "successful delivery after failures must not increment count");
    check(controller.running(), "controller must keep running after recovery");

    controller.stop();
    check(!controller.running(), "controller must stop cleanly");
    check(controller.sink_failure_count() == 3, "failure count changed after stop");
    const auto events = sink.memory.events();
    check(events.size() == 4, "expected one event per completed cycle");
    check(events[0].cycle_id == 1 && events[1].cycle_id == 2 && events[2].cycle_id == 3 && events[3].cycle_id == 4,
          "cycle ids must keep advancing after failed deliveries");
    check(events[0].completed_at == base && events[1].completed_at == base + 100ms &&
              events[2].completed_at == base + 200ms && events[3].completed_at == base + 300ms,
          "completion timestamps mismatch after failures");
    {
        std::lock_guard lock(mutex);
        check(probes == 4, "all four cycles must have probed");
    }
}

void test_no_event_without_attempted_probes() {
    TargetManager manager;
    manager.add({"off", "Off", "192.0.2.1", false, 200ms});
    std::mutex mutex;
    int probes = 0;
    FakeProbeSource source([&](const ProbeRequest&, std::stop_token) {
        std::lock_guard lock(mutex);
        ++probes;
        return ProbeResult{"192.0.2.1", ProbeStatus::Success, 1ms};
    });
    ManualClock clock{base};
    InMemoryCycleSink sink;
    MonitorController controller(manager, source, {.interval = 300ms, .clock = &clock, .sink = &sink});
    check(controller.start(), "start failed");
    check(clock.wait_for_deadline_count(1), "cycle with no enabled targets did not complete");
    controller.stop();
    check(probes == 0 && sink.size() == 0 && controller.sink_failure_count() == 0,
          "a cycle without attempted probes must not deliver an event");
}

void test_invalid_interval() {
    TargetManager manager;
    FakeProbeSource source([](const ProbeRequest&, std::stop_token) -> ProbeResult {
        throw std::runtime_error("invalid configuration must not start a probe");
    });
    for (const auto interval : {0ms, -100ms}) {
        bool rejected = false;
        try {
            MonitorController controller(manager, source, {.interval = interval});
            (void)controller;
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        check(rejected, "non-positive interval must be rejected");
    }
}
}

int main() {
    try {
        test_default_interval_and_stop_while_waiting();
        test_repeated_cycles_and_failure_continuation();
        test_no_overlapping_cycles();
        test_cancellation_between_probes();
        test_event_delivery_order_and_timestamps();
        test_sink_failure_does_not_stop_monitoring();
        test_no_event_without_attempted_probes();
        test_invalid_interval();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
