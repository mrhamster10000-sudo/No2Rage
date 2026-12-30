#include "mnm/app/alert_engine.hpp"
#include "mnm/app/application.hpp"
#include "mnm/app/diagnostics_engine.hpp"
#include "mnm/app/monitor.hpp"
#include "mnm/app/quality_analysis.hpp"
#include "mnm/infrastructure/history_reader.hpp"
#include "mnm/infrastructure/sqlite_cycle_sink.hpp"
#include <sqlite3.h>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace mnm;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
constexpr auto wait_limit = std::chrono::seconds{5};

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

std::string last_line_with(const std::string& text, const std::string& marker) {
    const auto start = text.rfind(marker);
    if (start == std::string::npos) return {};
    const auto begin = text.rfind('\n', start);
    const auto first = begin == std::string::npos ? 0 : begin + 1;
    const auto end = text.find('\n', start);
    return text.substr(first, end == std::string::npos ? std::string::npos : end - first);
}

std::vector<std::string> split_tokens(const std::string& line) {
    std::vector<std::string> result;
    std::istringstream input(line);
    std::string token;
    while (input >> token) result.push_back(token);
    return result;
}

struct Scratch {
    fs::path dir = "integration-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    Scratch() { check(fs::create_directory(dir), "scratch directory already exists"); }
    ~Scratch() { std::error_code ignored; fs::remove_all(dir, ignored); }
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

class SilentSound final : public AlertSoundNotifier {
public:
    bool notify(const AlertEvent&) override { return true; }
};

class ThrowingSound final : public AlertSoundNotifier {
public:
    bool notify(const AlertEvent&) override {
        ++calls;
        throw std::runtime_error("sound device unavailable");
    }
    std::atomic<int> calls{0};
};

class ThrowingDiagnosticEngine final : public DiagnosticEngine {
public:
    std::vector<DiagnosticFinding> process(const CycleEvent&, const MonitoringStatistics&) override {
        ++process_calls;
        throw std::runtime_error("diagnostic processing failure");
    }
    std::vector<DiagnosticFinding> active_findings() const override {
        throw std::runtime_error("diagnostic active-findings failure");
    }
    std::vector<DiagnosticFinding> findings() const override {
        ++findings_calls;
        throw std::runtime_error("diagnostic findings failure");
    }
    std::atomic<int> process_calls{0};
    mutable std::atomic<int> findings_calls{0};
};

struct SqliteConn {
    sqlite3* db = nullptr;
    explicit SqliteConn(const fs::path& file, int flags) {
        check(sqlite3_open_v2(file.string().c_str(), &db, flags, nullptr) == SQLITE_OK, "cannot open raw connection");
    }
    ~SqliteConn() { if (db) sqlite3_close(db); }
    SqliteConn(const SqliteConn&) = delete;
    SqliteConn& operator=(const SqliteConn&) = delete;
    void exec(const char* sql) {
        char* message = nullptr;
        const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &message);
        const std::string error = message ? message : "raw SQL failed";
        sqlite3_free(message);
        if (rc != SQLITE_OK) throw std::runtime_error(error);
    }
    int scalar(const char* sql) {
        sqlite3_stmt* stmt = nullptr;
        check(sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK, "raw prepare failed");
        const int rc = sqlite3_step(stmt);
        const int value = rc == SQLITE_ROW ? sqlite3_column_int(stmt, 0) : -1;
        sqlite3_finalize(stmt);
        check(rc == SQLITE_ROW, "raw scalar failed");
        return value;
    }
};

void test_monitoring_persists_and_reopens() {
    Scratch scratch;
    const auto file = scratch.dir / "monitor.db";
    TargetManager manager;
    manager.add({"a", "Alpha", "192.0.2.1", true, 200ms});
    manager.add({"b", "Beta", "192.0.2.2", true, 200ms});
    std::atomic<int> probes{0};
    FakeProbeSource source([&](const ProbeRequest& request, std::stop_token) {
        ++probes;
        if (request.target == "192.0.2.1") return ProbeResult{request.target, ProbeStatus::Success, 2ms};
        return ProbeResult{request.target, ProbeStatus::Timeout};
    });

    SessionId session1 = 0;
    {
        SqliteCycleSink sink(file, 1000ms);
        session1 = sink.session_id();
        ManualClock clock{std::chrono::steady_clock::time_point{100ms}};
        {
            MonitorController controller(manager, source, {.interval = 100ms, .clock = &clock, .sink = &sink});
            check(controller.start(), "controller start failed");
            check(clock.wait_for_deadline_count(1), "cycle 1 did not complete");
            check(controller.running() && controller.sink_failure_count() == 0, "controller stopped or failed unexpectedly");
            auto cycles = sink.list_cycles(session1);
            check(cycles.size() == 1 && cycles[0].cycle_id == 1 && cycles[0].session_id == session1, "cycle 1 not linked to session");
            auto results = sink.list_cycle_results(cycles[0].row_id);
            check(results.size() == 2, "cycle 1 results missing");
            check(results[0].target_id == "a" && results[0].status == ProbeStatus::Success && results[0].latency == 2ms, "target a result wrong");
            check(results[1].target_id == "b" && results[1].status == ProbeStatus::Timeout && !results[1].latency, "target b result wrong");

            // WAL lets an external reader inspect committed cycles while monitoring is active.
            SqliteConn reader(file, SQLITE_OPEN_READONLY);
            sqlite3_busy_timeout(reader.db, 1000);
            check(reader.scalar("SELECT count(*) FROM monitor_cycles") == 1, "concurrent reader did not see committed cycle");

            clock.release_wait(0);
            check(clock.wait_for_deadline_count(2), "cycle 2 did not complete");
            cycles = sink.list_cycles(session1);
            check(cycles.size() == 2 && cycles[0].cycle_id == 2 && cycles[1].cycle_id == 1, "cycle 2 not persisted");
            check(probes.load() == 4, "unexpected probe count");
            check(controller.sink_failure_count() == 0 && sink.failure_count() == 0, "unexpected sink failures");
            controller.stop();
            check(!controller.running(), "controller still running after stop");
        }
        check(sink.close_session(), "normal session close failed");
        const auto sessions = sink.list_sessions();
        check(sessions.size() == 1 && sessions[0].id == session1 && sessions[0].state == SessionState::Clean && sessions[0].ended_utc, "session 1 not closed cleanly");
    }
    {
        SqliteCycleSink sink(file, 1000ms);
        const auto session2 = sink.session_id();
        check(session2 > session1, "session 2 ID not new");
        auto sessions = sink.list_sessions();
        check(sessions.size() == 2 && sessions[0].id == session2 && sessions[0].state == SessionState::Active, "session 2 not active after reopen");
        check(sessions[1].id == session1 && sessions[1].state == SessionState::Clean, "session 1 not preserved after reopen");
        check(sink.list_cycles(session1).size() == 2, "session 1 cycles lost on reopen");
        ManualClock clock{std::chrono::steady_clock::time_point{500ms}};
        {
            MonitorController controller(manager, source, {.interval = 100ms, .clock = &clock, .sink = &sink});
            check(controller.start(), "controller restart failed");
            check(clock.wait_for_deadline_count(1), "cycle after reopen did not complete");
            controller.stop();
        }
        const auto new_cycles = sink.list_cycles(session2);
        check(new_cycles.size() == 1 && new_cycles[0].cycle_id == 1, "controller cycle ID should restart within a new session");
        const auto all = sink.list_cycles();
        check(all.size() == 3, "cycles from both sessions must be preserved");
        check(all[0].session_id == session2 && all[0].cycle_id == 1 && all[0].row_id != all[2].row_id, "cycle identity not unique across sessions");
        check(all[1].session_id == session1 && all[1].cycle_id == 2 && all[2].session_id == session1 && all[2].cycle_id == 1, "session 1 history changed");
        check(sink.list_target_history("a").size() == 3, "target history across sessions wrong");
        check(sink.close_session(), "session 2 close failed");
    }
    {
        SqliteCycleSink sink(file);
        const auto sessions = sink.list_sessions();
        check(sessions.size() == 3 && sessions[0].state == SessionState::Active && sessions[1].state == SessionState::Clean && sessions[2].state == SessionState::Clean, "sessions not clean after final reopen");
        check(sink.list_cycles().size() == 3, "cycles lost after final reopen");
        check(sink.close_session(), "final close failed");
    }
}

