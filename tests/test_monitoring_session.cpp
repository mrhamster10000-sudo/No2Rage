#include "mnm/app/monitoring_session.hpp"
#include "mnm/app/dashboard_model.hpp"
#include "mnm/infrastructure/history_reader.hpp"

#include <sqlite3.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <iostream>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace mnm;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

constexpr auto wait_limit = std::chrono::seconds{5};
constexpr auto base = std::chrono::steady_clock::time_point{std::chrono::hours{2}};

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

struct Scratch {
    fs::path dir = "session-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    Scratch() { check(fs::create_directory(dir), "scratch directory already exists"); }
    ~Scratch() {
        std::error_code ignored;
        fs::remove_all(dir, ignored);
    }
};

class ManualClock final : public MonitorClock {
public:
    explicit ManualClock(std::chrono::steady_clock::time_point start) : now_(start) {}

    std::chrono::steady_clock::time_point now() const override {
        std::lock_guard lock(mutex_);
        return now_;
    }

    bool wait_until(std::chrono::steady_clock::time_point deadline, std::stop_token stop) const override {
        std::unique_lock lock(mutex_);
        const std::size_t index = deadlines_.size();
        deadlines_.push_back(deadline);
        cv_.notify_all();
        cv_.wait(lock, stop, [&] { return released_ > index; });
        return !stop.stop_requested();
    }

    bool wait_for_deadline_count(std::size_t count) const {
        std::unique_lock lock(mutex_);
        return cv_.wait_for(lock, wait_limit, [&] { return deadlines_.size() >= count; });
    }

    std::size_t deadline_count() const {
        std::lock_guard lock(mutex_);
        return deadlines_.size();
    }

    std::vector<std::chrono::steady_clock::time_point> deadlines() const {
        std::lock_guard lock(mutex_);
        return deadlines_;
    }

    void release_wait(std::size_t index) {
        std::lock_guard lock(mutex_);
        released_ = index + 1;
        cv_.notify_all();
    }

private:
    mutable std::mutex mutex_;
    mutable std::condition_variable_any cv_;
    std::chrono::steady_clock::time_point now_;
    mutable std::vector<std::chrono::steady_clock::time_point> deadlines_;
    std::size_t released_ = 0;
};

class FakeProbeSource final : public ProbeSource {
public:
    using Handler = std::function<ProbeResult(const ProbeRequest&, std::stop_token)>;
    explicit FakeProbeSource(Handler handler) : handler_(std::move(handler)) {}
    ProbeResult probe(const ProbeRequest& request, std::stop_token stop) const override {
        return handler_(request, stop);
    }

private:
    Handler handler_;
};

// Blocks the first probe to one address so tests can mutate the live target
// catalog while that probe is genuinely in flight.
class GatedProbeSource final : public ProbeSource {
public:
    explicit GatedProbeSource(std::string blocked_address) : blocked_(std::move(blocked_address)) {}

    ProbeResult probe(const ProbeRequest& request, std::stop_token) const override {
        std::unique_lock lock(mutex_);
        requests_.push_back(request);
        if (request.target != blocked_) return ProbeResult{request.target, ProbeStatus::Success, 7ms};
        entered_ = true;
        cv_.notify_all();
        cv_.wait(lock, [&] { return released_; });
        return ProbeResult{request.target, ProbeStatus::Timeout};
    }

    bool wait_entered() const {
        std::unique_lock lock(mutex_);
        return cv_.wait_for(lock, wait_limit, [&] { return entered_; });
    }

    void release() {
        std::lock_guard lock(mutex_);
        released_ = true;
        cv_.notify_all();
    }

    std::size_t request_count(std::string_view address) const {
        std::lock_guard lock(mutex_);
        std::size_t count = 0;
        for (const auto& request : requests_) {
            if (request.target == address) ++count;
        }
        return count;
    }

private:
    std::string blocked_;
    mutable std::mutex mutex_;
    mutable std::condition_variable cv_;
    mutable bool entered_ = false;
    mutable bool released_ = false;
    mutable std::vector<ProbeRequest> requests_;
};

struct RawDb {
    sqlite3* db = nullptr;
    RawDb(const fs::path& file, int flags) {
        check(sqlite3_open_v2(file.string().c_str(), &db, flags, nullptr) == SQLITE_OK, "cannot open raw database");
    }
    ~RawDb() {
        if (db) sqlite3_close(db);
    }
    RawDb(const RawDb&) = delete;
    RawDb& operator=(const RawDb&) = delete;

    void exec(const char* sql) {
        char* message = nullptr;
        const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &message);
        const std::string error = message ? message : "raw SQL failed";
        sqlite3_free(message);
        if (rc != SQLITE_OK) throw std::runtime_error(error);
    }
    int scalar(const char* sql) {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            throw std::runtime_error(std::string("raw prepare failed for ") + sql + ": " + sqlite3_errmsg(db));
        }
        const int rc = sqlite3_step(stmt);
        const int result = rc == SQLITE_ROW ? sqlite3_column_int(stmt, 0) : -1;
        sqlite3_finalize(stmt);
        check(rc == SQLITE_ROW, "raw scalar failed");
        return result;
    }
};

// Drains the mailbox while waiting, retaining the newest snapshot and every
// discrete alert notice seen.
struct Collector {
    explicit Collector(MonitoringMailbox& mailbox_in) : mailbox(mailbox_in) {}

    void absorb(MonitoringMailboxUpdate update) {
        if (update.snapshot) {
            latest = std::move(*update.snapshot);
            has_latest = true;
        }
        for (auto& notice : update.alerts) alerts.push_back(std::move(notice));
    }

    bool wait_for(const std::function<bool(const MonitoringSnapshot&)>& predicate,
                  std::chrono::milliseconds timeout = wait_limit) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for (;;) {
            if (has_latest && predicate(latest)) return true;
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return has_latest && predicate(latest);
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
            MonitoringMailboxUpdate update;
            if (!mailbox.wait_take(update, remaining)) return has_latest && predicate(latest);
            absorb(std::move(update));
        }
    }

    MonitoringMailbox& mailbox;
    MonitoringSnapshot latest;
    bool has_latest = false;
    std::vector<MonitoringAlertNotice> alerts;
};

const TargetSnapshot* find_target(const MonitoringSnapshot& snapshot, std::string_view id) {
    for (const auto& target : snapshot.targets) {
        if (target.target.id == id) return &target;
    }
    return nullptr;
}

class RecordingSound final : public AlertSoundNotifier {
public:
    bool notify(const AlertEvent&) override {
        ++calls;
        threads.push_back(std::this_thread::get_id());
        if (throw_error) throw std::runtime_error("sound unavailable");
        return true;
    }
    std::atomic<int> calls{0};
    bool throw_error = false;
    std::vector<std::thread::id> threads;
};

class RecordingVisual final : public AlertVisualNotifier {
public:
    bool notify(const AlertEvent&) override {
        ++calls;
        threads.push_back(std::this_thread::get_id());
        return true;
    }
    int calls = 0;
    std::vector<std::thread::id> threads;
};

class ActionSound final : public AlertSoundNotifier {
public:
    bool notify(const AlertEvent& event) override {
        ++calls;
        if (action) action(event);
        return true;
    }
    int calls = 0;
    std::function<void(const AlertEvent&)> action;
};

class ThrowingDiagnosticEngine final : public DiagnosticEngine {
public:
    std::vector<DiagnosticFinding> process(const CycleEvent&, const MonitoringStatistics&) override {
        ++process_calls;
        throw std::runtime_error("diagnostic processing failure");
    }
    std::vector<DiagnosticFinding> findings() const override {
        ++findings_calls;
        throw std::runtime_error("diagnostic findings failure");
    }
    std::atomic<int> process_calls{0};
    mutable std::atomic<int> findings_calls{0};
};

template <class Exception, class Function>
void expect_throws(Function&& function, const char* why) {
    bool threw = false;
    try {
        function();
    } catch (const Exception&) {
        threw = true;
    }
    check(threw, why);
}

bool same_alert_config(const AlertConfig& left, const AlertConfig& right) {
    return left.cooldown == right.cooldown && left.sound_enabled == right.sound_enabled &&
           left.visual_enabled == right.visual_enabled &&
           left.rules.consecutive_timeouts == right.rules.consecutive_timeouts &&
           left.rules.packet_loss_percent == right.rules.packet_loss_percent &&
           left.rules.average_jitter == right.rules.average_jitter &&
           left.rules.connection_recovery == right.rules.connection_recovery;
}

void test_mailbox_coalesces_snapshots_and_keeps_alerts() {
    MonitoringMailbox mailbox;
    check(!mailbox.try_take().has_value() && !mailbox.latest_snapshot().has_value(),
          "empty mailbox must have no data");
    {
        MonitoringMailboxUpdate update;
        check(!mailbox.wait_take(update, 1ms), "empty mailbox wait must time out");
    }

    for (int i = 1; i <= 3; ++i) {
        MonitoringSnapshot snapshot;
        snapshot.session_id = 7;
        snapshot.cycles_completed = static_cast<std::uint64_t>(i);
        mailbox.publish_snapshot(snapshot);
        check(mailbox.has_pending_snapshot(), "snapshot not pending");
    }
    AlertEvent first;
    first.target_id = "a";
    first.message = "first";
    AlertEvent second;
    second.target_id = "b";
    second.message = "second";
    mailbox.publish_alert({1, first});
    mailbox.publish_alert({2, second});
    check(mailbox.pending_alert_count() == 2, "pending alert count mismatch");

    auto update = mailbox.try_take();
    check(update.has_value() && update->snapshot.has_value(), "mailbox update missing");
    check(update->snapshot->cycles_completed == 3 && update->snapshot->sequence == 3,
          "mailbox must coalesce to the newest snapshot and assign increasing sequences");
    check(update->alerts.size() == 2 && update->alerts[0].sequence == 1 &&
              update->alerts[0].alert.message == "first" && update->alerts[1].sequence == 2 &&
              update->alerts[1].alert.message == "second",
          "discrete alerts must remain ordered and complete");
    check(!mailbox.try_take().has_value(), "drain must consume pending data");
    check(!mailbox.has_pending_snapshot() && mailbox.pending_alert_count() == 0,
          "mailbox not empty after drain");
    check(mailbox.latest_snapshot() && mailbox.latest_snapshot()->cycles_completed == 3,
          "latest snapshot must remain available after drain");

    auto copy = *mailbox.latest_snapshot();
    copy.cycles_completed = 99;
    check(mailbox.latest_snapshot()->cycles_completed == 3, "returned snapshots must be immutable copies");

    mailbox.publish_snapshot(MonitoringSnapshot{});
    mailbox.publish_alert({3, first});
    std::thread producer([&] {
        std::this_thread::sleep_for(20ms);
        mailbox.publish_alert({4, second});
    });
    MonitoringMailboxUpdate first_wait;
    check(mailbox.wait_take(first_wait, wait_limit), "wait_take did not wake");
    check(first_wait.snapshot && first_wait.snapshot->sequence == 4 && first_wait.alerts.size() == 1 &&
              first_wait.alerts[0].sequence == 3,
          "wait_take returned wrong first batch");
    // Reusing the output object must not leak the previous batch's snapshot.
    check(mailbox.wait_take(first_wait, wait_limit), "wait_take missed later alert");
    check(!first_wait.snapshot && first_wait.alerts.size() == 1 && first_wait.alerts[0].sequence == 4,
          "alert-only batch mismatch or stale snapshot leaked");
    producer.join();
    MonitoringMailboxUpdate timeout_update;
    check(!mailbox.wait_take(timeout_update, 5ms), "empty wait_take must time out");
}

