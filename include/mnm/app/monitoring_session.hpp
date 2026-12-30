#pragma once

#include "mnm/app/alert_engine.hpp"
#include "mnm/app/diagnostics_engine.hpp"
#include "mnm/app/monitor.hpp"
#include "mnm/app/monitoring_display.hpp"
#include "mnm/app/monitoring_statistics.hpp"
#include "mnm/core/target.hpp"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mnm {
inline constexpr std::size_t max_recent_snapshot_alerts = 100;

enum class MonitoringRunState { Stopped, Running };
[[nodiscard]] std::string_view monitoring_run_state_name(MonitoringRunState state) noexcept;

// Last counted probe result for a target in the current runtime, if any.
struct TargetProbeSummary {
    ProbeStatus status = ProbeStatus::Error;
    std::optional<ProbeLatency> latency;
    std::error_code error;
};

// One target's immutable state inside a MonitoringSnapshot.
struct TargetSnapshot {
    Target target;
    ConnectionStatus status = ConnectionStatus::Pending;
    TargetMonitoringStatistics statistics;
    std::optional<TargetProbeSummary> last_probe;
};

// Alert with a session-monotonic sequence number. The same notice is carried by
// the mailbox (reliably, in order) and by bounded recent_alerts snapshot history.
struct MonitoringAlertNotice {
    std::uint64_t sequence = 0;
    AlertEvent alert;
};

// Immutable point-in-time view published by MonitoringSession. It contains
// no pointers or references to session-owned state and is safe for UI use.
struct MonitoringSnapshot {
    // Assigned by MonitoringMailbox::publish_snapshot (starts at 1).
    std::uint64_t sequence = 0;
    MonitoringRunState state = MonitoringRunState::Stopped;
    std::int64_t session_id = 0;
    std::chrono::milliseconds interval{1000};
    std::uint64_t cycles_completed = 0;
    std::optional<CycleId> last_cycle_id;
    std::optional<std::chrono::steady_clock::time_point> last_cycle_at;
    std::optional<std::chrono::system_clock::time_point> last_cycle_utc;
    std::vector<TargetSnapshot> targets;
    std::vector<MonitoringAlertNotice> recent_alerts;
    std::uint64_t total_alerts = 0;
    std::uint64_t notification_failures = 0;
    std::vector<DiagnosticFinding> diagnostics;
    std::uint64_t diagnostic_failures = 0;
    std::uint64_t alert_failures = 0;
    std::uint64_t delivery_failures = 0;
    std::string last_error;
};

// One mailbox drain. snapshot is the newest pending snapshot (older pending
// snapshots are coalesced away); alerts contains every pending alert notice in
// publication order. Alerts are never coalesced or dropped by the mailbox.
struct MonitoringMailboxUpdate {
    std::optional<MonitoringSnapshot> snapshot;
    std::vector<MonitoringAlertNotice> alerts;
};

// Thread-safe, UI-agnostic notification mailbox. Typically one consumer drains
// on its own thread/timer while the monitoring worker publishes.
class MonitoringMailbox final {
public:
    MonitoringMailbox() = default;
    MonitoringMailbox(const MonitoringMailbox&) = delete;
    MonitoringMailbox& operator=(const MonitoringMailbox&) = delete;

    // Overwrites any pending snapshot with this latest value and assigns a
    // monotonically increasing sequence number starting at 1.
    void publish_snapshot(MonitoringSnapshot snapshot);
    // Appends a discrete alert notice. Notices are retained until drained.
    void publish_alert(MonitoringAlertNotice notice);

    // Non-blocking drain of the latest pending snapshot and all pending alerts.
    [[nodiscard]] std::optional<MonitoringMailboxUpdate> try_take();
    // Blocks until pending data exists or timeout expires. Zero polls once.
    bool wait_take(MonitoringMailboxUpdate& out, std::chrono::milliseconds timeout);

    // Most recently published snapshot, even after it has been drained.
    [[nodiscard]] std::optional<MonitoringSnapshot> latest_snapshot() const;
    [[nodiscard]] std::size_t pending_alert_count() const;
    [[nodiscard]] bool has_pending_snapshot() const;

private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::optional<MonitoringSnapshot> pending_snapshot_;
    std::optional<MonitoringSnapshot> latest_snapshot_;
    std::vector<MonitoringAlertNotice> pending_alerts_;
    std::uint64_t next_snapshot_sequence_ = 0;
};