void test_monitoring_survives_busy_storage() {
    Scratch scratch;
    const auto file = scratch.dir / "busy.db";
    TargetManager manager;
    manager.add({"only", "Only", "192.0.2.1"});
    std::atomic<int> probes{0};
    FakeProbeSource source([&](const ProbeRequest& request, std::stop_token) {
        ++probes;
        return ProbeResult{request.target, ProbeStatus::Success, 1ms};
    });

    SqliteCycleSink sink(file, 50ms);
    SqliteConn blocker(file, SQLITE_OPEN_READWRITE);
    blocker.exec("BEGIN IMMEDIATE");
    ManualClock clock{std::chrono::steady_clock::time_point{100ms}};
    {
        MonitorController controller(manager, source, {.interval = 100ms, .clock = &clock, .sink = &sink});
        check(controller.start(), "controller start failed");
        check(clock.wait_for_deadline_count(1), "monitoring stopped after storage failure");
        check(probes.load() == 1, "first probe did not run");
        check(controller.running(), "controller stopped after sink failure");
        check(controller.sink_failure_count() == 1 && sink.failure_count() == 1, "storage failure not observable");
        check(!sink.last_error().empty(), "storage error message missing");
        check(sink.list_cycles().empty(), "failed cycle committed partial data");
        const auto sessions = sink.list_sessions();
        check(sessions.size() == 1 && sessions[0].state == SessionState::Active, "session not active after failed delivery");

        blocker.exec("ROLLBACK");
        clock.release_wait(0);
        check(clock.wait_for_deadline_count(2), "monitoring did not continue after lock release");
        const auto cycles = sink.list_cycles();
        check(cycles.size() == 1 && cycles[0].cycle_id == 2, "recovered delivery missing or wrong cycle id");
        check(sink.list_cycle_results(cycles[0].row_id).size() == 1, "recovered results missing");
        check(probes.load() == 2, "second cycle did not run");
        check(controller.running() && controller.sink_failure_count() == 1 && sink.failure_count() == 1, "unexpected failure count after recovery");
        controller.stop();
    }
    check(sink.close_session(), "close after busy recovery failed");
    {
        SqliteCycleSink reopened(file);
        const auto sessions = reopened.list_sessions();
        check(sessions.size() == 2 && sessions[0].state == SessionState::Active && sessions[1].state == SessionState::Clean, "sessions wrong after busy-test reopen");
        check(reopened.list_cycles().size() == 1, "cycle lost after busy-test reopen");
        check(reopened.close_session(), "busy-test final close failed");
    }
}
int run_cli(std::initializer_list<std::string> args, std::ostream& out, std::ostream& err,
            const ApplicationDependencies& deps = {}) {
    std::vector<std::string> storage(args);
    std::vector<std::string_view> views;
    views.reserve(storage.size());
    for (const auto& arg : storage) views.emplace_back(arg);
    return run_application(views, out, err, deps);
}

std::chrono::system_clock::time_point utc_time(int day, int hour, int minute = 0) {
    const std::chrono::year_month_day date{std::chrono::year{2025}, std::chrono::month{1},
                                           std::chrono::day{static_cast<unsigned>(day)}};
    return std::chrono::system_clock::time_point{std::chrono::sys_days{date} +
                                                 std::chrono::hours{hour} +
                                                 std::chrono::minutes{minute}};
}

// Deterministic UTC+02:00 mapping for CLI tests so local hour grouping does
// not depend on the machine timezone.
LocalTime fixed_plus_two(std::chrono::system_clock::time_point point) {
    const auto local = point + std::chrono::hours{2};
    const auto day = std::chrono::floor<std::chrono::days>(local);
    const std::chrono::year_month_day date{day};
    const auto hour = std::chrono::duration_cast<std::chrono::hours>(local - day).count();
    return LocalTime{static_cast<int>(date.year()), static_cast<unsigned>(date.month()),
                     static_cast<unsigned>(date.day()), static_cast<unsigned>(hour)};
}

void test_cli_analyze_usage_and_empty_history() {
    Scratch scratch;
    const auto missing = scratch.dir / "absent.db";
    ApplicationDependencies deps;
    deps.analysis_local_time = fixed_plus_two;
    {
        std::ostringstream out, err;
        check(run_cli({"--analyze", "--db", missing.string()}, out, err, deps) == 1,
              "analysis of a missing database must fail");
        check(out.str().empty(), "missing-database analysis wrote stdout");
        check(err.str().find("Cannot analyze database") != std::string::npos,
              "missing-database diagnostic missing");
        check(!fs::exists(missing), "analysis created a missing database");
    }
    auto expect_usage = [&](std::initializer_list<std::string> cli_args, const char* expected) {
        std::ostringstream out, err;
        const int status = run_cli(cli_args, out, err, deps);
        check(status == 2, "analyze usage error must exit 2");
        check(out.str().empty(), "analyze usage error wrote stdout");
        check(err.str().find(expected) != std::string::npos, "analyze usage diagnostic missing");
    };
    expect_usage({"--analyze", "--period", "0", "--db", missing.string()},
                 "Invalid analysis period");
    expect_usage({"--analyze", "--period", "-1", "--db", missing.string()},
                 "Invalid analysis period");
    expect_usage({"--analyze", "--period", "abc", "--db", missing.string()},
                 "Invalid analysis period");
    expect_usage({"--analyze", "--period", "24.5", "--db", missing.string()},
                 "Invalid analysis period");
    expect_usage({"--analyze", "--period", "24x", "--db", missing.string()},
                 "Invalid analysis period");
    expect_usage({"--analyze", "--period", "8761", "--db", missing.string()},
                 "Invalid analysis period");
    expect_usage({"--analyze", "--period"}, "Usage: No2Rage-cli --analyze");
    expect_usage({"--analyze", "--db"}, "Usage: No2Rage-cli --analyze");
    expect_usage({"--analyze", "--db", ""}, "Usage: No2Rage-cli --analyze");
    expect_usage({"--analyze", "--bogus"}, "Unknown option for --analyze");
    expect_usage({"--analyze", "extra"}, "Unknown option for --analyze");
    check(!fs::exists(missing), "analyze usage errors created a database");
    {
        std::ostringstream help_out, help_err;
        check(run_cli({"--help"}, help_out, help_err) == 0 &&
                  help_out.str().find("--analyze") != std::string::npos,
              "--analyze missing from help");
    }

    const auto empty = scratch.dir / "empty-history.db";
    {
        SqliteCycleSink setup(empty);
        check(setup.close_session(), "empty-history setup close failed");
    }
    {
        std::ostringstream out, err;
        check(run_cli({"--analyze", "--db", empty.string()}, out, err, deps) == 0,
              "empty-history analysis failed");
        check(err.str().empty(), "unexpected stderr from empty-history analysis");
        const auto text = out.str();
        check(text.find("Internet quality time analysis") != std::string::npos &&
                  text.find("Database: " + empty.string()) != std::string::npos,
              "empty-history header mismatch");
        check(text.find("Timezone: Windows local timezone") != std::string::npos,
              "empty-history timezone label missing");
        check(text.find("No stored monitoring history") != std::string::npos,
              "empty-history message missing");
        check(text.find("Recommendation: Insufficient history; run continuous monitoring for at least "
                        "24 hours") != std::string::npos,
              "empty-history 24-hour recommendation missing");
    }
    {
        SqliteConn verify(empty, SQLITE_OPEN_READONLY);
        check(verify.scalar("PRAGMA user_version") == 5, "analysis changed schema version");
        check(verify.scalar("SELECT count(*) FROM app_sessions") == 1,
              "analysis created or removed sessions");
        check(verify.scalar("SELECT count(*) FROM app_sessions WHERE clean=1 AND end_utc_ms IS NOT NULL") == 1,
              "analysis changed clean session state");
        check(verify.scalar("SELECT count(*) FROM monitor_cycles") == 0,
              "analysis changed cycle history");
    }
    check(!fs::exists(empty.string() + ".lock"), "analysis created a monitor lock file");
}

