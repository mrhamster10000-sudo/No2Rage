#include "mnm/app/monitoring_session.hpp"

#include "mnm/app/live_target_catalog.hpp"
#include "mnm/infrastructure/sqlite_cycle_sink.hpp"
#ifdef _WIN32
#include "mnm/infrastructure/windows_icmp_probe.hpp"
#endif

#include <algorithm>
#include <atomic>
#include <exception>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <thread>
#include <utility>

namespace mnm {
namespace {
bool same_alert_config(const AlertConfig& left, const AlertConfig& right) {
    return left.cooldown == right.cooldown && left.sound_enabled == right.sound_enabled &&
           left.visual_enabled == right.visual_enabled &&
           left.rules.consecutive_timeouts == right.rules.consecutive_timeouts &&
           left.rules.packet_loss_percent == right.rules.packet_loss_percent &&
           left.rules.average_jitter == right.rules.average_jitter &&
           left.rules.connection_recovery == right.rules.connection_recovery;
}

bool same_target(const Target& left, const Target& right) {
    return left.id == right.id && left.display_name == right.display_name &&
           left.ipv4 == right.ipv4 && left.enabled == right.enabled && left.timeout == right.timeout;
}

bool same_target_except_enabled(const Target& left, const Target& right) {
    return left.id == right.id && left.display_name == right.display_name &&
           left.ipv4 == right.ipv4 && left.timeout == right.timeout;
}

bool is_target_finding(const DiagnosticFinding& finding, std::string_view target_id) {
    return finding.scope_id == target_id;
}
}

std::string_view monitoring_run_state_name(MonitoringRunState state) noexcept {
    switch (state) {
    case MonitoringRunState::Stopped: return "Stopped";
    case MonitoringRunState::Running: return "Running";
    }
    return "Unknown";
}

void MonitoringMailbox::publish_snapshot(MonitoringSnapshot snapshot) {
    {
        std::lock_guard lock(mutex_);
        snapshot.sequence = ++next_snapshot_sequence_;
        latest_snapshot_ = snapshot;
        pending_snapshot_ = std::move(snapshot);
    }
    cv_.notify_all();
}

void MonitoringMailbox::publish_alert(MonitoringAlertNotice notice) {
    {
        std::lock_guard lock(mutex_);
        pending_alerts_.push_back(std::move(notice));
    }
    cv_.notify_all();
}

std::optional<MonitoringMailboxUpdate> MonitoringMailbox::try_take() {
    std::lock_guard lock(mutex_);
    if (!pending_snapshot_ && pending_alerts_.empty()) return std::nullopt;
    MonitoringMailboxUpdate update;
    if (pending_snapshot_) {
        update.snapshot = std::move(pending_snapshot_);
        pending_snapshot_.reset();
    }
    update.alerts = std::move(pending_alerts_);
    pending_alerts_.clear();
    return update;
}

bool MonitoringMailbox::wait_take(MonitoringMailboxUpdate& out, std::chrono::milliseconds timeout) {
    if (timeout < std::chrono::milliseconds::zero()) timeout = std::chrono::milliseconds::zero();
    std::unique_lock lock(mutex_);
    if (!cv_.wait_for(lock, timeout, [&] { return pending_snapshot_ || !pending_alerts_.empty(); }))
        return false;
    out = MonitoringMailboxUpdate{};
    if (pending_snapshot_) {
        out.snapshot = std::move(pending_snapshot_);
        pending_snapshot_.reset();
    }
    out.alerts = std::move(pending_alerts_);
    pending_alerts_.clear();
    return true;
}

std::optional<MonitoringSnapshot> MonitoringMailbox::latest_snapshot() const {
    std::lock_guard lock(mutex_);
    return latest_snapshot_;
}

std::size_t MonitoringMailbox::pending_alert_count() const {
    std::lock_guard lock(mutex_);
    return pending_alerts_.size();
}

bool MonitoringMailbox::has_pending_snapshot() const {
    std::lock_guard lock(mutex_);
    return pending_snapshot_.has_value();
}

struct MonitoringSession::Impl {
    struct Runtime;

    Impl(MonitoringSessionConfig config, MonitoringMailbox& output);

    void ensure_open() const;
    void ensure_external_command(const char* command) const;

