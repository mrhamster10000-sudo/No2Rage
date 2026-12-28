#include "mnm/app/quality_presentation.hpp"

#include <chrono>
#include <cstdio>
#include <iomanip>
#include <locale>
#include <optional>
#include <sstream>

namespace mnm {
namespace {
std::string fixed(double value, int precision = 2) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::fixed << std::setprecision(precision) << value;
    return out.str();
}

std::optional<double> millis(const std::optional<ProbeLatency>& value) {
    if (!value) return std::nullopt;
    return std::chrono::duration<double, std::milli>(*value).count();
}

std::string latency_text(const std::optional<ProbeLatency>& value) {
    const auto ms = millis(value);
    return ms ? fixed(*ms) : "-";
}

std::string loss_text(const QualityMetrics& metrics) {
    if (metrics.attempts == 0) return "-";
    return fixed(metrics.packet_loss_percent) + "%";
}

std::string signed_u64(std::uint64_t current, std::uint64_t previous) {
    const auto diff = static_cast<std::int64_t>(current) - static_cast<std::int64_t>(previous);
    std::ostringstream out;
    out.imbue(std::locale::classic());
    if (diff > 0) out << '+';
    out << diff;
    return out.str();
}

std::string signed_optional(std::optional<double> current, std::optional<double> previous,
                            const char* suffix) {
    if (!current || !previous) return "-";
    const double diff = *current - *previous;
    std::ostringstream out;
    out.imbue(std::locale::classic());
    if (diff > 0.0) out << '+';
    out << std::fixed << std::setprecision(2) << diff << suffix;
    return out.str();
}

std::string format_hour(unsigned hour) {
    char buffer[8]{};
    std::snprintf(buffer, sizeof(buffer), "%02u:00", hour % 24);
    return buffer;
}
}

QualityPresentation build_quality_presentation(const QualityAnalysisResult& result) {
    QualityPresentation presentation;
    presentation.has_samples = result.has_samples;
    presentation.history_sufficient = result.history_sufficient;
    const double coverage_hours =
        std::chrono::duration<double, std::ratio<3600>>(result.coverage_span).count();
    presentation.coverage_text = fixed(coverage_hours) + " h across " +
                                 std::to_string(result.current_overall.local_days) +
                                 " local day(s)";
    if (!result.has_samples) {
        presentation.recommendation =
            "Insufficient history; run continuous monitoring for at least 24 hours before "
            "drawing time-of-day conclusions.";
        return presentation;
    }
    if (result.history_sufficient) {
        presentation.recommendation = "Sufficient history for time-of-day summaries";
        if (result.coverage_span < result.period) {
            presentation.recommendation += " (requested period is not fully covered)";
        }
        presentation.recommendation += ".";
    } else {
        presentation.recommendation =
            "Insufficient history; run continuous monitoring for at least 24 hours before "
            "drawing time-of-day conclusions.";
    }

    const auto current_loss = result.current_overall.attempts > 0
                                  ? std::optional<double>{result.current_overall.packet_loss_percent}
                                  : std::nullopt;
    const auto previous_loss = result.previous_overall.attempts > 0
                                   ? std::optional<double>{result.previous_overall.packet_loss_percent}
                                   : std::nullopt;
    const auto current_latency = millis(result.current_overall.average_latency);
    const auto previous_latency = millis(result.previous_overall.average_latency);
    const auto current_jitter = millis(result.current_overall.average_jitter);
    const auto previous_jitter = millis(result.previous_overall.average_jitter);

    presentation.comparison = {
        {"Attempts", std::to_string(result.current_overall.attempts),
         std::to_string(result.previous_overall.attempts),
         signed_u64(result.current_overall.attempts, result.previous_overall.attempts)},
        {"Successes", std::to_string(result.current_overall.successes),
         std::to_string(result.previous_overall.successes),
         signed_u64(result.current_overall.successes, result.previous_overall.successes)},
        {"Packet loss", loss_text(result.current_overall), loss_text(result.previous_overall),
         signed_optional(current_loss, previous_loss, " pp")},
        {"Avg latency", latency_text(result.current_overall.average_latency) + " ms",
         latency_text(result.previous_overall.average_latency) + " ms",
         signed_optional(current_latency, previous_latency, " ms")},
        {"Avg jitter", latency_text(result.current_overall.average_jitter) + " ms",
         latency_text(result.previous_overall.average_jitter) + " ms",
         signed_optional(current_jitter, previous_jitter, " ms")},
        {"Jitter samples", std::to_string(result.current_overall.jitter_samples),
         std::to_string(result.previous_overall.jitter_samples),
         signed_u64(result.current_overall.jitter_samples, result.previous_overall.jitter_samples)},
    };

    for (const auto& entry : result.overall_hourly) {
        auto& cell = presentation.hourly[entry.hour];
        cell.hour = entry.hour;
        cell.status = entry.status;
        cell.status_text = std::string(quality_status_name(entry.status));
        cell.loss = loss_text(entry.metrics);
        cell.latency = latency_text(entry.metrics.average_latency);
        if (entry.status == QualityStatus::Poor || entry.status == QualityStatus::RecurringPoor) {
            presentation.poor_hours.push_back(format_hour(entry.hour) + " (" +
                                              std::string(quality_status_name(entry.status)) + ")");
        }
        if (entry.status == QualityStatus::RecurringPoor) {
            presentation.recurring_poor_hours.push_back(format_hour(entry.hour));
        }
    }
    return presentation;
}
}
