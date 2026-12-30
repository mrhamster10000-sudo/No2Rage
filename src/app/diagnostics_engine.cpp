#include "mnm/app/diagnostics_engine.hpp"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <locale>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace mnm {
namespace {
std::string format_fixed(double value) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::fixed << std::setprecision(2) << value;
    return out.str();
}

std::string format_milliseconds(ProbeLatency latency) {
    return format_fixed(std::chrono::duration<double, std::milli>(latency).count());
}

std::string_view probe_status_label(ProbeStatus status) noexcept {
    switch (status) {
    case ProbeStatus::Success: return "success";
    case ProbeStatus::Timeout: return "timeout";
    case ProbeStatus::Error: return "error";
    case ProbeStatus::Cancelled: return "cancelled";
    }
    return "unknown";
}

std::string target_label(const Target& target) {
    return target.display_name + " (" + target.id + ") " + target.ipv4;
}

std::string join_labels(const std::vector<std::string>& labels) {
    std::string result;
    for (std::size_t i = 0; i < labels.size(); ++i) {
        if (i > 0) result += ", ";
        result += labels[i];
    }
    return result;
}
}

std::string_view diagnostic_category_name(DiagnosticCategory category) noexcept {
    switch (category) {
    case DiagnosticCategory::TargetConnectivity: return "Target connectivity";
    case DiagnosticCategory::SimultaneousFailures: return "Simultaneous failures";
    case DiagnosticCategory::HighPacketLoss: return "High packet loss";
    case DiagnosticCategory::HighJitter: return "High jitter";
    case DiagnosticCategory::HighLatency: return "High latency";
    case DiagnosticCategory::ConnectivityRecovery: return "Connectivity recovery";
    }
    return "Unknown";
}

std::string_view diagnostic_severity_name(DiagnosticSeverity severity) noexcept {
    switch (severity) {
    case DiagnosticSeverity::Info: return "Info";
    case DiagnosticSeverity::Warning: return "Warning";
    case DiagnosticSeverity::Critical: return "Critical";
    }
    return "Unknown";
}

std::string_view diagnostic_basis_name(DiagnosticBasis basis) noexcept {
    switch (basis) {
    case DiagnosticBasis::Confirmed: return "Confirmed";
    case DiagnosticBasis::Probable: return "Probable";
    }
    return "Unknown";
}

std::string_view diagnostic_state_name(DiagnosticState state) noexcept {
    switch (state) {
    case DiagnosticState::Active: return "Active";
    case DiagnosticState::Cleared: return "Cleared";
    }
    return "Unknown";
}

DiagnosticEngine::DiagnosticEngine(DiagnosticConfig config) : config_(config) {
    if (!std::isfinite(config_.high_packet_loss_percent) || config_.high_packet_loss_percent < 0.0 ||
        config_.high_packet_loss_percent > 100.0) {
        throw std::invalid_argument("diagnostic packet-loss threshold must be between 0 and 100");
    }
    if (config_.high_jitter_threshold < ProbeLatency{0}) {
        throw std::invalid_argument("diagnostic jitter threshold must be non-negative");
    }
    if (config_.high_latency_threshold < ProbeLatency{0}) {
        throw std::invalid_argument("diagnostic latency threshold must be non-negative");
    }
    if (config_.simultaneous_failure_threshold == 1) {
        throw std::invalid_argument("simultaneous failure threshold must be zero or at least two");
    }
}

DiagnosticFinding DiagnosticEngine::make_global_finding(DiagnosticCategory category,
                                                        DiagnosticSeverity severity,
                                                        DiagnosticBasis basis, std::string explanation,
                                                        std::chrono::steady_clock::time_point at) {
    DiagnosticFinding finding;
    finding.category = category;
    finding.severity = severity;
    finding.basis = basis;
    finding.state = DiagnosticState::Active;
    finding.target_label = "Enabled targets";
    finding.explanation = std::move(explanation);
    finding.first_seen = at;
    finding.last_seen = at;
    return finding;
}