    void publish_locked(MonitoringSnapshot snapshot);
    MonitoringSnapshot make_idle_snapshot_unlocked() const;
    void publish_idle_locked();
    // Requires state_mutex.
    void publish_after_target_change_unlocked(Runtime* active);
    // Requires state_mutex. Clears only live per-target state, never the
    // runtime's alert history/counters or persisted SQLite history.
    void forget_target_runtime_state(Runtime& active, std::string_view id,
                                     bool forget_statistics);

    std::unique_ptr<Runtime> make_runtime_locked();
    void start_monitor_locked();
    void stop_runtime_locked();
    void shutdown_locked();
    bool handle_cycle(Runtime& runtime, const CycleEvent& event);

    void add_target_locked(Target target);
    void edit_target_locked(const Target& updated);
    bool remove_target_locked(std::string_view id);
    bool set_enabled_locked(std::string_view id, bool enabled);
    void set_interval_locked(std::chrono::milliseconds interval);
    void apply_settings_locked(std::chrono::milliseconds interval,
                               std::chrono::milliseconds target_timeout,
                               const AlertConfig& alerts);

    MonitoringMailbox& mailbox;
    std::filesystem::path database_path;
    std::chrono::milliseconds storage_busy_timeout;
    const ProbeSource* probe_source = nullptr;
#ifdef _WIN32
    std::unique_ptr<WindowsIcmpProbeSource> owned_probe_source;
#endif
    const MonitorClock* clock = nullptr;
    AlertConfig alert_config;
    DiagnosticConfig diagnostic_config;
    AlertSoundNotifier* sound_notifier = nullptr;
    AlertVisualNotifier* visual_notifier = nullptr;
    DiagnosticEngine* injected_diagnostics = nullptr;

    std::unique_ptr<SqliteCycleSink> storage;
    std::int64_t session_id = 0;
    LiveTargetCatalog catalog;

    mutable std::mutex lifecycle_mutex;
    // Serializes accepted-cycle processing, target catalog mutations and
    // target-persistence writes so in-flight results and storage have one
    // linearization point. Acquired after lifecycle_mutex when both are needed;
    // never held while joining the worker.
    mutable std::mutex state_mutex;
    // Protected by lifecycle_mutex (getter is thread-safe).
    std::unique_ptr<Runtime> runtime;
    std::atomic<bool> running{false};
    std::atomic<bool> shutdown_flag{false};
    std::atomic<std::int64_t> interval_ms{1000};
    std::atomic<CycleId> next_cycle_id{1};
    std::atomic<std::uint64_t> next_alert_sequence{0};
    // Populated by MonitorController for its complete worker run, independent
    // of callback entry/exit. This remains safe to read without a lifecycle lock.
    std::atomic<std::thread::id> worker_thread_id{};
    std::atomic<Runtime*> callback_runtime{nullptr};
};

// One controller run. Its lifetime is entirely managed under lifecycle_mutex;
// the worker only touches this object through handle_cycle()/snapshot helpers
// and is joined before destruction.
struct MonitoringSession::Impl::Runtime final : CycleEventSink {
    Runtime(Impl& owner_in, const LiveTargetCatalog& live_catalog, const ProbeSource& source,
            std::chrono::milliseconds interval, const MonitorClock* monitor_clock,
            const AlertConfig& alerts, const DiagnosticConfig& diagnostics_config,
            DiagnosticEngine* diagnostics_override, AlertSoundNotifier* sound,
            AlertVisualNotifier* visual)
        : owner(owner_in),
          catalog(live_catalog),
          alert_engine(alerts, sound, visual),
          owned_diagnostics(diagnostics_config),
          diagnostics(diagnostics_override ? diagnostics_override : &owned_diagnostics) {
        MonitorOptions options;
        options.interval = interval;
        options.clock = monitor_clock;
        options.sink = this;
        options.initial_cycle_id = owner.next_cycle_id.load(std::memory_order_acquire);
        // The controller publishes this ID before the first probe and clears it
        // only when the entire run (including waits and callbacks) has exited.
        options.worker_thread_id_out = &owner.worker_thread_id;
        controller = std::make_unique<MonitorController>(catalog, source, options);
    }

