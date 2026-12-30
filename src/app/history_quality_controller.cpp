#include "mnm/app/history_quality_controller.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <stdexcept>
#include <utility>

namespace mnm {
namespace {
std::string exception_text() {
    try {
        throw;
    } catch (const std::exception& error) {
        return error.what();
    } catch (...) {
        return "unknown history error";
    }
}

std::size_t bucket_index(std::chrono::system_clock::time_point ts,
                         std::chrono::system_clock::time_point from,
                         std::int64_t span_ns, std::size_t buckets) noexcept {
    if (span_ns <= 0) return 0;
    const auto offset = std::chrono::duration_cast<std::chrono::nanoseconds>(ts - from).count();
    if (offset <= 0) return 0;
    if (offset >= span_ns) return buckets - 1;
    const auto wide = static_cast<long double>(offset) * static_cast<long double>(buckets) /
                      static_cast<long double>(span_ns);
    const auto index = static_cast<std::size_t>(wide);
    return std::min(index, buckets - 1);
}
}

std::chrono::hours history_range_hours(HistoryRangePreset preset) noexcept {
    switch (preset) {
    case HistoryRangePreset::Last24Hours: return std::chrono::hours{24};
    case HistoryRangePreset::Last7Days: return std::chrono::hours{168};
    case HistoryRangePreset::Last30Days: return std::chrono::hours{720};
    case HistoryRangePreset::All: return std::chrono::hours{0};
    }
    return std::chrono::hours{168};
}

std::chrono::hours quality_period_hours(QualityPeriodPreset preset) noexcept {
    switch (preset) {
    case QualityPeriodPreset::Last24Hours: return std::chrono::hours{24};
    case QualityPeriodPreset::Last7Days: return std::chrono::hours{168};
    case QualityPeriodPreset::Last30Days: return std::chrono::hours{720};
    }
    return std::chrono::hours{168};
}

HistoryQualityController::HistoryQualityController(std::unique_ptr<HistorySource> source,
                                                   LocalTimeMapper local_time,
                                                   std::function<void()> notify)
    : source_(std::move(source)),
      local_time_(std::move(local_time)),
      notify_(std::move(notify)) {
    if (!source_) throw std::invalid_argument("history source cannot be null");
    worker_ = std::thread(&HistoryQualityController::worker_main, this);
}

HistoryQualityController::HistoryQualityController(std::filesystem::path file,
                                                   LocalTimeMapper local_time,
                                                   std::function<void()> notify,
                                                   std::chrono::milliseconds busy_timeout)
    : file_(std::move(file)),
      busy_timeout_(busy_timeout),
      use_path_(true),
      local_time_(std::move(local_time)),
      notify_(std::move(notify)) {
    worker_ = std::thread(&HistoryQualityController::worker_main, this);
}

HistoryQualityController::~HistoryQualityController() { stop(); }

std::uint64_t HistoryQualityController::request_history(HistoryRangePreset range,
                                                        std::size_t session_offset,
                                                        std::int64_t owner_session_id,
                                                        std::string target_id) {
    std::lock_guard lock(mutex_);
    if (stopped_) throw std::logic_error("history controller is stopped");
    const std::uint64_t generation = ++latest_generation_;
    Job job;
    job.kind = JobKind::History;
    job.generation = generation;
    job.history_range = range;
    job.session_offset = session_offset;
    job.owner_session_id = owner_session_id;
    job.target_id = std::move(target_id);
    pending_ = job;
    job_cv_.notify_all();
    return generation;
}

std::uint64_t HistoryQualityController::request_quality(QualityPeriodPreset period) {
    std::lock_guard lock(mutex_);
    if (stopped_) throw std::logic_error("history controller is stopped");
    const std::uint64_t generation = ++latest_generation_;
    Job job;
    job.kind = JobKind::Quality;
    job.generation = generation;
    job.quality_period = period;
    pending_ = job;
    job_cv_.notify_all();
    return generation;
}

void HistoryQualityController::cancel_all() {
    std::lock_guard lock(mutex_);
    ++latest_generation_;
    pending_.reset();
}

std::optional<HistoryViewData> HistoryQualityController::try_take_history() {
    std::lock_guard lock(mutex_);
    if (!history_result_) return std::nullopt;
    HistoryViewData out = std::move(*history_result_);
    history_result_.reset();
    return out;
}

std::optional<QualityViewData> HistoryQualityController::try_take_quality() {
    std::lock_guard lock(mutex_);
    if (!quality_result_) return std::nullopt;
    QualityViewData out = std::move(*quality_result_);
    quality_result_.reset();
    return out;
}

bool HistoryQualityController::wait_take_history(HistoryViewData& out,
                                                 std::chrono::milliseconds timeout) {
    if (timeout < std::chrono::milliseconds::zero()) timeout = std::chrono::milliseconds::zero();
    std::unique_lock lock(mutex_);
    if (!result_cv_.wait_for(lock, timeout, [&] { return history_result_.has_value() || stopped_; })) {
        return false;
    }
    if (!history_result_) return false;
    out = std::move(*history_result_);
    history_result_.reset();
    return true;
}

bool HistoryQualityController::wait_take_quality(QualityViewData& out,
                                                 std::chrono::milliseconds timeout) {
    if (timeout < std::chrono::milliseconds::zero()) timeout = std::chrono::milliseconds::zero();
    std::unique_lock lock(mutex_);
    if (!result_cv_.wait_for(lock, timeout, [&] { return quality_result_.has_value() || stopped_; })) {
        return false;
    }
    if (!quality_result_) return false;
    out = std::move(*quality_result_);
    quality_result_.reset();
    return true;
}

std::uint64_t HistoryQualityController::latest_generation() const {
    std::lock_guard lock(mutex_);
    return latest_generation_;
}

std::uint64_t HistoryQualityController::stale_results_dropped() const {
    std::lock_guard lock(mutex_);
    return stale_results_dropped_;
}

std::size_t HistoryQualityController::pending_count() const {
    std::lock_guard lock(mutex_);
    return (active_ ? 1U : 0U) + (pending_ ? 1U : 0U);
}

void HistoryQualityController::stop() noexcept {
    {
        std::lock_guard lock(mutex_);
        if (stopped_) return;
        stopped_ = true;
        stopping_.store(true, std::memory_order_release);
        pending_.reset();
    }
    job_cv_.notify_all();
    result_cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void HistoryQualityController::ensure_source() {
    if (!source_ && use_path_) source_ = std::make_unique<HistoryReader>(file_, busy_timeout_);
    if (!source_) throw std::runtime_error("history database is not open");
}

bool HistoryQualityController::job_cancelled(std::uint64_t generation) const noexcept {
    if (stopping_.load(std::memory_order_acquire)) return true;
    std::lock_guard lock(mutex_);
    return generation != latest_generation_ || stopped_;
}

void HistoryQualityController::worker_main() {
    for (;;) {
        Job job;
        {
            std::unique_lock lock(mutex_);
            job_cv_.wait(lock, [&] { return stopped_ || pending_.has_value(); });
            if (stopped_) break;
            job = std::move(*pending_);
            pending_.reset();
            active_ = true;
        }

        HistoryViewData history;
        QualityViewData quality;
        bool history_job = job.kind == JobKind::History;
        if (history_job) {
            history = run_history(job);
        } else {
            quality = run_quality(job);
        }

        bool publish = false;
        {
            std::lock_guard lock(mutex_);
            active_ = false;
            const bool cancelled = history_job ? history.cancelled : quality.cancelled;
            if (!stopping_.load(std::memory_order_acquire) && !stopped_ &&
                job.generation == latest_generation_ && !cancelled) {
                if (history_job) {
                    history_result_ = std::move(history);
                } else {
                    quality_result_ = std::move(quality);
                }
                publish = true;
            } else {
                ++stale_results_dropped_;
            }
        }
        if (publish) result_cv_.notify_all();

        if (publish && notify_) {
            try {
                notify_();
            } catch (...) {
            }
        }
    }
}

HistoryViewData HistoryQualityController::run_history(const Job& job) {
    HistoryViewData data;
    data.generation = job.generation;
    data.range = job.history_range;
    data.session_offset = job.session_offset;
    data.target_id = job.target_id;
    try {
        ensure_source();
        const auto cancelled = [this, &job] { return job_cancelled(job.generation); };
        const HistoryTimeBounds bounds = source_->load_time_bounds(cancelled);
        if (cancelled()) {
            data.cancelled = true;
            return data;
        }
        if (bounds.latest_utc) {
            data.to_utc = bounds.latest_utc;
            if (job.history_range == HistoryRangePreset::All) {
                data.from_utc = bounds.earliest_utc.value_or(*bounds.latest_utc);
            } else {
                data.from_utc = *bounds.latest_utc - history_range_hours(job.history_range);
            }
        }

        HistorySessionQuery session_query;
        session_query.from_utc = data.from_utc;
        session_query.to_utc = data.to_utc;
        session_query.offset = job.session_offset;
        session_query.limit = history_session_page_size;
        session_query.owner_session_id = job.owner_session_id;
        HistorySessionPage sessions = source_->load_sessions(session_query, cancelled);
        if (sessions.cancelled || cancelled()) {
            data.cancelled = true;
            return data;
        }
        data.sessions = std::move(sessions.sessions);
        data.sessions_has_more = sessions.has_more;

        if (!data.from_utc || !data.to_utc) return data;
        const auto from = *data.from_utc;
        const auto to = *data.to_utc;
        if (from > to) return data;

        const auto span_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count();
        const std::size_t buckets =
            span_ns > 0 ? history_chart_buckets : static_cast<std::size_t>(1);
        HistoryChartData chart;
        chart.bucket_start_utc.resize(buckets);
        chart.packet_loss_percent.assign(buckets, 0.0);
        chart.attempts.assign(buckets, 0);
        for (std::size_t i = 0; i < buckets; ++i) {
            chart.bucket_start_utc[i] =
                from + std::chrono::duration_cast<std::chrono::system_clock::duration>(
                           std::chrono::nanoseconds(static_cast<std::int64_t>(
                               static_cast<long double>(span_ns) *
                               static_cast<long double>(i) /
                               static_cast<long double>(buckets))));
        }

        struct PendingSeries {
            std::string target_id;
            std::vector<double> latency_sums;
            std::vector<std::uint64_t> latency_counts;
        };
        std::vector<PendingSeries> pending_series;
        std::map<std::string, std::size_t> target_index;
        std::vector<std::uint64_t> losses(buckets, 0);

        HistoryQuery query;
        query.from_utc = from;
        query.to_utc = to;
        query.limit = history_sample_page_size;
        std::size_t offset = 0;
        for (;;) {
            if (cancelled()) {
                data.cancelled = true;
                return data;
            }
            query.offset = offset;
            const HistoryPage page = source_->load_page(query, cancelled);
            if (page.cancelled || cancelled()) {
                data.cancelled = true;
                return data;
            }
            for (const auto& sample : page.samples) {
                if (!job.target_id.empty() && sample.target_id != job.target_id) continue;
                ++data.samples_scanned;
                if (sample.completed_utc < from || sample.completed_utc > to) continue;
                if (sample.status == ProbeStatus::Cancelled) continue;
                const std::size_t bucket = bucket_index(sample.completed_utc, from, span_ns, buckets);
                ++chart.attempts[bucket];
                if (sample.status != ProbeStatus::Success) ++losses[bucket];

                auto found = target_index.find(sample.target_id);
                if (found == target_index.end()) {
                    if (pending_series.size() < history_max_chart_targets) {
                        PendingSeries series;
                        series.target_id = sample.target_id;
                        series.latency_sums.assign(buckets, 0.0);
                        series.latency_counts.assign(buckets, 0);
                        pending_series.push_back(std::move(series));
                        found = target_index.emplace(sample.target_id, pending_series.size() - 1).first;
                    } else {
                        chart.targets_truncated = true;
                    }
                }
                if (sample.status == ProbeStatus::Success && sample.latency &&
                    found != target_index.end()) {
                    auto& series = pending_series[found->second];
                    const double ms =
                        std::chrono::duration<double, std::milli>(*sample.latency).count();
                    series.latency_sums[bucket] += ms;
                    ++series.latency_counts[bucket];
                }
            }
            if (!page.has_more) break;
            offset += history_sample_page_size;
        }

        for (std::size_t i = 0; i < buckets; ++i) {
            chart.packet_loss_percent[i] =
                chart.attempts[i] > 0
                    ? 100.0 * static_cast<double>(losses[i]) / static_cast<double>(chart.attempts[i])
                    : 0.0;
        }
        chart.latency_series.reserve(pending_series.size());
        for (auto& pending : pending_series) {
            HistoryLatencySeries series;
            series.target_id = std::move(pending.target_id);
            series.average_latency_ms.assign(buckets, std::nullopt);
            for (std::size_t i = 0; i < buckets; ++i) {
                if (pending.latency_counts[i] > 0) {
                    series.average_latency_ms[i] =
                        pending.latency_sums[i] / static_cast<double>(pending.latency_counts[i]);
                }
            }
            chart.latency_series.push_back(std::move(series));
        }
        data.chart = std::move(chart);
    } catch (...) {
        data.error = exception_text();
    }
    return data;
}

QualityViewData HistoryQualityController::run_quality(const Job& job) {
    QualityViewData data;
    data.generation = job.generation;
    data.period = job.quality_period;
    QualityAnalysisConfig config;
    config.period = quality_period_hours(job.quality_period);
    data.result.period = config.period;
    data.result.thresholds = config.thresholds;
    try {
        ensure_source();
        const auto cancelled = [this, &job] { return job_cancelled(job.generation); };
        const HistoryTimeBounds bounds = source_->load_time_bounds(cancelled);
        if (cancelled()) {
            data.cancelled = true;
            return data;
        }
        if (!bounds.latest_utc) return data;

        const auto anchor = *bounds.latest_utc;
        const auto window_start = anchor - config.period - config.period;
        QualityAnalysisAccumulator accumulator(anchor, config, local_time_);

        HistoryQuery query;
        query.from_utc = window_start;
        query.to_utc = anchor;
        query.limit = history_sample_page_size;
        std::size_t offset = 0;
        for (;;) {
            if (cancelled()) {
                data.cancelled = true;
                return data;
            }
            query.offset = offset;
            const HistoryPage page = source_->load_page(query, cancelled);
            if (page.cancelled || cancelled()) {
                data.cancelled = true;
                return data;
            }
            for (const auto& sample : page.samples) {
                ++data.samples_scanned;
                AnalysisSample analysis;
                analysis.target_id = sample.target_id;
                analysis.completed_utc = sample.completed_utc;
                analysis.status = sample.status;
                analysis.latency = sample.latency;
                accumulator.add(analysis);
            }
            if (!page.has_more) break;
            offset += history_sample_page_size;
        }
        data.result = accumulator.finish();
    } catch (...) {
        data.error = exception_text();
    }
    return data;
}
}