void test_cli_analyze_persisted_history() {
    Scratch scratch;
    const auto db = scratch.dir / "analyze.db";
    const Target a{"a", "Alpha", "192.0.2.1", true, 300ms};
    const Target b{"b", "Beta", "192.0.2.2", true, 300ms};
    {
        SqliteCycleSink setup(db);
        for (const auto& target : setup.load_targets().list()) {
            check(setup.remove_target(target.id), "cannot remove default target for analysis fixture");
        }
        setup.add_target(a);
        setup.add_target(b);
        CycleId cycle_id = 0;
        const auto deliver = [&](std::chrono::system_clock::time_point completed_utc,
                                 ProbeStatus a_status, std::optional<ProbeLatency> a_latency) {
            ++cycle_id;
            const ProbeResult a_result = a_latency
                                              ? ProbeResult{a.ipv4, a_status, *a_latency}
                                              : ProbeResult{a.ipv4, a_status};
            const ProbeResult b_result{b.ipv4, ProbeStatus::Success, 25ms};
            CycleEvent event{cycle_id,
                             std::chrono::steady_clock::time_point{std::chrono::milliseconds{cycle_id * 100}},
                             {{a, a_result}, {b, b_result}}};
            event.completed_utc = completed_utc;
            check(setup.deliver(event), "cannot store analysis fixture cycle");
        };

        // Previous 48-hour period: UTC 2025-01-13 12:00 .. 2025-01-15 12:00.
        deliver(utc_time(14, 7, 0), ProbeStatus::Success, 10ms);
        deliver(utc_time(14, 7, 1), ProbeStatus::Timeout, std::nullopt);
        deliver(utc_time(14, 7, 2), ProbeStatus::Success, 10ms);
        deliver(utc_time(14, 7, 3), ProbeStatus::Timeout, std::nullopt);
        deliver(utc_time(14, 12, 0), ProbeStatus::Success, 10ms);
        deliver(utc_time(14, 18, 0), ProbeStatus::Success, 10ms);

        // Current 48-hour period: UTC 2025-01-15 12:00 .. 2025-01-17 12:00.
        deliver(utc_time(15, 12, 0), ProbeStatus::Success, 10ms);
        for (int hour = 13; hour <= 16; ++hour) {
            deliver(utc_time(15, hour, 0), ProbeStatus::Success, 10ms);
        }
        for (int day : {16, 17}) {
            // UTC 07:00 is local 09:00 under fixed_plus_two. Target a loses
            // half of these attempts on two local days; target b stays healthy.
            deliver(utc_time(day, 7, 0), ProbeStatus::Success, 20ms);
            deliver(utc_time(day, 7, 1), ProbeStatus::Timeout, std::nullopt);
            deliver(utc_time(day, 7, 2), ProbeStatus::Success, 20ms);
            deliver(utc_time(day, 7, 3), ProbeStatus::Timeout, std::nullopt);
        }
        for (int hour = 12; hour <= 14; ++hour) {
            deliver(utc_time(16, hour, 0), ProbeStatus::Success, 10ms);
        }
        deliver(utc_time(17, 12, 0), ProbeStatus::Success, 10ms);
        check(setup.close_session(), "analysis fixture close failed");
    }

    std::vector<StoredHistorySample> samples_before;
    {
        HistoryReader reader(db);
        samples_before = reader.load_samples();
    }
    check(samples_before.size() == 46, "analysis fixture stored sample count mismatch");

    ApplicationDependencies deps;
    deps.analysis_local_time = fixed_plus_two;
    std::ostringstream out, err;
    check(run_cli({"--analyze", "--period", "48", "--db", db.string()}, out, err, deps) == 0,
          "persisted-history analysis failed");
    check(err.str().empty(), "unexpected stderr from persisted-history analysis");
    const auto text = out.str();
    check(text.find("Internet quality time analysis") != std::string::npos &&
              text.find("Database: " + db.string()) != std::string::npos &&
              text.find("Timezone: Windows local timezone") != std::string::npos,
          "analysis header missing");
    check(text.find("Analysis period: last 48 hours (2025-01-15 12:00 UTC to 2025-01-17 12:00 UTC)") !=
              std::string::npos,
          "current analysis period mismatch");
    check(text.find("Previous period: 2025-01-13 12:00 UTC to 2025-01-15 12:00 UTC") !=
              std::string::npos,
          "previous analysis period mismatch");
    check(text.find("History span (current period): 48.00 hours across 3 local day(s)") !=
              std::string::npos,
          "analysis history span mismatch");
    check(text.find("Samples: current 34 attempt(s), previous 12 attempt(s)") != std::string::npos,
          "analysis sample counts mismatch");
    check(text.find("Poor-quality criteria: at least 4 attempts") != std::string::npos &&
              text.find("packet loss >= 10.00%, average latency >= 200.00 ms (2+ samples), "
                        "or average jitter >= 50.00 ms (2+ samples)") != std::string::npos,
          "analysis criteria line mismatch");
    check(text.find("Recommendation: Sufficient history for time-of-day summaries.") !=
              std::string::npos,
          "sufficient-history recommendation missing");
    check(text.find("Insufficient history") == std::string::npos,
          "sufficient history was reported as insufficient");
    check(text.find("attempts 34, successes 30, latency samples 30, packet loss 11.76%, "
                    "latency ms 10.00 / 19.83 / 25.00") != std::string::npos,
          "overall current-period metrics mismatch");
    check(text.find("Target: a\n  Current: attempts 17, successes 13, latency samples 13, "
                    "packet loss 23.53%, latency ms 10.00 / 13.08 / 20.00") != std::string::npos,
          "target a current-period metrics mismatch");
    check(text.find("Target: a\n  Current: attempts 17, successes 13, latency samples 13, "
                    "packet loss 23.53%, latency ms 10.00 / 13.08 / 20.00, jitter ms 3.33 / 10.00 "
                    "(12 jitter samples)\n  Previous: attempts 6, successes 4, latency samples 4, "
                    "packet loss 33.33%, latency ms 10.00 / 10.00 / 10.00, "
                    "jitter ms 0.00 / 0.00 (3 jitter samples)") != std::string::npos,
          "target a period comparison mismatch");
    check(text.find("Target: b\n  Current: attempts 17, successes 17, latency samples 17, "
                    "packet loss 0.00%, latency ms 25.00 / 25.00 / 25.00") != std::string::npos,
          "target b current-period metrics mismatch");
    check(text.find("Period comparison (current vs previous)") != std::string::npos &&
              text.find("+22") != std::string::npos && text.find("+20") != std::string::npos &&
              text.find("-4.90 pp") != std::string::npos &&
              text.find("+0.83 ms") != std::string::npos,
          "current vs previous comparison mismatch");
    check(text.find("Poor-quality local hours: 09:00 (Recurring poor)\n") != std::string::npos,
          "recurring poor local hour missing");
    std::size_t recurring_mentions = 0;
    for (auto pos = text.find("Recurring poor"); pos != std::string::npos;
         pos = text.find("Recurring poor", pos + 1)) {
        ++recurring_mentions;
    }
    check(recurring_mentions == 3,
          "recurring poor hour should appear overall, for target a, and in the summary only");
    check(text.find("Hourly quality - overall (local hour of day)") != std::string::npos &&
              text.find("Hourly quality - target a (local hour of day)") != std::string::npos &&
              text.find("Hourly quality - target b (local hour of day)") != std::string::npos,
          "hourly analysis sections missing");
    check(text.find("Insufficient data") != std::string::npos,
          "insufficient-data hours not marked in CLI output");

    {
        std::ostringstream default_out, default_err;
        check(run_cli({"--analyze", "--db", db.string()}, default_out, default_err, deps) == 0,
              "default-period analysis failed");
        check(default_err.str().empty(), "unexpected stderr from default-period analysis");
        check(default_out.str().find("Analysis period: last 168 hours") != std::string::npos &&
                  default_out.str().find("Recommendation: Sufficient history for time-of-day summaries "
                                         "(requested period is not fully covered).") !=
                      std::string::npos,
              "default period or partial coverage note missing");
    }

    {
        SqliteConn verify(db, SQLITE_OPEN_READONLY);
        check(verify.scalar("PRAGMA user_version") == 5, "analysis changed schema version");
        check(verify.scalar("SELECT count(*) FROM app_sessions") == 1,
              "analysis created or removed sessions");
        check(verify.scalar("SELECT count(*) FROM app_sessions WHERE clean=1 AND end_utc_ms IS NOT NULL") == 1,
              "analysis changed clean session state");
        check(verify.scalar("SELECT count(*) FROM monitor_cycles") == 23,
              "analysis changed stored cycles");
        check(verify.scalar("SELECT count(*) FROM probe_results") == 46,
              "analysis changed stored results");
    }
    {
        HistoryReader reader(db);
        const auto samples_after = reader.load_samples();
        check(samples_after.size() == samples_before.size(), "analysis changed history sample count");
        for (std::size_t i = 0; i < samples_after.size(); ++i) {
            check(samples_after[i].target_id == samples_before[i].target_id &&
                      samples_after[i].completed_utc == samples_before[i].completed_utc &&
                      samples_after[i].status == samples_before[i].status &&
                      samples_after[i].latency == samples_before[i].latency,
                  "analysis changed stored history data or UTC timestamps");
        }
    }
}

