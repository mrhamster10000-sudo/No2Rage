#pragma once

#include "mnm/app/monitoring_session.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mnm {
inline constexpr std::size_t dashboard_max_ping_samples = 60;

// One dashboard chart observation. A null latency represents a counted failed
// attempt (timeout or probe error) and is rendered as a gap.
struct PingHistorySample {
    std::optional<double> latency_ms;
};

// Bounded in-memory ping history for one target.
struct TargetPingHistory {
    std::string target_id;
    std::string display_name;
    std::string ipv4;
    std::deque<PingHistorySample> samples;
    // Explicit 0xRRGGBB from GUI settings; nullopt uses the active theme palette.
    std::optional<std::uint32_t> custom_color;
    // Per-series legend visibility for the current UI session.
    bool visible = true;
};

// UI-neutral dashboard model fed by immutable MonitoringSnapshots. It tracks
// the latest snapshot, derives simple overall state, and keeps a bounded ping
// sample history for every configured target so the live chart can show and
// toggle all series independently. Duplicate or older sequenced snapshots are
// ignored. Live target changes do not restart history: disabled targets retain
// their samples, removal drops only that series, and unrelated series continue.
// A fresh monitoring run (the session restarts its runtime and cycles) clears
// chart history.
class DashboardModel final {
public:
    DashboardModel() = default;

    void reset();
    // Applies an immutable snapshot. Returns false only when an older or
    // duplicate sequenced snapshot was ignored.
    bool apply(const MonitoringSnapshot& snapshot);

    [[nodiscard]] bool has_snapshot() const noexcept { return has_snapshot_; }
    [[nodiscard]] const MonitoringSnapshot& snapshot() const noexcept { return snapshot_; }
    [[nodiscard]] MonitoringRunState run_state() const noexcept {
        return has_snapshot_ ? snapshot_.state : MonitoringRunState::Stopped;
    }
    // Enabled targets in the current snapshot while monitoring is running.
    [[nodiscard]] std::size_t active_target_count() const noexcept;
    [[nodiscard]] const std::vector<TargetPingHistory>& ping_histories() const noexcept {
        return histories_;
    }
    [[nodiscard]] const TargetPingHistory* find_ping_history(std::string_view target_id) const noexcept;

    // Per-target chart color overrides (0xRRGGBB), copied from GUI settings.
    // Affects existing histories immediately and future histories as they appear.
    void set_chart_colors(std::map<std::string, std::uint32_t, std::less<>> colors);
    // Hides or shows a chart series without discarding its samples. Visibility
    // is retained across snapshots and monitoring runs until changed again.
    bool toggle_series_visibility(std::string_view target_id);
    void set_series_visible(std::string_view target_id, bool visible);
    void set_series_visibility(std::map<std::string, bool, std::less<>> visibility);
    [[nodiscard]] bool series_visible(std::string_view target_id) const noexcept;
    [[nodiscard]] const std::map<std::string, bool, std::less<>>& series_visibility() const noexcept {
        return series_visibility_;
    }

private:
    MonitoringSnapshot snapshot_;
    bool has_snapshot_ = false;
    std::uint64_t last_sequence_ = 0;
    std::vector<TargetPingHistory> histories_;
    std::map<std::string, std::uint64_t, std::less<>> attempts_seen_;
    std::map<std::string, std::uint32_t, std::less<>> chart_colors_;
    std::map<std::string, bool, std::less<>> series_visibility_;
};
}