void test_lifecycle_snapshots_alerts_and_diagnostics() {
    Scratch scratch;
    const auto db = scratch.dir / "session.db";
    ManualClock clock{base};
    std::atomic<int> a_calls{0};
    FakeProbeSource source([&](const ProbeRequest& request, std::stop_token) {
        if (request.target == "192.0.2.1") {
            const int call = ++a_calls;
            if (call <= 2) return ProbeResult{request.target, ProbeStatus::Timeout};
            return ProbeResult{request.target, ProbeStatus::Success, 20ms};
        }
        return ProbeResult{request.target, ProbeStatus::Success, 25ms};
    });
    RecordingSound sound;
    sound.throw_error = true;
    MonitoringSessionConfig config;
    config.database_path = db;
    config.interval = 250ms;
    config.probe_source = &source;
    config.clock = &clock;
    config.alert_sound = &sound;
    config.alerts.sound_enabled = true;
    config.alerts.visual_enabled = false;
    config.alerts.cooldown = 0ms;
    config.alerts.rules.consecutive_timeouts = 2;
    config.alerts.rules.packet_loss_percent = 0.0;
    config.alerts.rules.average_jitter = ProbeLatency{0};
    config.alerts.rules.connection_recovery = true;

    MonitoringSession session(config);
    check(!session.running(), "session must not run initially");
    const auto initial = session.latest_snapshot();
    check(initial && initial->state == MonitoringRunState::Stopped && initial->session_id > 0 &&
              initial->targets.size() == 2,
          "initial snapshot mismatch");
    for (const auto& target : session.targets()) check(session.remove_target(target.id), "cannot remove default target");
    const Target a{"a", "Alpha", "192.0.2.1", true, 300ms};
    const Target b{"b", "Beta", "192.0.2.2", true, 300ms};
    session.add_target(a);
    session.add_target(b);

    Collector collected(session.mailbox());
    check(session.start(), "start failed");
    check(session.running(), "session should be running");
    check(!session.start(), "duplicate start must return false");
    check(clock.wait_for_deadline_count(1), "cycle 1 did not finish");
    check(collected.wait_for([](const MonitoringSnapshot& s) {
              return s.state == MonitoringRunState::Running && s.cycles_completed == 1;
          }),
          "cycle 1 snapshot missing");
    {
        const auto& snapshot = collected.latest;
        check(snapshot.session_id == session.session_id() && snapshot.interval == 250ms &&
                  snapshot.total_alerts == 0 && snapshot.delivery_failures == 0 &&
                  snapshot.diagnostic_failures == 0 && snapshot.last_cycle_id &&
                  *snapshot.last_cycle_id == 1 && snapshot.last_cycle_utc.has_value(),
              "cycle 1 snapshot metadata mismatch");
        const auto* ta = find_target(snapshot, "a");
        const auto* tb = find_target(snapshot, "b");
        check(ta && tb, "cycle 1 target snapshots missing");
        check(ta->status == ConnectionStatus::Offline && ta->statistics.attempted == 1 &&
                  ta->statistics.successful == 0 && ta->statistics.packet_loss_percent == 100.0 &&
                  ta->last_probe && ta->last_probe->status == ProbeStatus::Timeout &&
                  !ta->last_probe->latency,
              "target a cycle 1 statistics/status/last-probe mismatch");
        check(tb->status == ConnectionStatus::Online && tb->statistics.attempted == 1 &&
                  tb->statistics.successful == 1 && tb->last_probe &&
                  tb->last_probe->status == ProbeStatus::Success && tb->last_probe->latency &&
                  *tb->last_probe->latency == std::chrono::milliseconds{25},
              "target b cycle 1 statistics/status/last-probe mismatch");
        check(snapshot.diagnostics.empty(), "single failure must not create a diagnostic");
    }

    clock.release_wait(0);
    check(clock.wait_for_deadline_count(2), "cycle 2 did not finish");
    check(collected.wait_for([](const MonitoringSnapshot& s) {
              return s.cycles_completed == 2 && s.recent_alerts.size() == 1;
          }),
          "cycle 2 alert/snapshot missing");
    {
        const auto& snapshot = collected.latest;
        check(snapshot.total_alerts == 1 && snapshot.recent_alerts[0].sequence == 1 &&
                  snapshot.recent_alerts[0].alert.type == AlertType::ConsecutiveTimeouts &&
                  snapshot.notification_failures == 1 && snapshot.alert_failures == 0,
              "cycle 2 alert state mismatch");
        check(collected.alerts.size() == 1 && collected.alerts[0].alert.target_id == "a",
              "cycle 2 discrete alert missing");
        bool active_connectivity = false;
        for (const auto& finding : snapshot.diagnostics) {
            if (finding.category == DiagnosticCategory::TargetConnectivity &&
                finding.scope_id == "a" && finding.state == DiagnosticState::Active) {
                active_connectivity = true;
            }
        }
        check(active_connectivity, "cycle 2 active connectivity diagnostic missing");
        const auto* ta = find_target(snapshot, "a");
        check(ta && ta->statistics.timeouts == 2 && ta->statistics.attempted == 2,
              "target a timeout counts mismatch");
    }

    clock.release_wait(1);
    check(clock.wait_for_deadline_count(3), "cycle 3 did not finish");
    check(collected.wait_for([](const MonitoringSnapshot& s) {
              return s.cycles_completed == 3 && s.recent_alerts.size() == 2;
          }),
          "cycle 3 alert/snapshot missing");
    {
        const auto& snapshot = collected.latest;
        check(snapshot.recent_alerts[0].alert.type == AlertType::ConsecutiveTimeouts &&
                  snapshot.recent_alerts[1].alert.type == AlertType::ConnectionRecovery &&
                  snapshot.recent_alerts[1].sequence == 2 && snapshot.total_alerts == 2 &&
                  snapshot.notification_failures == 2,
              "cycle 3 recovery alert state mismatch");
        check(collected.alerts.size() == 2 && sound.calls >= 2, "recovery alert was not delivered reliably");
        const auto* ta = find_target(snapshot, "a");
        check(ta && ta->status == ConnectionStatus::Online && ta->statistics.attempted == 3 &&
                  ta->statistics.successful == 1 && ta->statistics.timeouts == 2,
              "target a cycle 3 statistics mismatch");
        bool cleared_connectivity = false;
        bool recovery_finding = false;
        for (const auto& finding : snapshot.diagnostics) {
            if (finding.category == DiagnosticCategory::TargetConnectivity &&
                finding.scope_id == "a" && finding.state == DiagnosticState::Cleared) {
                cleared_connectivity = true;
            }
            if (finding.category == DiagnosticCategory::ConnectivityRecovery &&
                finding.scope_id == "a" && finding.state == DiagnosticState::Active) {
                recovery_finding = true;
            }
        }
        check(cleared_connectivity && recovery_finding, "cycle 3 diagnostic transitions missing");
    }

    session.stop();
    check(!session.running(), "stop must clear running state");
    session.stop();
    const auto stopped = session.latest_snapshot();
    check(stopped && stopped->state == MonitoringRunState::Stopped && stopped->cycles_completed == 3 &&
              stopped->session_id == session.session_id(),
          "stopped snapshot must preserve final run state");
    const auto* final_a = find_target(*stopped, "a");
    check(final_a && final_a->statistics.attempted == 3 && final_a->status == ConnectionStatus::Online,
          "stopped snapshot lost final statistics");

    check(session.shutdown(), "shutdown failed");
    check(session.is_shutdown(), "shutdown flag missing");
    check(session.shutdown(), "repeated shutdown must succeed");
    expect_throws<std::logic_error>([&] { session.start(); }, "start after shutdown must throw");
    expect_throws<std::logic_error>([&] { session.add_target(Target{"c", "C", "192.0.2.3"}); },
                                    "target change after shutdown must throw");

    RawDb verify(db, SQLITE_OPEN_READONLY);
    check(verify.scalar("PRAGMA user_version") == 5, "schema version changed");
    check(verify.scalar("SELECT count(*) FROM app_sessions") == 1, "session row count mismatch");
    check(verify.scalar("SELECT count(*) FROM app_sessions WHERE clean=1 AND end_utc_ms IS NOT NULL") == 1,
          "session was not closed cleanly");
    check(verify.scalar("SELECT count(*) FROM monitor_cycles") == 3, "stored cycle count mismatch");
    check(verify.scalar("SELECT count(*) FROM probe_results") == 6, "stored probe result count mismatch");
    HistoryReader reader(db);
    check(reader.load_samples().size() == 6, "history sample count mismatch");
}

