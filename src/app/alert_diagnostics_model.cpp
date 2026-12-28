#include "mnm/app/alert_diagnostics_model.hpp"

#include <algorithm>
#include <utility>

namespace mnm {
namespace {
bool same_finding(const DiagnosticFinding& lhs, const DiagnosticFinding& rhs) {
    return lhs.category == rhs.category && lhs.severity == rhs.severity &&
           lhs.basis == rhs.basis && lhs.state == rhs.state && lhs.scope_id == rhs.scope_id &&
           lhs.target_label == rhs.target_label && lhs.explanation == rhs.explanation &&
           lhs.first_seen == rhs.first_seen && lhs.last_seen == rhs.last_seen;
}

bool same_finding_list(const std::vector<DiagnosticFinding>& lhs,
                       const std::vector<DiagnosticFinding>& rhs) {
    if (lhs.size() != rhs.size()) return false;
    for (std::size_t i = 0; i < lhs.size(); ++i) {
        if (!same_finding(lhs[i], rhs[i])) return false;
    }
    return true;
}

bool same_key(const DiagnosticFinding& lhs, const DiagnosticFinding& rhs) {
    return lhs.category == rhs.category && lhs.scope_id == rhs.scope_id;
}
}

AlertNoticeQueue::AlertNoticeQueue(std::size_t capacity) noexcept
    : capacity_(std::max<std::size_t>(1, capacity)) {}

bool AlertNoticeQueue::push(MonitoringAlertNotice notice) {
    bool dropped = false;
    if (notices_.size() >= capacity_) {
        notices_.pop_front();
        ++pending_dropped_;
        ++total_dropped_;
        dropped = true;
    }
    notices_.push_back(std::move(notice));
    return dropped;
}

std::size_t AlertNoticeQueue::push_all(std::vector<MonitoringAlertNotice> notices) {
    std::size_t dropped = 0;
    for (auto& notice : notices) {
        if (push(std::move(notice))) ++dropped;
    }
    return dropped;
}

AlertQueueDrain AlertNoticeQueue::drain() {
    AlertQueueDrain result;
    result.alerts.reserve(notices_.size());
    while (!notices_.empty()) {
        result.alerts.push_back(std::move(notices_.front()));
        notices_.pop_front();
    }
    result.dropped = pending_dropped_;
    pending_dropped_ = 0;
    return result;
}

AlertDiagnosticsModel::AlertDiagnosticsModel(std::size_t max_alerts, std::size_t max_cleared)
    : max_alerts_(std::max<std::size_t>(1, max_alerts)),
      max_cleared_(std::max<std::size_t>(1, max_cleared)) {}

bool AlertDiagnosticsModel::record_alert(const MonitoringAlertNotice& notice,
                                         std::chrono::system_clock::time_point received_utc) {
    if (notice.sequence != 0 && last_alert_sequence_ != 0 &&
        notice.sequence <= last_alert_sequence_) {
        return false;
    }
    AlertFeedEntry entry;
    entry.notice = notice;
    entry.received_utc = received_utc;
    alerts_.push_back(std::move(entry));
    ++total_alerts_received_;
    if (notice.sequence != 0) last_alert_sequence_ = notice.sequence;
    if (alerts_.size() > max_alerts_) {
        const auto excess = alerts_.size() - max_alerts_;
        alerts_.erase(alerts_.begin(), alerts_.begin() + static_cast<std::ptrdiff_t>(excess));
        trimmed_alerts_ += excess;
    }
    return true;
}

bool AlertDiagnosticsModel::add_dropped_alerts(std::uint64_t count) noexcept {
    if (count == 0) return false;
    dropped_alerts_ += count;
    return true;
}

bool AlertDiagnosticsModel::apply_snapshot(const MonitoringSnapshot& incoming) {
    if (incoming.sequence != 0 && last_snapshot_sequence_ != 0 &&
        incoming.sequence <= last_snapshot_sequence_) {
        return false;
    }

    bool changed = false;
    if (has_snapshot_) {
        const bool new_run =
            incoming.session_id != session_id_ ||
            (incoming.state == MonitoringRunState::Running &&
             (last_state_ != MonitoringRunState::Running ||
              incoming.cycles_completed < last_cycles_));
        if (new_run && (!active_diagnostics_.empty() || !cleared_diagnostics_.empty())) {
            active_diagnostics_.clear();
            cleared_diagnostics_.clear();
            changed = true;
        }
    }

    std::vector<DiagnosticFinding> next_active;
    std::vector<DiagnosticFinding> newly_cleared;
    for (const auto& finding : incoming.diagnostics) {
        if (finding.state == DiagnosticState::Cleared) newly_cleared.push_back(finding);
        else next_active.push_back(finding);
    }
    if (!same_finding_list(active_diagnostics_, next_active)) {
        active_diagnostics_ = std::move(next_active);
        changed = true;
    }

    if (!newly_cleared.empty()) {
        std::vector<DiagnosticFinding> next_cleared;
        next_cleared.reserve(newly_cleared.size() + cleared_diagnostics_.size());
        for (auto& finding : newly_cleared) next_cleared.push_back(std::move(finding));
        for (const auto& old : cleared_diagnostics_) {
            const bool replaced = std::any_of(next_cleared.begin(), next_cleared.end(),
                                              [&](const DiagnosticFinding& candidate) {
                                                  return same_key(candidate, old);
                                              });
            if (!replaced) next_cleared.push_back(old);
        }
        if (next_cleared.size() > max_cleared_) next_cleared.resize(max_cleared_);
        if (!same_finding_list(cleared_diagnostics_, next_cleared)) {
            cleared_diagnostics_ = std::move(next_cleared);
            changed = true;
        }
    }

    has_snapshot_ = true;
    session_id_ = incoming.session_id;
    last_state_ = incoming.state;
    last_cycles_ = incoming.cycles_completed;
    if (incoming.sequence != 0) last_snapshot_sequence_ = incoming.sequence;
    return changed;
}

void AlertDiagnosticsModel::reset() noexcept {
    alerts_.clear();
    last_alert_sequence_ = 0;
    total_alerts_received_ = 0;
    dropped_alerts_ = 0;
    trimmed_alerts_ = 0;
    active_diagnostics_.clear();
    cleared_diagnostics_.clear();
    has_snapshot_ = false;
    last_snapshot_sequence_ = 0;
    session_id_ = 0;
    last_state_ = MonitoringRunState::Stopped;
    last_cycles_ = 0;
}
}
