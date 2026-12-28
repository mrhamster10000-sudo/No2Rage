#pragma once

#include "mnm/app/monitoring_session.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace mnm {
inline constexpr std::size_t max_dashboard_alerts = 50;
inline constexpr std::size_t max_dashboard_cleared_diagnostics = 20;
// Bounded bridge between the mailbox watcher thread and the UI thread. The
// watcher appends discrete alert notices in publication order; if the UI falls
// behind, the oldest queued notices are dropped and counted, never silently
// discarded, while the newest notices and every snapshot remain available.
inline constexpr std::size_t max_pending_ui_alerts = 256;

struct AlertQueueDrain {
    std::vector<MonitoringAlertNotice> alerts;
    std::uint64_t dropped = 0;
};

// Bounded FIFO alert queue (not internally synchronized). Overflow policy:
// drop the oldest queued notice to make room for the newest one.
class AlertNoticeQueue final {
public:
    explicit AlertNoticeQueue(std::size_t capacity = max_pending_ui_alerts) noexcept;
    AlertNoticeQueue(const AlertNoticeQueue&) = delete;
    AlertNoticeQueue& operator=(const AlertNoticeQueue&) = delete;

    // Returns true when an older queued notice was dropped to make room.
    bool push(MonitoringAlertNotice notice);
    // Appends notices in order and returns how many were dropped.
    std::size_t push_all(std::vector<MonitoringAlertNotice> notices);
    // Removes all queued notices and returns them with the dropped count
    // accumulated since the previous drain.
    [[nodiscard]] AlertQueueDrain drain();

    [[nodiscard]] bool empty() const noexcept { return notices_.empty(); }
    [[nodiscard]] std::size_t size() const noexcept { return notices_.size(); }
    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
    [[nodiscard]] std::uint64_t total_dropped() const noexcept { return total_dropped_; }
    [[nodiscard]] std::uint64_t pending_dropped() const noexcept { return pending_dropped_; }

private:
    std::size_t capacity_ = 1;
    std::deque<MonitoringAlertNotice> notices_;
    std::uint64_t pending_dropped_ = 0;
    std::uint64_t total_dropped_ = 0;
};

struct AlertFeedEntry {
    MonitoringAlertNotice notice;
    // Wall-clock time when the UI/model accepted the notice; AlertEvent only
    // carries a steady-clock timestamp.
    std::chrono::system_clock::time_point received_utc{};
};

// UI-neutral state behind the GUI alerts and diagnostics panels. Alert notices
// are stored newest-last in a bounded feed; diagnostic findings are reconciled
// from MonitoringSnapshot diagnostics into active findings (deduplicated and
// updated in place) plus a bounded newest-first cleared history. A new
// monitoring run/session clears diagnostics but keeps the alert feed.
class AlertDiagnosticsModel final {
public:
    AlertDiagnosticsModel() = default;
    explicit AlertDiagnosticsModel(std::size_t max_alerts,
                                   std::size_t max_cleared = max_dashboard_cleared_diagnostics);

    // Records one discrete notice. Duplicate or older sequence numbers are
    // ignored. Returns true when the feed changed.
    bool record_alert(const MonitoringAlertNotice& notice,
                      std::chrono::system_clock::time_point received_utc);
    // Adds the host queue's dropped-notice count for display. Returns true when
    // the count changed.
    bool add_dropped_alerts(std::uint64_t count) noexcept;

    // Applies snapshot diagnostic findings. Duplicate/older sequenced snapshots
    // are ignored. Returns true when displayed diagnostics changed.
    bool apply_snapshot(const MonitoringSnapshot& snapshot);

    [[nodiscard]] const std::vector<AlertFeedEntry>& alerts() const noexcept { return alerts_; }
    [[nodiscard]] std::uint64_t total_alerts_received() const noexcept { return total_alerts_received_; }
    [[nodiscard]] std::uint64_t dropped_alerts() const noexcept { return dropped_alerts_; }
    [[nodiscard]] std::uint64_t trimmed_alerts() const noexcept { return trimmed_alerts_; }
    [[nodiscard]] const std::vector<DiagnosticFinding>& active_diagnostics() const noexcept {
        return active_diagnostics_;
    }
    [[nodiscard]] const std::vector<DiagnosticFinding>& cleared_diagnostics() const noexcept {
        return cleared_diagnostics_;
    }

    void reset() noexcept;

private:
    std::size_t max_alerts_ = max_dashboard_alerts;
    std::size_t max_cleared_ = max_dashboard_cleared_diagnostics;
    std::vector<AlertFeedEntry> alerts_;
    std::uint64_t last_alert_sequence_ = 0;
    std::uint64_t total_alerts_received_ = 0;
    std::uint64_t dropped_alerts_ = 0;
    std::uint64_t trimmed_alerts_ = 0;

    std::vector<DiagnosticFinding> active_diagnostics_;
    std::vector<DiagnosticFinding> cleared_diagnostics_;
    bool has_snapshot_ = false;
    std::uint64_t last_snapshot_sequence_ = 0;
    std::int64_t session_id_ = 0;
    MonitoringRunState last_state_ = MonitoringRunState::Stopped;
    std::uint64_t last_cycles_ = 0;
};
}