void test_cli_monitor_end_to_end() {
    Scratch scratch;
    const auto db = scratch.dir / "cli.db";
    {
        SqliteCycleSink setup(db);
        for (const auto& target : setup.load_targets().list()) check(setup.remove_target(target.id), "cannot remove default target");
        setup.add_target({"a", "Alpha", "192.0.2.1", true, 300ms});
        setup.add_target({"b", "Beta", "192.0.2.2", true, 300ms});
        setup.add_target({"off", "Disabled", "192.0.2.3", false, 300ms});
        check(setup.close_session(), "setup close failed");
    }
    std::atomic<int> probes{0};
    std::atomic<int> alpha_calls{0};
    FakeProbeSource source([&](const ProbeRequest& request, std::stop_token) {
        ++probes;
        if (request.target == "192.0.2.1") {
            const bool first = alpha_calls.fetch_add(1) == 0;
            return ProbeResult{request.target, ProbeStatus::Success, first ? 2ms : 6ms};
        }
        return ProbeResult{request.target, ProbeStatus::Timeout};
    });
    ManualClock clock{std::chrono::steady_clock::time_point{100ms}};
    std::mutex mutex;
    std::condition_variable cv;
    bool started = false;
    std::function<void()> stop;
    SilentSound silent_sound;
    ApplicationDependencies deps;
    deps.probe_source = &source;
    deps.clock = &clock;
    deps.alert_sound = &silent_sound;
    deps.on_monitor_started = [&](std::function<void()> request_stop) {
        std::lock_guard lock(mutex);
        stop = std::move(request_stop);
        started = true;
        cv.notify_all();
    };
    std::ostringstream out, err;
    int exit_code = -1;
    const std::vector<std::string> args{"--monitor", "--interval", "250", "--db", db.string()};
    std::vector<std::string_view> views(args.begin(), args.end());
    std::jthread monitor([&] { exit_code = run_application(views, out, err, deps); });
    {
        std::unique_lock lock(mutex);
        check(cv.wait_for(lock, wait_limit, [&] { return started; }), "monitor did not start");
    }
    check(clock.wait_for_deadline_count(1), "CLI cycle 1 did not complete");
    clock.release_wait(0);
    check(clock.wait_for_deadline_count(2), "CLI cycle 2 did not complete");
    {
        std::lock_guard lock(mutex);
        check(static_cast<bool>(stop), "stop callback missing");
        stop();
    }
    monitor.join();
    check(exit_code == 0, "monitor exited with failure");
    const auto text = out.str();
    const auto started_pos = text.find("Monitoring started: session");
    check(started_pos != std::string::npos, "startup banner missing");
    check(started_pos < text.find("Cycle 1"), "startup banner must precede cycle output");
    check(text.find("Monitoring started") == started_pos, "startup banner printed more than once");
    check(text.find("Cycle 1") != std::string::npos && text.find("Cycle 2") != std::string::npos, "cycles not displayed");
    check(text.find("Alpha (192.0.2.1): Success") != std::string::npos, "success result not displayed");
    check(text.find("Beta (192.0.2.2): Timeout") != std::string::npos, "timeout result not displayed");
    check(text.find("192.0.2.3") == std::string::npos, "disabled target was probed");
    check(text.find("4.2.2.4") == std::string::npos, "persisted targets were replaced by defaults");
    check(text.find("Live statistics:") != std::string::npos, "live statistics table missing");
    check(text.find("Packet Loss %") != std::string::npos && text.find("Consecutive failures") != std::string::npos,
          "live statistics columns missing");
    check(text.find("Alpha (a) 192.0.2.1") != std::string::npos &&
              text.find("Beta (b) 192.0.2.2") != std::string::npos,
          "live statistics targets missing");
    check(text.find("2.00 / 4.00 / 6.00") != std::string::npos && text.find("100.00%") != std::string::npos &&
              text.find("Online") != std::string::npos && text.find("Offline") != std::string::npos,
          "live statistics values missing");
    check(text.find("Jitter statistics:") != std::string::npos && text.find("Jitter samples") != std::string::npos &&
              text.find("Avg jitter (ms)") != std::string::npos && text.find("Max jitter (ms)") != std::string::npos,
          "live jitter statistics missing");
    const auto last_jitter_position = text.rfind("Jitter statistics:\n");
    const auto last_detection_position =
        last_jitter_position == std::string::npos
            ? std::string::npos
            : text.find("Intermittent loss detection:\n", last_jitter_position);
    check(last_jitter_position != std::string::npos && last_detection_position != std::string::npos,
          "live jitter or loss detection section missing");
    const auto last_jitter_text =
        text.substr(last_jitter_position, last_detection_position - last_jitter_position);
    const auto alpha_jitter = split_tokens(last_line_with(last_jitter_text, "Alpha (a) 192.0.2.1"));
    check(alpha_jitter.size() == 6 && alpha_jitter[3] == "1" && alpha_jitter[4] == "4.00" &&
              alpha_jitter[5] == "4.00",
          "CLI jitter values for Alpha mismatch");
    const auto beta_jitter = split_tokens(last_line_with(last_jitter_text, "Beta (b) 192.0.2.2"));
    check(beta_jitter.size() == 6 && beta_jitter[3] == "0" && beta_jitter[4] == "-" && beta_jitter[5] == "-",
          "CLI jitter values for Beta mismatch");
    check(text.find("Intermittent loss detection:") != std::string::npos &&
              text.find("Timeout streak cur / max") != std::string::npos &&
              text.find("Recoveries") != std::string::npos,
          "live loss detection indicators missing");
    std::vector<std::vector<std::string>> beta_detection_rows;
    {
        std::istringstream lines(text);
        std::string line;
        while (std::getline(lines, line)) {
            if (line.find("Beta (b) 192.0.2.2") == std::string::npos) continue;
            auto tokens = split_tokens(line);
            if (tokens.size() == 10) beta_detection_rows.push_back(std::move(tokens));
        }
    }
    check(beta_detection_rows.size() == 3, "CLI loss detection rows missing for Beta");
    const auto& initial_beta = beta_detection_rows[0];
    const bool initial_pending = initial_beta[3] == "0" && initial_beta[4] == "0" && initial_beta[5] == "0" &&
                                 initial_beta[6] == "0" && initial_beta[7] == "/" && initial_beta[8] == "0" &&
                                 initial_beta[9] == "0";
    const bool initial_isolated = initial_beta[3] == "1" && initial_beta[4] == "1" && initial_beta[5] == "0" &&
                                  initial_beta[6] == "1" && initial_beta[7] == "/" && initial_beta[8] == "1" &&
                                  initial_beta[9] == "0";
    check(initial_pending || initial_isolated, "CLI initial loss detection values mismatch");
    const auto& isolated_beta = beta_detection_rows[1];
    check(isolated_beta[3] == "1" && isolated_beta[4] == "1" && isolated_beta[5] == "0" &&
              isolated_beta[6] == "1" && isolated_beta[7] == "/" && isolated_beta[8] == "1" &&
              isolated_beta[9] == "0",
          "CLI isolated timeout detection mismatch");
    const auto& burst_beta = beta_detection_rows[2];
    check(burst_beta[3] == "1" && burst_beta[4] == "0" && burst_beta[5] == "1" &&
              burst_beta[6] == "2" && burst_beta[7] == "/" && burst_beta[8] == "2" &&
              burst_beta[9] == "0",
          "CLI timeout burst detection mismatch");
    const auto alpha_detection = split_tokens(last_line_with(text, "Alpha (a) 192.0.2.1"));
    check(alpha_detection.size() == 10 && alpha_detection[3] == "0" && alpha_detection[4] == "0" &&
              alpha_detection[5] == "0" && alpha_detection[6] == "0" && alpha_detection[7] == "/" &&
              alpha_detection[8] == "0" && alpha_detection[9] == "0",
          "CLI loss detection values for Alpha mismatch");
    std::size_t statistics_refreshes = 0;
    for (auto pos = text.find("Live statistics:"); pos != std::string::npos;
         pos = text.find("Live statistics:", pos + 1)) {
        ++statistics_refreshes;
    }
    check(statistics_refreshes == 3, "live statistics were not refreshed initially and after each cycle");
    std::size_t jitter_refreshes = 0;
    for (auto pos = text.find("Jitter statistics:"); pos != std::string::npos;
         pos = text.find("Jitter statistics:", pos + 1)) {
        ++jitter_refreshes;
    }
    check(jitter_refreshes == 3, "live jitter statistics were not refreshed initially and after each cycle");
    std::size_t detection_refreshes = 0;
    for (auto pos = text.find("Intermittent loss detection:"); pos != std::string::npos;
         pos = text.find("Intermittent loss detection:", pos + 1)) {
        ++detection_refreshes;
    }
    check(detection_refreshes == 3,
          "live loss detection indicators were not refreshed initially and after each cycle");
    check(alpha_calls.load() == 2, "unexpected Alpha probe count");
    check(text.find("closed cleanly") != std::string::npos, "clean shutdown not reported");
    check(err.str().empty(), "unexpected stderr during monitor run");
    check(probes.load() == 4, "unexpected probe count");
    {
        SqliteCycleSink verify(db);
        const auto sessions = verify.list_sessions();
        check(sessions.size() == 3, "unexpected session count after CLI run");
        check(sessions[0].state == SessionState::Active, "verifier session should be active");
        check(sessions[1].state == SessionState::Clean && sessions[1].ended_utc, "CLI session not closed cleanly");
        check(sessions[2].state == SessionState::Clean, "setup session changed");
        const auto cycles = verify.list_cycles(sessions[1].id);
        check(cycles.size() == 2 && cycles[0].cycle_id == 2 && cycles[1].cycle_id == 1, "CLI cycles not persisted in order");
        const auto results = verify.list_cycle_results(cycles[0].row_id);
        check(results.size() == 2 && results[0].target_id == "a" && results[0].status == ProbeStatus::Success &&
              results[1].target_id == "b" && results[1].status == ProbeStatus::Timeout, "CLI results not persisted");
        check(verify.list_target_history("a").size() == 2, "target history missing CLI cycles");
        check(verify.close_session(), "verify close failed");
    }
}

