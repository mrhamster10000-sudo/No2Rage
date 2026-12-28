#include "mnm/app/quality_analysis.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <iomanip>
#include <locale>
#include <map>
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

std::string format_fixed(double value, const char* suffix) {
    return format_fixed(value) + suffix;
}

std::string format_utc(std::chrono::system_clock::time_point time) {
    const std::time_t raw = std::chrono::system_clock::to_time_t(time);
    std::tm utc{};
#ifdef _WIN32
    if (gmtime_s(&utc, &raw) != 0) throw std::runtime_error("cannot format UTC timestamp");
#else
    if (!gmtime_r(&raw, &utc)) throw std::runtime_error("cannot format UTC timestamp");
#endif
    char buffer[32]{};
    if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M UTC", &utc) == 0) {
        throw std::runtime_error("cannot format UTC timestamp");
    }
    return buffer;
}

std::string format_hour(unsigned hour) {
    char buffer[8]{};
    std::snprintf(buffer, sizeof(buffer), "%02u:00", hour % 24);
    return buffer;
}

std::string latency_summary(const QualityMetrics& metrics) {
    if (!metrics.min_latency || !metrics.average_latency || !metrics.max_latency) return "- / - / -";
    return format_fixed(std::chrono::duration<double, std::milli>(*metrics.min_latency).count()) + " / " +
           format_fixed(std::chrono::duration<double, std::milli>(*metrics.average_latency).count()) +
           " / " +
           format_fixed(std::chrono::duration<double, std::milli>(*metrics.max_latency).count());
}

std::string jitter_summary(const QualityMetrics& metrics) {
    if (!metrics.average_jitter || !metrics.max_jitter) return "- / -";
    return format_fixed(std::chrono::duration<double, std::milli>(*metrics.average_jitter).count()) + " / " +
           format_fixed(std::chrono::duration<double, std::milli>(*metrics.max_jitter).count());
}

std::string loss_summary(const QualityMetrics& metrics) {
    if (metrics.attempts == 0) return "-";
    return format_fixed(metrics.packet_loss_percent, "%");
}

std::string metrics_summary(const QualityMetrics& metrics) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "attempts " << metrics.attempts << ", successes " << metrics.successes
        << ", latency samples " << metrics.latency_samples << ", packet loss " << loss_summary(metrics)
        << ", latency ms " << latency_summary(metrics) << ", jitter ms " << jitter_summary(metrics) << " ("
        << metrics.jitter_samples << " jitter samples)";
    return out.str();
}

void append_row(std::ostringstream& out, const std::vector<std::string>& cells,
                const std::vector<std::size_t>& widths, const std::vector<bool>& right_align) {
    for (std::size_t i = 0; i < cells.size(); ++i) {
        if (i > 0) out << "  ";
        out << (right_align[i] ? std::right : std::left) << std::setw(static_cast<int>(widths[i]))
            << cells[i];
    }
    out << '\n';
}

void render_table(std::ostringstream& out, const std::vector<std::string>& headers,
                  const std::vector<std::vector<std::string>>& rows,
                  const std::vector<bool>& right_align) {
    std::vector<std::size_t> widths(headers.size(), 0);
    for (std::size_t i = 0; i < headers.size(); ++i) widths[i] = headers[i].size();
    for (const auto& row : rows) {
        for (std::size_t i = 0; i < row.size(); ++i) widths[i] = std::max(widths[i], row[i].size());
    }
    append_row(out, headers, widths, right_align);
    for (const auto& row : rows) append_row(out, row, widths, right_align);
}

std::string signed_u64(std::uint64_t current, std::uint64_t previous) {
    const auto diff = static_cast<std::int64_t>(current) - static_cast<std::int64_t>(previous);
    std::ostringstream out;
    out.imbue(std::locale::classic());
    if (diff > 0) out << '+';
    out << diff;
    return out.str();
}

std::string signed_metric(std::optional<double> current, std::optional<double> previous,
                          const char* suffix) {
    if (!current || !previous) return "-";
    const double diff = *current - *previous;
    std::ostringstream out;
    out.imbue(std::locale::classic());
    if (diff > 0.0) out << '+';
    out << std::fixed << std::setprecision(2) << diff << suffix;
    return out.str();
}