void test_target_commands_apply_live_without_restart() {
    Scratch scratch;
    const auto db = scratch.dir / "targets.db";
    ManualClock clock{base};
    std::atomic<int> probes_at_2{0};
    std::atomic<int> probes_at_22{0};
    FakeProbeSource source([&](const ProbeRequest& request, std::stop_token) {
        if (request.target == "192.0.2.2") ++probes_at_2;
        if (request.target == "192.0.2.22") ++probes_at_22;
        return ProbeResult{request.target, ProbeStatus::Success, 5ms};
    });
    MonitoringSessionConfig config;
    config.database_path = db;
    config.interval = 250ms;
    config.probe_source = &source;
    config.clock = &clock;
    config.alerts.sound_enabled = false;
    config.alerts.visual_enabled = false;
    config.alerts.rules.consecutive_timeouts = 0;
    config.alerts.rules.packet_loss_percent = 0.0;
    config.alerts.rules.average_jitter = ProbeLatency{0};
    config.alerts.rules.connection_recovery = false;

    MonitoringSession session(config);
    for (const auto& target : session.targets()) check(session.remove_target(target.id), "cannot remove default target");
    const Target a{"a", "Alpha", "192.0.2.1", true, 300ms};
    const Target b{"b", "Beta", "192.0.2.2", true, 300ms};
    session.add_target(a);
    Collector collected(session.mailbox());
    check(session.start(), "start failed");
    check(clock.wait_for_deadline_count(1), "cycle 1 did not finish");
    check(collected.wait_for([](const MonitoringSnapshot& s) { return s.cycles_completed == 1; }),
          "cycle 1 snapshot missing");

    // Validation failures must not stop or restart the running monitor.
    expect_throws<std::invalid_argument>(
        [&] { session.add_target(Target{"bad", "Bad", "999.1.1.1"}); }, "invalid target must be rejected");
    expect_throws<std::out_of_range>(
        [&] { session.edit_target(Target{"unknown", "Unknown", "192.0.2.99"}); }, "unknown edit must throw");
    check(session.running() && clock.deadline_count() == 1, "invalid target command interrupted monitoring");

    // Adding a target while running does not restart the worker or reset
    // cycle counters/statistics; the new target is picked up next cycle.
    session.add_target(b);
    check(session.running() && clock.deadline_count() == 1, "target add restarted the monitor");
    check(collected.wait_for([&](const MonitoringSnapshot& s) {
              const auto* ta = find_target(s, "a");
              const auto* tb = find_target(s, "b");
              return s.state == MonitoringRunState::Running && s.cycles_completed == 1 && ta && tb &&
                     ta->statistics.attempted == 1 && tb->statistics.attempted == 0;
          }),
          "target add was not applied live");
    {
        RawDb verify(db, SQLITE_OPEN_READONLY);
        check(verify.scalar("SELECT count(*) FROM targets") == 2, "target add was not persisted");
    }

    clock.release_wait(0);
    check(clock.wait_for_deadline_count(2), "cycle 2 did not finish");
    check(collected.wait_for([&](const MonitoringSnapshot& s) {
              const auto* ta = find_target(s, "a");
              const auto* tb = find_target(s, "b");
              return s.cycles_completed == 2 && s.last_cycle_id && *s.last_cycle_id == 2 && ta && tb &&
                     ta->statistics.attempted == 2 && tb->statistics.attempted == 1;
          }),
          "added target was not probed in the same running session");
    check(probes_at_2.load() == 1, "new target probed wrong number of times");

    // Disabling stops new probes immediately, keeps historical runtime stats,
    // and does not restart or drop the cycle counter.
    check(session.set_enabled("b", false), "disable target failed");
    check(clock.deadline_count() == 2 && session.running(), "disable restarted the monitor");
    check(collected.wait_for([&](const MonitoringSnapshot& s) {
              const auto* tb = find_target(s, "b");
              return s.cycles_completed == 2 && tb && !tb->target.enabled && tb->statistics.attempted == 1;
          }),
          "disabled target snapshot mismatch");
    clock.release_wait(1);
    check(clock.wait_for_deadline_count(3), "cycle 3 did not finish");
    check(collected.wait_for([&](const MonitoringSnapshot& s) {
              const auto* ta = find_target(s, "a");
              const auto* tb = find_target(s, "b");
              return s.cycles_completed == 3 && ta && tb && ta->statistics.attempted == 3 &&
                     tb->statistics.attempted == 1;
          }),
          "disabled target was probed after disable");
    check(probes_at_2.load() == 1, "disabled target received a new probe");

    // Editing resets only the edited target's runtime statistics and persists
    // the new definition without restarting monitoring.
    const Target b_edited{"b", "Beta Edited", "192.0.2.22", false, 200ms};
    session.edit_target(b_edited);
    check(clock.deadline_count() == 3 && session.running(), "edit restarted the monitor");
    check(collected.wait_for([&](const MonitoringSnapshot& s) {
              const auto* ta = find_target(s, "a");
              const auto* tb = find_target(s, "b");
              return s.cycles_completed == 3 && ta && tb && ta->statistics.attempted == 3 &&
                     tb->target.display_name == "Beta Edited" && tb->target.ipv4 == "192.0.2.22" &&
                     tb->statistics.attempted == 0 && !tb->last_probe;
          }),
          "edited target snapshot mismatch");
    {
        RawDb verify(db, SQLITE_OPEN_READONLY);
        check(verify.scalar("SELECT count(*) FROM targets WHERE id='b' AND name='Beta Edited' "
                            "AND ipv4='192.0.2.22' AND timeout_ms=200") == 1,
              "target edit was not persisted");
    }

    // Enabling resumes probing the edited definition on the next cycle.
    check(session.set_enabled("b", true), "enable target failed");
    check(clock.deadline_count() == 3 && session.running(), "enable restarted the monitor");
    clock.release_wait(2);
    check(clock.wait_for_deadline_count(4), "cycle 4 did not finish");
    check(collected.wait_for([&](const MonitoringSnapshot& s) {
              const auto* ta = find_target(s, "a");
              const auto* tb = find_target(s, "b");
              return s.cycles_completed == 4 && ta && tb && ta->statistics.attempted == 4 &&
                     tb->target.enabled && tb->statistics.attempted == 1;
          }),
          "re-enabled target was not probed in the same running session");
    check(probes_at_2.load() == 1 && probes_at_22.load() == 1,
          "re-enabled target did not probe its edited address");

    // Removing a target while running drops it (and its runtime stats) from the
    // next snapshot without restarting the worker.
    check(session.remove_target("b"), "target removal failed");
    check(clock.deadline_count() == 4 && session.running(), "removal restarted the monitor");
    check(collected.wait_for([](const MonitoringSnapshot& s) {
              return s.cycles_completed == 4 && s.targets.size() == 1 && s.targets[0].target.id == "a";
          }),
          "removed target still present in snapshot");
    clock.release_wait(3);
    check(clock.wait_for_deadline_count(5), "cycle 5 did not finish");
    check(collected.wait_for([&](const MonitoringSnapshot& s) {
              const auto* ta = find_target(s, "a");
              return s.cycles_completed == 5 && s.targets.size() == 1 && ta &&
                     ta->statistics.attempted == 5;
          }),
          "removed target was probed or cycle counter reset");
    check(probes_at_2.load() == 1 && probes_at_22.load() == 1, "removed target was probed");
    check(!session.remove_target("missing"), "unknown removal must return false");
    check(clock.deadline_count() == 5 && session.running(), "unknown removal interrupted monitoring");

    // Interval changes keep their documented restart behavior.
    const std::size_t before_interval = clock.deadline_count();
    session.set_interval(500ms);
    check(session.interval() == 500ms && session.running(), "interval change failed");
    check(clock.wait_for_deadline_count(before_interval + 1), "interval change did not restart monitor");
    check(collected.wait_for([](const MonitoringSnapshot& s) {
              return s.interval == 500ms && s.cycles_completed == 1 && s.targets.size() == 1;
          }),
          "interval snapshot mismatch");
    check(clock.deadlines().back() == base + 500ms, "new interval deadline mismatch");
    expect_throws<std::invalid_argument>([&] { session.set_interval(0ms); },
                                         "zero interval must be rejected");
    check(session.running() && session.interval() == 500ms, "invalid interval interrupted monitoring");

    session.stop();
    check(session.shutdown(), "shutdown failed");
    RawDb verify(db, SQLITE_OPEN_READONLY);
    check(verify.scalar("PRAGMA user_version") == 5, "schema version changed");
    check(verify.scalar("SELECT count(*) FROM app_sessions") == 1, "target commands created extra sessions");
    check(verify.scalar("SELECT count(*) FROM app_sessions WHERE clean=1 AND end_utc_ms IS NOT NULL") == 1,
          "target test session not closed cleanly");
    check(verify.scalar("SELECT count(*) FROM targets") == 1, "final target count mismatch");
    check(verify.scalar("SELECT count(*) FROM targets WHERE id='a'") == 1, "final target row mismatch");
    // 5 live cycles plus 1 cycle from the controller restarted by set_interval.
    check(verify.scalar("SELECT count(*) FROM monitor_cycles") == 6, "stored cycle count mismatch");
    check(verify.scalar("SELECT count(DISTINCT cycle_id) FROM monitor_cycles") == 6,
          "cycle IDs repeated within the same database session");
    check(verify.scalar("SELECT count(*) FROM probe_results") == 8,
          "stored probe results must match accepted live cycle outcomes");
}

void test_alert_config_applies_live_without_restart_or_cycle_reset() {
    Scratch scratch;
    const auto db = scratch.dir / "alert-config.db";
    ManualClock clock{base};
    std::atomic<int> a_calls{0};
    FakeProbeSource source([&](const ProbeRequest& request, std::stop_token) {
        const int call = ++a_calls;
        if (call <= 2 || call == 4) return ProbeResult{request.target, ProbeStatus::Timeout};
        return ProbeResult{request.target, ProbeStatus::Success, 7ms};
    });
    RecordingSound sound;
    RecordingVisual visual;
    MonitoringSessionConfig config;
    config.database_path = db;
    config.interval = 250ms;
    config.probe_source = &source;
    config.clock = &clock;
    config.alert_sound = &sound;
    config.alert_visual = &visual;
    config.alerts.rules.consecutive_timeouts = 2;
    config.alerts.rules.packet_loss_percent = 0.0;
    config.alerts.rules.average_jitter = ProbeLatency{0};
    config.alerts.rules.connection_recovery = true;
    config.alerts.cooldown = 60s;
    config.alerts.sound_enabled = true;
    config.alerts.visual_enabled = false;
    config.diagnostics.connectivity_failure_threshold = 0;
    config.diagnostics.simultaneous_failure_threshold = 0;
    config.diagnostics.high_packet_loss_percent = 0.0;
    config.diagnostics.high_jitter_threshold = ProbeLatency{0};
    config.diagnostics.high_latency_threshold = ProbeLatency{0};

    MonitoringSession session(config);
    for (const auto& target : session.targets()) check(session.remove_target(target.id), "cannot remove defaults");
    session.add_target(Target{"a", "Alpha", "192.0.2.1", true, 300ms});
    const auto session_id = session.session_id();
    Collector collected(session.mailbox());
    check(session.start() && clock.wait_for_deadline_count(1), "alert config test start failed");
    check(collected.wait_for([&](const MonitoringSnapshot& snapshot) {
              return snapshot.state == MonitoringRunState::Running && snapshot.cycles_completed == 1 &&
                     snapshot.session_id == session_id && snapshot.last_cycle_id == std::optional<CycleId>{1};
          }),
          "initial alert config cycle missing");
    const auto* first_a = find_target(collected.latest, "a");
    check(first_a && first_a->statistics.attempted == 1 && first_a->statistics.timeouts == 1 &&
              collected.latest.total_alerts == 0 && sound.calls.load() == 0 && visual.calls == 0,
          "initial offline state or notification fixture mismatch");

    AlertConfig visual_alert = session.alert_config();
    visual_alert.rules.consecutive_timeouts = 1;
    visual_alert.cooldown = 30s;
    visual_alert.sound_enabled = false;
    visual_alert.visual_enabled = true;
    const auto sequence_before_config = session.latest_snapshot()->sequence;
    const std::size_t deadlines_before_config = clock.deadline_count();
    session.set_alert_config(visual_alert);
    check(same_alert_config(session.alert_config(), visual_alert), "live alert configuration was not applied");
    check(session.running() && session.session_id() == session_id &&
              clock.deadline_count() == deadlines_before_config,
          "live alert configuration restarted the worker or changed the session");
    check(collected.wait_for([&](const MonitoringSnapshot& snapshot) {
              return snapshot.sequence > sequence_before_config && snapshot.session_id == session_id &&
                     snapshot.cycles_completed == 1 && snapshot.last_cycle_id == std::optional<CycleId>{1};
          }),
          "live alert configuration did not publish a continuity-preserving snapshot");
    const auto* reconfigured_a = find_target(collected.latest, "a");
    check(reconfigured_a && reconfigured_a->statistics.attempted == 1 &&
              reconfigured_a->statistics.timeouts == 1 && collected.latest.total_alerts == 0,
          "live alert configuration reset cycle statistics or alert history");

    // The lowered timeout threshold and switched notification channel must take
    // effect in this already-running worker, not only in the stored configuration.
    clock.release_wait(0);
    check(clock.wait_for_deadline_count(2), "cycle after live alert reconfiguration did not finish");
    check(collected.wait_for([&](const MonitoringSnapshot& snapshot) {
              return snapshot.cycles_completed == 2 && snapshot.total_alerts == 1;
          }),
          "live-configured timeout alert was not emitted");
    check(session.running() && session.session_id() == session_id &&
              collected.latest.last_cycle_id == std::optional<CycleId>{2} &&
              collected.alerts.size() == 1 && collected.alerts[0].sequence == 1 &&
              collected.latest.recent_alerts.size() == 1 &&
              collected.latest.recent_alerts[0].alert.type == AlertType::ConsecutiveTimeouts &&
              sound.calls.load() == 0 && visual.calls == 1 && visual.threads.size() == 1,
          "live-configured rules or notification channel were not used");

    AlertConfig sound_recovery = visual_alert;
    sound_recovery.rules.consecutive_timeouts = 3;
    sound_recovery.cooldown = 12s;
    sound_recovery.sound_enabled = true;
    sound_recovery.visual_enabled = false;
    const auto sequence_before_second_config = session.latest_snapshot()->sequence;
    const std::size_t deadlines_before_second_config = clock.deadline_count();
    session.set_alert_config(sound_recovery);
    check(same_alert_config(session.alert_config(), sound_recovery), "second live alert configuration was not applied");
    check(session.running() && session.session_id() == session_id &&
              clock.deadline_count() == deadlines_before_second_config,
          "second live alert configuration restarted the worker or changed the session");
    check(collected.wait_for([&](const MonitoringSnapshot& snapshot) {
              return snapshot.sequence > sequence_before_second_config && snapshot.session_id == session_id &&
                     snapshot.cycles_completed == 2 && snapshot.total_alerts == 1;
          }),
          "second live alert configuration lost cycle or alert continuity");
    const auto* second_a = find_target(collected.latest, "a");
    check(second_a && second_a->statistics.attempted == 2 && second_a->statistics.timeouts == 2,
          "second live alert configuration reset runtime statistics");

    const auto before_invalid = session.latest_snapshot();
    check(before_invalid.has_value(), "running snapshot missing before invalid alert configuration");
    const auto reject_invalid = [&](AlertConfig invalid, const char* why) {
        expect_throws<std::invalid_argument>([&] { session.set_alert_config(invalid); }, why);
        const auto current = session.latest_snapshot();
        check(same_alert_config(session.alert_config(), sound_recovery) && current &&
                  current->sequence == before_invalid->sequence && current->session_id == session_id &&
                  current->cycles_completed == 2 && current->last_cycle_id == std::optional<CycleId>{2} &&
                  current->total_alerts == 1 && session.running() &&
                  clock.deadline_count() == deadlines_before_second_config,
              "invalid alert configuration mutated or interrupted the running session");
    };
    AlertConfig bad = sound_recovery;
    bad.cooldown = -1ms;
    reject_invalid(bad, "negative live alert cooldown must throw");
    bad = sound_recovery;
    bad.rules.packet_loss_percent = 101.0;
    reject_invalid(bad, "out-of-range live packet loss must throw");
    bad = sound_recovery;
    bad.rules.packet_loss_percent = std::numeric_limits<double>::quiet_NaN();
    reject_invalid(bad, "NaN live packet loss must throw");
    bad = sound_recovery;
    bad.rules.average_jitter = -1ms;
    reject_invalid(bad, "negative live jitter threshold must throw");

    clock.release_wait(1);
    check(clock.wait_for_deadline_count(3), "recovery cycle after invalid configurations did not finish");
    check(collected.wait_for([&](const MonitoringSnapshot& snapshot) {
              return snapshot.cycles_completed == 3 && snapshot.total_alerts == 2;
          }),
          "offline recovery after live reconfiguration was not emitted");
    const auto* recovered_a = find_target(collected.latest, "a");
    check(recovered_a && recovered_a->statistics.attempted == 3 &&
              recovered_a->statistics.successful == 1 && recovered_a->statistics.timeouts == 2 &&
              collected.latest.last_cycle_id == std::optional<CycleId>{3} &&
              collected.latest.recent_alerts.size() == 2 &&
              collected.latest.recent_alerts[1].alert.type == AlertType::ConnectionRecovery &&
              sound.calls.load() == 1 && sound.threads.size() == 1 && visual.calls == 1 &&
              visual.threads.size() == 1 && sound.threads[0] == visual.threads[0] &&
              collected.latest.notification_failures == 0,
          "live configuration lost offline state, switched workers, or used the wrong notification channel");

    // The raised timeout threshold also applies without replacing the runtime.
    clock.release_wait(2);
    check(clock.wait_for_deadline_count(4), "continuity cycle after live alert configuration did not finish");
    check(collected.wait_for([](const MonitoringSnapshot& snapshot) { return snapshot.cycles_completed == 4; }),
          "post-recovery continuity snapshot missing");
    const auto* final_a = find_target(collected.latest, "a");
    check(final_a && final_a->statistics.attempted == 4 && final_a->statistics.successful == 1 &&
              final_a->statistics.timeouts == 3 && collected.latest.last_cycle_id == std::optional<CycleId>{4} &&
              collected.latest.total_alerts == 2 && collected.latest.recent_alerts.size() == 2 &&
              collected.alerts.size() == 2 && collected.alerts[0].sequence == 1 &&
              collected.alerts[1].sequence == 2 && sound.calls.load() == 1 && visual.calls == 1 &&
              session.running() && session.session_id() == session_id && clock.deadline_count() == 4 &&
              a_calls.load() == 4,
          "live alert configuration changed cycle continuity, alert sequences, or the active threshold");

    session.stop();
    check(!session.running(), "alert config test stop failed");
    const auto stopped = session.latest_snapshot();
    check(stopped && stopped->cycles_completed == 4 && stopped->session_id == session_id &&
              stopped->total_alerts == 2,
          "stop after live alert reconfiguration lost final state");
    check(session.shutdown(), "alert config test shutdown failed");
    RawDb verify(db, SQLITE_OPEN_READONLY);
    check(verify.scalar("SELECT count(*) FROM app_sessions") == 1 &&
              verify.scalar("SELECT count(*) FROM app_sessions WHERE clean=1 AND end_utc_ms IS NOT NULL") == 1 &&
              verify.scalar("SELECT count(*) FROM monitor_cycles") == 4 &&
              verify.scalar("SELECT count(DISTINCT cycle_id) FROM monitor_cycles") == 4 &&
              verify.scalar("SELECT count(DISTINCT session_fk) FROM monitor_cycles") == 1 &&
              verify.scalar("SELECT count(*) FROM probe_results") == 4,
          "live alert reconfiguration created a new session or broke stored cycle continuity");
}