void test_cli_monitor_alerts() {
    Scratch scratch;
    const auto db = scratch.dir / "alerts.db";
    {
        SqliteCycleSink setup(db);
        for (const auto& target : setup.load_targets().list()) {
            check(setup.remove_target(target.id), "cannot remove default target");
        }
        setup.add_target({"a", "Alpha", "192.0.2.1", true, 300ms});
        check(setup.close_session(), "alert setup close failed");
    }
    std::atomic<int> calls{0};
    FakeProbeSource source([&](const ProbeRequest& request, std::stop_token) {
        const int call = calls.fetch_add(1) + 1;
        if (call <= 2) return ProbeResult{request.target, ProbeStatus::Timeout};
        return ProbeResult{request.target, ProbeStatus::Success, 5ms};
    });
    ManualClock clock{std::chrono::steady_clock::time_point{100ms}};
    std::mutex mutex;
    std::condition_variable cv;
    bool started = false;
    std::function<void()> stop;
    ThrowingSound failing_sound;
    ApplicationDependencies deps;
    deps.probe_source = &source;
    deps.clock = &clock;
    deps.alert_sound = &failing_sound;
    deps.on_monitor_started = [&](std::function<void()> request_stop) {
        std::lock_guard lock(mutex);
        stop = std::move(request_stop);
        started = true;
        cv.notify_all();
    };
    std::ostringstream out, err;
    int exit_code = -1;
    const std::vector<std::string> args{
        "--monitor", "--interval", "250", "--db", db.string(),
        "--alert-timeouts", "2", "--alert-loss", "0", "--alert-jitter", "0",
        "--alert-cooldown", "10000", "--alert-recovery", "on",
        "--alert-sound", "on", "--alert-visual", "on",
    };
    std::vector<std::string_view> views(args.begin(), args.end());
    std::jthread monitor([&] { exit_code = run_application(views, out, err, deps); });
    {
        std::unique_lock lock(mutex);
        check(cv.wait_for(lock, wait_limit, [&] { return started; }), "alert monitor did not start");
    }
    check(clock.wait_for_deadline_count(1), "alert cycle 1 did not complete");
    clock.release_wait(0);
    check(clock.wait_for_deadline_count(2), "alert cycle 2 did not complete");
    clock.release_wait(1);
    check(clock.wait_for_deadline_count(3), "alert cycle 3 did not complete");
    {
        std::lock_guard lock(mutex);
        check(static_cast<bool>(stop), "alert stop callback missing");
        stop();
    }
    monitor.join();
    check(exit_code == 0, "alert monitor did not shut down cleanly");
    check(failing_sound.calls.load() == 2, "failing sound notifier was not called for both alerts");
    const auto text = out.str();
    check(text.find("ALERT [Consecutive timeouts] Alpha (a) 192.0.2.1: 2 consecutive timeouts "
                    "(threshold 2)") != std::string::npos,
          "CLI consecutive timeout visual alert missing");
    check(text.find("ALERT [Connection recovery] Alpha (a) 192.0.2.1: connection recovered") !=
              std::string::npos,
          "CLI connection recovery visual alert missing");
    check(text.find("ALERT [Packet loss]") == std::string::npos &&
              text.find("ALERT [Average jitter]") == std::string::npos,
          "disabled CLI alert rules fired");
    std::size_t statistics_refreshes = 0;
    for (auto pos = text.find("Live statistics:"); pos != std::string::npos;
         pos = text.find("Live statistics:", pos + 1)) {
        ++statistics_refreshes;
    }
    check(statistics_refreshes == 4, "alert monitor statistics refresh count mismatch");
    check(err.str().empty(), "unexpected stderr during alert monitor run");
    check(calls.load() == 3, "monitoring did not continue after notification failures");
    {
        SqliteCycleSink verify(db);
        const auto sessions = verify.list_sessions();
        check(sessions.size() == 3 && sessions[1].state == SessionState::Clean &&
                  sessions[1].ended_utc,
              "alert monitor session not closed cleanly");
        const auto cycles = verify.list_cycles(sessions[1].id);
        check(cycles.size() == 3 && cycles[0].cycle_id == 3 && cycles[1].cycle_id == 2 &&
                  cycles[2].cycle_id == 1,
              "alert monitor cycles not persisted");
        const auto latest = verify.list_cycle_results(cycles[0].row_id);
        const auto middle = verify.list_cycle_results(cycles[1].row_id);
        const auto first = verify.list_cycle_results(cycles[2].row_id);
        check(latest.size() == 1 && latest[0].status == ProbeStatus::Success &&
                  middle.size() == 1 && middle[0].status == ProbeStatus::Timeout &&
                  first.size() == 1 && first[0].status == ProbeStatus::Timeout,
              "alert monitor persisted results mismatch");
        check(verify.close_session(), "alert verify close failed");
    }
}

