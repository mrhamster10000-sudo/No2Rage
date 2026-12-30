#include "mnm/app/dashboard_model.hpp"

#include <chrono>
#include <iostream>
#include <map>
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

void test_all_targets_history_and_pruning() {
    DashboardModel model;
    std::vector<Target> many;
    for (int i = 0; i < 10; ++i) many.push_back(target(std::to_string(i), i != 8 && i != 9));
    auto snapshot = running_snapshot(1, 0, many);
    for (auto& entry : snapshot.targets) set_attempt(entry, 1, success(5));
    check(model.apply(snapshot), "many-target snapshot rejected");
    check(model.ping_histories().size() == 10, "chart histories must include every configured target");
    check(model.active_target_count() == 8, "active target count mismatch with disabled targets");
    check(model.find_ping_history("0") != nullptr && model.find_ping_history("7") != nullptr &&
              model.find_ping_history("8") != nullptr && model.find_ping_history("9") != nullptr,
          "chart histories must not be capped to the first eight targets");
    for (const auto& history : model.ping_histories()) {
        check(history.samples.size() == 1,
              "every configured target must receive its own chart sample");
    }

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

void test_live_target_mutations_keep_cycle_and_history_continuity() {
    DashboardModel model;
    check(model.apply(running_snapshot(1, 0, {target("1"), target("2")})),
          "initial live-target snapshot rejected");
    auto first = running_snapshot(2, 1, {target("1"), target("2")});
    set_attempt(first.targets[0], 1, success(10));
    set_attempt(first.targets[1], 1, success(20));
    check(model.apply(first), "first live-target cycle rejected");

    auto added = first;
    added.sequence = 3;
    TargetSnapshot third;
    third.target = target("3");
    third.statistics.target_id = "3";
    added.targets.push_back(third);
    check(model.apply(added), "active target addition rejected");
    check(model.active_target_count() == 3 && model.find_ping_history("1")->samples.size() == 1 &&
              model.find_ping_history("2")->samples.size() == 1 &&
              model.find_ping_history("3")->samples.empty(),
          "active addition did not update counts/history immediately");

    auto disabled = added;
    disabled.sequence = 4;
    disabled.targets[1].target.enabled = false;
    check(model.apply(disabled), "active disable snapshot rejected");
    check(model.active_target_count() == 2 && model.find_ping_history("2")->samples.size() == 1,
          "active disable lost samples or retained an enabled count");

    auto unchanged = disabled;
    unchanged.sequence = 5;
    check(model.apply(unchanged), "identical target snapshot rejected");
    check(model.find_ping_history("2")->samples.size() == 1 &&
              model.find_ping_history("1")->samples.size() == 1,
          "identical target update discarded history");

    auto removed = unchanged;
    removed.sequence = 6;
    removed.targets.erase(removed.targets.begin());
    check(model.apply(removed), "active target removal rejected");
    check(model.active_target_count() == 1 && !model.find_ping_history("1") &&
              model.find_ping_history("2")->samples.size() == 1 &&
              model.find_ping_history("3") != nullptr,
          "active removal changed unrelated series/count incorrectly");

    auto enabled = removed;
    enabled.sequence = 7;
    enabled.targets[0].target.enabled = true;
    check(model.apply(enabled), "active re-enable snapshot rejected");
    check(model.active_target_count() == 2 && model.find_ping_history("2")->samples.size() == 1,
          "active re-enable did not restore count or lost existing samples");

    auto next = running_snapshot(8, 2, {target("2"), target("3")});
    set_attempt(next.targets[0], 2, success(30));
    set_attempt(next.targets[1], 1, success(40));
    check(model.apply(next), "cycle after live mutations rejected");
    const auto* second = model.find_ping_history("2");
    const auto* third_history = model.find_ping_history("3");
    check(second && second->samples.size() == 2 &&
              second->samples[0].latency_ms == std::optional<double>{20.0} &&
              second->samples[1].latency_ms == std::optional<double>{30.0} && third_history &&
              third_history->samples.size() == 1 &&
              third_history->samples[0].latency_ms == std::optional<double>{40.0},
          "cycle continuity after live target changes lost or reset samples");
}

void test_chart_colors_and_series_visibility() {
    DashboardModel model;
    check(model.apply(running_snapshot(1, 0, {target("1"), target("2"), target("3")})),
          "initial color snapshot rejected");
    auto cycle = running_snapshot(2, 1, {target("1"), target("2"), target("3")});
    for (auto& entry : cycle.targets) set_attempt(entry, 1, success(10));
    check(model.apply(cycle), "color cycle snapshot rejected");
    for (const auto& history : model.ping_histories()) {
        check(!history.custom_color.has_value() && history.visible,
              "defaults must use theme palette and be visible");
    }

    // Configuring colors applies immediately without dropping samples; entries
    // for targets that do not exist yet are kept for when they appear.
    model.set_chart_colors({{"1", 0x112233u}, {"3", 0xAABBCCu}, {"4", 0x445566u}, {"ghost", 0x010203u}});
    check(model.find_ping_history("1")->custom_color == std::optional<std::uint32_t>{0x112233u} &&
              !model.find_ping_history("2")->custom_color.has_value() &&
              model.find_ping_history("3")->custom_color == std::optional<std::uint32_t>{0xAABBCCu} &&
              model.find_ping_history("1")->samples.size() == 1 &&
              *model.find_ping_history("1")->samples.back().latency_ms == 10.0,
          "color update must apply immediately and preserve samples");

    auto next = running_snapshot(3, 2, {target("1"), target("2"), target("3"), target("4")});
    for (auto& entry : next.targets) set_attempt(entry, 2, success(20));
    check(model.apply(next), "color second cycle rejected");
    check(model.find_ping_history("4") &&
              model.find_ping_history("4")->custom_color == std::optional<std::uint32_t>{0x445566u} &&
              model.find_ping_history("1")->custom_color == std::optional<std::uint32_t>{0x112233u} &&
              model.find_ping_history("1")->samples.size() == 2,
          "colors must persist across snapshots and reach newly appearing targets");

    // Replacing the color map clears removed overrides immediately.
    model.set_chart_colors({{"1", 0x112233u}, {"3", 0x000001u}});
    check(model.find_ping_history("1")->custom_color == std::optional<std::uint32_t>{0x112233u} &&
              model.find_ping_history("3")->custom_color == std::optional<std::uint32_t>{0x000001u} &&
              !model.find_ping_history("4")->custom_color.has_value(),
          "replacing the color map did not update every history");

    // Hiding a series keeps its samples, keeps collecting, and persists across
    // snapshots and runs; visibility can be toggled independently per target.
    check(model.series_visible("1") && model.find_ping_history("1")->visible,
          "series must start visible");
    check(!model.toggle_series_visibility("1"), "toggle must report hidden state");
    check(!model.series_visible("1") && !model.find_ping_history("1")->visible &&
              model.find_ping_history("1")->samples.size() == 2,
          "hidden series must retain samples");
    check(!model.toggle_series_visibility("5"), "hidden-without-history target not tracked");
    check(model.series_visible("2") && model.find_ping_history("2")->visible &&
              model.find_ping_history("3")->visible,
          "other series must stay visible");

    auto hidden_cycle = running_snapshot(4, 3, {target("1"), target("2"), target("3"), target("4"), target("5")});
    for (auto& entry : hidden_cycle.targets) set_attempt(entry, 3, success(30));
    check(model.apply(hidden_cycle), "hidden series snapshot rejected");
    const auto* hidden = model.find_ping_history("1");
    const auto* appeared_hidden = model.find_ping_history("5");
    check(hidden && !hidden->visible && hidden->samples.size() == 3 &&
              *hidden->samples.back().latency_ms == 30.0,
          "hidden series must keep collecting samples without becoming visible");
    check(appeared_hidden && !appeared_hidden->visible,
          "visibility choice must apply to a target that appears later");

    model.set_series_visible("1", true);
    check(model.series_visible("1") && model.find_ping_history("1")->visible,
          "explicit show failed");
    check(model.toggle_series_visibility("2") == false && !model.find_ping_history("2")->visible,
          "second series must toggle independently");

    // Stop preserves histories/flags; starting a new run resets samples but
    // retains per-target color and visibility choices.
    auto stopped = stopped_snapshot(5, {target("1"), target("2"), target("3"), target("4"), target("5")});
    stopped.cycles_completed = 3;
    check(model.apply(stopped), "stopped snapshot rejected");
    check(model.find_ping_history("1")->samples.size() == 3 &&
              model.find_ping_history("1")->visible &&
              !model.find_ping_history("2")->visible,
          "stopped snapshot must preserve histories and visibility");
    auto restarted = running_snapshot(6, 0, {target("1"), target("2"), target("3"), target("5")});
    check(model.apply(restarted), "restarted snapshot rejected");
    const auto* restarted1 = model.find_ping_history("1");
    const auto* restarted2 = model.find_ping_history("2");
    const auto* restarted3 = model.find_ping_history("3");
    const auto* restarted5 = model.find_ping_history("5");
    check(restarted1 && restarted2 && restarted3 && restarted5, "restarted histories missing");
    check(restarted1->samples.empty(), "new run must clear samples");
    check(restarted1->custom_color == std::optional<std::uint32_t>{0x112233u} &&
              restarted3->custom_color == std::optional<std::uint32_t>{0x000001u} &&
              !restarted2->custom_color.has_value() && !restarted5->custom_color.has_value(),
          "new run must preserve color preferences");
    check(restarted1->visible && !restarted2->visible && !restarted5->visible,
          "new run must preserve visibility preferences");
}

void test_bulk_series_visibility_restore_preserves_samples() {
    DashboardModel model;
    check(model.apply(running_snapshot(1, 0, {target("1"), target("2"), target("3")})),
          "bulk visibility initial snapshot rejected");
    auto first = running_snapshot(2, 1, {target("1"), target("2"), target("3")});
    set_attempt(first.targets[0], 1, success(11));
    set_attempt(first.targets[1], 1, success(22));
    set_attempt(first.targets[2], 1, success(33));
    check(model.apply(first), "bulk visibility sample snapshot rejected");
    const auto latency_one = model.find_ping_history("1")->samples.front().latency_ms;
    const auto latency_two = model.find_ping_history("2")->samples.front().latency_ms;
    const auto latency_three = model.find_ping_history("3")->samples.front().latency_ms;
    check(latency_one == std::optional<double>{11.0} && latency_two == std::optional<double>{22.0} &&
              latency_three == std::optional<double>{33.0},
          "bulk visibility sample fixture missing");

    const std::map<std::string, bool, std::less<>> restored{
        {"1", true}, {"2", false}, {"4", false}};
    model.set_series_visible("1", false);
    model.set_series_visible("2", true);
    model.set_series_visible("3", false);
    model.set_series_visible("stale", false);
    model.set_series_visibility(restored);
    check(model.series_visibility() == restored,
          "bulk visibility setter did not replace and expose the exact visibility map");
    check(model.find_ping_history("1")->visible && !model.find_ping_history("2")->visible &&
              model.find_ping_history("3")->visible && model.series_visible("1") &&
              !model.series_visible("2") && model.series_visible("3") &&
              !model.series_visible("4") && model.series_visible("stale") &&
              model.series_visible("absent"),
          "bulk visibility restore did not restore visible/hidden states or absent-target defaults");
    check(model.find_ping_history("1")->samples.size() == 1 &&
              model.find_ping_history("1")->samples.front().latency_ms == latency_one &&
              model.find_ping_history("2")->samples.size() == 1 &&
              model.find_ping_history("2")->samples.front().latency_ms == latency_two &&
              model.find_ping_history("3")->samples.size() == 1 &&
              model.find_ping_history("3")->samples.front().latency_ms == latency_three,
          "bulk visibility restore discarded existing samples");

    auto next = running_snapshot(3, 2, {target("1"), target("2"), target("3"), target("4")});
    set_attempt(next.targets[0], 2, success(12));
    set_attempt(next.targets[1], 2, success(24));
    set_attempt(next.targets[2], 2, success(34));
    set_attempt(next.targets[3], 1, success(44));
    check(model.apply(next), "snapshot after bulk visibility restore rejected");
    check(model.series_visibility() == restored && model.find_ping_history("1")->visible &&
              !model.find_ping_history("2")->visible && model.find_ping_history("3")->visible &&
              model.find_ping_history("4") && !model.find_ping_history("4")->visible,
          "bulk visibility map did not persist across snapshots");
    const auto* one = model.find_ping_history("1");
    const auto* two = model.find_ping_history("2");
    const auto* three = model.find_ping_history("3");
    const auto* four = model.find_ping_history("4");
    check(one && two && three && four && one->samples.size() == 2 &&
              one->samples[0].latency_ms == std::optional<double>{11.0} &&
              one->samples[1].latency_ms == std::optional<double>{12.0} && two->samples.size() == 2 &&
              two->samples[0].latency_ms == std::optional<double>{22.0} &&
              two->samples[1].latency_ms == std::optional<double>{24.0} && three->samples.size() == 2 &&
              three->samples[0].latency_ms == std::optional<double>{33.0} &&
              three->samples[1].latency_ms == std::optional<double>{34.0} && four->samples.size() == 1 &&
              four->samples[0].latency_ms == std::optional<double>{44.0},
          "restored visibility states lost samples, stopped hidden collection, or missed a new series");
}

void test_many_target_chart_series_colors_and_visibility() {
    DashboardModel model;
    std::vector<Target> many;
    for (int i = 0; i < 24; ++i) many.push_back(target("m" + std::to_string(i)));
    auto first = running_snapshot(1, 0, many);
    for (std::size_t i = 0; i < first.targets.size(); ++i) {
        set_attempt(first.targets[i], 1, success(static_cast<int>(i + 1)));
    }
    check(model.apply(first), "24-target snapshot rejected");
    check(model.ping_histories().size() == 24,
          "every configured target must be retained as a chart series");
    check(model.find_ping_history("m23") && model.find_ping_history("m23")->samples.size() == 1,
          "series beyond the first eight must collect samples");

    model.set_chart_colors({{"m0", 0x102030u}, {"m23", 0xA0B0C0u}});
    check(model.find_ping_history("m0")->custom_color == std::optional<std::uint32_t>{0x102030u} &&
              model.find_ping_history("m23")->custom_color == std::optional<std::uint32_t>{0xA0B0C0u} &&
              !model.find_ping_history("m12")->custom_color.has_value(),
          "colors must be independent for series beyond eight");
    check(!model.toggle_series_visibility("m23"), "late series visibility toggle failed");
    check(!model.toggle_series_visibility("m2"), "early series visibility toggle failed");
    check(model.find_ping_history("m23") && !model.find_ping_history("m23")->visible &&
              model.find_ping_history("m2") && !model.find_ping_history("m2")->visible &&
              model.find_ping_history("m12") && model.find_ping_history("m12")->visible,
          "hiding late series must not hide the others");

    auto second = running_snapshot(2, 1, many);
    for (auto& entry : second.targets) set_attempt(entry, 2, success(40));
    check(model.apply(second), "second 24-target snapshot rejected");
    check(model.ping_histories().size() == 24,
          "snapshot update dropped a series beyond eight");
    const auto* first_series = model.find_ping_history("m0");
    const auto* late_series = model.find_ping_history("m23");
    const auto* middle_series = model.find_ping_history("m12");
    check(first_series && first_series->samples.size() == 2 &&
              first_series->custom_color == std::optional<std::uint32_t>{0x102030u} &&
              first_series->visible,
          "first series color or samples lost across snapshots");
    check(late_series && late_series->samples.size() == 2 && !late_series->visible &&
              late_series->custom_color == std::optional<std::uint32_t>{0xA0B0C0u},
          "late series color, visibility, or samples lost across snapshots");
    check(middle_series && middle_series->samples.size() == 2 && middle_series->visible,
          "middle series must keep collecting with the other series");
}
}

int main() {
    try {
        test_overall_state_and_active_targets();
        test_samples_sequence_and_failures();
        test_bounded_history_and_coalesced_attempts();
        test_new_run_clears_history();
        test_all_targets_history_and_pruning();
        test_live_target_mutations_keep_cycle_and_history_continuity();
        test_chart_colors_and_series_visibility();
        test_bulk_series_visibility_restore_preserves_samples();
        test_many_target_chart_series_colors_and_visibility();
    } catch (const std::exception& error) {
        std::cerr << "dashboard model test failed: " << error.what() << '\n';
        return 1;
    }
    std::cout << "dashboard model tests passed\n";
    return 0;
}