std::optional<double> milliseconds(const std::optional<ProbeLatency>& value) {
    if (!value) return std::nullopt;
    return std::chrono::duration<double, std::milli>(*value).count();
}

void append_hourly_table(std::ostringstream& out, const std::array<HourlyQuality, 24>& hourly) {
    std::vector<std::vector<std::string>> rows;
    rows.reserve(24);
    for (const auto& entry : hourly) {
        rows.push_back({
            format_hour(entry.hour),
            std::to_string(entry.metrics.local_days),
            std::to_string(entry.metrics.attempts),
            std::to_string(entry.metrics.successes),
            std::to_string(entry.metrics.latency_samples),
            loss_summary(entry.metrics),
            latency_summary(entry.metrics),
            jitter_summary(entry.metrics),
            std::to_string(entry.metrics.jitter_samples),
            std::string(quality_status_name(entry.status)),
        });
    }
    render_table(out,
                 {"Hour", "Days", "Attempts", "Successes", "Latency n", "Loss %",
                  "Latency ms min/avg/max", "Jitter ms avg/max", "Jitter n", "Status"},
                 rows, {false, true, true, true, true, true, true, true, true, false});
}

struct MetricsBuilder {
    std::uint64_t attempts = 0;
    std::uint64_t successes = 0;
    std::uint64_t latency_samples = 0;
    std::uint64_t jitter_samples = 0;
    std::chrono::nanoseconds total_latency{0};
    std::chrono::nanoseconds total_jitter{0};
    std::optional<ProbeLatency> min_latency;
    std::optional<ProbeLatency> max_latency;
    std::optional<ProbeLatency> max_jitter;
    std::set<int> days;

    void add_attempt(int day_key) {
        ++attempts;
        days.insert(day_key);
    }
    void add_success() { ++successes; }
    void add_latency(ProbeLatency latency) {
        ++latency_samples;
        total_latency += std::chrono::duration_cast<std::chrono::nanoseconds>(latency);
        if (!min_latency || latency < *min_latency) min_latency = latency;
        if (!max_latency || latency > *max_latency) max_latency = latency;
    }
    void add_jitter(ProbeLatency jitter) {
        ++jitter_samples;
        total_jitter += std::chrono::duration_cast<std::chrono::nanoseconds>(jitter);
        if (!max_jitter || jitter > *max_jitter) max_jitter = jitter;
    }
    [[nodiscard]] QualityMetrics finish() const {
        QualityMetrics metrics;
        metrics.attempts = attempts;
        metrics.successes = successes;
        metrics.latency_samples = latency_samples;
        metrics.jitter_samples = jitter_samples;
        metrics.local_days = static_cast<std::uint64_t>(days.size());
        if (attempts > 0) {
            metrics.packet_loss_percent =
                100.0 * static_cast<double>(attempts - successes) / static_cast<double>(attempts);
        }
        metrics.min_latency = min_latency;
        metrics.max_latency = max_latency;
        if (latency_samples > 0) {
            metrics.average_latency = std::chrono::duration_cast<ProbeLatency>(
                total_latency / static_cast<std::chrono::nanoseconds::rep>(latency_samples));
        }
        metrics.max_jitter = max_jitter;
        if (jitter_samples > 0) {
            metrics.average_jitter = std::chrono::duration_cast<ProbeLatency>(
                total_jitter / static_cast<std::chrono::nanoseconds::rep>(jitter_samples));
        }
        return metrics;
    }
};

struct TargetBuilder {
    MetricsBuilder current;
    MetricsBuilder previous;
    std::array<MetricsBuilder, 24> hourly;
    std::optional<ProbeLatency> current_previous_latency;
    std::optional<ProbeLatency> previous_previous_latency;
};