std::vector<DiagnosticFinding> DiagnosticEngine::process(const CycleEvent& event,
                                                         const MonitoringStatistics& statistics) {
    std::lock_guard lock(mutex_);
    cleared_latest_.clear();

    bool has_counted_outcome = false;
    std::vector<const TargetProbeOutcome*> counted;
    counted.reserve(event.outcomes.size());
    for (const auto& outcome : event.outcomes) {
        if (!outcome.target.enabled || !outcome.result.counts_as_attempt()) continue;
        counted.push_back(&outcome);
        has_counted_outcome = true;
    }
    if (!has_counted_outcome) {
        std::vector<DiagnosticFinding> current;
        current.reserve(active_.size());
        for (const auto& [key, finding] : active_) current.push_back(finding);
        return current;
    }

    std::map<FindingKey, DiagnosticFinding> triggered;
    auto trigger = [&](DiagnosticCategory category, std::string scope_id, std::string label,
                       DiagnosticSeverity severity, DiagnosticBasis basis, std::string explanation) {
        DiagnosticFinding finding;
        finding.category = category;
        finding.severity = severity;
        finding.basis = basis;
        finding.state = DiagnosticState::Active;
        finding.scope_id = std::move(scope_id);
        finding.target_label = std::move(label);
        finding.explanation = std::move(explanation);
        finding.first_seen = event.completed_at;
        finding.last_seen = event.completed_at;
        const FindingKey key{finding.category, finding.scope_id};
        triggered[key] = std::move(finding);
    };

    std::set<std::string> evaluated_targets;
    std::vector<std::string> failed_labels;
    std::size_t success_count = 0;

    for (const auto* outcome_ptr : counted) {
        const auto& outcome = *outcome_ptr;
        const auto& target = outcome.target;
        const auto label = target_label(target);
        const auto snapshot = statistics.snapshot(target.id);
        evaluated_targets.insert(target.id);

        const bool failed = outcome.result.status == ProbeStatus::Timeout ||
                            outcome.result.status == ProbeStatus::Error;
        if (failed) {
            failed_labels.push_back(label);
        } else if (outcome.result.status == ProbeStatus::Success) {
            ++success_count;
        }

        const auto connectivity_key =
            FindingKey{DiagnosticCategory::TargetConnectivity, target.id};
        const bool connectivity_active = active_.find(connectivity_key) != active_.end();
        const bool connectivity_problem =
            config_.connectivity_failure_threshold > 0 &&
            snapshot.consecutive_failures >= config_.connectivity_failure_threshold && failed;

        if (connectivity_problem) {
            failure_counts_[target.id] = snapshot.consecutive_failures;
            trigger(DiagnosticCategory::TargetConnectivity, target.id, label,
                    DiagnosticSeverity::Warning, DiagnosticBasis::Confirmed,
                    "Confirmed: " + std::to_string(snapshot.consecutive_failures) +
                        " consecutive failed probes (latest: " +
                        std::string(probe_status_label(outcome.result.status)) + ").");
        } else {
            const auto recovery_key =
                FindingKey{DiagnosticCategory::ConnectivityRecovery, target.id};
            const bool recovery_active = active_.find(recovery_key) != active_.end();
            if (connectivity_active && outcome.result.status == ProbeStatus::Success) {
                const auto count_it = failure_counts_.find(target.id);
                const auto count = count_it == failure_counts_.end() ? 0 : count_it->second;
                failure_counts_.erase(target.id);
                trigger(DiagnosticCategory::ConnectivityRecovery, target.id, label,
                        DiagnosticSeverity::Info, DiagnosticBasis::Confirmed,
                        "Confirmed: connection recovered after " + std::to_string(count) +
                            " consecutive failed probes; latest probe succeeded.");
            } else if (recovery_active && outcome.result.status == ProbeStatus::Success) {
                const auto it = active_.find(recovery_key);
                if (it != active_.end()) {
                    triggered[recovery_key] = it->second;
                    triggered[recovery_key].last_seen = event.completed_at;
                }
            }
            if (connectivity_active) failure_counts_.erase(target.id);
        }

        if (config_.high_packet_loss_percent > 0.0 &&
            snapshot.attempted >= config_.min_packet_loss_attempts &&
            snapshot.packet_loss_percent >= config_.high_packet_loss_percent) {
            trigger(DiagnosticCategory::HighPacketLoss, target.id, label,
                    DiagnosticSeverity::Warning, DiagnosticBasis::Confirmed,
                    "Confirmed: packet loss " + format_fixed(snapshot.packet_loss_percent) +
                        "% over " + std::to_string(snapshot.attempted) +
                        " attempts (threshold " + format_fixed(config_.high_packet_loss_percent) +
                        "%).");
        }

        if (config_.high_jitter_threshold > ProbeLatency{0} &&
            snapshot.jitter_samples >= config_.min_jitter_samples && snapshot.average_jitter &&
            *snapshot.average_jitter >= config_.high_jitter_threshold) {
            trigger(DiagnosticCategory::HighJitter, target.id, label, DiagnosticSeverity::Warning,
                    DiagnosticBasis::Confirmed,
                    "Confirmed: average jitter " + format_milliseconds(*snapshot.average_jitter) +
                        " ms over " + std::to_string(snapshot.jitter_samples) +
                        " samples (threshold " + format_milliseconds(config_.high_jitter_threshold) +
                        " ms).");
        }

        if (config_.high_latency_threshold > ProbeLatency{0} &&
            snapshot.successful >= config_.min_latency_successes && snapshot.average_latency &&
            *snapshot.average_latency >= config_.high_latency_threshold) {
            trigger(DiagnosticCategory::HighLatency, target.id, label, DiagnosticSeverity::Warning,
                    DiagnosticBasis::Confirmed,
                    "Confirmed: average latency " + format_milliseconds(*snapshot.average_latency) +
                        " ms over " + std::to_string(snapshot.successful) +
                        " successful probes (threshold " +
                        format_milliseconds(config_.high_latency_threshold) + " ms).");
        }
    }

    const bool simultaneous =
        config_.simultaneous_failure_threshold >= 2 &&
        failed_labels.size() >= config_.simultaneous_failure_threshold;
    if (simultaneous) {
        trigger(DiagnosticCategory::SimultaneousFailures, "", "Enabled targets",
                DiagnosticSeverity::Critical, DiagnosticBasis::Probable,
                "Probable: " + std::to_string(failed_labels.size()) +
                    " enabled targets failed in the same cycle (" + join_labels(failed_labels) +
                    "); a shared network-path issue is suspected, but the root cause is not confirmed.");
    } else {
        const FindingKey global_recovery{DiagnosticCategory::ConnectivityRecovery, ""};
        const bool simultaneous_was_active =
            active_.find(FindingKey{DiagnosticCategory::SimultaneousFailures, ""}) != active_.end();
        if (simultaneous_was_active && success_count > 0) {
            trigger(DiagnosticCategory::ConnectivityRecovery, "", "Enabled targets",
                    DiagnosticSeverity::Info, DiagnosticBasis::Confirmed,
                    "Confirmed: simultaneous failures cleared; " + std::to_string(success_count) +
                        " enabled target(s) succeeded in the latest cycle.");
        } else if (active_.find(global_recovery) != active_.end()) {
            triggered[global_recovery] = active_.at(global_recovery);
            triggered[global_recovery].last_seen = event.completed_at;
        }
    }

    for (auto& [key, finding] : triggered) {
        const auto existing = active_.find(key);
        if (existing != active_.end()) {
            finding.first_seen = existing->second.first_seen;
        }
        active_[key] = std::move(finding);
    }

    for (auto it = active_.begin(); it != active_.end();) {
        const auto& key = it->first;
        const bool global_scope = key.scope_id.empty();
        const bool in_scope = global_scope || evaluated_targets.contains(key.scope_id);
        if (in_scope && triggered.find(key) == triggered.end()) {
            auto cleared = it->second;
            cleared.state = DiagnosticState::Cleared;
            cleared.last_seen = event.completed_at;
            cleared_latest_.push_back(std::move(cleared));
            it = active_.erase(it);
        } else {
            ++it;
        }
    }

    std::sort(cleared_latest_.begin(), cleared_latest_.end(),
              [](const DiagnosticFinding& lhs, const DiagnosticFinding& rhs) {
                  if (lhs.category != rhs.category)
                      return static_cast<int>(lhs.category) < static_cast<int>(rhs.category);
                  return lhs.scope_id < rhs.scope_id;
              });

    std::vector<DiagnosticFinding> current;
    current.reserve(active_.size());
    for (const auto& [key, finding] : active_) current.push_back(finding);
    return current;
}

