#pragma once

#include "mnm/app/quality_analysis.hpp"
#include "mnm/infrastructure/history_reader.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace mnm {
enum class HistoryRangePreset { Last24Hours, Last7Days, Last30Days, All };
enum class QualityPeriodPreset { Last24Hours, Last7Days, Last30Days };

inline constexpr std::size_t history_session_page_size = 8;
inline constexpr std::size_t history_sample_page_size = max_history_page_size;
inline constexpr std::size_t history_chart_buckets = 60;
inline constexpr std::size_t history_max_chart_targets = 8;

[[nodiscard]] std::chrono::hours history_range_hours(HistoryRangePreset preset) noexcept;
[[nodiscard]] std::chrono::hours quality_period_hours(QualityPeriodPreset preset) noexcept;

struct HistoryLatencySeries {
    std::string target_id;
    std::vector<std::optional<double>> average_latency_ms;  // one value per bucket
};

struct HistoryChartData {
    std::vector<std::chrono::system_clock::time_point> bucket_start_utc;
    std::vector<double> packet_loss_percent;
    std::vector<std::uint64_t> attempts;
    std::vector<HistoryLatencySeries> latency_series;
    bool targets_truncated = false;
};

// One completed History view request. Only the latest requested generation is
// published; cancelled or superseded work never reaches the UI.
struct HistoryViewData {
    std::uint64_t generation = 0;
    HistoryRangePreset range = HistoryRangePreset::Last7Days;
    std::size_t session_offset = 0;
    std::optional<std::chrono::system_clock::time_point> from_utc;
    std::optional<std::chrono::system_clock::time_point> to_utc;
    std::vector<StoredHistorySession> sessions;
    bool sessions_has_more = false;
    HistoryChartData chart;
    std::string target_id;
    std::uint64_t samples_scanned = 0;
    bool cancelled = false;
    std::string error;
};

struct QualityViewData {
    std::uint64_t generation = 0;
    QualityPeriodPreset period = QualityPeriodPreset::Last7Days;
    QualityAnalysisResult result;
    std::uint64_t samples_scanned = 0;
    bool cancelled = false;
    std::string error;
};

// Single-worker read-only query/analysis controller for the GUI History and
// Internet Quality views. Every database read and analysis runs on the worker
// thread; samples are streamed in bounded pages (<= 500) into fixed-size chart
// buckets or the incremental quality accumulator, never retained wholesale.
// Requests are latest-wins: a new request marks the active query stale via its
// cancellation predicate, replaces any queued request, and only the newest
// generation is published. Results are retrieved with try_take/wait_take.
class HistoryQualityController final {
public:
    explicit HistoryQualityController(std::unique_ptr<HistorySource> source,
                                      LocalTimeMapper local_time = {},
                                      std::function<void()> notify = {});
    explicit HistoryQualityController(std::filesystem::path file,
                                      LocalTimeMapper local_time = {},
                                      std::function<void()> notify = {},
                                      std::chrono::milliseconds busy_timeout = std::chrono::milliseconds{5000});
    ~HistoryQualityController();
    HistoryQualityController(const HistoryQualityController&) = delete;
    HistoryQualityController& operator=(const HistoryQualityController&) = delete;

    // Replaces any queued request and cancels superseded work. Returns the new
    // generation. Throws std::logic_error after stop().
    // owner_session_id identifies the caller's live session; only that row is
    // reported as Active. Zero (unknown) leaves every unfinished row Unfinished.
    // target_id optionally restricts the chart and its attempt/loss counters to
    // one stable target. Empty preserves the existing all-target request.
    std::uint64_t request_history(HistoryRangePreset range, std::size_t session_offset = 0,
                                  std::int64_t owner_session_id = 0,
                                  std::string target_id = {});
    std::uint64_t request_quality(QualityPeriodPreset period);
    // Cancels active/queued work without starting a replacement.
    void cancel_all();

    [[nodiscard]] std::optional<HistoryViewData> try_take_history();
    [[nodiscard]] std::optional<QualityViewData> try_take_quality();
    bool wait_take_history(HistoryViewData& out, std::chrono::milliseconds timeout);
    bool wait_take_quality(QualityViewData& out, std::chrono::milliseconds timeout);

    [[nodiscard]] std::uint64_t latest_generation() const;
    [[nodiscard]] std::uint64_t stale_results_dropped() const;
    [[nodiscard]] std::size_t pending_count() const;
    void stop() noexcept;

private:
    enum class JobKind { History, Quality };
    struct Job {
        JobKind kind = JobKind::History;
        std::uint64_t generation = 0;
        HistoryRangePreset history_range = HistoryRangePreset::Last7Days;
        std::size_t session_offset = 0;
        std::int64_t owner_session_id = 0;
        std::string target_id;
        QualityPeriodPreset quality_period = QualityPeriodPreset::Last7Days;
    };

    void worker_main();
    void ensure_source();
    [[nodiscard]] bool job_cancelled(std::uint64_t generation) const noexcept;
    HistoryViewData run_history(const Job& job);
    QualityViewData run_quality(const Job& job);

    std::unique_ptr<HistorySource> source_;
    std::filesystem::path file_;
    std::chrono::milliseconds busy_timeout_{5000};
    bool use_path_ = false;
    LocalTimeMapper local_time_;
    std::function<void()> notify_;

    mutable std::mutex mutex_;
    std::condition_variable job_cv_;
    std::condition_variable result_cv_;
    std::optional<Job> pending_;
    bool active_ = false;
    bool stopped_ = false;
    std::atomic<bool> stopping_{false};
    std::uint64_t latest_generation_ = 0;
    std::uint64_t stale_results_dropped_ = 0;
    std::optional<HistoryViewData> history_result_;
    std::optional<QualityViewData> quality_result_;
    std::thread worker_;
};
}
