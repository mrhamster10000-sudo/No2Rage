#pragma once

#include "mnm/app/monitor_event.hpp"
#include "mnm/app/monitoring_statistics.hpp"
#include "mnm/core/probe.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iosfwd>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mnm {
enum class AlertType {
    ConsecutiveTimeouts,
    PacketLoss,
    AverageJitter,
    ConnectionRecovery,
};

[[nodiscard]] std::string_view alert_type_name(AlertType type) noexcept;

struct AlertEvent {
    AlertType type = AlertType::ConsecutiveTimeouts;
    std::string target_id;
    std::string target_label;
    std::string message;
    std::chrono::steady_clock::time_point occurred_at{};
};

// Rule thresholds. A zero threshold disables that rule; recovery is controlled
// by its boolean flag.
struct AlertRules {
    std::uint64_t consecutive_timeouts = 3;
    double packet_loss_percent = 50.0;
    ProbeLatency average_jitter{std::chrono::milliseconds{100}};
    bool connection_recovery = true;
};

struct AlertConfig {
    AlertRules rules;
    std::chrono::milliseconds cooldown{30000};
    bool sound_enabled = true;
    bool visual_enabled = true;
};

class AlertSoundNotifier {
public:
    virtual ~AlertSoundNotifier() = default;
    // Returning false or throwing counts as a notification failure.
    virtual bool notify(const AlertEvent& event) = 0;
};

class AlertVisualNotifier {
public:
    virtual ~AlertVisualNotifier() = default;
    // Returning false or throwing counts as a notification failure.
    virtual bool notify(const AlertEvent& event) = 0;
};

// Native default notification channels. The console visual notifier writes an
// alert line to the supplied stream; the Windows sound notifier uses the
// built-in warning system sound without adding a third-party dependency.
class SystemAlertSoundNotifier final : public AlertSoundNotifier {
public:
    bool notify(const AlertEvent& event) override;
    bool play() noexcept;
};

class StreamAlertVisualNotifier final : public AlertVisualNotifier {
public:
    explicit StreamAlertVisualNotifier(std::ostream& out) : out_(out) {}
    bool notify(const AlertEvent& event) override;

private:
    std::ostream& out_;
};

// Evaluates each completed cycle against the existing statistics snapshots.
// Cooldown is tracked per target and alert type using event.completed_at.
// Cancelled probes are ignored; errors never count as timeout loss, while a
// success after a timeout or error emits a connection recovery alert. State is
// protected by a mutex, notifications run outside that lock, and each channel
// failure/exception is isolated so monitoring can continue.
class AlertEngine final {
public:
    explicit AlertEngine(AlertConfig config = {}, AlertSoundNotifier* sound = nullptr,
                         AlertVisualNotifier* visual = nullptr);
    AlertEngine(const AlertEngine&) = delete;
    AlertEngine& operator=(const AlertEngine&) = delete;

    // Returns alerts that passed rule checks and cooldown, and dispatches the
    // enabled sound/visual notifications for them.
    std::vector<AlertEvent> process(const CycleEvent& event, const MonitoringStatistics& statistics);
    // Clears per-session offline, cooldown and failure/emitted counters.
    void reset();
    // Forgets one target's offline and cooldown state without changing counters
    // or already emitted alert history. Waits for in-progress notification
    // dispatch so alerts accepted before the call finish before it returns.
    void forget_target(std::string_view target_id);
    // Updates notification/rule preferences without discarding session state.
    void set_config(AlertConfig config);
    [[nodiscard]] AlertConfig config() const;
    [[nodiscard]] std::uint64_t notification_failure_count() const noexcept {
        return notification_failures_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t emitted_alert_count() const noexcept {
        return emitted_alerts_.load(std::memory_order_relaxed);
    }

private:
    struct RuleKey {
        std::string target_id;
        AlertType type = AlertType::ConsecutiveTimeouts;
        bool operator<(const RuleKey& other) const {
            if (target_id != other.target_id) return target_id < other.target_id;
            return static_cast<int>(type) < static_cast<int>(other.type);
        }
    };

    AlertConfig config_;
    AlertSoundNotifier* sound_ = nullptr;
    AlertVisualNotifier* visual_ = nullptr;
    mutable std::mutex mutex_;
    std::mutex dispatch_mutex_;
    std::map<RuleKey, std::chrono::steady_clock::time_point> last_notified_;
    std::map<std::string, bool> offline_;
    std::atomic<std::uint64_t> notification_failures_{0};
    std::atomic<std::uint64_t> emitted_alerts_{0};
};
}
