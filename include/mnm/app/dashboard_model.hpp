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
inline constexpr std::size_t dashboard_max_chart_targets = 8;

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
};

// UI-neutral dashboard model fed by immutable MonitoringSnapshots. It tracks
// the latest snapshot, derives simple overall state, and keeps a bounded ping
// sample history per target for the live chart. Duplicate or older sequenced
// snapshots are ignored. A fresh monitoring run (the session restarts its
// runtime and cycles) clears chart history.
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

private:
    MonitoringSnapshot snapshot_;
    bool has_snapshot_ = false;
    std::uint64_t last_sequence_ = 0;
    std::vector<TargetPingHistory> histories_;
    std::map<std::string, std::uint64_t, std::less<>> attempts_seen_;
};
}