QualityStatus classify_quality(const QualityMetrics& metrics, const QualityThresholds& thresholds) {
    if (metrics.attempts == 0 || metrics.attempts < thresholds.min_hour_attempts) {
        return QualityStatus::InsufficientData;
    }
    bool poor = thresholds.poor_packet_loss_percent > 0.0 &&
                metrics.packet_loss_percent >= thresholds.poor_packet_loss_percent;
    if (!poor && thresholds.poor_average_latency > ProbeLatency{0} &&
        metrics.latency_samples >= thresholds.min_latency_samples && metrics.average_latency &&
        *metrics.average_latency >= thresholds.poor_average_latency) {
        poor = true;
    }
    if (!poor && thresholds.poor_average_jitter > ProbeLatency{0} &&
        metrics.jitter_samples >= thresholds.min_jitter_samples && metrics.average_jitter &&
        *metrics.average_jitter >= thresholds.poor_average_jitter) {
        poor = true;
    }
    if (!poor) return QualityStatus::Good;
    return metrics.local_days >= 2 ? QualityStatus::RecurringPoor : QualityStatus::Poor;
}

void validate_config(const QualityAnalysisConfig& config) {
    if (config.period <= std::chrono::hours{0}) {
        throw std::invalid_argument("analysis period must be positive");
    }
    if (!std::isfinite(config.thresholds.poor_packet_loss_percent) ||
        config.thresholds.poor_packet_loss_percent < 0.0 ||
        config.thresholds.poor_packet_loss_percent > 100.0) {
        throw std::invalid_argument("poor-quality packet-loss threshold must be between 0 and 100");
    }
    if (config.thresholds.poor_average_latency < ProbeLatency{0}) {
        throw std::invalid_argument("poor-quality latency threshold must be non-negative");
    }
    if (config.thresholds.poor_average_jitter < ProbeLatency{0}) {
        throw std::invalid_argument("poor-quality jitter threshold must be non-negative");
    }
    if (config.thresholds.min_history_span < std::chrono::nanoseconds{0}) {
        throw std::invalid_argument("minimum history span must be non-negative");
    }
}
}

LocalTime windows_local_time(std::chrono::system_clock::time_point utc) {
    const std::time_t raw = std::chrono::system_clock::to_time_t(utc);
    std::tm local{};
#ifdef _WIN32
    if (localtime_s(&local, &raw) != 0) {
        throw std::runtime_error("cannot convert UTC timestamp to Windows local time");
    }
#else
    if (!localtime_r(&raw, &local)) {
        throw std::runtime_error("cannot convert UTC timestamp to local time");
    }
#endif
    return LocalTime{local.tm_year + 1900, static_cast<unsigned>(local.tm_mon + 1),
                     static_cast<unsigned>(local.tm_mday), static_cast<unsigned>(local.tm_hour)};
}

std::string_view quality_status_name(QualityStatus status) noexcept {
    switch (status) {
    case QualityStatus::InsufficientData: return "Insufficient data";
    case QualityStatus::Good: return "Good";
    case QualityStatus::Poor: return "Poor";
    case QualityStatus::RecurringPoor: return "Recurring poor";
    }
    return "Unknown";
}

struct QualityAnalysisAccumulator::Impl {
    QualityAnalysisConfig config;
    LocalTimeMapper mapper;
    QualityAnalysisResult result;
    MetricsBuilder current_overall;
    MetricsBuilder previous_overall;
    std::array<MetricsBuilder, 24> hourly_overall;
    std::map<std::string, TargetBuilder> target_builders;
    std::optional<std::chrono::system_clock::time_point> first_counted;
    std::optional<std::chrono::system_clock::time_point> last_counted;
    bool finished = false;

    Impl(std::chrono::system_clock::time_point anchor_utc, QualityAnalysisConfig config,
         LocalTimeMapper local_time)
        : config(std::move(config)), mapper(local_time ? std::move(local_time)
                                                       : LocalTimeMapper{windows_local_time}) {
        validate_config(this->config);
        result.period = this->config.period;
        result.thresholds = this->config.thresholds;
        result.anchor_utc = anchor_utc;
        result.current_end_utc = anchor_utc;
        result.current_start_utc = anchor_utc - this->config.period;
        result.previous_end_utc = result.current_start_utc;
        result.previous_start_utc = result.previous_end_utc - this->config.period;
    }

