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

std::string format_live_statistics(std::span<const Target> targets, const MonitoringStatistics& statistics) {
    std::vector<Row> rows;
    rows.reserve(targets.size());
    for (const auto& target : targets) {
        if (!target.enabled) continue;
        const auto snapshot = statistics.snapshot(target.id);
        rows.push_back({
            target.display_name + " (" + target.id + ") " + target.ipv4,
            std::string(connection_status_name(connection_status(snapshot))),
            std::to_string(snapshot.attempted),
            std::to_string(snapshot.successful),
            format_fixed(snapshot.packet_loss_percent, "%"),
            format_latencies(snapshot),
            std::to_string(snapshot.consecutive_failures),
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
    return out.str();
}
}
