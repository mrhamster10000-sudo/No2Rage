#include "mnm/app/dashboard_model.hpp"

#include <chrono>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace mnm;
using namespace std::chrono_literals;

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

Target target(std::string id, bool enabled = true) {
    return Target{std::move(id), "Target " + id, "192.0.2." + id, enabled, 1000ms};
}

TargetProbeSummary success(int ms) {
    return TargetProbeSummary{ProbeStatus::Success, ProbeLatency{std::chrono::milliseconds{ms}}, {}};
}

TargetProbeSummary failure(ProbeStatus status) {
    return TargetProbeSummary{status, std::nullopt, {}};
}

MonitoringSnapshot stopped_snapshot(std::uint64_t sequence, std::vector<Target> targets) {
    MonitoringSnapshot snapshot;
    snapshot.sequence = sequence;
    snapshot.state = MonitoringRunState::Stopped;
    snapshot.session_id = 7;
    for (const auto& t : targets) {
        TargetSnapshot entry;
        entry.target = t;
        entry.statistics = TargetMonitoringStatistics{};
        entry.statistics.target_id = t.id;
        snapshot.targets.push_back(std::move(entry));
    }
    return snapshot;
}

MonitoringSnapshot running_snapshot(std::uint64_t sequence, std::uint64_t cycles,
                                    std::vector<Target> targets) {
    auto snapshot = stopped_snapshot(sequence, std::move(targets));
    snapshot.state = MonitoringRunState::Running;
    snapshot.cycles_completed = cycles;
    return snapshot;
}

void set_attempt(TargetSnapshot& entry, std::uint64_t attempted, std::optional<TargetProbeSummary> probe) {
    entry.statistics.attempted = attempted;
    entry.last_probe = std::move(probe);
}

void test_overall_state_and_active_targets() {
    DashboardModel model;
    check(!model.has_snapshot() && model.run_state() == MonitoringRunState::Stopped &&
              model.active_target_count() == 0 && model.ping_histories().empty(),
          "empty dashboard mismatch");

    auto stopped = stopped_snapshot(1, {target("1"), target("2", false), target("3")});
    check(model.apply(stopped), "initial stopped snapshot rejected");
    check(model.has_snapshot() && model.run_state() == MonitoringRunState::Stopped &&
              model.active_target_count() == 0 && model.ping_histories().size() == 3,
          "stopped dashboard mismatch");
    for (const auto& history : model.ping_histories()) {
        check(history.samples.empty(), "stopped history must start empty");
    }

    auto running = running_snapshot(2, 1, {target("1"), target("2", false), target("3")});
    set_attempt(running.targets[0], 1, success(12));
    check(model.apply(running), "running snapshot rejected");
    check(model.run_state() == MonitoringRunState::Running && model.active_target_count() == 2,
          "active target count must include enabled targets while running");

    auto stopped_after = stopped_snapshot(3, {target("1"), target("2", false), target("3")});
    stopped_after.session_id = 7;
    stopped_after.cycles_completed = 1;
    check(model.apply(stopped_after), "final stopped snapshot rejected");
    check(model.run_state() == MonitoringRunState::Stopped && model.active_target_count() == 0 &&
              model.find_ping_history("1")->samples.size() == 1,
          "stop must clear active count but preserve the visible chart");
}

void test_samples_sequence_and_failures() {
    DashboardModel model;
    check(model.apply(stopped_snapshot(1, {target("1"), target("2")})), "initial snapshot rejected");
    auto initial = running_snapshot(2, 0, {target("1"), target("2")});
    check(model.apply(initial), "running initial snapshot rejected");

    auto cycle1 = running_snapshot(3, 1, {target("1"), target("2")});
    set_attempt(cycle1.targets[0], 1, success(12));
    set_attempt(cycle1.targets[1], 1, failure(ProbeStatus::Timeout));
    check(model.apply(cycle1), "cycle 1 rejected");
    const auto* first = model.find_ping_history("1");
    const auto* second = model.find_ping_history("2");
    check(first && first->samples.size() == 1 && first->samples[0].latency_ms &&
              *first->samples[0].latency_ms == 12.0,
          "successful ping sample mismatch");
    check(second && second->samples.size() == 1 && !second->samples[0].latency_ms,
          "timeout must add a gap sample");

    auto cycle2 = running_snapshot(4, 2, {target("1"), target("2")});
    set_attempt(cycle2.targets[0], 2, failure(ProbeStatus::Error));
    set_attempt(cycle2.targets[1], 2, success(30));
    check(model.apply(cycle2), "cycle 2 rejected");
    check(model.find_ping_history("1")->samples.size() == 2 &&
              !model.find_ping_history("1")->samples[1].latency_ms &&
              model.find_ping_history("2")->samples[1].latency_ms &&
              *model.find_ping_history("2")->samples[1].latency_ms == 30.0,
          "error gap or later success mismatch");

    check(!model.apply(cycle2), "duplicate sequence must be ignored");
    check(!model.apply(cycle1), "older sequence must be ignored");
    check(model.find_ping_history("1")->samples.size() == 2 &&
              model.find_ping_history("2")->samples.size() == 2,
          "ignored snapshots must not append samples");
}