    void local_components(std::chrono::system_clock::time_point utc, unsigned& hour,
                          int& day_key) const {
        const LocalTime local = mapper(utc);
        if (local.hour > 23 || local.month < 1 || local.month > 12 || local.day < 1 || local.day > 31) {
            throw std::invalid_argument("local time mapper returned an invalid civil time");
        }
        hour = local.hour;
        day_key = local.year * 10000 + static_cast<int>(local.month) * 100 + static_cast<int>(local.day);
    }

    static void add_jitter_difference(MetricsBuilder& metrics, ProbeLatency latency,
                                      ProbeLatency previous) {
        const auto difference = latency >= previous ? latency - previous : previous - latency;
        metrics.add_jitter(difference);
    }

    void add(const AnalysisSample& sample) {
        if (finished) throw std::logic_error("quality analysis accumulator is already finished");
        const auto ts = sample.completed_utc;
        if (ts < result.previous_start_utc || ts > result.current_end_utc) return;
        result.has_samples = true;

        if (ts >= result.current_start_utc) {
            if (sample.status == ProbeStatus::Cancelled) return;
            unsigned hour = 0;
            int day_key = 0;
            local_components(ts, hour, day_key);
            auto& target = target_builders[sample.target_id];

            current_overall.add_attempt(day_key);
            hourly_overall[hour].add_attempt(day_key);
            target.current.add_attempt(day_key);
            target.hourly[hour].add_attempt(day_key);
            if (!first_counted || ts < *first_counted) first_counted = ts;
            if (!last_counted || ts > *last_counted) last_counted = ts;

            if (sample.status != ProbeStatus::Success) return;
            current_overall.add_success();
            hourly_overall[hour].add_success();
            target.current.add_success();
            target.hourly[hour].add_success();
            if (!sample.latency) return;
            const auto latency = std::chrono::duration_cast<ProbeLatency>(*sample.latency);
            if (target.current_previous_latency) {
                add_jitter_difference(current_overall, latency, *target.current_previous_latency);
                add_jitter_difference(hourly_overall[hour], latency, *target.current_previous_latency);
                add_jitter_difference(target.current, latency, *target.current_previous_latency);
                add_jitter_difference(target.hourly[hour], latency, *target.current_previous_latency);
            }
            current_overall.add_latency(latency);
            hourly_overall[hour].add_latency(latency);
            target.current.add_latency(latency);
            target.hourly[hour].add_latency(latency);
            target.current_previous_latency = latency;
            return;
        }

        if (ts < result.previous_end_utc) {
            if (sample.status == ProbeStatus::Cancelled) return;
            unsigned hour = 0;
            int day_key = 0;
            local_components(ts, hour, day_key);
            (void)hour;
            auto& target = target_builders[sample.target_id];
            previous_overall.add_attempt(day_key);
            target.previous.add_attempt(day_key);
            if (sample.status != ProbeStatus::Success) return;
            previous_overall.add_success();
            target.previous.add_success();
            if (!sample.latency) return;
            const auto latency = std::chrono::duration_cast<ProbeLatency>(*sample.latency);
            if (target.previous_previous_latency) {
                add_jitter_difference(previous_overall, latency, *target.previous_previous_latency);
                add_jitter_difference(target.previous, latency, *target.previous_previous_latency);
            }
            previous_overall.add_latency(latency);
            target.previous.add_latency(latency);
            target.previous_previous_latency = latency;
        }
    }