void test_cli_monitor_diagnostics() {
    Scratch scratch;
    const auto db = scratch.dir / "diagnostics.db";
    {
        SqliteCycleSink setup(db);
        for (const auto& target : setup.load_targets().list()) {
            check(setup.remove_target(target.id), "cannot remove default target");
        }
        setup.add_target({"a", "Alpha", "192.0.2.1", true, 300ms});
        setup.add_target({"b", "Beta", "192.0.2.2", true, 300ms});
        check(setup.close_session(), "diagnostic setup close failed");
    }
    std::atomic<int> a_calls{0};
    std::atomic<int> b_calls{0};
    std::atomic<int> total_calls{0};
    FakeProbeSource source([&](const ProbeRequest& request, std::stop_token) {
        ++total_calls;
        const int call =
            (request.target == "192.0.2.1" ? a_calls.fetch_add(1) : b_calls.fetch_add(1)) + 1;
        if (call <= 2) return ProbeResult{request.target, ProbeStatus::Timeout};
        return ProbeResult{request.target, ProbeStatus::Success, 5ms};
    });
    ManualClock clock{std::chrono::steady_clock::time_point{100ms}};
    std::mutex mutex;
    std::condition_variable cv;
    bool started = false;
    std::function<void()> stop;
    ApplicationDependencies deps;
    deps.probe_source = &source;
    deps.clock = &clock;
    deps.on_monitor_started = [&](std::function<void()> request_stop) {
        std::lock_guard lock(mutex);
        stop = std::move(request_stop);
        started = true;
        cv.notify_all();
    };
    std::ostringstream out, err;
    int exit_code = -1;
    const std::vector<std::string> args{
        "--monitor", "--interval", "250", "--db", db.string(),
        "--alert-sound", "off", "--alert-visual", "off",
    };
    std::vector<std::string_view> views(args.begin(), args.end());
    std::jthread monitor([&] { exit_code = run_application(views, out, err, deps); });
    {
        std::unique_lock lock(mutex);
        check(cv.wait_for(lock, wait_limit, [&] { return started; }),
              "diagnostic monitor did not start");
    }
    check(clock.wait_for_deadline_count(1), "diagnostic cycle 1 did not complete");
    clock.release_wait(0);
    check(clock.wait_for_deadline_count(2), "diagnostic cycle 2 did not complete");
    clock.release_wait(1);
    check(clock.wait_for_deadline_count(3), "diagnostic cycle 3 did not complete");
    {
        std::lock_guard lock(mutex);
        check(static_cast<bool>(stop), "diagnostic stop callback missing");
        stop();
    }
    monitor.join();
    check(exit_code == 0, "diagnostic monitor did not shut down cleanly");
    check(a_calls.load() == 3 && b_calls.load() == 3 && total_calls.load() == 6,
          "monitoring did not run all diagnostic cycles");
    check(err.str().empty(), "unexpected stderr during diagnostic monitor run");

    const auto text = out.str();
    std::size_t diagnostic_refreshes = 0;
    for (auto pos = text.find("Diagnostics:\n"); pos != std::string::npos;
         pos = text.find("Diagnostics:\n", pos + 1)) {
        ++diagnostic_refreshes;
    }
    check(diagnostic_refreshes == 4,
          "diagnostics were not displayed initially and after each cycle");
    const auto diag_pos = text.rfind("Diagnostics:\n");
    check(diag_pos != std::string::npos, "diagnostics section missing from monitor output");
    const auto diag = text.substr(diag_pos);
    auto count_text = [](const std::string& haystack, const std::string& needle) {
        std::size_t count = 0;
        for (auto pos = haystack.find(needle); pos != std::string::npos;
             pos = haystack.find(needle, pos + needle.size())) {
            ++count;
        }
        return count;
    };
    check(count_text(diag, "Target connectivity") == 2,
          "expected two cleared target connectivity findings");
    check(count_text(diag, "Simultaneous failures") == 1,
          "expected one cleared simultaneous failure finding");
    check(count_text(diag, "Connectivity recovery") == 3,
          "expected three active recovery findings");
    check(count_text(diag,
                     "Confirmed: connection recovered after 2 consecutive failed probes; "
                     "latest probe succeeded.") == 2,
          "target recovery explanations missing");
    check(diag.find("Critical") != std::string::npos &&
              diag.find("Info") != std::string::npos &&
              diag.find("Warning") != std::string::npos,
          "diagnostic severities missing");
    check(diag.find("Probable") != std::string::npos &&
              diag.find("Confirmed") != std::string::npos,
          "diagnostic basis labels missing");
    check(diag.find("Cleared") != std::string::npos && diag.find("Active") != std::string::npos,
          "diagnostic states missing");
    check(diag.find("Probable: 2 enabled targets failed in the same cycle") != std::string::npos &&
              diag.find("Alpha (a) 192.0.2.1") != std::string::npos &&
              diag.find("Beta (b) 192.0.2.2") != std::string::npos &&
              diag.find("not confirmed") != std::string::npos,
          "simultaneous failure explanation missing");
    check(diag.find("Confirmed: simultaneous failures cleared; 2 enabled target(s) succeeded "
                    "in the latest cycle.") != std::string::npos,
          "global recovery explanation missing");
    std::string lowered;
    lowered.reserve(diag.size());
    for (const unsigned char c : diag) lowered.push_back(static_cast<char>(std::tolower(c)));
    check(lowered.find("isp") == std::string::npos &&
              lowered.find("modem") == std::string::npos &&
              lowered.find("gateway") == std::string::npos &&
              lowered.find("dns") == std::string::npos,
          "diagnostics made an unsupported cause claim");

    {
        SqliteCycleSink verify(db);
        const auto sessions = verify.list_sessions();
        check(sessions.size() == 3 && sessions[1].state == SessionState::Clean &&
                  sessions[1].ended_utc,
              "diagnostic monitor session not closed cleanly");
        const auto cycles = verify.list_cycles(sessions[1].id);
        check(cycles.size() == 3 && cycles[0].cycle_id == 3 && cycles[1].cycle_id == 2 &&
                  cycles[2].cycle_id == 1,
              "diagnostic monitor cycles not persisted");
        const auto newest = verify.list_cycle_results(cycles[0].row_id);
        const auto older = verify.list_cycle_results(cycles[1].row_id);
        const auto oldest = verify.list_cycle_results(cycles[2].row_id);
        check(newest.size() == 2 && newest[0].status == ProbeStatus::Success &&
                  newest[1].status == ProbeStatus::Success &&
                  older.size() == 2 && older[0].status == ProbeStatus::Timeout &&
                  older[1].status == ProbeStatus::Timeout &&
                  oldest.size() == 2 && oldest[0].status == ProbeStatus::Timeout &&
                  oldest[1].status == ProbeStatus::Timeout,
              "diagnostic monitor persisted results mismatch");
        check(verify.close_session(), "diagnostic verify close failed");
    }
}

