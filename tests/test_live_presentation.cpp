#include "mnm/app/live_presentation.hpp"

#include <iostream>
#include <stdexcept>
#include <string>
#include <tuple>

using namespace mnm;

namespace {
void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

Target make_target(const std::string& id, bool enabled = true) {
    return Target{id, "Target " + id, "192.0.2.1", enabled, std::chrono::milliseconds{1000}};
}

void test_toggle_state() {
    const auto ready_stopped = monitoring_toggle_state(true, false, false, false, false);
    check(ready_stopped.enabled && !ready_stopped.active && !ready_stopped.lamp_green,
          "ready stopped toggle must offer Start with a gray lamp");
    check(ready_stopped.action == MonitoringToggleAction::Start, "stopped toggle action must be Start");
    check(std::wstring{ready_stopped.label()} == L"Start", "stopped toggle label must be Start");

    const auto ready_running = monitoring_toggle_state(true, true, false, false, false);
    check(ready_running.enabled && ready_running.active && ready_running.lamp_green,
          "running toggle must offer Stop with a green lamp");
    check(ready_running.action == MonitoringToggleAction::Stop, "running toggle action must be Stop");
    check(std::wstring{ready_running.label()} == L"Stop", "running toggle label must be Stop");

    for (const auto& args : {
             std::tuple{false, true, false, false, false},  // host not ready
             std::tuple{true, true, true, false, false},    // command pending
             std::tuple{true, false, false, true, false},   // closing
             std::tuple{true, true, false, false, true},    // host error
         }) {
        const auto state = monitoring_toggle_state(std::get<0>(args), std::get<1>(args),
                                                   std::get<2>(args), std::get<3>(args),
                                                   std::get<4>(args));
        check(!state.enabled, "disabled toggle must not be clickable");
        check(state.lamp_green == state.active, "lamp must only be green when service is active");
    }
    const auto not_ready_running = monitoring_toggle_state(false, true, false, false, false);
    check(!not_ready_running.active && !not_ready_running.lamp_green,
          "lamp must be gray until host session is ready");
}

void test_row_expansion() {
    LiveRowExpansionModel expansion;
    check(!expansion.is_expanded("a") && !expansion.is_expanded("b"),
          "rows must default to collapsed");
    check(expansion.toggle("a"), "toggling collapsed row must expand it");
    check(expansion.is_expanded("a") && !expansion.is_expanded("b"),
          "expansion must be independent per target");
    check(!expansion.toggle("a"), "toggling expanded row must collapse it");
    check(!expansion.is_expanded("a"), "row must collapse independently");

    expansion.set_expanded("a", true);
    expansion.set_expanded("b", true);
    expansion.prune({make_target("b"), make_target("c")});
    check(!expansion.is_expanded("a") && expansion.is_expanded("b"),
          "prune must drop removed targets and keep remaining expansion");
    expansion.clear();
    check(expansion.expanded_ids().empty(), "clear must collapse every row");
}

void test_chart_series_descriptors() {
    std::array<std::uint32_t, 8> palette{};
    for (std::size_t i = 0; i < palette.size(); ++i) palette[i] = 0x100000u + static_cast<std::uint32_t>(i);

    std::vector<TargetPingHistory> histories(10);
    for (std::size_t i = 0; i < histories.size(); ++i) {
        histories[i].target_id = "t" + std::to_string(i);
        histories[i].display_name = i == 0 ? "" : "Target " + std::to_string(i);
    }
    histories[2].custom_color = 0xABCDEFu;
    histories[3].visible = false;
    histories[9].custom_color = 0x010203u;

    const auto series = chart_series_descriptors(histories, palette);
    check(series.size() == histories.size(), "one descriptor per target series required");
    check(series[0].display_name == "t0", "empty display name must fall back to target id");
    check(series[1].color == palette[1], "default palette must advance per series");
    check(series[2].color == 0xABCDEFu, "custom color must override the palette");
    check(!series[3].visible && series[4].visible, "visibility must be per series");
    check(series[8].color == palette[0], "default palette must cycle after eight series");
    check(series[9].color == 0x010203u, "custom color must override cycling default");
}

void test_chart_legend_paging() {
    check(chart_legend_page(0, 5, 2, 0).count == 0 &&
              chart_legend_page(0, 5, 2, 0).page_count == 0,
          "empty legend must have no pages");

    // 23 targets at 5 columns x 2 rows => 10 entries per page, 3 pages. Every
    // target appears exactly once and the requested page is clamped.
    const std::size_t total = 23;
    const std::size_t columns = 5;
    std::vector<bool> seen(total, false);
    std::size_t covered = 0;
    for (std::size_t requested = 0; requested < 3; ++requested) {
        const auto page = chart_legend_page(total, columns, live_chart_legend_rows, requested);
        check(page.page_count == 3, "23 entries at 10 per page must produce 3 pages");
        check(page.page == requested, "legend page index mismatch");
        check(page.count > 0 && page.first + page.count <= total, "legend page bounds invalid");
        for (std::size_t i = page.first; i < page.first + page.count; ++i) {
            check(!seen[i], "legend page overlap or duplicate entry");
            seen[i] = true;
            ++covered;
        }
    }
    check(covered == total, "legend pages must cover every configured target");
    for (std::size_t i = 0; i < total; ++i) {
        check(seen[i], "legend page omitted a target");
    }
    const auto clamped = chart_legend_page(total, columns, live_chart_legend_rows, 99);
    check(clamped.page_count == 3 && clamped.page == 2 && clamped.first == 20 && clamped.count == 3,
          "out-of-range legend page must clamp to the final page");
    const auto single = chart_legend_page(4, 5, 2, 9);
    check(single.page == 0 && single.page_count == 1 && single.first == 0 && single.count == 4,
          "single-page legend must show all entries and clamp out-of-range requests");
    const auto narrow = chart_legend_page(9, 1, 2, 4);
    check(narrow.page_count == 5 && narrow.page == 4 && narrow.first == 8 && narrow.count == 1,
          "one-column legend must still reach the final entry");
}

void test_attempt_reset_after_edit() {
    // DashboardModel clears samples when runtime statistics restart for an edit.
    DashboardModel model;
    MonitoringSnapshot first;
    first.sequence = 1;
    first.state = MonitoringRunState::Running;
    first.session_id = 1;
    first.cycles_completed = 1;
    TargetSnapshot a;
    a.target = make_target("a");
    a.statistics.target_id = "a";
    a.statistics.attempted = 3;
    a.last_probe = TargetProbeSummary{ProbeStatus::Success, ProbeLatency{std::chrono::milliseconds{10}}, {}};
    first.targets.push_back(a);
    check(model.apply(first), "first snapshot rejected");
    check(model.find_ping_history("a")->samples.size() == 1, "first sample missing");

    MonitoringSnapshot edited = first;
    edited.sequence = 2;
    edited.targets[0].statistics.attempted = 1;
    check(model.apply(edited), "edited snapshot rejected");
    check(model.find_ping_history("a")->samples.size() == 1 &&
              model.find_ping_history("a")->samples[0].latency_ms == std::optional<double>{10.0},
          "edit must restart the series at the new attempt");
}
}  // namespace

int main() {
    try {
        test_toggle_state();
        test_row_expansion();
        test_chart_series_descriptors();
        test_chart_legend_paging();
        test_attempt_reset_after_edit();
        std::cout << "live presentation tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "live presentation test failed: " << error.what() << '\n';
        return 1;
    }
}