// Configuration for MonitoringSession. Pointer overrides must outlive the
// session. Null probe_source selects the native Windows ICMP source; null
// notifiers mean alerts are published only through the mailbox/snapshot.
struct MonitoringSessionConfig {
    std::filesystem::path database_path{"data/mnm.db"};
    std::chrono::milliseconds interval{1000};
    std::chrono::milliseconds storage_busy_timeout{5000};
    AlertConfig alerts;
    DiagnosticConfig diagnostics;
    const ProbeSource* probe_source = nullptr;
    const MonitorClock* clock = nullptr;
    AlertSoundNotifier* alert_sound = nullptr;
    AlertVisualNotifier* alert_visual = nullptr;
    // Optional diagnostics override. The session calls reset() on each start and
    // treats process()/findings() failures as isolated (counting diagnostic_failures).
    DiagnosticEngine* diagnostic_engine = nullptr;
};

// UI-neutral monitoring facade. It owns a SQLite application session, live
// target catalog and the running MonitorController. All public commands are
// thread-safe. Target add/edit/enable/disable/delete changes are applied live
// while monitoring runs: the worker is not stopped or restarted, new targets
// are eligible for the next safely snapshotted cycle, disabled/removed targets
// receive no new probes, and in-flight results for edited, disabled or deleted
// targets are discarded. An already-running synchronous probe may finish before
// its result is discarded. Interval/probe-timeout settings changes still stop
// and restart monitoring when active.
//
// Notifier callbacks never acquire the session lifecycle lock, and no UI
// callback is required: state is consumed from the mailbox, snapshot and query
// methods. Calling stop() from a notifier on the monitoring worker requests
// cancellation and returns without joining; a later external stop() (or
// destruction) completes shutdown. Other lifecycle/target commands from the
// worker throw std::logic_error before taking any lock.
class MonitoringSession final {
public:
    explicit MonitoringSession(MonitoringSessionConfig config = {});
    ~MonitoringSession();

    MonitoringSession(const MonitoringSession&) = delete;
    MonitoringSession& operator=(const MonitoringSession&) = delete;

    // Starts or resumes monitoring in this database session. Returns false when
    // already running. A self-stopped worker is finalized first.
    bool start();
    // Stops monitoring and joins the worker. Idempotent and noexcept. On a
    // worker callback it only requests stop and returns.
    void stop() noexcept;
    [[nodiscard]] bool running() const noexcept;

    // Closes monitoring and cleanly closes the SQLite session. Idempotent;
    // returns false if the clean close failed or was requested from a worker
    // callback (in which case a later external call completes it).
    bool shutdown() noexcept;
    [[nodiscard]] bool is_shutdown() const noexcept;

    // Target commands. Invalid targets throw std::invalid_argument before the
    // running monitor is interrupted; edit_target throws std::out_of_range for
    // an unknown ID. Storage failures propagate. Successful changes take effect
    // atomically with respect to the monitor and persist in SQLite. Identical
    // edits are successful no-ops. Enabled-only edits preserve runtime statistics
    // and last-probe history. Removal, definition changes and actual enable-state
    // changes clear only that target's live diagnostics and alert-rule state;
    // stored probe/alert history and unrelated targets are retained.
    void add_target(Target target);
    void edit_target(const Target& updated);
    bool remove_target(std::string_view id);
    bool set_enabled(std::string_view id, bool enabled);
    // Changes the delay between monitor cycles for this session (not persisted).
    void set_interval(std::chrono::milliseconds interval);
    // Applies interval, per-target probe timeout and alert channel settings
    // together. Persists the timeout to SQLite and restarts a running monitor
    // at most once. Invalid values throw before the monitor is interrupted.
    void apply_settings(std::chrono::milliseconds interval,
                        std::chrono::milliseconds target_timeout,
                        const AlertConfig& alerts);
    // Updates alert/notification preferences without restarting the worker or
    // resetting session statistics. Invalid values throw.
    void set_alert_config(const AlertConfig& alerts);
    [[nodiscard]] AlertConfig alert_config() const;

    [[nodiscard]] MonitoringMailbox& mailbox() noexcept { return mailbox_; }
    [[nodiscard]] std::optional<MonitoringSnapshot> latest_snapshot() const {
        return mailbox_.latest_snapshot();
    }
    [[nodiscard]] std::vector<Target> targets() const;
    [[nodiscard]] std::chrono::milliseconds interval() const noexcept;
    [[nodiscard]] std::int64_t session_id() const noexcept;
    [[nodiscard]] const std::filesystem::path& database_path() const noexcept;

private:
    struct Impl;
    MonitoringMailbox mailbox_;
    std::unique_ptr<Impl> impl_;
};
}
