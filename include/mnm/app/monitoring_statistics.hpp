#pragma once

#include "mnm/app/probe_runner.hpp"
#include "mnm/core/probe.hpp"

#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mnm {
// Immutable snapshot of one target's statistics for the current monitoring
// session. Latency values are present only after at least one success.
// Jitter is the absolute difference between consecutive successful latency
// samples. Timeout, error and cancelled probes add no jitter sample and keep
// the previous successful latency as the baseline for the next success.
// average_jitter and max_jitter are present only when jitter_samples > 0.
struct TargetMonitoringStatistics {
    std::string target_id;
    std::uint64_t attempted = 0;
    std::uint64_t successful = 0;
    std::uint64_t timeouts = 0;
    std::uint64_t errors = 0;
    double packet_loss_percent = 0.0;
    std::optional<ProbeLatency> min_latency;
    std::optional<ProbeLatency> average_latency;
    std::optional<ProbeLatency> max_latency;
    std::uint64_t consecutive_failures = 0;
    std::uint64_t jitter_samples = 0;
    std::optional<ProbeLatency> average_jitter;
    std::optional<ProbeLatency> max_jitter;
    // Intermittent timeout-based loss detection. Probe errors are not counted
    // as packet loss; a success ending an active timeout streak counts as a
    // recovery. Each timeout streak is classified as isolated (length 1) or a
    // burst (length >= 2), updating as the streak grows.
    std::uint64_t current_timeout_streak = 0;
    std::uint64_t longest_timeout_streak = 0;
    std::uint64_t intermittent_loss_events = 0;
    std::uint64_t isolated_timeouts = 0;
    std::uint64_t timeout_bursts = 0;
    std::uint64_t recoveries = 0;
};

// Thread-safe per-target statistics collector. Cancelled probes are ignored
// completely; they are neither attempts nor failures, do not reset the
// consecutive-failure count, and do not affect jitter. Call reset() when a new
// monitoring session starts.
class MonitoringStatistics final {
public:
    MonitoringStatistics() = default;
    MonitoringStatistics(const MonitoringStatistics&) = delete;
    MonitoringStatistics& operator=(const MonitoringStatistics&) = delete;

    void reset();
    // Removes accumulated runtime statistics for one target (for example when
    // the target is deleted or its definition is changed).
    void forget(std::string_view target_id);
    void record(const TargetProbeOutcome& outcome);
    void record(std::string_view target_id, const ProbeResult& result);

    // Returns zeroed statistics for a target that has no recorded attempts yet.
    [[nodiscard]] TargetMonitoringStatistics snapshot(std::string_view target_id) const;
    // Returns statistics for all targets with at least one non-cancelled attempt,
    // ordered by target ID.
    [[nodiscard]] std::vector<TargetMonitoringStatistics> snapshots() const;

private:
    struct Accumulator {
        std::uint64_t attempted = 0;
        std::uint64_t successful = 0;
        std::uint64_t timeouts = 0;
        std::uint64_t errors = 0;
        std::uint64_t consecutive_failures = 0;
        std::chrono::nanoseconds total_latency{0};
        std::optional<ProbeLatency> min_latency;
        std::optional<ProbeLatency> max_latency;
        std::uint64_t jitter_samples = 0;
        std::chrono::nanoseconds total_jitter{0};
        std::optional<ProbeLatency> max_jitter;
        std::optional<ProbeLatency> last_success_latency;
        std::uint64_t current_timeout_streak = 0;
        std::uint64_t longest_timeout_streak = 0;
        std::uint64_t intermittent_loss_events = 0;
        std::uint64_t isolated_timeouts = 0;
        std::uint64_t timeout_bursts = 0;
        std::uint64_t recoveries = 0;
    };

    [[nodiscard]] static TargetMonitoringStatistics make_snapshot(std::string_view target_id,
                                                                  const Accumulator& accumulator);

    mutable std::mutex mutex_;
    std::map<std::string, Accumulator> entries_;
};
}