    QualityAnalysisResult finish() {
        if (finished) throw std::logic_error("quality analysis accumulator is already finished");
        finished = true;
        result.current_overall = current_overall.finish();
        result.previous_overall = previous_overall.finish();
        for (unsigned hour = 0; hour < result.overall_hourly.size(); ++hour) {
            auto& entry = result.overall_hourly[hour];
            entry.hour = hour;
            entry.metrics = hourly_overall[hour].finish();
            entry.status = classify_quality(entry.metrics, config.thresholds);
        }
        for (const auto& [target_id, builder] : target_builders) {
            TargetQualityAnalysis target;
            target.target_id = target_id;
            target.current = builder.current.finish();
            target.previous = builder.previous.finish();
            for (unsigned hour = 0; hour < target.hourly.size(); ++hour) {
                auto& entry = target.hourly[hour];
                entry.hour = hour;
                entry.metrics = builder.hourly[hour].finish();
                entry.status = classify_quality(entry.metrics, config.thresholds);
            }
            result.targets.push_back(std::move(target));
        }
        result.has_current_data = result.current_overall.attempts > 0;
        result.has_previous_data = result.previous_overall.attempts > 0;
        if (first_counted && last_counted) {
            result.coverage_span =
                std::chrono::duration_cast<std::chrono::nanoseconds>(*last_counted - *first_counted);
        }
        result.history_sufficient =
            result.has_current_data &&
            result.coverage_span >= config.thresholds.min_history_span &&
            result.current_overall.attempts >= config.thresholds.min_period_attempts;
        return result;
    }
};

QualityAnalysisAccumulator::QualityAnalysisAccumulator(
    std::chrono::system_clock::time_point anchor_utc, QualityAnalysisConfig config,
    LocalTimeMapper local_time)
    : impl_(std::make_unique<Impl>(anchor_utc, std::move(config), std::move(local_time))) {}
QualityAnalysisAccumulator::~QualityAnalysisAccumulator() = default;
void QualityAnalysisAccumulator::add(const AnalysisSample& sample) { impl_->add(sample); }
QualityAnalysisResult QualityAnalysisAccumulator::finish() { return impl_->finish(); }

QualityAnalysisResult analyze_quality(std::span<const AnalysisSample> samples,
                                      const QualityAnalysisConfig& config,
                                      const LocalTimeMapper& local_time) {
    validate_config(config);
    QualityAnalysisResult empty;
    empty.period = config.period;
    empty.thresholds = config.thresholds;
    if (samples.empty()) return empty;

    std::vector<const AnalysisSample*> ordered;
    ordered.reserve(samples.size());
    for (const auto& sample : samples) ordered.push_back(&sample);
    std::stable_sort(ordered.begin(), ordered.end(), [](const AnalysisSample* lhs, const AnalysisSample* rhs) {
        return lhs->completed_utc < rhs->completed_utc;
    });

    QualityAnalysisAccumulator accumulator(ordered.back()->completed_utc, config, local_time);
    for (const AnalysisSample* sample : ordered) accumulator.add(*sample);
    return accumulator.finish();
}

