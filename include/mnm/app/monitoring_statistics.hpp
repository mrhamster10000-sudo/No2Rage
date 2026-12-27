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
};

// Thread-safe per-target statistics collector. Cancelled probes are ignored
// completely; they are neither attempts nor failures and do not reset the
// consecutive-failure count. Call reset() when a new monitoring session starts.
class MonitoringStatistics final {
public:
    MonitoringStatistics() = default;
    MonitoringStatistics(const MonitoringStatistics&) = delete;
    MonitoringStatistics& operator=(const MonitoringStatistics&) = delete;

    void reset();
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
    };

    [[nodiscard]] static TargetMonitoringStatistics make_snapshot(std::string_view target_id,
                                                                  const Accumulator& accumulator);

    mutable std::mutex mutex_;
    std::map<std::string, Accumulator> entries_;
};
}