void test_cli_monitor_diagnostic_failures() {
    Scratch scratch;
    const auto db = scratch.dir / "diagnostic_failures.db";
    {
        SqliteCycleSink setup(db);
        for (const auto& target : setup.load_targets().list()) {
            check(setup.remove_target(target.id), "cannot remove default target");
        }
        setup.add_target({"a", "Alpha", "192.0.2.1", true, 300ms});
        check(setup.close_session(), "diagnostic failure setup close failed");
    }
    std::atomic<int> probes{0};
    FakeProbeSource source([&](const ProbeRequest& request, std::stop_token) {
        ++probes;
        return ProbeResult{request.target, ProbeStatus::Success, 3ms};
    });
    ManualClock clock{std::chrono::steady_clock::time_point{100ms}};
    std::mutex mutex;
    std::condition_variable cv;
    bool started = false;
    std::function<void()> stop;
    ThrowingDiagnosticEngine throwing_diagnostics;
    SilentSound silent_sound;
    ApplicationDependencies deps;
    deps.probe_source = &source;
    deps.clock = &clock;
    deps.alert_sound = &silent_sound;
    deps.diagnostic_engine = &throwing_diagnostics;
    deps.on_monitor_started = [&](std::function<void()> request_stop) {
        std::lock_guard lock(mutex);
        stop = std::move(request_stop);
        started = true;
        cv.notify_all();
    };
    std::ostringstream out, err;
    int exit_code = -1;
    const std::vector<std::string> args{"--monitor", "--interval", "250", "--db", db.string()};
    std::vector<std::string_view> views(args.begin(), args.end());
    std::jthread monitor([&] { exit_code = run_application(views, out, err, deps); });
    {
        std::unique_lock lock(mutex);
        check(cv.wait_for(lock, wait_limit, [&] { return started; }),
              "diagnostic-failure monitor did not start");
    }
    check(clock.wait_for_deadline_count(1), "diagnostic-failure cycle 1 did not complete");
    clock.release_wait(0);
    check(clock.wait_for_deadline_count(2), "diagnostic-failure cycle 2 did not complete");
    {
        std::lock_guard lock(mutex);
        check(static_cast<bool>(stop), "diagnostic-failure stop callback missing");
        stop();
    }
    monitor.join();
    check(exit_code == 0, "diagnostic failures stopped monitoring");
    check(throwing_diagnostics.process_calls.load() == 2,
          "diagnostic processing did not run for both cycles");
    check(throwing_diagnostics.findings_calls.load() >= 2,
          "diagnostic findings were not queried during display");
    check(probes.load() == 2, "monitoring did not continue after diagnostic failures");
    check(err.str().empty(), "unexpected stderr from isolated diagnostic failures");
    const auto text = out.str();
    std::size_t statistics_refreshes = 0;
    for (auto pos = text.find("Live statistics:"); pos != std::string::npos;
         pos = text.find("Live statistics:", pos + 1)) {
        ++statistics_refreshes;
    }
    check(statistics_refreshes == 3, "statistics refreshes missing after diagnostic failures");
    check(text.find("Diagnostics:\n(none)\n") != std::string::npos,
          "diagnostic failure fallback display missing");
    {
        SqliteCycleSink verify(db);
        const auto sessions = verify.list_sessions();
        check(sessions.size() == 3 && sessions[1].state == SessionState::Clean &&
                  sessions[1].ended_utc,
              "diagnostic-failure session not closed cleanly");
        const auto cycles = verify.list_cycles(sessions[1].id);
        check(cycles.size() == 2, "diagnostic-failure cycles not persisted");
        for (const auto& cycle : cycles) {
            const auto results = verify.list_cycle_results(cycle.row_id);
            check(results.size() == 1 && results[0].status == ProbeStatus::Success,
                  "diagnostic-failure results mismatch");
        }
        check(verify.close_session(), "diagnostic-failure verify close failed");
    }
}