std::string format_quality_analysis(const QualityAnalysisResult& result,
                                    std::string_view database_path) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "Internet quality time analysis\n";
    if (!database_path.empty()) out << "Database: " << database_path << "\n";
    out << "Timezone: Windows local timezone (hours grouped by local hour of day)\n";
    if (!result.has_samples) {
        out << "No stored monitoring history with UTC timestamps was found.\n"
            << "Recommendation: Insufficient history; run continuous monitoring for at least 24 hours "
               "before drawing time-of-day conclusions.\n";
        return out.str();
    }

    const double coverage_hours =
        std::chrono::duration<double, std::ratio<3600>>(result.coverage_span).count();
    out << "Analysis period: last " << result.period.count() << " hours ("
        << format_utc(result.current_start_utc) << " to " << format_utc(result.current_end_utc)
        << ")\n";
    out << "Previous period: " << format_utc(result.previous_start_utc) << " to "
        << format_utc(result.previous_end_utc) << "\n";
    out << "History span (current period): " << format_fixed(coverage_hours) << " hours across "
        << result.current_overall.local_days << " local day(s)\n";
    out << "Samples: current " << result.current_overall.attempts << " attempt(s), previous "
        << result.previous_overall.attempts << " attempt(s)\n";
    out << "Poor-quality criteria: at least " << result.thresholds.min_hour_attempts
        << " attempts in a local hour; packet loss >= "
        << format_fixed(result.thresholds.poor_packet_loss_percent) << "%, average latency >= "
        << format_fixed(
               std::chrono::duration<double, std::milli>(result.thresholds.poor_average_latency).count())
        << " ms (" << result.thresholds.min_latency_samples << "+ samples), or average jitter >= "
        << format_fixed(
               std::chrono::duration<double, std::milli>(result.thresholds.poor_average_jitter).count())
        << " ms (" << result.thresholds.min_jitter_samples
        << "+ samples). Recurring requires at least 2 local days; a zero threshold disables that rule.\n";
    if (result.history_sufficient) {
        out << "Recommendation: Sufficient history for time-of-day summaries";
        if (result.coverage_span < result.period) out << " (requested period is not fully covered)";
        out << ".\n";
    } else {
        out << "Recommendation: Insufficient history; run continuous monitoring for at least 24 hours "
               "before drawing time-of-day conclusions.\n";
    }

    out << "\nOverall quality (current period)\n  " << metrics_summary(result.current_overall) << "\n";
    if (!result.targets.empty()) {
        out << "\nPer-target quality (current vs previous)\n";
        for (const auto& target : result.targets) {
            out << "Target: " << target.target_id << "\n  Current: " << metrics_summary(target.current)
                << "\n  Previous: " << metrics_summary(target.previous) << "\n";
        }
    }

    auto format_millis_cell = [](const std::optional<double>& value) {
        return value ? format_fixed(*value) : std::string{"-"};
    };
    const auto current_loss = result.current_overall.attempts > 0
                                  ? std::optional<double>{result.current_overall.packet_loss_percent}
                                  : std::optional<double>{};
    const auto previous_loss = result.previous_overall.attempts > 0
                                   ? std::optional<double>{result.previous_overall.packet_loss_percent}
                                   : std::optional<double>{};
    const auto current_latency = milliseconds(result.current_overall.average_latency);
    const auto previous_latency = milliseconds(result.previous_overall.average_latency);
    const auto current_jitter = milliseconds(result.current_overall.average_jitter);
    const auto previous_jitter = milliseconds(result.previous_overall.average_jitter);
    const std::vector<std::vector<std::string>> comparison_rows{
        {"Attempts", std::to_string(result.current_overall.attempts),
         std::to_string(result.previous_overall.attempts),
         signed_u64(result.current_overall.attempts, result.previous_overall.attempts)},
        {"Successes", std::to_string(result.current_overall.successes),
         std::to_string(result.previous_overall.successes),
         signed_u64(result.current_overall.successes, result.previous_overall.successes)},
        {"Packet loss %", loss_summary(result.current_overall), loss_summary(result.previous_overall),
         signed_metric(current_loss, previous_loss, " pp")},
        {"Avg latency (ms)", format_millis_cell(current_latency),
         format_millis_cell(previous_latency), signed_metric(current_latency, previous_latency, " ms")},
        {"Avg jitter (ms)", format_millis_cell(current_jitter), format_millis_cell(previous_jitter),
         signed_metric(current_jitter, previous_jitter, " ms")},
        {"Jitter samples", std::to_string(result.current_overall.jitter_samples),
         std::to_string(result.previous_overall.jitter_samples),
         signed_u64(result.current_overall.jitter_samples, result.previous_overall.jitter_samples)},
    };
    out << "\nPeriod comparison (current vs previous)\n";
    render_table(out, {"Metric", "Current", "Previous", "Change"}, comparison_rows,
                 {false, true, true, true});

    std::vector<std::string> poor_hours;
    for (const auto& entry : result.overall_hourly) {
        if (entry.status == QualityStatus::Poor || entry.status == QualityStatus::RecurringPoor) {
            poor_hours.push_back(format_hour(entry.hour) + " (" +
                                 std::string(quality_status_name(entry.status)) + ")");
        }
    }
    out << "Poor-quality local hours: ";
    if (poor_hours.empty()) {
        out << "(none)\n";
    } else {
        for (std::size_t i = 0; i < poor_hours.size(); ++i) {
            if (i > 0) out << ", ";
            out << poor_hours[i];
        }
        out << "\n";
    }

    out << "\nHourly quality - overall (local hour of day)\n";
    append_hourly_table(out, result.overall_hourly);
    for (const auto& target : result.targets) {
        out << "\nHourly quality - target " << target.target_id << " (local hour of day)\n";
        append_hourly_table(out, target.hourly);
    }
    return out.str();
}
}