void test_live_target_cleanup_preserves_history_and_unrelated_state() {
    Scratch scratch;
    const auto db = scratch.dir / "live-cleanup.db";
    ManualClock clock{base};
    std::atomic<int> a_calls{0};
    std::atomic<int> b_calls{0};
    std::atomic<int> c_calls{0};
    std::atomic<int> edited_c_calls{0};
    FakeProbeSource source([&](const ProbeRequest& request, std::stop_token) {
        if (request.target == "192.0.2.1") {
            const int call = ++a_calls;
            if (call == 1 || call == 3) return ProbeResult{request.target, ProbeStatus::Timeout};
            return ProbeResult{request.target, ProbeStatus::Success, 10ms};
        }
        if (request.target == "192.0.2.2") {
            ++b_calls;
            return ProbeResult{request.target, ProbeStatus::Success, 20ms};
        }
        if (request.target == "192.0.2.3") {
            ++c_calls;
            return ProbeResult{request.target, ProbeStatus::Success, 30ms};
        }
        ++edited_c_calls;
        return ProbeResult{request.target, ProbeStatus::Success, 12ms};
    });

    MonitoringSessionConfig config;
    config.database_path = db;
    config.interval = 250ms;
    config.probe_source = &source;
    config.clock = &clock;
    config.alerts.sound_enabled = false;
    config.alerts.visual_enabled = false;
    config.alerts.cooldown = 60s;
    config.alerts.rules.consecutive_timeouts = 1;
    config.alerts.rules.packet_loss_percent = 0.0;
    config.alerts.rules.average_jitter = ProbeLatency{0};
    config.alerts.rules.connection_recovery = true;
    config.diagnostics.connectivity_failure_threshold = 1;
    config.diagnostics.simultaneous_failure_threshold = 0;
    config.diagnostics.high_packet_loss_percent = 0.0;
    config.diagnostics.high_jitter_threshold = ProbeLatency{0};
    config.diagnostics.high_latency_threshold = 15ms;
    config.diagnostics.min_latency_successes = 1;

    MonitoringSession session(config);
    for (const auto& target : session.targets()) check(session.remove_target(target.id), "cannot remove defaults");
    session.add_target(Target{"a", "Alpha", "192.0.2.1", true, 300ms});
    session.add_target(Target{"b", "Beta", "192.0.2.2", true, 300ms});
    const auto session_id = session.session_id();

    DashboardModel model;
    check(model.apply(*session.latest_snapshot()), "initial stopped snapshot rejected");
    Collector collected(session.mailbox());
    auto has_target_finding = [](const MonitoringSnapshot& snapshot, std::string_view id) {
        return std::any_of(snapshot.diagnostics.begin(), snapshot.diagnostics.end(),
                           [&](const DiagnosticFinding& finding) { return finding.scope_id == id; });
    };
    auto has_active_finding = [&](const MonitoringSnapshot& snapshot, std::string_view id) {
        return std::any_of(snapshot.diagnostics.begin(), snapshot.diagnostics.end(),
                           [&](const DiagnosticFinding& finding) {
                               return finding.scope_id == id && finding.state == DiagnosticState::Active;
                           });
    };

    check(session.start(), "live cleanup test start failed");
    check(clock.wait_for_deadline_count(1), "live cleanup first cycle did not finish");
    check(collected.wait_for([](const MonitoringSnapshot& s) { return s.cycles_completed == 1; }),
          "live cleanup first snapshot missing");
    check(model.apply(collected.latest), "live cleanup first snapshot rejected by dashboard");
    const auto* initial_a = find_target(collected.latest, "a");
    const auto* initial_b = find_target(collected.latest, "b");
    check(initial_a && initial_b && initial_a->statistics.attempted == 1 &&
              initial_a->last_probe && initial_a->last_probe->status == ProbeStatus::Timeout &&
              initial_b->statistics.attempted == 1 && initial_b->statistics.successful == 1 &&
              has_active_finding(collected.latest, "a") && has_active_finding(collected.latest, "b"),
          "initial statistics/diagnostic fixtures missing");
    check(collected.latest.total_alerts == 1 && collected.alerts.size() == 1 &&
              collected.alerts[0].alert.type == AlertType::ConsecutiveTimeouts,
          "initial alert fixture missing");
    check(model.find_ping_history("a")->samples.size() == 1 &&
              model.find_ping_history("b")->samples.size() == 1,
          "initial chart history missing");
    const auto b_latency = initial_b->last_probe->latency;
    const auto samples_before_disable = HistoryReader(db).load_samples().size();
    check(samples_before_disable == 2, "initial stored samples missing");

    // An identical edit must not publish, clear diagnostics, reset statistics,
    // change alert state or invalidate the running cycle.
    const Target identical_a = initial_a->target;
    const auto sequence_before_noop = session.latest_snapshot()->sequence;
    session.edit_target(identical_a);
    check(session.latest_snapshot()->sequence == sequence_before_noop && session.running() &&
              clock.deadline_count() == 1 && has_active_finding(*session.latest_snapshot(), "a") &&
              find_target(*session.latest_snapshot(), "a")->statistics.attempted == 1,
          "identical edit was not a successful no-op");

    // Disabling preserves the disabled target's measured samples and alert
    // history, but removes its live diagnostics/alert-rule state immediately.
    check(session.set_enabled("a", false), "active disable failed");
    auto snapshot = session.latest_snapshot();
    auto* disabled_a = snapshot ? find_target(*snapshot, "a") : nullptr;
    auto* unchanged_b = snapshot ? find_target(*snapshot, "b") : nullptr;
    check(snapshot && snapshot->state == MonitoringRunState::Running && snapshot->cycles_completed == 1 &&
              snapshot->last_cycle_id == std::optional<CycleId>{1} && disabled_a && unchanged_b &&
              !disabled_a->target.enabled && disabled_a->statistics.attempted == 1 &&
              disabled_a->statistics.timeouts == 1 && disabled_a->last_probe &&
              disabled_a->last_probe->status == ProbeStatus::Timeout &&
              unchanged_b->statistics.attempted == 1 && unchanged_b->last_probe &&
              unchanged_b->last_probe->latency == b_latency && !has_target_finding(*snapshot, "a") &&
              has_active_finding(*snapshot, "b") && snapshot->total_alerts == 1 &&
              snapshot->recent_alerts.size() == 1 && collected.alerts.size() == 1,
          "disable cleanup changed history/unrelated state or left target diagnostics");
    check(model.apply(*snapshot) && model.active_target_count() == 1 &&
              model.find_ping_history("a")->samples.size() == 1 &&
              model.find_ping_history("b")->samples.size() == 1 &&
              HistoryReader(db).load_samples().size() == samples_before_disable,
          "disable changed live/stored sample history");
    check(session.running() && session.session_id() == session_id && clock.deadline_count() == 1,
          "disable restarted the session or worker");

    // A new target is visible/countable immediately but waits for the next
    // safely snapshotted cycle. Existing targets and histories stay intact.
    session.add_target(Target{"c", "Gamma", "192.0.2.3", true, 300ms});
    snapshot = session.latest_snapshot();
    const auto* added_c = snapshot ? find_target(*snapshot, "c") : nullptr;
    check(snapshot && snapshot->cycles_completed == 1 && snapshot->last_cycle_id == std::optional<CycleId>{1} &&
              added_c && added_c->statistics.attempted == 0 &&
              added_c->status == ConnectionStatus::Pending && !added_c->last_probe &&
              find_target(*snapshot, "a")->statistics.attempted == 1 &&
              find_target(*snapshot, "b")->statistics.attempted == 1 && session.running() &&
              clock.deadline_count() == 1,
          "active addition did not apply immediately without restarting monitoring");
    check(model.apply(*snapshot) && model.active_target_count() == 2 &&
              model.find_ping_history("a")->samples.size() == 1 &&
              model.find_ping_history("b")->samples.size() == 1 &&
              model.find_ping_history("c")->samples.empty(),
          "active addition changed unrelated history/live count incorrectly");

    clock.release_wait(0);
    check(clock.wait_for_deadline_count(2), "second live cleanup cycle did not finish");
    check(collected.wait_for([](const MonitoringSnapshot& s) { return s.cycles_completed == 2; }),
          "second live cleanup snapshot missing");
    check(model.apply(collected.latest), "second live cleanup dashboard snapshot rejected");
    const auto* cycle2_a = find_target(collected.latest, "a");
    const auto* cycle2_b = find_target(collected.latest, "b");
    const auto* cycle2_c = find_target(collected.latest, "c");
    check(cycle2_a && cycle2_b && cycle2_c && cycle2_a->statistics.attempted == 1 &&
              cycle2_b->statistics.attempted == 2 && cycle2_c->statistics.attempted == 1 &&
              cycle2_c->statistics.successful == 1 && collected.latest.last_cycle_id == std::optional<CycleId>{2} &&
              a_calls.load() == 1 && b_calls.load() == 2 && c_calls.load() == 1 &&
              !has_target_finding(collected.latest, "a"),
          "disabled target was probed or new target missed the next cycle");
    check(model.find_ping_history("a")->samples.size() == 1 &&
              model.find_ping_history("b")->samples.size() == 2 &&
              model.find_ping_history("c")->samples.size() == 1,
          "second cycle did not preserve/append the correct samples");

    // An enabled-only edit uses the same safe path: measured state is retained,
    // and the forgotten offline state must not create a stale recovery later.
    Target enabled_a = cycle2_a->target;
    enabled_a.enabled = true;
    session.edit_target(enabled_a);
    snapshot = session.latest_snapshot();
    const auto* enabled_a_entry = snapshot ? find_target(*snapshot, "a") : nullptr;
    check(enabled_a_entry && enabled_a_entry->target.enabled &&
              enabled_a_entry->statistics.attempted == 1 && enabled_a_entry->last_probe &&
              enabled_a_entry->last_probe->status == ProbeStatus::Timeout && session.running() &&
              clock.deadline_count() == 2,
          "enabled-only edit discarded runtime statistics/history");
    check(model.apply(*snapshot) && model.active_target_count() == 3 &&
              model.find_ping_history("a")->samples.size() == 1 &&
              model.find_ping_history("b")->samples.size() == 2,
          "enabled-only edit changed chart history/count incorrectly");

    clock.release_wait(1);
    check(clock.wait_for_deadline_count(3), "third live cleanup cycle did not finish");
    check(collected.wait_for([](const MonitoringSnapshot& s) { return s.cycles_completed == 3; }),
          "third live cleanup snapshot missing");
    check(model.apply(collected.latest), "third live cleanup dashboard snapshot rejected");
    check(a_calls.load() == 2 && find_target(collected.latest, "a")->statistics.successful == 1 &&
              collected.latest.total_alerts == 1 && collected.alerts.size() == 1 &&
              !has_target_finding(collected.latest, "a"),
          "forgotten alert/diagnostic state reappeared as a stale recovery");
    check(model.find_ping_history("a")->samples.size() == 2 &&
              model.find_ping_history("b")->samples.size() == 3 &&
              model.find_ping_history("c")->samples.size() == 2,
          "re-enabled target did not continue the existing sample history");

    // A real definition edit clears only that target's runtime diagnostic state.
    // Old SQLite samples remain; unrelated runtime/chart state is untouched.
    const auto samples_before_edit = HistoryReader(db).load_samples().size();
    session.edit_target(Target{"c", "Gamma Edited", "192.0.2.33", true, 200ms});
    snapshot = session.latest_snapshot();
    const auto* edited_c = snapshot ? find_target(*snapshot, "c") : nullptr;
    const auto* edit_a = snapshot ? find_target(*snapshot, "a") : nullptr;
    const auto* edit_b = snapshot ? find_target(*snapshot, "b") : nullptr;
    check(edited_c && edited_c->target.display_name == "Gamma Edited" &&
              edited_c->target.ipv4 == "192.0.2.33" && edited_c->statistics.attempted == 0 &&
              !edited_c->last_probe && edit_a && edit_b && edit_a->statistics.attempted == 2 &&
              edit_b->statistics.attempted == 3 && !has_target_finding(*snapshot, "c") &&
              has_active_finding(*snapshot, "b") && snapshot->total_alerts == 1 &&
              snapshot->recent_alerts.size() == 1 && HistoryReader(db).load_samples().size() == samples_before_edit,
          "reconfiguration cleanup lost unrelated/stored history or left target diagnostics");
    check(model.apply(*snapshot) && model.find_ping_history("a")->samples.size() == 2 &&
              model.find_ping_history("b")->samples.size() == 3,
          "reconfiguration changed unrelated chart history");

    clock.release_wait(2);
    check(clock.wait_for_deadline_count(4), "fourth live cleanup cycle did not finish");
    check(collected.wait_for([](const MonitoringSnapshot& s) { return s.cycles_completed == 4; }),
          "fourth live cleanup snapshot missing");
    check(model.apply(collected.latest), "fourth live cleanup dashboard snapshot rejected");
    check(edited_c_calls.load() == 1 && find_target(collected.latest, "c")->statistics.attempted == 1 &&
              a_calls.load() == 3 && find_target(collected.latest, "a")->statistics.timeouts == 2 &&
              collected.latest.total_alerts == 2 && collected.latest.recent_alerts.size() == 2 &&
              collected.alerts.size() == 2 && collected.latest.recent_alerts[1].alert.target_id == "a" &&
              collected.latest.recent_alerts[1].alert.type == AlertType::ConsecutiveTimeouts &&
              has_active_finding(collected.latest, "a"),
          "reconfigured target or forgotten cooldown/diagnostic state behaved incorrectly");

    const auto sequence_before_active_noop = session.latest_snapshot()->sequence;
    session.edit_target(find_target(collected.latest, "a")->target);
    check(session.latest_snapshot()->sequence == sequence_before_active_noop &&
              has_active_finding(*session.latest_snapshot(), "a") &&
              find_target(*session.latest_snapshot(), "a")->statistics.attempted == 3 &&
              collected.latest.total_alerts == 2,
          "identical edit cleared live diagnostic state or reset runtime statistics");

    // Active removal drops the target and its live diagnostic/alert state, not
    // prior stored samples or alert history, and does not disturb other targets.
    const auto stored_before_remove = HistoryReader(db).load_samples().size();
    check(session.remove_target("a"), "active removal failed");
    snapshot = session.latest_snapshot();
    const auto* removal_b = snapshot ? find_target(*snapshot, "b") : nullptr;
    const auto* removal_c = snapshot ? find_target(*snapshot, "c") : nullptr;
    check(snapshot && !find_target(*snapshot, "a") && removal_b && removal_c &&
              snapshot->state == MonitoringRunState::Running && snapshot->cycles_completed == 4 &&
              snapshot->last_cycle_id == std::optional<CycleId>{4} &&
              removal_b->statistics.attempted == 4 && removal_c->statistics.attempted == 1 &&
              !has_target_finding(*snapshot, "a") && has_active_finding(*snapshot, "b") &&
              snapshot->total_alerts == 2 && snapshot->recent_alerts.size() == 2 &&
              collected.alerts.size() == 2 && HistoryReader(db).load_samples().size() == stored_before_remove,
          "active removal lost stored/alert history or changed unrelated target state");
    check(model.apply(*snapshot) && model.active_target_count() == 2 && !model.find_ping_history("a") &&
              model.find_ping_history("b")->samples.size() == 4 &&
              model.find_ping_history("c")->samples.size() == 1,
          "active removal changed unrelated chart history/count incorrectly");
    check(session.running() && session.session_id() == session_id && clock.deadline_count() == 4,
          "active removal restarted the session or worker");

    clock.release_wait(3);
    check(clock.wait_for_deadline_count(5), "fifth live cleanup cycle did not finish");
    check(collected.wait_for([](const MonitoringSnapshot& s) { return s.cycles_completed == 5; }),
          "fifth live cleanup snapshot missing");
    check(model.apply(collected.latest), "fifth live cleanup dashboard snapshot rejected");
    check(!find_target(collected.latest, "a") && find_target(collected.latest, "b")->statistics.attempted == 5 &&
              find_target(collected.latest, "c")->statistics.attempted == 2 && a_calls.load() == 3 &&
              collected.latest.last_cycle_id == std::optional<CycleId>{5} && session.running() &&
              session.session_id() == session_id && model.active_target_count() == 2,
          "removed target was probed or cycle/session continuity was lost");

    session.stop();
    check(session.shutdown(), "live cleanup test shutdown failed");
    RawDb verify(db, SQLITE_OPEN_READONLY);
    check(verify.scalar("SELECT count(*) FROM monitor_cycles") == 5 &&
              verify.scalar("SELECT count(*) FROM probe_results") == 12 &&
              verify.scalar("SELECT count(*) FROM probe_results WHERE target_id='a'") == 3 &&
              verify.scalar("SELECT count(*) FROM targets") == 2 &&
              verify.scalar("SELECT count(*) FROM targets WHERE id='a'") == 0 &&
              HistoryReader(db).load_samples().size() == 12,
          "live target changes deleted stored samples or persisted incorrect target data");
}