void test_bounded_history_and_coalesced_attempts() {
    DashboardModel model;
    check(model.apply(running_snapshot(1, 0, {target("1")})), "initial running rejected");
    for (int i = 1; i <= 75; ++i) {
        auto snapshot = running_snapshot(static_cast<std::uint64_t>(i + 1),
                                         static_cast<std::uint64_t>(i), {target("1")});
        set_attempt(snapshot.targets[0], static_cast<std::uint64_t>(i), success(i));
        check(model.apply(snapshot), "bounded sample snapshot rejected");
    }
    const auto* history = model.find_ping_history("1");
    check(history && history->samples.size() == dashboard_max_ping_samples,
          "history must stay at the configured bound");
    check(history->samples.front().latency_ms && *history->samples.front().latency_ms == 16.0 &&
              history->samples.back().latency_ms && *history->samples.back().latency_ms == 75.0,
          "history must retain the newest samples in order");

    auto coalesced = running_snapshot(77, 76, {target("1")});
    set_attempt(coalesced.targets[0], 80, success(99));
    check(model.apply(coalesced), "coalesced snapshot rejected");
    history = model.find_ping_history("1");
    check(history->samples.size() == dashboard_max_ping_samples &&
              history->samples.back().latency_ms && *history->samples.back().latency_ms == 99.0,
          "coalesced attempts must append only the latest observation once");
    auto unchanged = running_snapshot(78, 77, {target("1")});
    set_attempt(unchanged.targets[0], 80, success(100));
    check(model.apply(unchanged), "same-attempt snapshot rejected");
    check(model.find_ping_history("1")->samples.size() == dashboard_max_ping_samples &&
              *model.find_ping_history("1")->samples.back().latency_ms == 99.0,
          "same attempt count must not append another sample");
}

void test_new_run_clears_history() {
    DashboardModel model;
    check(model.apply(running_snapshot(1, 0, {target("1")})), "run 1 initial rejected");
    auto first = running_snapshot(2, 1, {target("1")});
    set_attempt(first.targets[0], 1, success(11));
    check(model.apply(first), "run 1 cycle rejected");

    auto stopped = stopped_snapshot(3, {target("1")});
    stopped.session_id = 7;
    stopped.cycles_completed = 1;
    check(model.apply(stopped), "run 1 stop rejected");
    check(model.find_ping_history("1")->samples.size() == 1, "stop must keep prior history visible");

    auto restarted = running_snapshot(4, 0, {target("1")});
    check(model.apply(restarted), "run 2 initial rejected");
    check(model.find_ping_history("1")->samples.empty(), "new run must clear old history");
    auto next = running_snapshot(5, 1, {target("1")});
    set_attempt(next.targets[0], 1, success(22));
    check(model.apply(next), "run 2 cycle rejected");
    check(model.find_ping_history("1")->samples.size() == 1 &&
              *model.find_ping_history("1")->samples[0].latency_ms == 22.0,
          "new run must append from attempt one");
    auto later = running_snapshot(6, 2, {target("1")});
    set_attempt(later.targets[0], 2, success(44));
    check(model.apply(later), "run 2 second cycle rejected");

    auto missed_restart = running_snapshot(7, 1, {target("1")});
    set_attempt(missed_restart.targets[0], 1, success(33));
    check(model.apply(missed_restart), "restart without a stopped snapshot rejected");
    check(model.find_ping_history("1")->samples.size() == 1 &&
              *model.find_ping_history("1")->samples[0].latency_ms == 33.0,
          "decreasing cycle count must clear and restart history");
}

void test_history_cap_and_pruning() {
    DashboardModel model;
    std::vector<Target> many;
    for (int i = 0; i < 10; ++i) many.push_back(target(std::to_string(i), i != 8 && i != 9));
    auto snapshot = running_snapshot(1, 0, many);
    for (auto& entry : snapshot.targets) set_attempt(entry, 1, success(5));
    check(model.apply(snapshot), "many-target snapshot rejected");
    check(model.ping_histories().size() == dashboard_max_chart_targets,
          "chart histories must be capped");
    check(model.active_target_count() == 8, "active target count mismatch with disabled targets");
    check(model.find_ping_history("7") != nullptr && model.find_ping_history("8") == nullptr,
          "chart histories must be the first bounded targets");

    auto smaller = running_snapshot(2, 0, {target("7")});
    set_attempt(smaller.targets[0], 1, success(9));
    check(model.apply(smaller), "pruned target snapshot rejected");
    check(model.ping_histories().size() == 1 && model.ping_histories()[0].target_id == "7" &&
              model.find_ping_history("0") == nullptr && model.find_ping_history("7")->samples.size() == 1,
          "removed targets must not retain history");

    DashboardModel missing_probe;
    auto no_probe = running_snapshot(1, 1, {target("1")});
    set_attempt(no_probe.targets[0], 1, std::nullopt);
    check(missing_probe.apply(no_probe), "missing-last-probe snapshot rejected");
    check(missing_probe.find_ping_history("1")->samples.empty(),
          "unknown latest latency must not fabricate a sample");
    auto with_probe = running_snapshot(2, 2, {target("1")});
    set_attempt(with_probe.targets[0], 2, success(14));
    check(missing_probe.apply(with_probe), "later probe snapshot rejected");
    check(missing_probe.find_ping_history("1")->samples.size() == 1,
          "only observations with a latest probe may append samples");
}
}

int main() {
    try {
        test_overall_state_and_active_targets();
        test_samples_sequence_and_failures();
        test_bounded_history_and_coalesced_attempts();
        test_new_run_clears_history();
        test_history_cap_and_pruning();
    } catch (const std::exception& error) {
        std::cerr << "dashboard model test failed: " << error.what() << '\n';
        return 1;
    }
    std::cout << "dashboard model tests passed\n";
    return 0;
}
