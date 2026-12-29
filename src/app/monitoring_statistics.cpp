#include "mnm/app/monitoring_statistics.hpp"

namespace mnm {
void MonitoringStatistics::reset() {
    std::lock_guard lock(mutex_);
    entries_.clear();
}

void MonitoringStatistics::forget(std::string_view target_id) {
    std::lock_guard lock(mutex_);
    entries_.erase(std::string(target_id));
}

void MonitoringStatistics::record(const TargetProbeOutcome& outcome) {
    record(outcome.target.id, outcome.result);
}

void MonitoringStatistics::record(std::string_view target_id, const ProbeResult& result) {
    if (!result.counts_as_attempt()) return;
    std::lock_guard lock(mutex_);
    auto& accumulator = entries_[std::string(target_id)];
    ++accumulator.attempted;
    switch (result.status) {
    case ProbeStatus::Success:
        ++accumulator.successful;
        if (result.latency) {
            const auto latency = *result.latency;
            accumulator.total_latency += std::chrono::duration_cast<std::chrono::nanoseconds>(latency);
            if (!accumulator.min_latency || latency < *accumulator.min_latency) accumulator.min_latency = latency;
            if (!accumulator.max_latency || latency > *accumulator.max_latency) accumulator.max_latency = latency;
            if (accumulator.last_success_latency) {
                const auto difference = latency >= *accumulator.last_success_latency
                                            ? latency - *accumulator.last_success_latency
                                            : *accumulator.last_success_latency - latency;
                ++accumulator.jitter_samples;
                accumulator.total_jitter +=
                    std::chrono::duration_cast<std::chrono::nanoseconds>(difference);
                if (!accumulator.max_jitter || difference > *accumulator.max_jitter) {
                    accumulator.max_jitter = difference;
                }
            }
            accumulator.last_success_latency = latency;
        }
        if (accumulator.current_timeout_streak > 0) {
            ++accumulator.recoveries;
            accumulator.current_timeout_streak = 0;
        }
        accumulator.consecutive_failures = 0;
        break;
    case ProbeStatus::Timeout:
        ++accumulator.timeouts;
        ++accumulator.consecutive_failures;
        ++accumulator.current_timeout_streak;
        if (accumulator.current_timeout_streak > accumulator.longest_timeout_streak) {
            accumulator.longest_timeout_streak = accumulator.current_timeout_streak;
        }
        if (accumulator.current_timeout_streak == 1) {
            ++accumulator.intermittent_loss_events;
            ++accumulator.isolated_timeouts;
        } else if (accumulator.current_timeout_streak == 2) {
            --accumulator.isolated_timeouts;
            ++accumulator.timeout_bursts;
        }
        break;
    case ProbeStatus::Error:
        ++accumulator.errors;
        ++accumulator.consecutive_failures;
        accumulator.current_timeout_streak = 0;
        break;
    case ProbeStatus::Cancelled:
        break;
    }
}

TargetMonitoringStatistics MonitoringStatistics::snapshot(std::string_view target_id) const {
    std::lock_guard lock(mutex_);
    const auto it = entries_.find(std::string(target_id));
    if (it == entries_.end()) {
        TargetMonitoringStatistics result;
        result.target_id = std::string(target_id);
        return result;
    }
    return make_snapshot(it->first, it->second);
}

std::vector<TargetMonitoringStatistics> MonitoringStatistics::snapshots() const {
    std::lock_guard lock(mutex_);
    std::vector<TargetMonitoringStatistics> result;
    result.reserve(entries_.size());
    for (const auto& [target_id, accumulator] : entries_) {
        result.push_back(make_snapshot(target_id, accumulator));
    }
    return result;
}

TargetMonitoringStatistics MonitoringStatistics::make_snapshot(std::string_view target_id,
                                                               const Accumulator& accumulator) {
    TargetMonitoringStatistics result;
    result.target_id = std::string(target_id);
    result.attempted = accumulator.attempted;
    result.successful = accumulator.successful;
    result.timeouts = accumulator.timeouts;
    result.errors = accumulator.errors;
    result.consecutive_failures = accumulator.consecutive_failures;
    if (accumulator.attempted > 0) {
        result.packet_loss_percent = 100.0 * static_cast<double>(accumulator.attempted - accumulator.successful) /
                                     static_cast<double>(accumulator.attempted);
    }
    result.min_latency = accumulator.min_latency;
    result.max_latency = accumulator.max_latency;
    if (accumulator.successful > 0) {
        const auto average_ns =
            accumulator.total_latency / static_cast<std::chrono::nanoseconds::rep>(accumulator.successful);
        result.average_latency = std::chrono::duration_cast<ProbeLatency>(average_ns);
    }
    result.jitter_samples = accumulator.jitter_samples;
    result.max_jitter = accumulator.max_jitter;
    if (accumulator.jitter_samples > 0) {
        const auto average_ns =
            accumulator.total_jitter / static_cast<std::chrono::nanoseconds::rep>(accumulator.jitter_samples);
        result.average_jitter = std::chrono::duration_cast<ProbeLatency>(average_ns);
    }
    result.current_timeout_streak = accumulator.current_timeout_streak;
    result.longest_timeout_streak = accumulator.longest_timeout_streak;
    result.intermittent_loss_events = accumulator.intermittent_loss_events;
    result.isolated_timeouts = accumulator.isolated_timeouts;
    result.timeout_bursts = accumulator.timeout_bursts;
    result.recoveries = accumulator.recoveries;
    return result;
}
}