void test_stale_inflight_results_are_discarded() {
    enum class Mutation { Delete, Edit, Disable, DisableThenEnable };
    const std::pair<Mutation, const char*> cases[] = {
        {Mutation::Delete, "delete-in-flight"},
        {Mutation::Edit, "edit-in-flight"},
        {Mutation::Disable, "disable-in-flight"},
        {Mutation::DisableThenEnable, "disable-enable-in-flight"},
    };
    for (const auto& [mutation, name] : cases) {
        Scratch scratch;
        const auto db = scratch.dir / "stale.db";
        ManualClock clock{base};
        GatedProbeSource source("192.0.2.1");
        RecordingSound sound;
        MonitoringSessionConfig config;
        config.database_path = db;
        config.interval = 250ms;
        config.probe_source = &source;
        config.clock = &clock;
        config.alert_sound = &sound;
        config.alerts.sound_enabled = true;
        config.alerts.visual_enabled = false;
        config.alerts.cooldown = 0ms;
        config.alerts.rules.consecutive_timeouts = 1;
        config.alerts.rules.packet_loss_percent = 0.0;
        config.alerts.rules.average_jitter = ProbeLatency{0};
        config.alerts.rules.connection_recovery = false;

        MonitoringSession session(config);
        for (const auto& target : session.targets())
            check(session.remove_target(target.id), "cannot remove default target");
        session.add_target(Target{"a", "Alpha", "192.0.2.1", true, 300ms});
        session.add_target(Target{"b", "Beta", "192.0.2.2", true, 300ms});
        Collector collected(session.mailbox());
        check(session.start(), "stale test start failed");
        check(source.wait_entered(), "blocked probe did not start");
        check(session.running() && clock.deadline_count() == 0,
              "cycle must still be in flight while the probe is blocked");

        switch (mutation) {
        case Mutation::Delete:
            check(session.remove_target("a"), "in-flight removal failed");
            check(!find_target(*session.latest_snapshot(), "a"), "removed target still visible immediately");
            break;
        case Mutation::Edit:
            session.edit_target(Target{"a", "Alpha Edited", "192.0.2.11", false, 200ms});
            break;
        case Mutation::Disable:
            check(session.set_enabled("a", false), "in-flight disable failed");
            break;
        case Mutation::DisableThenEnable:
            check(session.set_enabled("a", false), "in-flight disable failed");
            check(session.set_enabled("a", true), "in-flight re-enable failed");
            break;
        }
        check(session.running() && clock.deadline_count() == 0, "target mutation restarted the worker");

        source.release();
        check(clock.wait_for_deadline_count(1), "cycle with stale outcome did not finish");
        check(collected.wait_for([&](const MonitoringSnapshot& s) {
                  const auto* ta = find_target(s, "a");
                  const auto* tb = find_target(s, "b");
                  if (s.cycles_completed != 1 || s.last_cycle_id != std::optional<CycleId>{1} || !tb)
                      return false;
                  if (mutation == Mutation::Delete) return ta == nullptr && tb->statistics.attempted == 1;
                  if (!ta || ta->statistics.attempted != 0 || ta->status != ConnectionStatus::Pending ||
                      ta->last_probe.has_value()) {
                      return false;
                  }
                  if (mutation == Mutation::Edit) {
                      return ta->target.display_name == "Alpha Edited" &&
                             ta->target.ipv4 == "192.0.2.11" && !ta->target.enabled &&
                             tb->statistics.attempted == 1;
                  }
                  if (mutation == Mutation::Disable) {
                      return !ta->target.enabled && tb->statistics.attempted == 1;
                  }
                  return ta->target.enabled && tb->statistics.attempted == 1;
              }),
              "stale in-flight outcome leaked into the snapshot");
        check(collected.latest.total_alerts == 0 && collected.latest.recent_alerts.empty() &&
                  collected.alerts.empty() && sound.calls == 0,
              "stale timeout produced an alert");
        check(collected.latest.diagnostics.empty() && collected.latest.diagnostic_failures == 0,
              "stale timeout produced a diagnostic finding");
        check(collected.latest.total_alerts == 0 && collected.latest.last_error.empty(),
              "stale cycle left alert/error state");
        {
            const auto* tb = find_target(collected.latest, "b");
            check(tb && tb->statistics.successful == 1 && tb->statistics.attempted == 1 &&
                      tb->status == ConnectionStatus::Online && tb->last_probe &&
                      tb->last_probe->status == ProbeStatus::Success,
                  "current target in the same cycle was not recorded");
        }
        {
            RawDb verify(db, SQLITE_OPEN_READONLY);
            check(verify.scalar("SELECT count(*) FROM monitor_cycles") == 1,
                  "stale test stored wrong number of cycles");
            check(verify.scalar("SELECT count(*) FROM probe_results") == 1,
                  "stale outcome was persisted");
            check(verify.scalar("SELECT count(*) FROM probe_results WHERE target_id='a'") == 0,
                  "stale outcome stored for mutated target");
            check(verify.scalar("SELECT count(*) FROM probe_results WHERE target_id='b' AND status='Success'") == 1,
                  "current outcome was not persisted");
            check(verify.scalar("SELECT count(*) FROM targets WHERE id='a'") ==
                          (mutation == Mutation::Delete ? 0 : 1),
                  "mutation persistence mismatch");
        }

        // The live worker must remain healthy for the next cycle.
        clock.release_wait(0);
        check(clock.wait_for_deadline_count(2), "post-stale cycle did not finish");
        check(collected.wait_for([&](const MonitoringSnapshot& s) {
                  const auto* tb = find_target(s, "b");
                  return s.cycles_completed == 2 && s.last_cycle_id &&
                         *s.last_cycle_id == 2 && tb && tb->statistics.attempted == 2;
              }),
              "worker did not continue after discarding stale outcomes");
        check(source.request_count("192.0.2.1") ==
                  (mutation == Mutation::DisableThenEnable ? 2u : 1u),
              "mutated/deleted target must only be probed again when re-enabled");
        session.stop();
        check(session.shutdown(), "stale test shutdown failed");
    }
}

