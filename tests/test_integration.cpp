#include "mnm/app/application.hpp"
#include "mnm/app/monitor.hpp"
#include "mnm/infrastructure/sqlite_cycle_sink.hpp"
#include <sqlite3.h>
#include <atomic>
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
    FakeProbeSource source([&](const ProbeRequest& request, std::stop_token) {
        ++probes;
        if (request.target == "192.0.2.1") return ProbeResult{request.target, ProbeStatus::Success, 2ms};
        return ProbeResult{request.target, ProbeStatus::Timeout};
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
    check(text.find("2.00 / 2.00 / 2.00") != std::string::npos && text.find("100.00%") != std::string::npos &&
              text.find("Online") != std::string::npos && text.find("Offline") != std::string::npos,
          "live statistics values missing");
    std::size_t statistics_refreshes = 0;
    for (auto pos = text.find("Live statistics:"); pos != std::string::npos;
         pos = text.find("Live statistics:", pos + 1)) {
        ++statistics_refreshes;
    }
    check(statistics_refreshes == 3, "live statistics were not refreshed initially and after each cycle");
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
    expect_usage_error({"--monitor", "--interval"}, "Usage: mnm_app --monitor");
    expect_usage_error({"--monitor", "--bogus", "--db", error_db}, "Unknown option");
    expect_usage_error({"--monitor", "--db"}, "Usage: mnm_app --monitor");
    expect_usage_error({"--monitor", "--db", ""}, "Usage: mnm_app --monitor");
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
        test_cli_monitor_duplicate_and_errors();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
