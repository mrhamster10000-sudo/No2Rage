#include "mnm/app/monitoring_display.hpp"

#include <algorithm>
#include <chrono>
#include <iomanip>
#include <locale>
#include <sstream>
#include <vector>

namespace mnm {
namespace {
struct Row {
    std::string target;
    std::string status;
    std::string sent;
    std::string received;
    std::string loss;
    std::string latency;
    std::string failures;
};

struct JitterRow {
    std::string target;
    std::string samples;
    std::string average;
    std::string maximum;
};

struct DetectionRow {
    std::string target;
    std::string events;
    std::string isolated;
    std::string bursts;
    std::string streak;
    std::string recoveries;
};

struct DiagnosticRow {
    std::string severity;
    std::string basis;
    std::string state;
    std::string category;
    std::string target;
    std::string explanation;
};

std::string format_fixed(double value, const char* suffix = "") {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::fixed << std::setprecision(2) << value << suffix;
    return out.str();
}

std::string format_latency(ProbeLatency latency) {
    return format_fixed(std::chrono::duration<double, std::milli>(latency).count());
}

std::string format_latencies(const TargetMonitoringStatistics& statistics) {
    if (!statistics.min_latency || !statistics.average_latency || !statistics.max_latency) {
        return "- / - / -";
    }
    return format_latency(*statistics.min_latency) + " / " + format_latency(*statistics.average_latency) +
           " / " + format_latency(*statistics.max_latency);
}

void append_row(std::ostringstream& out, const std::vector<std::string>& cells,
                const std::vector<std::size_t>& widths, const std::vector<bool>& right_align) {
    for (std::size_t i = 0; i < cells.size(); ++i) {
        if (i > 0) out << "  ";
        const auto padding = widths[i] > cells[i].size() ? widths[i] - cells[i].size() : 0;
        if (right_align[i]) out << std::string(padding, ' ') << cells[i];
        else out << cells[i] << std::string(padding, ' ');
    }
    out << '\n';
}
}

ConnectionStatus connection_status(const TargetMonitoringStatistics& statistics) noexcept {
    if (statistics.attempted == 0) return ConnectionStatus::Pending;
    return statistics.consecutive_failures == 0 ? ConnectionStatus::Online : ConnectionStatus::Offline;
}

std::string_view connection_status_name(ConnectionStatus status) noexcept {
    switch (status) {
    case ConnectionStatus::Pending: return "Pending";
    case ConnectionStatus::Online: return "Online";
    case ConnectionStatus::Offline: return "Offline";
    }
    return "Unknown";
}

std::string format_live_statistics(std::span<const Target> targets, const MonitoringStatistics& statistics,
                                   std::span<const DiagnosticFinding> diagnostics) {
    std::vector<Row> rows;
    std::vector<JitterRow> jitter_rows;
    std::vector<DetectionRow> detection_rows;
    rows.reserve(targets.size());
    jitter_rows.reserve(targets.size());
    detection_rows.reserve(targets.size());
    for (const auto& target : targets) {
        if (!target.enabled) continue;
        const auto snapshot = statistics.snapshot(target.id);
        const auto label = target.display_name + " (" + target.id + ") " + target.ipv4;
        rows.push_back({
            label,
            std::string(connection_status_name(connection_status(snapshot))),
            std::to_string(snapshot.attempted),
            std::to_string(snapshot.successful),
            format_fixed(snapshot.packet_loss_percent, "%"),
            format_latencies(snapshot),
            std::to_string(snapshot.consecutive_failures),
        });
        jitter_rows.push_back({
            label,
            std::to_string(snapshot.jitter_samples),
            snapshot.average_jitter ? format_latency(*snapshot.average_jitter) : "-",
            snapshot.max_jitter ? format_latency(*snapshot.max_jitter) : "-",
        });
        detection_rows.push_back({
            label,
            std::to_string(snapshot.intermittent_loss_events),
            std::to_string(snapshot.isolated_timeouts),
            std::to_string(snapshot.timeout_bursts),
            std::to_string(snapshot.current_timeout_streak) + " / " +
                std::to_string(snapshot.longest_timeout_streak),
            std::to_string(snapshot.recoveries),
        });
    }

    std::ostringstream out;
    out << "Live statistics:\n";
    if (rows.empty()) {
        out << "(no enabled targets)\n";
        return out.str();
    }

    const std::vector<std::string> headers{
        "Target", "Status", "Sent", "Received", "Packet Loss %",
        "Min / Avg / Max latency (ms)", "Consecutive failures",
    };
    const std::vector<bool> right_align{false, false, true, true, true, true, true};
    std::vector<std::size_t> widths(headers.size(), 0);
    for (std::size_t i = 0; i < headers.size(); ++i) widths[i] = headers[i].size();
    for (const auto& row : rows) {
        const std::vector<std::string> cells{row.target, row.status, row.sent, row.received,
                                             row.loss, row.latency, row.failures};
        for (std::size_t i = 0; i < cells.size(); ++i) widths[i] = std::max(widths[i], cells[i].size());
    }

    append_row(out, headers, widths, right_align);
    for (const auto& row : rows) {
        append_row(out,
                   std::vector<std::string>{row.target, row.status, row.sent, row.received,
                                            row.loss, row.latency, row.failures},
                   widths, right_align);
    }

    out << "Jitter statistics:\n";
    const std::vector<std::string> jitter_headers{
        "Target", "Jitter samples", "Avg jitter (ms)", "Max jitter (ms)",
    };
    const std::vector<bool> jitter_right_align{false, true, true, true};
    std::vector<std::size_t> jitter_widths(jitter_headers.size(), 0);
    for (std::size_t i = 0; i < jitter_headers.size(); ++i) jitter_widths[i] = jitter_headers[i].size();
    for (const auto& row : jitter_rows) {
        const std::vector<std::string> cells{row.target, row.samples, row.average, row.maximum};
        for (std::size_t i = 0; i < cells.size(); ++i) {
            jitter_widths[i] = std::max(jitter_widths[i], cells[i].size());
        }
    }
    append_row(out, jitter_headers, jitter_widths, jitter_right_align);
    for (const auto& row : jitter_rows) {
        append_row(out,
                   std::vector<std::string>{row.target, row.samples, row.average, row.maximum},
                   jitter_widths, jitter_right_align);
    }

    out << "Intermittent loss detection:\n";
    const std::vector<std::string> detection_headers{
        "Target", "Loss events", "Isolated", "Bursts", "Timeout streak cur / max", "Recoveries",
    };
    const std::vector<bool> detection_right_align{false, true, true, true, true, true};
    std::vector<std::size_t> detection_widths(detection_headers.size(), 0);
    for (std::size_t i = 0; i < detection_headers.size(); ++i) {
        detection_widths[i] = detection_headers[i].size();
    }
    for (const auto& row : detection_rows) {
        const std::vector<std::string> cells{row.target, row.events, row.isolated, row.bursts,
                                             row.streak, row.recoveries};
        for (std::size_t i = 0; i < cells.size(); ++i) {
            detection_widths[i] = std::max(detection_widths[i], cells[i].size());
        }
    }
    append_row(out, detection_headers, detection_widths, detection_right_align);
    for (const auto& row : detection_rows) {
        append_row(out,
                   std::vector<std::string>{row.target, row.events, row.isolated, row.bursts,
                                            row.streak, row.recoveries},
                   detection_widths, detection_right_align);
    }

    out << "Diagnostics:\n";
    if (diagnostics.empty()) {
        out << "(none)\n";
        return out.str();
    }
    std::vector<DiagnosticRow> diagnostic_rows;
    diagnostic_rows.reserve(diagnostics.size());
    for (const auto& finding : diagnostics) {
        diagnostic_rows.push_back({
            std::string(diagnostic_severity_name(finding.severity)),
            std::string(diagnostic_basis_name(finding.basis)),
            std::string(diagnostic_state_name(finding.state)),
            std::string(diagnostic_category_name(finding.category)),
            finding.target_label.empty() ? "-" : finding.target_label,
            finding.explanation,
        });
    }
    const std::vector<std::string> diagnostic_headers{
        "Severity", "Basis", "State", "Category", "Target", "Explanation",
    };
    const std::vector<bool> diagnostic_right_align{false, false, false, false, false, false};
    std::vector<std::size_t> diagnostic_widths(diagnostic_headers.size(), 0);
    for (std::size_t i = 0; i < diagnostic_headers.size(); ++i) {
        diagnostic_widths[i] = diagnostic_headers[i].size();
    }
    for (const auto& row : diagnostic_rows) {
        const std::vector<std::string> cells{row.severity, row.basis, row.state, row.category,
                                             row.target, row.explanation};
        for (std::size_t i = 0; i < cells.size(); ++i) {
            diagnostic_widths[i] = std::max(diagnostic_widths[i], cells[i].size());
        }
    }
    append_row(out, diagnostic_headers, diagnostic_widths, diagnostic_right_align);
    for (const auto& row : diagnostic_rows) {
        append_row(out,
                   std::vector<std::string>{row.severity, row.basis, row.state, row.category,
                                            row.target, row.explanation},
                   diagnostic_widths, diagnostic_right_align);
    }
    return out.str();
}
}