    bool deliver(const CycleEvent& event) override {
        return owner.handle_cycle(*this, event);
    }

    MonitoringSnapshot snapshot(MonitoringRunState state, std::chrono::milliseconds interval) const;

    Impl& owner;
    const LiveTargetCatalog& catalog;
    AlertEngine alert_engine;
    DiagnosticEngine owned_diagnostics;
    DiagnosticEngine* diagnostics = nullptr;
    std::unique_ptr<MonitorController> controller;
    MonitoringStatistics statistics;

    std::uint64_t cycles_completed = 0;
    std::optional<CycleId> last_cycle_id;
    std::optional<std::chrono::steady_clock::time_point> last_cycle_at;
    std::optional<std::chrono::system_clock::time_point> last_cycle_utc;
    std::vector<MonitoringAlertNotice> recent_alerts;
    std::uint64_t total_alerts = 0;
    std::vector<DiagnosticFinding> diagnostic_findings;
    std::map<std::string, TargetProbeSummary, std::less<>> last_probes;
    std::uint64_t diagnostic_failures = 0;
    std::uint64_t alert_failures = 0;
    std::uint64_t delivery_failures = 0;
    std::string last_error;
};

MonitoringSnapshot MonitoringSession::Impl::Runtime::snapshot(MonitoringRunState state,
                                                              std::chrono::milliseconds interval) const {
    MonitoringSnapshot result;
    result.state = state;
    result.session_id = owner.session_id;
    result.interval = interval;
    result.cycles_completed = cycles_completed;
    result.last_cycle_id = last_cycle_id;
    result.last_cycle_at = last_cycle_at;
    result.last_cycle_utc = last_cycle_utc;
    const auto target_list = catalog.list();
    result.targets.reserve(target_list.size());
    for (const auto& target : target_list) {
        TargetSnapshot entry;
        entry.target = target;
        entry.statistics = statistics.snapshot(target.id);
        entry.status = connection_status(entry.statistics);
        const auto probe = last_probes.find(target.id);
        if (probe != last_probes.end()) entry.last_probe = probe->second;
        result.targets.push_back(std::move(entry));
    }
    result.recent_alerts = recent_alerts;
    result.total_alerts = total_alerts;
    result.notification_failures = alert_engine.notification_failure_count();
    result.diagnostics = diagnostic_findings;
    result.diagnostic_failures = diagnostic_failures;
    result.alert_failures = alert_failures;
    result.delivery_failures = delivery_failures;
    result.last_error = last_error;
    return result;
}

MonitoringSession::Impl::Impl(MonitoringSessionConfig config, MonitoringMailbox& output)
    : mailbox(output),
      database_path(config.database_path),
      storage_busy_timeout(config.storage_busy_timeout),
      probe_source(config.probe_source),
      clock(config.clock),
      alert_config(config.alerts),
      diagnostic_config(config.diagnostics),
      sound_notifier(config.alert_sound),
      visual_notifier(config.alert_visual),
      injected_diagnostics(config.diagnostic_engine) {
    if (database_path.empty() || database_path.filename().empty())
        throw std::invalid_argument("monitoring database path must name a file");
    if (config.interval <= std::chrono::milliseconds::zero())
        throw std::invalid_argument("monitor interval must be positive");
    if (storage_busy_timeout < std::chrono::milliseconds::zero())
        throw std::invalid_argument("storage busy timeout cannot be negative");
#ifdef _WIN32
    if (!probe_source) {
        owned_probe_source = std::make_unique<WindowsIcmpProbeSource>();
        probe_source = owned_probe_source.get();
    }
#else
    if (!probe_source) throw std::invalid_argument("monitoring session requires a probe source on this platform");
#endif
    interval_ms.store(config.interval.count(), std::memory_order_release);
    storage = std::make_unique<SqliteCycleSink>(database_path, storage_busy_timeout);
    session_id = storage->session_id();
    try {
        catalog.replace_all(storage->load_targets());
    } catch (...) {
        storage.reset();
        throw;
    }
    MonitoringSnapshot initial;
    initial.session_id = session_id;
    initial.interval = config.interval;
    const auto target_list = catalog.list();
    initial.targets.reserve(target_list.size());
    for (const auto& target : target_list) {
        TargetSnapshot entry;
        entry.target = target;
        initial.targets.push_back(std::move(entry));
    }
    mailbox.publish_snapshot(std::move(initial));
}

void MonitoringSession::Impl::ensure_open() const {
    if (shutdown_flag.load(std::memory_order_acquire))
        throw std::logic_error("monitoring session is shut down");
}

void MonitoringSession::Impl::ensure_external_command(const char* command) const {
    if (worker_thread_id.load(std::memory_order_acquire) == std::this_thread::get_id())
        throw std::logic_error(std::string(command) + " cannot be called from a monitoring worker callback");
}

void MonitoringSession::Impl::publish_locked(MonitoringSnapshot snapshot) {
    mailbox.publish_snapshot(std::move(snapshot));
}

MonitoringSnapshot MonitoringSession::Impl::make_idle_snapshot_unlocked() const {
    MonitoringSnapshot snapshot;
    snapshot.state = MonitoringRunState::Stopped;
    snapshot.session_id = session_id;
    snapshot.interval = std::chrono::milliseconds{interval_ms.load(std::memory_order_acquire)};
    const auto target_list = catalog.list();
    snapshot.targets.reserve(target_list.size());
    for (const auto& target : target_list) {
        TargetSnapshot entry;
        entry.target = target;
        entry.statistics = MonitoringStatistics{}.snapshot(target.id);
        snapshot.targets.push_back(std::move(entry));
    }
    return snapshot;
}

void MonitoringSession::Impl::publish_idle_locked() {
    std::lock_guard state_lock(state_mutex);
    publish_locked(make_idle_snapshot_unlocked());
}

void MonitoringSession::Impl::publish_after_target_change_unlocked(Runtime* active) {
    const auto interval = std::chrono::milliseconds{interval_ms.load(std::memory_order_acquire)};
    if (active && active->controller && active->controller->running()) {
        publish_locked(active->snapshot(MonitoringRunState::Running, interval));
    } else if (active) {
        publish_locked(active->snapshot(MonitoringRunState::Stopped, interval));
    } else {
        publish_locked(make_idle_snapshot_unlocked());
    }
}

void MonitoringSession::Impl::forget_target_runtime_state(Runtime& active, std::string_view id,
                                                            bool forget_statistics) {
    if (forget_statistics) {
        active.statistics.forget(id);
        active.last_probes.erase(std::string{id});
    }

    try {
        active.alert_engine.forget_target(id);
    } catch (const std::exception& e) {
        ++active.alert_failures;
        active.last_error = std::string("alert target cleanup failed: ") + e.what();
    } catch (...) {
        ++active.alert_failures;
        active.last_error = "alert target cleanup failed";
    }

    // Filter the cached view first so an injected engine cannot leave a stale
    // removed/disabled target visible when cleanup or findings retrieval fails.
    std::erase_if(active.diagnostic_findings, [&](const DiagnosticFinding& finding) {
        return is_target_finding(finding, id);
    });
    try {
        active.diagnostics->forget_target(id);
    } catch (const std::exception& e) {
        ++active.diagnostic_failures;
        active.last_error = std::string("diagnostics target cleanup failed: ") + e.what();
    } catch (...) {
        ++active.diagnostic_failures;
        active.last_error = "diagnostics target cleanup failed";
    }
    try {
        auto findings = active.diagnostics->findings();
        std::erase_if(findings, [&](const DiagnosticFinding& finding) {
            return is_target_finding(finding, id);
        });
        active.diagnostic_findings = std::move(findings);
    } catch (const std::exception& e) {
        ++active.diagnostic_failures;
        active.last_error = std::string("diagnostics failed: ") + e.what();
    } catch (...) {
        ++active.diagnostic_failures;
        active.last_error = "diagnostics failed";
    }
}

std::unique_ptr<MonitoringSession::Impl::Runtime> MonitoringSession::Impl::make_runtime_locked() {
    const auto interval = std::chrono::milliseconds{interval_ms.load(std::memory_order_acquire)};
    return std::make_unique<Runtime>(*this, catalog, *probe_source, interval, clock, alert_config,
                                     diagnostic_config, injected_diagnostics, sound_notifier,
                                     visual_notifier);
}

void MonitoringSession::Impl::start_monitor_locked() {
    auto created = make_runtime_locked();
    try {
        created->diagnostics->reset();
    } catch (const std::exception& e) {
        ++created->diagnostic_failures;
        created->last_error = std::string("diagnostics reset failed: ") + e.what();
    } catch (...) {
        ++created->diagnostic_failures;
        created->last_error = "diagnostics reset failed";
    }
    const auto interval = std::chrono::milliseconds{interval_ms.load(std::memory_order_acquire)};
    // Publish the zero-cycle Running state before the worker can publish its
    // first cycle, otherwise a fast first cycle could be overwritten.
    MonitoringSnapshot initial;
    {
        std::lock_guard state_lock(state_mutex);
        initial = created->snapshot(MonitoringRunState::Running, interval);
    }
    publish_locked(std::move(initial));
    Runtime* raw = created.get();
    runtime = std::move(created);
    callback_runtime.store(raw, std::memory_order_release);
    worker_thread_id.store(std::thread::id{}, std::memory_order_release);
    try {
        if (!runtime->controller->start()) throw std::logic_error("monitor controller is already running");
    } catch (...) {
        callback_runtime.store(nullptr, std::memory_order_release);
        runtime.reset();
        running.store(false, std::memory_order_release);
        publish_idle_locked();
        throw;
    }
    // A notifier may have requested stop during the very first cycle before
    // start() returned; report the controller's actual state in that case.
    running.store(runtime->controller->running(), std::memory_order_release);
}

void MonitoringSession::Impl::stop_runtime_locked() {
    if (!runtime) {
        running.store(false, std::memory_order_release);
        return;
    }
    Runtime* raw = runtime.get();
    raw->controller->stop();
    callback_runtime.store(nullptr, std::memory_order_release);
    worker_thread_id.store(std::thread::id{}, std::memory_order_release);
    MonitoringSnapshot stopped;
    bool have_snapshot = false;
    try {
        std::lock_guard state_lock(state_mutex);
        stopped = raw->snapshot(MonitoringRunState::Stopped,
                                std::chrono::milliseconds{interval_ms.load(std::memory_order_acquire)});
        have_snapshot = true;
    } catch (...) {
    }
    runtime.reset();
    running.store(false, std::memory_order_release);
    if (have_snapshot) {
        try {
            publish_locked(std::move(stopped));
        } catch (...) {
        }
    }
}

void MonitoringSession::Impl::shutdown_locked() {
    stop_runtime_locked();
    bool closed = true;
    if (storage) {
        if (storage->session_id() != 0) closed = storage->close_session();
        storage.reset();
    }
    shutdown_flag.store(true, std::memory_order_release);
    if (!closed) throw std::runtime_error("monitoring session could not be closed cleanly");
}

bool MonitoringSession::Impl::handle_cycle(Runtime& rt, const CycleEvent& event) {
    std::lock_guard state_lock(state_mutex);
    const CycleId next_cycle = event.cycle_id == std::numeric_limits<CycleId>::max()
                                   ? event.cycle_id
                                   : event.cycle_id + 1;
    CycleId expected = next_cycle_id.load(std::memory_order_relaxed);
    while (expected < next_cycle &&
           !next_cycle_id.compare_exchange_weak(expected, next_cycle, std::memory_order_acq_rel)) {
    }

    // Revalidate against the live catalog under the same lock used to apply
    // target mutations. Any target deleted, disabled or edited after its probe
    // started is rejected before statistics, alerts, diagnostics or storage.
    CycleEvent accepted = event;
    accepted.outcomes.clear();
    accepted.outcomes.reserve(event.outcomes.size());
    for (const auto& outcome : event.outcomes) {
        if (outcome.target_revision == 0) continue;
        if (!catalog.is_current(outcome.target.id, outcome.target_revision)) continue;
        accepted.outcomes.push_back(outcome);
    }
    if (accepted.outcomes.empty()) return true;

    rt.last_error.clear();
    ++rt.cycles_completed;
    rt.last_cycle_id = accepted.cycle_id;
    rt.last_cycle_at = accepted.completed_at;
    rt.last_cycle_utc = accepted.completed_utc;
    for (const auto& outcome : accepted.outcomes) {
        rt.statistics.record(outcome);
        if (!outcome.result.counts_as_attempt()) continue;
        rt.last_probes.insert_or_assign(
            outcome.target.id,
            TargetProbeSummary{outcome.result.status, outcome.result.latency, outcome.result.error});
    }

    std::vector<AlertEvent> emitted;
    try {
        emitted = rt.alert_engine.process(accepted, rt.statistics);
    } catch (const std::exception& e) {
        ++rt.alert_failures;
        rt.last_error = std::string("alert processing failed: ") + e.what();
    } catch (...) {
        ++rt.alert_failures;
        rt.last_error = "alert processing failed";
    }

    try {
        (void)rt.diagnostics->process(accepted, rt.statistics);
        rt.diagnostic_findings = rt.diagnostics->findings();
    } catch (const std::exception& e) {
        ++rt.diagnostic_failures;
        rt.last_error = std::string("diagnostics failed: ") + e.what();
    } catch (...) {
        ++rt.diagnostic_failures;
        rt.last_error = "diagnostics failed";
    }

    // Discrete alerts are published before the (possibly slow/failing) storage
    // write and before the coalesced snapshot so they cannot be lost.
    for (auto& alert : emitted) {
        MonitoringAlertNotice notice;
        notice.sequence = next_alert_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
        notice.alert = std::move(alert);
        rt.recent_alerts.push_back(notice);
        if (rt.recent_alerts.size() > max_recent_snapshot_alerts) {
            const auto excess = rt.recent_alerts.size() - max_recent_snapshot_alerts;
            rt.recent_alerts.erase(rt.recent_alerts.begin(),
                                   rt.recent_alerts.begin() + static_cast<std::ptrdiff_t>(excess));
        }
        ++rt.total_alerts;
        try {
            mailbox.publish_alert(std::move(notice));
        } catch (...) {
            ++rt.alert_failures;
            rt.last_error = "alert mailbox publication failed";
        }
    }

    bool stored = false;
    try {
        stored = storage->deliver(accepted);
    } catch (const std::exception& e) {
        rt.last_error = std::string("storage delivery failed: ") + e.what();
    } catch (...) {
        rt.last_error = "storage delivery failed";
    }
    if (!stored) {
        ++rt.delivery_failures;
        const auto storage_error = storage->last_error();
        if (!storage_error.empty()) rt.last_error = storage_error;
    }

    const auto interval = std::chrono::milliseconds{interval_ms.load(std::memory_order_acquire)};
    try {
        publish_locked(rt.snapshot(MonitoringRunState::Running, interval));
    } catch (...) {
        ++rt.delivery_failures;
        rt.last_error = "snapshot publication failed";
    }
    return stored;
}

void MonitoringSession::Impl::add_target_locked(Target target) {
    // Validate before acquiring state, then persist and publish under the same
    // lock used by cycle delivery. This avoids both partial changes and a
    // state/storage lock inversion with a concurrently completing cycle.
    TargetManager candidate = catalog.manager_snapshot();
    candidate.add(target);
    std::lock_guard state_lock(state_mutex);
    storage->add_target(target);
    catalog.add(std::move(target));
    publish_after_target_change_unlocked(runtime.get());
}

void MonitoringSession::Impl::edit_target_locked(const Target& updated) {
    TargetManager candidate = catalog.manager_snapshot();
    candidate.edit(updated);
    std::lock_guard state_lock(state_mutex);
    const auto existing = catalog.find(updated.id);
    if (!existing) throw std::out_of_range("unknown target id: " + updated.id);
    if (same_target(*existing, updated)) return;
    if (same_target_except_enabled(*existing, updated)) {
        // Preserve statistics and last-probe history for enabled-only edits,
        // including callers that use edit_target instead of set_enabled.
        storage->set_enabled(updated.id, updated.enabled);
        catalog.set_enabled(updated.id, updated.enabled);
        if (runtime) forget_target_runtime_state(*runtime, updated.id, false);
        publish_after_target_change_unlocked(runtime.get());
        return;
    }

    storage->edit_target(updated);
    catalog.edit(updated);
    if (runtime) forget_target_runtime_state(*runtime, updated.id, true);
    publish_after_target_change_unlocked(runtime.get());
}

bool MonitoringSession::Impl::remove_target_locked(std::string_view id) {
    std::lock_guard state_lock(state_mutex);
    if (!catalog.contains(id)) return false;
    storage->remove_target(id);
    catalog.remove(id);
    if (runtime) forget_target_runtime_state(*runtime, id, true);
    publish_after_target_change_unlocked(runtime.get());
    return true;
}

bool MonitoringSession::Impl::set_enabled_locked(std::string_view id, bool enabled) {
    std::lock_guard state_lock(state_mutex);
    const auto existing = catalog.find(id);
    if (!existing) return false;
    if (existing->enabled == enabled) return true;
    storage->set_enabled(id, enabled);
    catalog.set_enabled(id, enabled);
    if (runtime) forget_target_runtime_state(*runtime, id, false);
    publish_after_target_change_unlocked(runtime.get());
    return true;
}

void MonitoringSession::Impl::set_interval_locked(std::chrono::milliseconds interval) {
    if (interval <= std::chrono::milliseconds::zero())
        throw std::invalid_argument("monitor interval must be positive");
    if (interval.count() == interval_ms.load(std::memory_order_acquire)) return;
    const bool was_running = runtime && runtime->controller->running();
    stop_runtime_locked();
    interval_ms.store(interval.count(), std::memory_order_release);
    if (was_running) start_monitor_locked();
    else publish_idle_locked();
}

void MonitoringSession::Impl::apply_settings_locked(std::chrono::milliseconds interval,
                                                    std::chrono::milliseconds target_timeout,
                                                    const AlertConfig& alerts) {
    if (interval <= std::chrono::milliseconds::zero())
        throw std::invalid_argument("monitor interval must be positive");
    if (target_timeout <= std::chrono::milliseconds::zero())
        throw std::invalid_argument("probe timeout must be positive");
    AlertEngine validate_only(alerts); // Same validation as runtime alert creation.
    (void)validate_only;

    const bool interval_changed = interval.count() != interval_ms.load(std::memory_order_acquire);
    const bool alerts_changed = !same_alert_config(alerts, alert_config);
    bool timeout_changed = false;
    TargetManager candidate = catalog.manager_snapshot();
    for (auto target : candidate.list()) {
        if (target.timeout == target_timeout) continue;
        target.timeout = target_timeout;
        candidate.edit(target);
        timeout_changed = true;
    }
    if (!interval_changed && !alerts_changed && !timeout_changed) return;

    const bool was_running = runtime && runtime->controller->running();
    stop_runtime_locked();
    try {
        if (timeout_changed) storage->set_all_timeouts(target_timeout);
        interval_ms.store(interval.count(), std::memory_order_release);
        alert_config = alerts;
        if (timeout_changed) {
            std::lock_guard state_lock(state_mutex);
            catalog.replace_all(std::move(candidate));
        }
    } catch (...) {
        if (was_running) {
            try {
                start_monitor_locked();
            } catch (...) {
            }
        }
        throw;
    }
    if (was_running) start_monitor_locked();
    else publish_idle_locked();
}

MonitoringSession::MonitoringSession(MonitoringSessionConfig config)
    : mailbox_(), impl_(std::make_unique<Impl>(std::move(config), mailbox_)) {}

MonitoringSession::~MonitoringSession() {
    if (!impl_) return;
    try {
        shutdown();
    } catch (...) {
    }
}

bool MonitoringSession::start() {
    std::lock_guard lock(impl_->lifecycle_mutex);
    impl_->ensure_external_command("start");
    impl_->ensure_open();
    if (impl_->runtime) {
        if (impl_->runtime->controller->running()) return false;
        impl_->stop_runtime_locked();
    }
    impl_->start_monitor_locked();
    return true;
}

void MonitoringSession::stop() noexcept {
    if (!impl_) return;
    if (impl_->worker_thread_id.load(std::memory_order_acquire) == std::this_thread::get_id()) {
        auto* runtime = impl_->callback_runtime.load(std::memory_order_acquire);
        if (runtime) runtime->controller->stop();
        return;
    }
    try {
        std::lock_guard lock(impl_->lifecycle_mutex);
        impl_->stop_runtime_locked();
    } catch (...) {
    }
}

bool MonitoringSession::running() const noexcept {
    return impl_ && impl_->running.load(std::memory_order_acquire);
}

bool MonitoringSession::shutdown() noexcept {
    if (!impl_) return true;
    if (impl_->worker_thread_id.load(std::memory_order_acquire) == std::this_thread::get_id()) {
        auto* runtime = impl_->callback_runtime.load(std::memory_order_acquire);
        if (runtime) runtime->controller->stop();
        return false;
    }
    try {
        std::lock_guard lock(impl_->lifecycle_mutex);
        impl_->shutdown_locked();
        return true;
    } catch (...) {
        return false;
    }
}

bool MonitoringSession::is_shutdown() const noexcept {
    return !impl_ || impl_->shutdown_flag.load(std::memory_order_acquire);
}

void MonitoringSession::add_target(Target target) {
    impl_->ensure_external_command("add_target");
    std::lock_guard lock(impl_->lifecycle_mutex);
    impl_->ensure_open();
    impl_->add_target_locked(std::move(target));
}

void MonitoringSession::edit_target(const Target& updated) {
    impl_->ensure_external_command("edit_target");
    std::lock_guard lock(impl_->lifecycle_mutex);
    impl_->ensure_open();
    impl_->edit_target_locked(updated);
}

bool MonitoringSession::remove_target(std::string_view id) {
    impl_->ensure_external_command("remove_target");
    std::lock_guard lock(impl_->lifecycle_mutex);
    impl_->ensure_open();
    return impl_->remove_target_locked(id);
}

bool MonitoringSession::set_enabled(std::string_view id, bool enabled) {
    impl_->ensure_external_command("set_enabled");
    std::lock_guard lock(impl_->lifecycle_mutex);
    impl_->ensure_open();
    return impl_->set_enabled_locked(id, enabled);
}

void MonitoringSession::set_interval(std::chrono::milliseconds interval) {
    impl_->ensure_external_command("set_interval");
    std::lock_guard lock(impl_->lifecycle_mutex);
    impl_->ensure_open();
    impl_->set_interval_locked(interval);
}

void MonitoringSession::apply_settings(std::chrono::milliseconds interval,
                                       std::chrono::milliseconds target_timeout,
                                       const AlertConfig& alerts) {
    impl_->ensure_external_command("apply_settings");
    std::lock_guard lock(impl_->lifecycle_mutex);
    impl_->ensure_open();
    impl_->apply_settings_locked(interval, target_timeout, alerts);
}

void MonitoringSession::set_alert_config(const AlertConfig& alerts) {
    impl_->ensure_external_command("set_alert_config");
    if (alerts.cooldown < std::chrono::milliseconds::zero() ||
        !std::isfinite(alerts.rules.packet_loss_percent) ||
        alerts.rules.packet_loss_percent < 0.0 || alerts.rules.packet_loss_percent > 100.0 ||
        alerts.rules.average_jitter < ProbeLatency{0}) {
        throw std::invalid_argument("invalid alert configuration");
    }
    std::scoped_lock lock(impl_->lifecycle_mutex, impl_->state_mutex);
    impl_->ensure_open();
    impl_->alert_config = alerts;
    if (impl_->runtime) impl_->runtime->alert_engine.set_config(alerts);
    impl_->publish_after_target_change_unlocked(impl_->runtime.get());
}

AlertConfig MonitoringSession::alert_config() const {
    std::lock_guard lock(impl_->lifecycle_mutex);
    return impl_->alert_config;
}

std::vector<Target> MonitoringSession::targets() const {
    const auto snapshot = mailbox_.latest_snapshot();
    if (!snapshot) return {};
    std::vector<Target> result;
    result.reserve(snapshot->targets.size());
    for (const auto& entry : snapshot->targets) result.push_back(entry.target);
    return result;
}

std::chrono::milliseconds MonitoringSession::interval() const noexcept {
    return std::chrono::milliseconds{impl_->interval_ms.load(std::memory_order_acquire)};
}

std::int64_t MonitoringSession::session_id() const noexcept {
    return impl_->session_id;
}

const std::filesystem::path& MonitoringSession::database_path() const noexcept {
    return impl_->database_path;
}
}