void test_identical_edit_keeps_inflight_result_current() {
    Scratch scratch;
    const auto db = scratch.dir / "identical-inflight.db";
    ManualClock clock{base};
    GatedProbeSource source("192.0.2.1");
    MonitoringSessionConfig config;
    config.database_path = db;
    config.interval = 250ms;
    config.probe_source = &source;
    config.clock = &clock;
    config.alerts.sound_enabled = false;
    config.alerts.visual_enabled = false;
    config.alerts.rules.consecutive_timeouts = 0;
    config.alerts.rules.packet_loss_percent = 0.0;
    config.alerts.rules.average_jitter = ProbeLatency{0};
    config.alerts.rules.connection_recovery = false;
    config.diagnostics.connectivity_failure_threshold = 0;
    config.diagnostics.simultaneous_failure_threshold = 0;
    config.diagnostics.high_packet_loss_percent = 0.0;
    config.diagnostics.high_jitter_threshold = ProbeLatency{0};
    config.diagnostics.high_latency_threshold = ProbeLatency{0};

    MonitoringSession session(config);
    for (const auto& target : session.targets()) check(session.remove_target(target.id), "cannot remove defaults");
    session.add_target(Target{"a", "Alpha", "192.0.2.1", true, 300ms});
    session.add_target(Target{"b", "Beta", "192.0.2.2", true, 300ms});
    const Target identical = find_target(*session.latest_snapshot(), "a")->target;
    Collector collected(session.mailbox());
    check(session.start() && source.wait_entered(), "identical in-flight test probe did not start");

    session.edit_target(identical);
    check(session.running() && clock.deadline_count() == 0, "identical edit interrupted an in-flight cycle");
    source.release();
    check(clock.wait_for_deadline_count(1), "cycle after identical edit did not finish");
    check(collected.wait_for([](const MonitoringSnapshot& s) { return s.cycles_completed == 1; }),
          "identical in-flight snapshot missing");
    const auto* a = find_target(collected.latest, "a");
    const auto* b = find_target(collected.latest, "b");
    check(a && b && a->statistics.attempted == 1 && a->statistics.timeouts == 1 && a->last_probe &&
              a->last_probe->status == ProbeStatus::Timeout && b->statistics.attempted == 1 &&
              collected.latest.last_cycle_id == std::optional<CycleId>{1},
          "identical edit discarded or corrupted an in-flight result");

    session.stop();
    check(session.shutdown(), "identical in-flight test shutdown failed");
    RawDb verify(db, SQLITE_OPEN_READONLY);
    check(verify.scalar("SELECT count(*) FROM monitor_cycles") == 1 &&
              verify.scalar("SELECT count(*) FROM probe_results") == 2,
          "identical edit stored an unexpected cycle/result count");
}

void test_all_disabled_can_add_and_enable_without_restart() {
    Scratch scratch;
    const auto db = scratch.dir / "all-disabled.db";
    ManualClock clock{base};
    std::atomic<int> a_calls{0};
    std::atomic<int> b_calls{0};
    FakeProbeSource source([&](const ProbeRequest& request, std::stop_token) {
        if (request.target == "192.0.2.1") ++a_calls;
        if (request.target == "192.0.2.2") ++b_calls;
        return ProbeResult{request.target, ProbeStatus::Success, 4ms};
    });
    MonitoringSessionConfig config;
    config.database_path = db;
    config.interval = 250ms;
    config.probe_source = &source;
    config.clock = &clock;
    config.alerts.sound_enabled = false;
    config.alerts.visual_enabled = false;
    config.alerts.rules.consecutive_timeouts = 0;
    config.alerts.rules.packet_loss_percent = 0.0;
    config.alerts.rules.average_jitter = ProbeLatency{0};
    config.alerts.rules.connection_recovery = false;
    config.diagnostics.simultaneous_failure_threshold = 0;
    config.diagnostics.high_packet_loss_percent = 0.0;
    config.diagnostics.high_jitter_threshold = ProbeLatency{0};
    config.diagnostics.high_latency_threshold = ProbeLatency{0};

    MonitoringSession session(config);
    for (const auto& target : session.targets()) check(session.remove_target(target.id), "cannot remove defaults");
    session.add_target(Target{"a", "Alpha", "192.0.2.1", true, 100ms});
    DashboardModel model;
    check(model.apply(*session.latest_snapshot()), "all-disabled initial snapshot rejected");
    Collector collected(session.mailbox());
    const auto session_id = session.session_id();
    check(session.start() && clock.wait_for_deadline_count(1), "all-disabled test start failed");
    check(collected.wait_for([](const MonitoringSnapshot& s) { return s.cycles_completed == 1; }) &&
              model.apply(collected.latest) && model.active_target_count() == 1,
          "all-disabled first cycle missing");

    check(session.set_enabled("a", false), "last enabled target could not be disabled");
    check(model.apply(*session.latest_snapshot()) && model.active_target_count() == 0 &&
              model.find_ping_history("a")->samples.size() == 1 && session.running() &&
              clock.deadline_count() == 1,
          "all-disabled state/count was not immediate or lost history");
    clock.release_wait(0);
    check(clock.wait_for_deadline_count(2), "empty monitoring cycle did not reach the next safe wait");
    check(session.latest_snapshot()->cycles_completed == 1 &&
              session.latest_snapshot()->last_cycle_id == std::optional<CycleId>{1} && a_calls.load() == 1,
          "all-disabled cycle probed or advanced cycle history");

    session.add_target(Target{"b", "Beta", "192.0.2.2", true, 100ms});
    auto snapshot = session.latest_snapshot();
    const auto* added_b = snapshot ? find_target(*snapshot, "b") : nullptr;
    check(snapshot && added_b && added_b->statistics.attempted == 0 && snapshot->cycles_completed == 1 &&
              model.apply(*snapshot) && model.active_target_count() == 1 &&
              model.find_ping_history("a")->samples.size() == 1 &&
              model.find_ping_history("b")->samples.empty() && session.running() &&
              clock.deadline_count() == 2,
          "adding an enabled target from all-disabled state did not apply safely");
    clock.release_wait(1);
    check(clock.wait_for_deadline_count(3), "cycle with target added from all-disabled state did not finish");
    check(collected.wait_for([](const MonitoringSnapshot& s) { return s.cycles_completed == 2; }) &&
              model.apply(collected.latest) && a_calls.load() == 1 && b_calls.load() == 1 &&
              find_target(collected.latest, "a")->statistics.attempted == 1 &&
              find_target(collected.latest, "b")->statistics.attempted == 1,
          "new target from all-disabled state was not eligible on the next safe cycle");

    check(session.set_enabled("b", false), "second all-disabled transition failed");
    check(model.apply(*session.latest_snapshot()) && model.active_target_count() == 0 &&
              model.find_ping_history("b")->samples.size() == 1,
          "second all-disabled transition lost count/history");
    clock.release_wait(2);
    check(clock.wait_for_deadline_count(4), "second empty cycle did not reach the next safe wait");
    check(session.latest_snapshot()->cycles_completed == 2 && a_calls.load() == 1 && b_calls.load() == 1,
          "second all-disabled cycle advanced or probed a disabled target");

    check(session.set_enabled("a", true), "enabling from all-disabled state failed");
    snapshot = session.latest_snapshot();
    check(snapshot && snapshot->cycles_completed == 2 && model.apply(*snapshot) &&
              model.active_target_count() == 1 && find_target(*snapshot, "a")->statistics.attempted == 1 &&
              find_target(*snapshot, "b")->statistics.attempted == 1 &&
              model.find_ping_history("a")->samples.size() == 1 &&
              model.find_ping_history("b")->samples.size() == 1 && session.running() &&
              clock.deadline_count() == 4,
          "enable from all-disabled state lost statistics/history or restarted monitoring");
    clock.release_wait(3);
    check(clock.wait_for_deadline_count(5), "enabled-from-all-disabled cycle did not finish");
    check(collected.wait_for([](const MonitoringSnapshot& s) { return s.cycles_completed == 3; }) &&
              model.apply(collected.latest) && a_calls.load() == 2 && b_calls.load() == 1 &&
              find_target(collected.latest, "a")->statistics.attempted == 2 &&
              find_target(collected.latest, "b")->statistics.attempted == 1 &&
              collected.latest.last_cycle_id == std::optional<CycleId>{3} &&
              model.active_target_count() == 1 && model.find_ping_history("a")->samples.size() == 2 &&
              model.find_ping_history("b")->samples.size() == 1 && session.running() &&
              session.session_id() == session_id,
          "all-disabled add/enable flow did not continue safely in the same session");

    session.stop();
    check(session.shutdown(), "all-disabled test shutdown failed");
    RawDb verify(db, SQLITE_OPEN_READONLY);
    check(verify.scalar("SELECT count(*) FROM monitor_cycles") == 3 &&
              verify.scalar("SELECT count(*) FROM probe_results") == 3 &&
              verify.scalar("SELECT count(*) FROM targets") == 2,
          "all-disabled flow stored unexpected cycle/target history");
}

