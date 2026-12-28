#pragma once

#include "mnm/core/probe.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mnm {
struct LocalTime {
    int year = 1970;
    unsigned month = 1;
    unsigned day = 1;
    unsigned hour = 0;
};

// Maps a stored UTC timestamp to the local civil time used for hour-of-day
// grouping. The default Windows implementation uses the local timezone.
using LocalTimeMapper = std::function<LocalTime(std::chrono::system_clock::time_point)>;
[[nodiscard]] LocalTime windows_local_time(std::chrono::system_clock::time_point utc);

struct AnalysisSample {
    std::string target_id;
    std::chrono::system_clock::time_point completed_utc{};
    ProbeStatus status = ProbeStatus::Success;
    std::optional<std::chrono::nanoseconds> latency;
};

enum class QualityStatus { InsufficientData, Good, Poor, RecurringPoor };
[[nodiscard]] std::string_view quality_status_name(QualityStatus status) noexcept;

struct QualityMetrics {
    std::uint64_t attempts = 0;  // Success + Timeout + Error; cancelled excluded.
    std::uint64_t successes = 0;
    std::uint64_t latency_samples = 0;
    std::uint64_t jitter_samples = 0;
    std::uint64_t local_days = 0;
    double packet_loss_percent = 0.0;
    std::optional<ProbeLatency> min_latency;
    std::optional<ProbeLatency> average_latency;
    std::optional<ProbeLatency> max_latency;
    std::optional<ProbeLatency> average_jitter;
    std::optional<ProbeLatency> max_jitter;
};

struct HourlyQuality {
    unsigned hour = 0;
    QualityMetrics metrics;
    QualityStatus status = QualityStatus::InsufficientData;
};

struct QualityThresholds {
    std::uint64_t min_hour_attempts = 4;
    std::uint64_t min_period_attempts = 24;
    std::chrono::nanoseconds min_history_span{std::chrono::hours{24}};
    double poor_packet_loss_percent = 10.0;
    ProbeLatency poor_average_latency{std::chrono::milliseconds{200}};
    std::uint64_t min_latency_samples = 2;
    ProbeLatency poor_average_jitter{std::chrono::milliseconds{50}};
    std::uint64_t min_jitter_samples = 2;
};

struct QualityAnalysisConfig {
    std::chrono::hours period{168};
    QualityThresholds thresholds;
};

struct TargetQualityAnalysis {
    std::string target_id;
    QualityMetrics current;
    QualityMetrics previous;
    std::array<HourlyQuality, 24> hourly{};
};

struct QualityAnalysisResult {
    std::chrono::system_clock::time_point anchor_utc{};
    std::chrono::system_clock::time_point current_start_utc{};
    std::chrono::system_clock::time_point current_end_utc{};
    std::chrono::system_clock::time_point previous_start_utc{};
    std::chrono::system_clock::time_point previous_end_utc{};
    std::chrono::hours period{168};
    QualityThresholds thresholds;
    QualityMetrics current_overall;
    QualityMetrics previous_overall;
    std::array<HourlyQuality, 24> overall_hourly{};
    std::vector<TargetQualityAnalysis> targets;
    std::chrono::nanoseconds coverage_span{0};
    bool has_samples = false;
    bool has_current_data = false;
    bool has_previous_data = false;
    bool history_sufficient = false;
};

// Incremental form of analyze_quality for bounded/paginated readers. Samples
// for the current and previous windows are fed in chronological order (the
// order produced by HistoryReader) without retaining them in memory. The
// anchor is the latest stored sample timestamp; results match analyze_quality
// over the same window. Throws std::invalid_argument for invalid config or
// mapper output, and std::logic_error if add() is called after finish().
class QualityAnalysisAccumulator final {
public:
    explicit QualityAnalysisAccumulator(std::chrono::system_clock::time_point anchor_utc,
                                        QualityAnalysisConfig config = {},
                                        LocalTimeMapper local_time = {});
    ~QualityAnalysisAccumulator();
    QualityAnalysisAccumulator(const QualityAnalysisAccumulator&) = delete;
    QualityAnalysisAccumulator& operator=(const QualityAnalysisAccumulator&) = delete;

    // Feeds one sample in chronological order. Samples outside the previous
    // and current windows are ignored.
    void add(const AnalysisSample& sample);
    [[nodiscard]] QualityAnalysisResult finish();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Analyzes stored samples without modifying them. The current window is the
// configured number of hours ending at the latest stored sample timestamp; the
// previous window is the immediately preceding equal-length period. Jitter is
// abs(latency[i] - latency[i-1]) between consecutive successful stored latency
// samples of the same target inside each window. Hourly jitter is attributed to
// the local hour of the later sample in each consecutive pair, even when the
// previous successful sample falls in an earlier hour or day. A local hour is
// recurring-poor when it is poor on at least two local days. Zero thresholds
// disable that poor-quality rule. Throws std::invalid_argument for invalid
// configuration.
[[nodiscard]] QualityAnalysisResult analyze_quality(std::span<const AnalysisSample> samples,
                                                    const QualityAnalysisConfig& config = {},
                                                    const LocalTimeMapper& local_time = {});

// Formats the analysis as plain console text. database_path is optional.
[[nodiscard]] std::string format_quality_analysis(const QualityAnalysisResult& result,
                                                  std::string_view database_path = {});
}