void test_cli_monitor_duplicate_and_errors() {
    Scratch scratch;
    const auto db = scratch.dir / "dup.db";
    FakeProbeSource source([](const ProbeRequest& request, std::stop_token) {
        return ProbeResult{request.target, ProbeStatus::Success, 1ms};
    });
    ManualClock clock{std::chrono::steady_clock::time_point{100ms}};
    std::mutex mutex;
    std::condition_variable cv;
    bool started = false;
    std::function<void()> stop;
    ApplicationDependencies deps;
    deps.probe_source = &source;
    deps.clock = &clock;
    deps.on_monitor_started = [&](std::function<void()> request_stop) {
        std::lock_guard lock(mutex);
        stop = std::move(request_stop);
        started = true;
        cv.notify_all();
    };
    std::ostringstream out, err;
    int exit_code = -1;
    const std::vector<std::string> args{"--monitor", "--db", db.string()};
    std::vector<std::string_view> views(args.begin(), args.end());
    std::jthread monitor([&] { exit_code = run_application(views, out, err, deps); });
    {
        std::unique_lock lock(mutex);
        check(cv.wait_for(lock, wait_limit, [&] { return started; }), "first monitor did not start");
    }
    {
        SqliteConn reader(db, SQLITE_OPEN_READONLY);
        sqlite3_busy_timeout(reader.db, 1000);
        check(reader.scalar("SELECT count(*) FROM app_sessions") == 1, "first monitor session missing");
        std::ostringstream out2, err2;
        const auto duplicate = run_cli({"--monitor", "--db", db.string()}, out2, err2, deps);
        check(duplicate == 1, "duplicate monitor must fail");
        check(err2.str().find("already active") != std::string::npos, "duplicate monitor diagnostic missing");
        check(out2.str().find("Monitoring started") == std::string::npos, "banner printed on failed duplicate start");
        check(reader.scalar("SELECT count(*) FROM app_sessions") == 1, "duplicate monitor changed sessions");
    }
    {
        std::lock_guard lock(mutex);
        check(static_cast<bool>(stop), "first stop callback missing");
        stop();
    }
    monitor.join();
    check(exit_code == 0, "first monitor did not shut down cleanly");
    check(err.str().empty(), "unexpected stderr from first monitor");
    {
        SqliteCycleSink verify(db);
        const auto sessions = verify.list_sessions();
        check(sessions.size() == 2 && sessions[0].state == SessionState::Active && sessions[1].state == SessionState::Clean,
              "first monitor session not preserved cleanly");
        check(verify.close_session(), "verify close failed");
    }
    {
        std::ostringstream quick_out, quick_err;
        ApplicationDependencies quick;
        quick.probe_source = &source;
        quick.on_monitor_started = [](std::function<void()> request_stop) { request_stop(); };
        const auto status = run_cli({"--monitor", "--db", db.string()}, quick_out, quick_err, quick);
        check(status == 0, "lock was not released after monitor shutdown");
        check(quick_err.str().empty(), "unexpected stderr from quick monitor run");
    }
    {
        SqliteCycleSink verify(db);
        const auto sessions = verify.list_sessions();
        check(sessions.size() == 4 && sessions[1].state == SessionState::Clean && sessions[2].state == SessionState::Clean &&
              sessions[3].state == SessionState::Clean, "all completed sessions should be clean");
        check(verify.close_session(), "final verify close failed");
    }

    const auto error_db = (scratch.dir / "errors.db").string();
    auto expect_usage_error = [&](std::initializer_list<std::string> cli_args, const char* expected) {
        std::ostringstream eout, eerr;
        const int status = run_cli(cli_args, eout, eerr, deps);
        check(status == 2, "usage error must exit 2");
        check(eerr.str().find(expected) != std::string::npos, "usage diagnostic missing");
    };
    expect_usage_error({"--monitor", "--interval", "0", "--db", error_db}, "Invalid interval");
    expect_usage_error({"--monitor", "--interval", "abc", "--db", error_db}, "Invalid interval");
    expect_usage_error({"--monitor", "--interval", "-5", "--db", error_db}, "Invalid interval");
    expect_usage_error({"--monitor", "--interval", "--db", error_db}, "Invalid interval");
    expect_usage_error({"--monitor", "--interval"}, "Usage: No2Rage-cli --monitor");
    expect_usage_error({"--monitor", "--bogus", "--db", error_db}, "Unknown option");
    expect_usage_error({"--monitor", "--db"}, "Usage: No2Rage-cli --monitor");
    expect_usage_error({"--monitor", "--db", ""}, "Usage: No2Rage-cli --monitor");
    expect_usage_error({"--monitor", "--alert-timeouts", "abc", "--db", error_db},
                       "Invalid alert timeout threshold");
    expect_usage_error({"--monitor", "--alert-timeouts", "-1", "--db", error_db},
                       "Invalid alert timeout threshold");
    expect_usage_error({"--monitor", "--alert-loss", "101", "--db", error_db},
                       "Invalid alert loss threshold");
    expect_usage_error({"--monitor", "--alert-loss", "abc", "--db", error_db},
                       "Invalid alert loss threshold");
    expect_usage_error({"--monitor", "--alert-jitter", "-5", "--db", error_db},
                       "Invalid alert jitter threshold");
    expect_usage_error({"--monitor", "--alert-cooldown", "-1", "--db", error_db},
                       "Invalid alert cooldown");
    expect_usage_error({"--monitor", "--alert-recovery", "maybe", "--db", error_db},
                       "Invalid alert recovery setting");
    expect_usage_error({"--monitor", "--alert-sound", "maybe", "--db", error_db},
                       "Invalid alert sound setting");
    expect_usage_error({"--monitor", "--alert-visual", "maybe", "--db", error_db},
                       "Invalid alert visual setting");
    expect_usage_error({"--monitor", "--alert-cooldown"}, "Usage: No2Rage-cli --monitor");
    expect_usage_error({"--monitor", "--alert-sound"}, "Usage: No2Rage-cli --monitor");
    check(!fs::exists(error_db), "usage errors must not create a database");

    {
        std::ostringstream hout, herr;
        check(run_cli({"--help"}, hout, herr) == 0 && hout.str().find("--monitor") != std::string::npos, "--monitor missing from help");
        std::ostringstream vout, verr;
        check(run_cli({"--version"}, vout, verr) == 0 && vout.str().find("Version:") != std::string::npos, "--version changed");
    }
    {
        const auto blocked = scratch.dir / "blocked";
        { std::ofstream file(blocked); file << "x"; }
        std::ostringstream bout, berr;
        const int status = run_cli({"--monitor", "--db", (blocked / "sub" / "x.db").string()}, bout, berr, deps);
        check(status == 1 && !berr.str().empty(), "directory creation failure not handled");
        check(bout.str().find("Monitoring started") == std::string::npos, "banner printed on startup failure");
        check(fs::is_regular_file(blocked), "blocking file modified");
    }
    {
        const auto dir_db = scratch.dir / "dir_as_db";
        fs::create_directory(dir_db);
        std::ostringstream dout, derr;
        const int status = run_cli({"--monitor", "--db", dir_db.string()}, dout, derr, deps);
        check(status == 1, "storage open failure must exit 1");
        check(derr.str().find("Cannot open database") != std::string::npos, "storage open diagnostic missing");
        check(dout.str().find("Monitoring started") == std::string::npos, "banner printed on storage open failure");
        check(fs::is_directory(dir_db), "directory database path modified");
    }
}
}
int main() {
    try {
        test_monitoring_persists_and_reopens();
        test_monitoring_survives_busy_storage();
        test_cli_monitor_end_to_end();
        test_cli_monitor_alerts();
        test_cli_monitor_diagnostics();
        test_cli_monitor_diagnostic_failures();
        test_cli_analyze_usage_and_empty_history();
        test_cli_analyze_persisted_history();
        test_cli_monitor_duplicate_and_errors();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