void test_storage_and_diagnostic_failures_are_isolated() {
    Scratch scratch;
    const auto db = scratch.dir / "failures.db";
    ManualClock clock{base};
    FakeProbeSource source([](const ProbeRequest& request, std::stop_token) {
        return ProbeResult{request.target, ProbeStatus::Timeout};
    });
    ThrowingDiagnosticEngine diagnostics;
    MonitoringSessionConfig config;
    config.database_path = db;
    config.interval = 250ms;
    config.storage_busy_timeout = 20ms;
    config.probe_source = &source;
    config.clock = &clock;
    config.diagnostic_engine = &diagnostics;
    config.alerts.sound_enabled = false;
    config.alerts.visual_enabled = false;
    config.alerts.cooldown = 0ms;
    config.alerts.rules.consecutive_timeouts = 1;
    config.alerts.rules.packet_loss_percent = 0.0;
    config.alerts.rules.average_jitter = ProbeLatency{0};
    config.alerts.rules.connection_recovery = false;

    MonitoringSession session(config);
    for (const auto& target : session.targets()) check(session.remove_target(target.id), "cannot remove default target");
    session.add_target(Target{"a", "Alpha", "192.0.2.1", true, 100ms});
    {
        // Hold the SQLite write lock before the first cycle so persistence fails
        // while alerting and diagnostics still run.
        RawDb locker(db, SQLITE_OPEN_READWRITE);
        locker.exec("BEGIN IMMEDIATE");
        Collector collected(session.mailbox());
        check(session.start(), "start failed");
        check(clock.wait_for_deadline_count(1), "failed-delivery cycle did not finish");
        check(collected.wait_for([](const MonitoringSnapshot& s) {
                  return s.cycles_completed == 1 && s.delivery_failures == 1;
              }),
              "storage failure snapshot missing");
        check(session.running(), "storage failure stopped monitoring");
        check(collected.latest.total_alerts == 1 && collected.latest.recent_alerts.size() == 1 &&
                  collected.latest.alert_failures == 0 && collected.latest.diagnostic_failures >= 1 &&
                  diagnostics.process_calls.load() == 1,
              "storage failure was not isolated from alerts/diagnostics");
        check(!collected.latest.last_error.empty(), "storage failure did not set last_error");
        check(collected.alerts.size() == 1, "alert lost on storage failure");

        locker.exec("ROLLBACK");
        clock.release_wait(0);
        check(clock.wait_for_deadline_count(2), "recovered cycle did not finish");
        check(collected.wait_for([](const MonitoringSnapshot& s) {
                  return s.cycles_completed == 2 && s.total_alerts == 2;
              }),
              "recovered cycle snapshot missing");
        check(session.running() && collected.latest.delivery_failures == 1 &&
                  diagnostics.process_calls.load() == 2,
              "monitoring did not continue after failures");
        check(collected.alerts.size() == 2, "alerts were not delivered across failure/recovery");
        check(collected.latest.last_error.find("diagnostics failed") != std::string::npos,
              "diagnostic failure should remain observable");

        // A diagnostic cleanup/query failure must not reject an otherwise valid
        // live target change or erase the already published alert history.
        const auto failures_before_cleanup = collected.latest.diagnostic_failures;
        check(session.set_enabled("a", false), "live disable failed during diagnostic cleanup failure");
        const auto cleaned = session.latest_snapshot();
        const auto* disabled_a = cleaned ? find_target(*cleaned, "a") : nullptr;
        check(cleaned && cleaned->state == MonitoringRunState::Running && disabled_a &&
                  !disabled_a->target.enabled && cleaned->diagnostic_failures > failures_before_cleanup &&
                  cleaned->diagnostics.empty() && cleaned->total_alerts == 2 &&
                  cleaned->recent_alerts.size() == 2 && session.running(),
              "diagnostic cleanup failure was not isolated from live target management");
    }
    session.stop();
    check(session.shutdown(), "shutdown after isolated failures failed");
    RawDb verify(db, SQLITE_OPEN_READONLY);
    check(verify.scalar("PRAGMA user_version") == 5, "schema version changed");
    check(verify.scalar("SELECT count(*) FROM app_sessions") == 1 &&
              verify.scalar("SELECT count(*) FROM app_sessions WHERE clean=1 AND end_utc_ms IS NOT NULL") == 1,
          "session bookkeeping mismatch");
    check(verify.scalar("SELECT count(*) FROM monitor_cycles") == 1,
          "failed cycle should not be stored and recovered cycle should be stored once");
    check(verify.scalar("SELECT count(*) FROM probe_results") == 1, "failed cycle results should not be stored");
}

