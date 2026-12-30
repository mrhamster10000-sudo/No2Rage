#pragma once

#include "mnm/app/monitor_event.hpp"
#include "mnm/app/monitoring_statistics.hpp"
#include "mnm/core/probe.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace mnm {
enum class DiagnosticCategory {
    TargetConnectivity,
    SimultaneousFailures,
    HighPacketLoss,
    HighJitter,
    HighLatency,
    ConnectivityRecovery,
};

enum class DiagnosticSeverity { Info, Warning, Critical };
enum class DiagnosticBasis { Confirmed, Probable };
enum class DiagnosticState { Active, Cleared };

[[nodiscard]] std::string_view diagnostic_category_name(DiagnosticCategory category) noexcept;
[[nodiscard]] std::string_view diagnostic_severity_name(DiagnosticSeverity severity) noexcept;
[[nodiscard]] std::string_view diagnostic_basis_name(DiagnosticBasis basis) noexcept;
[[nodiscard]] std::string_view diagnostic_state_name(DiagnosticState state) noexcept;

struct DiagnosticFinding {
    DiagnosticCategory category = DiagnosticCategory::TargetConnectivity;
    DiagnosticSeverity severity = DiagnosticSeverity::Info;
    DiagnosticBasis basis = DiagnosticBasis::Confirmed;
    DiagnosticState state = DiagnosticState::Active;
    // Target ID for target-scoped findings; empty for network-wide findings.
    std::string scope_id;
    std::string target_label;
    std::string explanation;
    std::chrono::steady_clock::time_point first_seen{};
    std::chrono::steady_clock::time_point last_seen{};
};

// Thresholds used by the read-only diagnostic engine. Zero thresholds disable
// their rule; simultaneous failures require a threshold of at least two.
struct DiagnosticConfig {
    std::uint64_t connectivity_failure_threshold = 2;
    std::size_t simultaneous_failure_threshold = 2;
    std::uint64_t min_packet_loss_attempts = 4;
    double high_packet_loss_percent = 50.0;
    std::uint64_t min_jitter_samples = 2;
    ProbeLatency high_jitter_threshold{std::chrono::milliseconds{100}};
    std::uint64_t min_latency_successes = 2;
    ProbeLatency high_latency_threshold{std::chrono::milliseconds{200}};
};

// Read-only diagnostic state machine fed by completed CycleEvents and existing
// MonitoringStatistics snapshots. Findings are keyed by category and scope so
// repeated cycles update one active finding instead of duplicating it. When a
// condition clears it is returned as a Cleared finding for the latest cycle;
// connectivity recovery emits an Info/Confirmed finding. State is mutex-
// protected and reset() clears all session-scoped diagnostics.
class DiagnosticEngine {
public:
    explicit DiagnosticEngine(DiagnosticConfig config = {});
    virtual ~DiagnosticEngine() = default;
    DiagnosticEngine(const DiagnosticEngine&) = delete;
    DiagnosticEngine& operator=(const DiagnosticEngine&) = delete;

    // Updates findings from one completed cycle and returns active findings.
    virtual std::vector<DiagnosticFinding> process(const CycleEvent& event,
                                                   const MonitoringStatistics& statistics);
    [[nodiscard]] virtual std::vector<DiagnosticFinding> active_findings() const;
    // Returns active findings plus findings that became Cleared in the latest
    // processed cycle, ordered deterministically.
    [[nodiscard]] virtual std::vector<DiagnosticFinding> findings() const;
    // Forgets active/latest-cleared findings and failure counts for one target.
    // Unrelated targets and network-wide findings are retained. Custom engines
    // that own separate state should override this hook.
    virtual void forget_target(std::string_view target_id);
    virtual void reset();
    [[nodiscard]] DiagnosticConfig config() const { return config_; }

private:
    struct FindingKey {
        DiagnosticCategory category = DiagnosticCategory::TargetConnectivity;
        std::string scope_id;
        bool operator<(const FindingKey& other) const {
            if (category != other.category) return static_cast<int>(category) < static_cast<int>(other.category);
            return scope_id < other.scope_id;
        }
    };

    [[nodiscard]] static DiagnosticFinding make_global_finding(DiagnosticCategory category,
                                                                DiagnosticSeverity severity,
                                                                DiagnosticBasis basis,
                                                                std::string explanation,
                                                                std::chrono::steady_clock::time_point at);

    DiagnosticConfig config_;
    mutable std::mutex mutex_;
    std::map<FindingKey, DiagnosticFinding> active_;
    std::vector<DiagnosticFinding> cleared_latest_;
    std::map<std::string, std::uint64_t> failure_counts_;
};
}