std::vector<DiagnosticFinding> DiagnosticEngine::active_findings() const {
    std::lock_guard lock(mutex_);
    std::vector<DiagnosticFinding> result;
    result.reserve(active_.size());
    for (const auto& [key, finding] : active_) result.push_back(finding);
    return result;
}

std::vector<DiagnosticFinding> DiagnosticEngine::findings() const {
    std::lock_guard lock(mutex_);
    std::vector<DiagnosticFinding> result = cleared_latest_;
    result.reserve(cleared_latest_.size() + active_.size());
    for (const auto& [key, finding] : active_) result.push_back(finding);
    std::sort(result.begin(), result.end(),
              [](const DiagnosticFinding& lhs, const DiagnosticFinding& rhs) {
                  if (lhs.state != rhs.state)
                      return static_cast<int>(lhs.state) < static_cast<int>(rhs.state);
                  if (lhs.category != rhs.category)
                      return static_cast<int>(lhs.category) < static_cast<int>(rhs.category);
                  return lhs.scope_id < rhs.scope_id;
              });
    return result;
}

void DiagnosticEngine::forget_target(std::string_view target_id) {
    std::lock_guard lock(mutex_);
    for (auto it = active_.begin(); it != active_.end();) {
        if (it->first.scope_id == target_id) {
            it = active_.erase(it);
        } else {
            ++it;
        }
    }
    std::erase_if(cleared_latest_, [&](const DiagnosticFinding& finding) {
        return finding.scope_id == target_id;
    });
    failure_counts_.erase(std::string{target_id});
}

void DiagnosticEngine::reset() {
    std::lock_guard lock(mutex_);
    active_.clear();
    cleared_latest_.clear();
    failure_counts_.clear();
}
}