void test_worker_callback_stop_and_illegal_commands_do_not_deadlock() {
    Scratch scratch;
    ManualClock clock{base};
    FakeProbeSource source([](const ProbeRequest& request, std::stop_token) {
        return ProbeResult{request.target, ProbeStatus::Timeout};
    });

    auto make_config = [&](const fs::path& db, ActionSound& sound) {
        MonitoringSessionConfig config;
        config.database_path = db;
        config.interval = 250ms;
        config.probe_source = &source;
        config.clock = &clock;
        config.alert_sound = &sound;
        config.alerts.sound_enabled = true;
        config.alerts.visual_enabled = false;
        config.alerts.cooldown = 0ms;
        config.alerts.rules.consecutive_timeouts = 1;
        config.alerts.rules.packet_loss_percent = 0.0;
        config.alerts.rules.average_jitter = ProbeLatency{0};
        config.alerts.rules.connection_recovery = false;
        return config;
    };

    {
        ActionSound sound;
        MonitoringSessionConfig config = make_config(scratch.dir / "callback-stop.db", sound);
        MonitoringSession session(config);
        for (const auto& target : session.targets()) check(session.remove_target(target.id), "cannot remove default target");
        session.add_target(Target{"a", "Alpha", "192.0.2.1", true, 100ms});
        std::atomic<bool> action_done{false};
        sound.action = [&](const AlertEvent&) {
            session.stop();
            action_done.store(true);
        };
        Collector collected(session.mailbox());
        check(session.start(), "callback-stop start failed");
        check(collected.wait_for([](const MonitoringSnapshot& s) {
                  return s.cycles_completed == 1 && s.total_alerts == 1;
              }),
              "callback-stop cycle snapshot missing");
        const auto deadline = std::chrono::steady_clock::now() + wait_limit;
        while (!action_done.load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        check(action_done.load() && sound.calls == 1, "callback stop was not invoked");
        // The callback only requested stop; an external stop joins and finalizes.
        session.stop();
        check(!session.running(), "external stop after callback stop failed");
        const auto stopped = session.latest_snapshot();
        check(stopped && stopped->state == MonitoringRunState::Stopped,
              "external stop did not publish the stopped state");
        check(session.shutdown(), "callback-stop shutdown failed");
    }
    {
        ActionSound sound;
        MonitoringSessionConfig config = make_config(scratch.dir / "callback-command.db", sound);
        MonitoringSession session(config);
        for (const auto& target : session.targets()) check(session.remove_target(target.id), "cannot remove default target");
        session.add_target(Target{"a", "Alpha", "192.0.2.1", true, 100ms});
        std::atomic<bool> rejected{false};
        std::atomic<bool> completed{false};
        sound.action = [&](const AlertEvent&) {
            try {
                session.add_target(Target{"b", "Beta", "192.0.2.2"});
            } catch (const std::logic_error&) {
                rejected.store(true);
                completed.store(true);
                throw;
            }
            completed.store(true);
        };
        Collector collected(session.mailbox());
        check(session.start(), "callback-command start failed");
        check(collected.wait_for([](const MonitoringSnapshot& s) {
                  return s.cycles_completed == 1 && s.recent_alerts.size() == 1;
              }),
              "callback-command cycle snapshot missing");
        const auto deadline = std::chrono::steady_clock::now() + wait_limit;
        while (!completed.load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        check(completed.load() && rejected.load(), "worker target command was not rejected");
        check(session.running() && session.targets().size() == 1,
              "rejected worker command changed monitor state");
        check(collected.latest.notification_failures == 1,
              "worker callback exception should be isolated as a notification failure");
        session.stop();
        check(session.shutdown(), "callback-command shutdown failed");
    }
    {
        Scratch callback_scratch;
        ManualClock callback_clock{base};
        MonitoringSession* session_ptr = nullptr;
        std::atomic<bool> stop_returned{false};
        std::atomic<bool> command_rejected{false};
        std::atomic<bool> callback_completed{false};
        FakeProbeSource callback_source([&](const ProbeRequest& request, std::stop_token) {
            // This runs before the first CycleEvent delivery. The controller's
            // full-lifetime worker ID must already make stop non-joining and
            // reject lifecycle/target commands without taking their locks.
            session_ptr->stop();
            stop_returned.store(true);
            try {
                session_ptr->add_target(Target{"b", "Beta", "192.0.2.2"});
            } catch (const std::logic_error&) {
                command_rejected.store(true);
            }
            callback_completed.store(true);
            return ProbeResult{request.target, ProbeStatus::Cancelled};
        });
        MonitoringSessionConfig config;
        config.database_path = callback_scratch.dir / "probe-callback.db";
        config.interval = 250ms;
        config.probe_source = &callback_source;
        config.clock = &callback_clock;
        config.alerts.sound_enabled = false;
        config.alerts.visual_enabled = false;
        config.alerts.rules.consecutive_timeouts = 0;
        config.alerts.rules.packet_loss_percent = 0.0;
        config.alerts.rules.average_jitter = ProbeLatency{0};
        config.alerts.rules.connection_recovery = false;
        MonitoringSession session(config);
        session_ptr = &session;
        for (const auto& target : session.targets()) check(session.remove_target(target.id), "cannot remove defaults");
        session.add_target(Target{"a", "Alpha", "192.0.2.1", true, 100ms});
        check(session.start(), "probe callback test start failed");
        const auto deadline = std::chrono::steady_clock::now() + wait_limit;
        while (!callback_completed.load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        check(callback_completed.load() && stop_returned.load() && command_rejected.load(),
              "probe callback worker identity was not protected for the full run");
        session.stop();
        check(!session.running() && session.targets().size() == 1 &&
                  session.targets()[0].id == "a",
              "probe callback stop/command handling deadlocked or changed the catalog");
        check(session.shutdown(), "probe callback test shutdown failed");
    }
}

void test_concurrent_commands_and_readers() {
    Scratch scratch;
    const auto db = scratch.dir / "concurrent.db";
    ManualClock clock{base};
    FakeProbeSource source([](const ProbeRequest& request, std::stop_token) {
        return ProbeResult{request.target, ProbeStatus::Success, 4ms};
    });
    MonitoringSessionConfig config;
    config.database_path = db;
    config.interval = 1000ms;
    config.probe_source = &source;
    config.clock = &clock;
    config.alerts.sound_enabled = false;
    config.alerts.visual_enabled = false;
    config.alerts.rules.consecutive_timeouts = 0;
    config.alerts.rules.packet_loss_percent = 0.0;
    config.alerts.rules.average_jitter = ProbeLatency{0};
    config.alerts.rules.connection_recovery = false;

    MonitoringSession session(config);
    for (const auto& target : session.targets()) check(session.remove_target(target.id), "cannot remove default target");
    session.add_target(Target{"a", "Alpha", "192.0.2.1", true, 100ms});
    check(session.start(), "concurrent test start failed");
    check(clock.wait_for_deadline_count(1), "concurrent test first cycle did not finish");

    std::atomic<bool> failed{false};
    std::atomic<bool> stop_flag{false};
    std::vector<std::thread> workers;
    for (int worker_index = 0; worker_index < 2; ++worker_index) {
        workers.emplace_back([&, worker_index] {
            try {
                for (int i = 0; i < 8; ++i) {
                    const bool enabled = ((i + worker_index) % 2) == 0;
                    check(session.set_enabled("a", enabled), "concurrent set_enabled failed");
                }
            } catch (...) {
                failed.store(true);
            }
        });
    }
    workers.emplace_back([&] {
        try {
            for (int i = 0; i < 5; ++i) {
                check(session.start() || session.running() || session.latest_snapshot().has_value(),
                      "concurrent start failed unexpectedly");
                session.stop();
            }
        } catch (...) {
            failed.store(true);
        }
    });
    workers.emplace_back([&] {
        try {
            while (!stop_flag.load()) {
                const auto snapshot = session.latest_snapshot();
                check(snapshot.has_value() && !session.targets().empty(), "concurrent snapshot/catalog read failed");
                MonitoringMailboxUpdate update;
                session.mailbox().wait_take(update, 1ms);
                (void)update;
            }
        } catch (...) {
            failed.store(true);
        }
    });
    for (std::size_t i = 0; i < 3; ++i) workers[i].join();
    stop_flag.store(true);
    workers[3].join();
    check(!failed.load(), "concurrent command or reader failed");

    session.stop();
    check(session.running() == false, "concurrent test session still running");
    check(session.targets().size() == 1, "concurrent test target count changed");
    check(session.shutdown(), "concurrent test shutdown failed");
    RawDb verify(db, SQLITE_OPEN_READONLY);
    check(verify.scalar("PRAGMA user_version") == 5, "concurrent test changed schema");
    check(verify.scalar("SELECT count(*) FROM app_sessions") == 1 &&
              verify.scalar("SELECT count(*) FROM app_sessions WHERE clean=1 AND end_utc_ms IS NOT NULL") == 1,
          "concurrent test session bookkeeping mismatch");
    check(verify.scalar("SELECT count(*) FROM targets") == 1, "concurrent test target row count mismatch");
    const int target_enabled = verify.scalar("SELECT enabled FROM targets WHERE id='a'");
    const auto final_snapshot = session.latest_snapshot();
    const auto* final_a = final_snapshot ? find_target(*final_snapshot, "a") : nullptr;
    check(final_a && static_cast<int>(final_a->target.enabled) == target_enabled,
          "persisted target state does not match final snapshot");
    check(verify.scalar("SELECT count(*) FROM monitor_cycles") >= 1, "concurrent test stored no cycles");
    check(verify.scalar("SELECT count(DISTINCT cycle_id) FROM monitor_cycles") ==
              verify.scalar("SELECT count(*) FROM monitor_cycles"),
          "concurrent test produced duplicate cycle IDs within the session");
}

void test_concurrent_live_target_changes_preserve_unrelated_target() {
    Scratch scratch;
    const auto db = scratch.dir / "concurrent-live-targets.db";
    ManualClock clock{base};
    GatedProbeSource source("192.0.2.1");
    MonitoringSessionConfig config;
    config.database_path = db;
    config.interval = 250ms;
    config.probe_source = &source;
    config.clock = &clock;
    config.alerts.sound_enabled = false;
    config.alerts.visual_enabled = false;
    config.alerts.rules.consecutive_timeouts = 0;
    config.alerts.rules.packet_loss_percent = 0.0;
    config.alerts.rules.average_jitter = ProbeLatency{0};
    config.alerts.rules.connection_recovery = false;
    config.diagnostics.connectivity_failure_threshold = 0;
    config.diagnostics.simultaneous_failure_threshold = 0;
    config.diagnostics.high_packet_loss_percent = 0.0;
    config.diagnostics.high_jitter_threshold = ProbeLatency{0};
    config.diagnostics.high_latency_threshold = ProbeLatency{0};

    MonitoringSession session(config);
    for (const auto& target : session.targets()) check(session.remove_target(target.id), "cannot remove defaults");
    session.add_target(Target{"a", "Alpha", "192.0.2.1", true, 100ms});
    session.add_target(Target{"b", "Beta", "192.0.2.2", true, 100ms});
    const auto session_id = session.session_id();
    check(session.start() && source.wait_entered(), "concurrent live-target probe did not start");

    std::atomic<bool> failed{false};
    std::atomic<bool> stop_readers{false};
    std::vector<std::thread> workers;
    for (int worker_index = 0; worker_index < 2; ++worker_index) {
        workers.emplace_back([&, worker_index] {
            try {
                for (int i = 0; i < 12; ++i) {
                    const std::string id = "dyn-" + std::to_string(worker_index) + "-" + std::to_string(i);
                    const std::string address =
                        "192.0.2." + std::to_string(20 + worker_index * 20 + i);
                    Target target{id, "Dynamic " + id, address, true, 100ms};
                    session.add_target(target);
                    check(session.set_enabled(id, false), "concurrent live disable failed");
                    check(session.set_enabled(id, true), "concurrent live enable failed");
                    target.display_name = "Edited " + id;
                    target.timeout = 150ms;
                    session.edit_target(target);
                    check(session.remove_target(id), "concurrent live remove failed");
                }
            } catch (...) {
                failed.store(true);
            }
        });
    }
    workers.emplace_back([&] {
        try {
            for (int i = 0; i < 24; ++i) {
                check(session.set_enabled("a", i % 2 == 0), "concurrent stable-target toggle failed");
            }
            check(session.set_enabled("a", true), "concurrent stable-target restore failed");
        } catch (...) {
            failed.store(true);
        }
    });
    workers.emplace_back([&] {
        try {
            DashboardModel model;
            std::size_t previous_b_samples = 0;
            while (!stop_readers.load()) {
                const auto snapshot = session.latest_snapshot();
                check(snapshot.has_value(), "concurrent live snapshot missing");
                const auto* b = find_target(*snapshot, "b");
                check(b && b->target.enabled, "unrelated target disappeared or was disabled");
                if (b->statistics.attempted > 0) {
                    check(b->statistics.successful == b->statistics.attempted && b->last_probe &&
                              b->last_probe->status == ProbeStatus::Success,
                          "unrelated target runtime data changed during concurrent mutations");
                }
                if (model.apply(*snapshot)) {
                    const auto* history = model.find_ping_history("b");
                    check(history && history->samples.size() >= previous_b_samples,
                          "unrelated target chart history was reset during concurrent mutations");
                    previous_b_samples = history->samples.size();
                }
                const auto targets = session.targets();
                check(!targets.empty(), "concurrent live target list disappeared");
            }
        } catch (...) {
            failed.store(true);
        }
    });

    // Complete the initially gated cycle and drive four more cycles while the
    // add/edit/enable/remove workers and readers are active.
    source.release();
    for (std::size_t i = 0; i < 4; ++i) {
        check(clock.wait_for_deadline_count(i + 1), "concurrent live-target cycle did not finish");
        clock.release_wait(i);
    }
    check(clock.wait_for_deadline_count(5), "concurrent live-target final cycle did not finish");
    for (std::size_t i = 0; i < 3; ++i) workers[i].join();
    stop_readers.store(true);
    workers[3].join();
    check(!failed.load(), "concurrent live target commands/readers failed");

    const auto snapshot = session.latest_snapshot();
    const auto* b = snapshot ? find_target(*snapshot, "b") : nullptr;
    const auto* a = snapshot ? find_target(*snapshot, "a") : nullptr;
    check(snapshot && snapshot->state == MonitoringRunState::Running &&
              snapshot->cycles_completed == 5 && snapshot->last_cycle_id == std::optional<CycleId>{5} &&
              snapshot->targets.size() == 2 && a && a->target.enabled && b && b->target.enabled &&
              b->statistics.attempted == 5 && b->statistics.successful == 5 && b->last_probe &&
              b->last_probe->status == ProbeStatus::Success && session.running() &&
              session.session_id() == session_id,
          "concurrent live changes restarted monitoring or lost unrelated target continuity");
    DashboardModel final_model;
    check(final_model.apply(*snapshot) && final_model.active_target_count() == 2 &&
              final_model.find_ping_history("b") && final_model.find_ping_history("b")->samples.size() == 1,
          "final concurrent live count/snapshot mismatch");

    session.stop();
    check(session.shutdown(), "concurrent live-target shutdown failed");
    RawDb verify(db, SQLITE_OPEN_READONLY);
    check(verify.scalar("SELECT count(*) FROM targets") == 2 &&
              verify.scalar("SELECT count(*) FROM targets WHERE id LIKE 'dyn-%'") == 0 &&
              verify.scalar("SELECT count(*) FROM monitor_cycles") == 5 &&
              verify.scalar("SELECT count(DISTINCT cycle_id) FROM monitor_cycles") == 5 &&
              verify.scalar("SELECT count(*) FROM probe_results WHERE target_id='b' AND status='Success'") == 5,
          "concurrent live target persistence/history mismatch");
}
}

int main() {
    try {
        test_mailbox_coalesces_snapshots_and_keeps_alerts();
        test_lifecycle_snapshots_alerts_and_diagnostics();
        test_target_commands_apply_live_without_restart();
        test_alert_config_applies_live_without_restart_or_cycle_reset();
        test_live_target_cleanup_preserves_history_and_unrelated_state();
        test_stale_inflight_results_are_discarded();
        test_identical_edit_keeps_inflight_result_current();
        test_all_disabled_can_add_and_enable_without_restart();
        test_storage_and_diagnostic_failures_are_isolated();
        test_worker_callback_stop_and_illegal_commands_do_not_deadlock();
        test_concurrent_commands_and_readers();
        test_concurrent_live_target_changes_preserve_unrelated_target();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
