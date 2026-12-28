#pragma once

#include "mnm/app/diagnostics_engine.hpp"
#include "mnm/app/monitoring_statistics.hpp"
#include "mnm/core/target.hpp"

#include <span>
#include <string>
#include <string_view>

namespace mnm {
// Connection state derived from the most recent counted probe attempt.
enum class ConnectionStatus {
    Pending, // no non-cancelled probe has been recorded yet
    Online,  // the latest counted probe succeeded
    Offline, // the latest counted probe timed out or errored
};

[[nodiscard]] ConnectionStatus connection_status(const TargetMonitoringStatistics& statistics) noexcept;
[[nodiscard]] std::string_view connection_status_name(ConnectionStatus status) noexcept;

// Formats the live per-target tables for the enabled targets in the order
// supplied, followed by the diagnostics section. Targets without attempts are
// shown as Pending with zero counts.
[[nodiscard]] std::string format_live_statistics(
    std::span<const Target> targets, const MonitoringStatistics& statistics,
    std::span<const DiagnosticFinding> diagnostics = {});
}
