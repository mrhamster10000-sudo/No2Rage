#include "mnm/infrastructure/history_reader.hpp"
#include "mnm/infrastructure/sqlite_cycle_sink.hpp"
#include <sqlite3.h>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

namespace {
using namespace mnm;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
void check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
struct Scratch {
    fs::path dir = "storage-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    Scratch() { check(fs::create_directory(dir), "scratch directory already exists"); }
    ~Scratch() { std::error_code ignored; fs::remove_all(dir, ignored); }
};
struct Reader {
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db{nullptr, sqlite3_close};
    explicit Reader(const fs::path& file) {
        sqlite3* raw = nullptr;
        int rc = sqlite3_open_v2(file.string().c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr);
        db.reset(raw);
        check(rc == SQLITE_OK, "cannot reopen database");
    }
    int scalar(const char* sql) {
        sqlite3_stmt* raw = nullptr;
        int rc = sqlite3_prepare_v2(db.get(), sql, -1, &raw, nullptr);
        std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(raw, sqlite3_finalize);
        check(rc == SQLITE_OK && sqlite3_step(raw) == SQLITE_ROW, sql);
        return sqlite3_column_int(raw, 0);
    }
};
struct RawDb {
    sqlite3* db = nullptr;
    explicit RawDb(const fs::path& file) {
        check(sqlite3_open(file.string().c_str(), &db) == SQLITE_OK, "cannot create fixture database");
    }
    ~RawDb() { sqlite3_close(db); }
    RawDb(const RawDb&) = delete;
    RawDb& operator=(const RawDb&) = delete;
    void exec(const char* sql) {
        char* message = nullptr;
        const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &message);
        const std::string error = message ? message : "fixture SQL failed";
        sqlite3_free(message);
        if (rc != SQLITE_OK) throw std::runtime_error("fixture SQL: " + error);
    }
};
constexpr int schema_version = 5;

void test_targets() {
    Scratch scratch;
    const auto file = scratch.dir / "targets.db";
    {
        SqliteCycleSink db(file);
        auto defaults = db.load_targets().list();
        check(defaults.size()==2 && defaults[0].ipv4=="4.2.2.4" && defaults[1].ipv4=="8.8.8.8", "wrong defaults");
        db.add_target({"new", "Name", "192.0.2.5"});
        db.edit_target({"new", "Changed", "192.0.2.6", true, 312ms});
        check(db.set_enabled("new",false), "disable failed");
        bool rejected=false;
        try { db.add_target({"new", "duplicate", "192.0.2.1"}); } catch(const std::invalid_argument&) { rejected=true; }
        check(rejected,"duplicate accepted");
    }
    {
        SqliteCycleSink db(file);
        auto targets=db.load_targets().list();
        check(targets.size()==3 && targets[2].id=="new" && targets[2].display_name=="Changed" && targets[2].ipv4=="192.0.2.6" && targets[2].timeout==312ms && !targets[2].enabled,"target fields not persisted");
        for(const auto& t:targets) check(db.remove_target(t.id),"remove failed");
    }
    check(SqliteCycleSink(file).load_targets().list().empty(),"deleted targets were reseeded");
}

void test_storage() {
    Scratch scratch;
    const auto file = scratch.dir / "history.db";
    Target a{"A's", "Alpha", "192.0.2.1"};
    Target b{"B", "Beta", "192.0.2.2"};
    const auto completed = std::chrono::steady_clock::time_point{75ms};
    const auto failure = std::make_error_code(std::errc::io_error);
    CycleEvent event{1, completed, {{a, {a.ipv4, ProbeStatus::Success, 2ms}}, {b, {b.ipv4, ProbeStatus::Error, {}, failure}}}};
    event.completed_utc = std::chrono::system_clock::time_point{1735787045678ms};
    {
        SqliteCycleSink sink(file);
        check(sink.deliver(event), "first delivery failed");
        check(!sink.deliver({1, completed, {}}), "duplicate cycle id in the same session must fail");
        check(sink.failure_count() == 1 && !sink.last_error().empty(), "duplicate cycle failure not observable");
        CycleEvent bad{2, completed, {event.outcomes[0], event.outcomes[0]}};
        check(!sink.deliver(bad), "duplicate target should roll back entire transaction");
        check(sink.failure_count() == 2, "duplicate target failure not counted");
        check(sink.deliver({3, completed, {{a, {a.ipv4, ProbeStatus::Timeout}}, {b, {b.ipv4, ProbeStatus::Cancelled}}}}), "failed delivery poisoned sink");
        check(sink.last_error().empty() && sink.failure_count() == 2, "successful delivery did not clear last error");
    }
    {
        SqliteCycleSink reopened(file);
        check(reopened.deliver(event), "controller-local ID cannot be reused on reopen");
    }
    Reader reader(file);
    check(reader.scalar("PRAGMA user_version") == schema_version, "incorrect schema version");
    check(reader.scalar("SELECT count(*) FROM monitor_cycles WHERE session_fk IS NOT NULL") == 3, "cycles not associated with sessions");
    check(reader.scalar("SELECT count(DISTINCT session_fk) FROM monitor_cycles") == 2, "reopen should use a new session");
    check(reader.scalar("SELECT count(*) FROM app_sessions WHERE clean=1 AND end_utc_ms IS NOT NULL") == 2, "sessions not closed cleanly");
    check(reader.scalar("SELECT count(*) FROM app_sessions WHERE clean=0") == 0, "cleanly closed database has unclean session");
    check(reader.scalar("SELECT count(*) FROM monitor_cycles WHERE cycle_id=1 AND completed_utc_ms=1735787045678") == 2, "UTC timestamp changed on reopen");
    check(reader.scalar("SELECT count(*) FROM monitor_cycles") == 3, "unexpected cycles after rollback/reopen");
    check(reader.scalar("SELECT count(*) FROM probe_results") == 6, "unexpected results after rollback/reopen");
    check(reader.scalar("SELECT count(*) FROM monitor_cycles WHERE cycle_id=1 AND completed_steady_ns=75000000") == 2, "ID or timestamp changed");
    check(reader.scalar("SELECT count(*) FROM probe_results JOIN monitor_cycles ON monitor_cycles.id=cycle_fk") == 6, "broken cycle link");
    check(reader.scalar("SELECT count(*) FROM probe_results WHERE target_id='A''s' AND status='Success' AND latency_ns=2000000 AND error_code IS NULL") == 2, "success fields changed");
    check(reader.scalar("SELECT count(*) FROM probe_results WHERE target_id='B' AND status='Error' AND latency_ns IS NULL AND length(error_category)>0 AND length(error_message)>0") == 2, "missing error details");
    check(reader.scalar("SELECT error_code FROM probe_results WHERE status='Error'") == failure.value(), "wrong error code");
    check(reader.scalar("SELECT count(DISTINCT status) FROM probe_results WHERE status IN ('Timeout','Cancelled') AND latency_ns IS NULL AND error_code IS NULL") == 2, "absent fields not preserved");
}

void test_sessions() {
    Scratch scratch;
    const auto file = scratch.dir / "sessions.db";
    std::int64_t first_id = 0;
    {
        SqliteCycleSink sink(file);
        first_id = sink.session_id();
        check(first_id > 0, "no active session on open");
        Reader reader(file);
        std::string sql = "SELECT count(*) FROM app_sessions WHERE id=" + std::to_string(first_id) +
                          " AND end_utc_ms IS NULL AND clean IS NULL AND start_utc_ms > 0";
        check(reader.scalar(sql.c_str()) == 1, "active session row incorrect");
        check(sink.close_session(), "clean close failed");
        check(sink.session_id() == 0, "session still active after close");
        check(!sink.close_session(), "second close must return false");
        const std::string closed = "SELECT count(*) FROM app_sessions WHERE id=" + std::to_string(first_id) +
                                   " AND end_utc_ms >= start_utc_ms AND clean=1";
        check(reader.scalar(closed.c_str()) == 1, "session not closed cleanly");
        CycleEvent after_close{1, std::chrono::steady_clock::time_point{1ms}, {}};
        check(!sink.deliver(after_close), "delivery after close must fail");
        check(sink.failure_count() == 1 && !sink.last_error().empty(), "closed-session failure not observable");
    }
    {
        SqliteCycleSink sink(file);
        check(sink.session_id() > first_id, "session IDs must grow");
    }
    {
        Reader reader(file);
        check(reader.scalar("SELECT count(*) FROM app_sessions") == 2, "previous session lost");
        check(reader.scalar("SELECT count(*) FROM app_sessions WHERE clean=1 AND end_utc_ms IS NOT NULL") == 2, "destructor did not close session");
    }
    {
        SqliteCycleSink first(file);
        const auto first_now = first.session_id();
        SqliteCycleSink second(file);
        check(second.session_id() != first_now, "second opener reused session ID");
        Reader reader(file);
        check(reader.scalar(("SELECT count(*) FROM app_sessions WHERE id=" + std::to_string(first_now) + " AND end_utc_ms IS NULL AND clean=0").c_str()) == 1, "unfinished session not marked unclean");
        check(reader.scalar(("SELECT count(*) FROM app_sessions WHERE id=" + std::to_string(second.session_id()) + " AND end_utc_ms IS NULL AND clean IS NULL").c_str()) == 1, "new session not active");
        check(second.close_session(), "second clean close failed");
        check(!first.close_session(), "stale opener closed a recovered session");
    }
    Reader reader(file);
    check(reader.scalar("SELECT count(*) FROM app_sessions") == 4, "session rows lost");
    check(reader.scalar("SELECT count(*) FROM app_sessions WHERE clean=0 AND end_utc_ms IS NULL") == 1, "unclean session state changed");
    check(reader.scalar("SELECT count(*) FROM app_sessions WHERE clean=1 AND end_utc_ms IS NOT NULL") == 3, "clean sessions lost");
}

void test_history() {
    Scratch scratch;
    const auto file = scratch.dir / "history-api.db";
    Target a{"A's", "Alpha", "192.0.2.1"};
    Target b{"B", "Beta", "192.0.2.2"};
    const auto failure = std::make_error_code(std::errc::timed_out);
    const auto steady1 = std::chrono::steady_clock::time_point{100ms};
    const auto steady2 = std::chrono::steady_clock::time_point{200ms};
    const auto utc1 = std::chrono::system_clock::time_point{1735787045000ms};
    const auto utc2 = std::chrono::system_clock::time_point{1735787046000ms};
    SessionId first = 0, second = 0;
    {
        SqliteCycleSink sink(file);
        first = sink.session_id();
        CycleEvent e1{1, steady1, {{a, {a.ipv4, ProbeStatus::Success, 2ms}}, {b, {b.ipv4, ProbeStatus::Error, {}, failure}}}};
        e1.completed_utc = utc1;
        CycleEvent e2{2, steady2, {{a, {a.ipv4, ProbeStatus::Timeout}}}};
        e2.completed_utc = utc2;
        check(sink.deliver(e1) && sink.deliver(e2), "history deliveries failed");
        auto cycles = sink.list_cycles();
        check(cycles.size() == 2 && cycles[0].cycle_id == 2 && cycles[1].cycle_id == 1, "cycle order wrong");
        check(cycles[0].session_id == first && cycles[1].session_id == first, "cycle session wrong");
        check(cycles[0].completed_steady == steady2 && cycles[0].completed_utc == utc2, "cycle timestamps wrong");
        auto results = sink.list_cycle_results(cycles[1].row_id);
        check(results.size() == 2, "result count wrong");
        check(results[0].target_id == "A's" && results[0].status == ProbeStatus::Success && results[0].latency == 2ms && !results[0].error_code, "success result wrong");
        check(results[1].target_id == "B" && results[1].status == ProbeStatus::Error && !results[1].latency && results[1].error_code == failure.value() && !results[1].error_category.empty() && !results[1].error_message.empty(), "error result wrong");
        auto sessions = sink.list_sessions();
        check(sessions.size() == 1 && sessions[0].id == first && sessions[0].state == SessionState::Active && !sessions[0].ended_utc, "active session record wrong");
    }
    {
        SqliteCycleSink sink(file);
        second = sink.session_id();
        check(second > first, "second session id wrong");
        CycleEvent e3{1, std::chrono::steady_clock::time_point{300ms}, {{a, {a.ipv4, ProbeStatus::Success, 5ms}}}};
        e3.completed_utc = std::chrono::system_clock::time_point{1735787047000ms};
        check(sink.deliver(e3), "second session delivery failed");
        check(sink.list_cycles(first).size() == 2, "session filter wrong");
        check(sink.list_cycles(std::nullopt, 1).size() == 1 && sink.list_cycles(std::nullopt, 1)[0].session_id == second, "limit/order wrong");
        auto history = sink.list_target_history("A's");
        check(history.size() == 3, "target history count wrong");
        check(history[0].cycle.session_id == second && history[0].cycle.cycle_id == 1 && history[0].result.latency == 5ms, "newest history wrong");
        check(history[2].cycle.session_id == first && history[2].cycle.cycle_id == 1 && history[2].result.status == ProbeStatus::Success, "oldest history wrong");
        check(sink.list_target_history("A's", 1).size() == 1, "target history limit wrong");
        check(sink.list_target_history("missing").empty(), "unknown target history not empty");
        check(sink.list_cycle_results(999999).empty(), "missing cycle results not empty");
        auto sessions = sink.list_sessions();
        check(sessions.size() == 2 && sessions[0].id == second && sessions[0].state == SessionState::Active, "sessions newest first wrong");
        auto found = sink.find_session(first);
        check(found && found->state == SessionState::Clean && found->ended_utc && found->ended_utc >= found->started_utc, "closed session lookup wrong");
        check(!sink.find_session(999999), "unknown session found");
        check(sink.close_session(), "close failed");
        sessions = sink.list_sessions();
        check(sessions[0].state == SessionState::Clean && sessions[0].ended_utc, "closed session not clean");
    }
    {
        SqliteCycleSink crashed(file);
        const auto crashed_id = crashed.session_id();
        SqliteCycleSink observer(file);
        auto sessions = observer.list_sessions();
        check(sessions.size() == 4 && sessions[0].id == observer.session_id() && sessions[0].state == SessionState::Active, "active/recovered sessions wrong");
        check(sessions[1].id == crashed_id && sessions[1].state == SessionState::Unclean && !sessions[1].ended_utc, "crashed session not unclean");
        check(sessions[2].state == SessionState::Clean && sessions[3].state == SessionState::Clean, "older clean sessions wrong");
        check(observer.close_session(), "observer close failed");
        check(!crashed.close_session(), "stale opener closed recovered session");
    }
}

void test_history_reader() {
    Scratch scratch;
    const auto file = scratch.dir / "history-reader.db";
    Target a{"A", "Alpha", "192.0.2.1"};
    Target b{"B", "Beta", "192.0.2.2"};
    Target c{"C", "Gamma", "192.0.2.3"};
    const auto utc1 = std::chrono::system_clock::time_point{1735787045000ms};
    const auto utc2 = std::chrono::system_clock::time_point{1735787046000ms};
    const auto failure = std::make_error_code(std::errc::timed_out);
    {
        SqliteCycleSink sink(file);
        CycleEvent e1{1, std::chrono::steady_clock::time_point{100ms},
                      {{a, {a.ipv4, ProbeStatus::Success, 2ms}},
                       {b, {b.ipv4, ProbeStatus::Timeout}},
                       {c, {c.ipv4, ProbeStatus::Cancelled}}}};
        e1.completed_utc = utc1;
        CycleEvent e2{2, std::chrono::steady_clock::time_point{200ms},
                      {{a, {a.ipv4, ProbeStatus::Success, 5ms}},
                       {b, {b.ipv4, ProbeStatus::Error, {}, failure}}}};
        e2.completed_utc = utc2;
        check(sink.deliver(e1) && sink.deliver(e2), "history reader fixture delivery failed");

        // Reading while a monitor session is active must not close or alter it.
        HistoryReader reader(file);
        const auto samples = reader.load_samples();
        check(samples.size() == 5, "active history sample count mismatch");
        check(samples[0].target_id == "A" && samples[0].status == ProbeStatus::Success &&
                  samples[0].latency == 2ms && samples[0].completed_utc == utc1,
              "first stored sample mismatch");
        check(samples[1].target_id == "B" && samples[1].status == ProbeStatus::Timeout &&
                  !samples[1].latency && samples[1].completed_utc == utc1,
              "timeout sample mismatch");
        check(samples[2].target_id == "C" && samples[2].status == ProbeStatus::Cancelled &&
                  !samples[2].latency,
              "cancelled sample mismatch");
        check(samples[3].target_id == "A" && samples[3].status == ProbeStatus::Success &&
                  samples[3].latency == 5ms && samples[3].completed_utc == utc2,
              "second cycle success sample mismatch");
        check(samples[4].target_id == "B" && samples[4].status == ProbeStatus::Error && !samples[4].latency &&
                  samples[4].completed_utc == utc2,
              "error sample mismatch");
        const auto sessions = sink.list_sessions();
        check(sessions.size() == 1 && sessions[0].state == SessionState::Active,
              "read-only history access changed the active session");
        check(sink.close_session(), "read-only history access prevented clean close");
    }

    // Add one older cycle with a UTC timestamp and one v1-style legacy cycle
    // without UTC. Only the timestamped records are analyzable.
    {
        RawDb raw(file);
        raw.exec("INSERT INTO monitor_cycles(cycle_id,completed_steady_ns,completed_utc_ms,session_fk) "
                 "VALUES(50,50000000,1735787040000,NULL);"
                 "INSERT INTO monitor_cycles(cycle_id,completed_steady_ns,completed_utc_ms,session_fk) "
                 "VALUES(51,51000000,NULL,NULL);"
                 "INSERT INTO probe_results(cycle_fk,target_id,status) VALUES(3,'early','Timeout');"
                 "INSERT INTO probe_results(cycle_fk,target_id,status,latency_ns) "
                 "VALUES(4,'legacy','Success',1);");
    }

    int cycles_before = 0, results_before = 0, sessions_before = 0;
    {
        Reader before(file);
        cycles_before = before.scalar("SELECT count(*) FROM monitor_cycles");
        results_before = before.scalar("SELECT count(*) FROM probe_results");
        sessions_before = before.scalar("SELECT count(*) FROM app_sessions");
        check(before.scalar("PRAGMA user_version") == schema_version, "history fixture schema mismatch");
        check(before.scalar("SELECT count(*) FROM app_sessions WHERE clean=1 AND end_utc_ms IS NOT NULL") == 1,
              "history fixture session not clean");
    }
    {
        HistoryReader reader(file);
        const auto samples = reader.load_samples();
        check(samples.size() == 6, "history reader should include only UTC-timestamped results");
        check(samples[0].target_id == "early" && samples[0].status == ProbeStatus::Timeout &&
                  samples[0].completed_utc == std::chrono::system_clock::time_point{1735787040000ms},
              "history reader must order samples chronologically");
        check(samples[1].target_id == "A" && samples[1].completed_utc == utc1,
              "history reader changed first cycle timestamp");
        check(samples[3].target_id == "C" && samples[3].status == ProbeStatus::Cancelled,
              "history reader must preserve cancelled results for the analyzer");
        check(samples[5].target_id == "B" && samples[5].status == ProbeStatus::Error &&
                  samples[5].completed_utc == utc2,
              "history reader changed last sample");
        for (const auto& sample : samples) {
            check(sample.target_id != "legacy", "legacy result without UTC timestamp was returned");
        }
    }
    {
        Reader after(file);
        check(after.scalar("SELECT count(*) FROM monitor_cycles") == cycles_before,
              "history reader changed cycle count");
        check(after.scalar("SELECT count(*) FROM probe_results") == results_before,
              "history reader changed result count");
        check(after.scalar("SELECT count(*) FROM app_sessions") == sessions_before,
              "history reader changed session count");
        check(after.scalar("PRAGMA user_version") == schema_version, "history reader changed schema version");
        check(after.scalar("SELECT count(*) FROM app_sessions WHERE clean=1 AND end_utc_ms IS NOT NULL") == 1,
              "history reader changed clean session state");
        check(after.scalar("SELECT count(*) FROM monitor_cycles WHERE completed_utc_ms=1735787045000") == 1,
              "history reader changed stored UTC timestamp");
    }

    const auto missing = scratch.dir / "missing.db";
    bool threw = false;
    try {
        HistoryReader reader(missing);
        (void)reader.load_samples();
    } catch (const std::runtime_error&) {
        threw = true;
    }
    check(threw && !fs::exists(missing), "read-only reader must not create a missing database");
}

void make_fixture(const fs::path& file, int version) {
    RawDb raw(file);
    raw.exec("CREATE TABLE monitor_cycles(id INTEGER PRIMARY KEY, cycle_id INTEGER NOT NULL CHECK(cycle_id > 0), completed_steady_ns INTEGER NOT NULL);");
    if (version >= 2) raw.exec("ALTER TABLE monitor_cycles ADD COLUMN completed_utc_ms INTEGER;");
    raw.exec("CREATE TABLE probe_results(id INTEGER PRIMARY KEY, cycle_fk INTEGER NOT NULL REFERENCES monitor_cycles(id), target_id TEXT NOT NULL, status TEXT NOT NULL, latency_ns INTEGER, error_category TEXT, error_code INTEGER, error_message TEXT, UNIQUE(cycle_fk, target_id));");
    if (version >= 3) {
        raw.exec("CREATE TABLE targets(position INTEGER PRIMARY KEY, id TEXT NOT NULL UNIQUE, name TEXT NOT NULL, ipv4 TEXT NOT NULL, enabled INTEGER NOT NULL CHECK(enabled IN(0,1)), timeout_ms INTEGER NOT NULL CHECK(timeout_ms>0));"
                 "INSERT INTO targets(id, name, ipv4, enabled, timeout_ms) VALUES('legacy', 'Legacy', '192.0.2.9', 1, 250);");
    }
    if (version >= 4) {
        raw.exec("CREATE TABLE app_sessions(id INTEGER PRIMARY KEY, start_utc_ms INTEGER NOT NULL, end_utc_ms INTEGER, clean INTEGER CHECK(clean IN (0,1)));"
                 "INSERT INTO app_sessions(id, start_utc_ms, end_utc_ms, clean) VALUES(1, 1000, 2000, 1), (2, 3000, NULL, NULL);");
    }
    if (version >= 5) {
        raw.exec("ALTER TABLE monitor_cycles ADD COLUMN session_fk INTEGER REFERENCES app_sessions(id);"
                 "CREATE UNIQUE INDEX ux_monitor_cycles_session_cycle ON monitor_cycles(session_fk, cycle_id) WHERE session_fk IS NOT NULL;"
                 "CREATE INDEX ix_monitor_cycles_session ON monitor_cycles(session_fk);"
                 "CREATE INDEX ix_probe_results_target ON probe_results(target_id);");
    }
    raw.exec(version == 1
        ? "INSERT INTO monitor_cycles(cycle_id, completed_steady_ns) VALUES(1, 75000000);"
        : "INSERT INTO monitor_cycles(cycle_id, completed_steady_ns, completed_utc_ms) VALUES(1, 75000000, 1735787045678);");
    raw.exec("INSERT INTO probe_results(cycle_fk, target_id, status, latency_ns) VALUES(1, 't1', 'Success', 2000000);"
             "INSERT INTO probe_results(cycle_fk, target_id, status) VALUES(1, 't2', 'Timeout');");
    if (version >= 5) {
        raw.exec("INSERT INTO monitor_cycles(id, cycle_id, completed_steady_ns, completed_utc_ms, session_fk) VALUES(2, 2, 200000000, 1735787045999, 1);"
                 "INSERT INTO probe_results(cycle_fk, target_id, status, latency_ns) VALUES(2, 't1', 'Success', 3000000);");
    }
    raw.exec(("PRAGMA user_version=" + std::to_string(version) + ";").c_str());
}

void test_migrations() {
    Scratch scratch;
    for (int version = 1; version <= 5; ++version) {
        const auto file = scratch.dir / ("legacy-v" + std::to_string(version) + ".db");
        make_fixture(file, version);
        const bool has_v5 = version >= 5;
        const int old_cycles = has_v5 ? 2 : 1;
        const int old_results = has_v5 ? 3 : 2;
        {
            SqliteCycleSink sink(file);
            Reader reader(file);
            check(reader.scalar("PRAGMA user_version") == schema_version, "legacy version not migrated");
            check(reader.scalar("SELECT count(*) FROM monitor_cycles") == old_cycles, "migration lost cycles");
            check(reader.scalar("SELECT count(*) FROM probe_results") == old_results, "migration lost results");
            check(reader.scalar(version == 1
                ? "SELECT count(*) FROM monitor_cycles WHERE completed_utc_ms IS NULL"
                : "SELECT count(*) FROM monitor_cycles WHERE completed_utc_ms=1735787045678") == 1, "UTC history changed");
            if (version <= 2) {
                check(reader.scalar("SELECT count(*) FROM targets") == 2, "defaults not seeded");
                check(reader.scalar("SELECT count(*) FROM targets WHERE ipv4='4.2.2.4' OR ipv4='8.8.8.8'") == 2, "wrong default targets");
            } else {
                check(reader.scalar("SELECT count(*) FROM targets") == 1, "existing targets changed");
                check(reader.scalar("SELECT count(*) FROM targets WHERE id='legacy' AND name='Legacy' AND ipv4='192.0.2.9' AND timeout_ms=250") == 1, "legacy target lost");
            }
            if (version < 4) {
                check(reader.scalar("SELECT count(*) FROM app_sessions") == 1, "new database should have one session");
                check(reader.scalar("SELECT count(*) FROM app_sessions WHERE end_utc_ms IS NULL AND clean IS NULL") == 1, "new session not active");
                check(sink.session_id() == 1, "unexpected session ID");
            } else {
                check(reader.scalar("SELECT count(*) FROM app_sessions") == 3, "existing sessions lost");
                check(reader.scalar("SELECT count(*) FROM app_sessions WHERE id=1 AND clean=1 AND end_utc_ms=2000") == 1, "clean session changed");
                check(reader.scalar("SELECT count(*) FROM app_sessions WHERE id=2 AND clean=0 AND end_utc_ms IS NULL") == 1, "unfinished session not marked unclean");
                check(reader.scalar("SELECT count(*) FROM app_sessions WHERE id=3 AND end_utc_ms IS NULL AND clean IS NULL") == 1, "new active session missing");
                check(sink.session_id() == 3, "session ID not continued");
            }
            if (has_v5) {
                check(reader.scalar("SELECT count(*) FROM monitor_cycles WHERE cycle_id=1 AND session_fk IS NULL") == 1, "legacy cycle association changed");
                check(reader.scalar("SELECT count(*) FROM monitor_cycles WHERE cycle_id=2 AND session_fk=1") == 1, "v5 session association lost");
            } else {
                check(reader.scalar("SELECT count(*) FROM monitor_cycles WHERE session_fk IS NULL") == old_cycles, "legacy cycles should stay unassociated");
            }
            const auto records = sink.list_cycles();
            check(records.size() == static_cast<std::size_t>(old_cycles), "history API cycle count mismatch");
            check(records.back().session_id == 0 && records.back().cycle_id == 1, "legacy cycle should be unassociated");
            if (version == 1) check(!records.back().completed_utc, "v1 cycle UTC should stay unknown");
            if (has_v5) {
                check(records.front().session_id == 1 && records.front().cycle_id == 2, "v5 associated cycle missing from history");
                check(sink.list_cycle_results(records.front().row_id).size() == 1, "v5 cycle results missing");
            }
            Target t{"t1", "T1", "192.0.2.1"};
            CycleEvent event{1, std::chrono::steady_clock::time_point{75ms}, {{t, {t.ipv4, ProbeStatus::Success, 2ms}}}};
            event.completed_utc = std::chrono::system_clock::time_point{1735787045678ms};
            check(sink.deliver(event), "cannot append after migration");
            const auto active = std::to_string(sink.session_id());
            check(reader.scalar(("SELECT count(*) FROM monitor_cycles WHERE cycle_id=1 AND session_fk=" + active).c_str()) == 1, "new cycle not linked to active session");
            check(reader.scalar(("SELECT count(*) FROM probe_results JOIN monitor_cycles ON monitor_cycles.id=cycle_fk WHERE monitor_cycles.session_fk=" + active).c_str()) == 1, "new results not linked to active session");
            check(sink.list_cycles(sink.session_id()).size() == 1, "history API active session filter wrong");
            const auto latest = sink.list_target_history("t1", 1);
            check(latest.size() == 1 && latest[0].cycle.session_id == sink.session_id(), "history API target filter wrong");
        }
        Reader after(file);
        check(after.scalar("SELECT count(*) FROM monitor_cycles") == old_cycles + 1, "migrated records changed");
        check(after.scalar("SELECT count(*) FROM probe_results") == old_results + 1, "migrated results changed");
        check(after.scalar("SELECT count(*) FROM app_sessions WHERE clean=1 AND end_utc_ms IS NOT NULL") == (version >= 4 ? 2 : 1), "normal shutdown did not close session");
        if (version >= 4) check(after.scalar("SELECT count(*) FROM app_sessions WHERE id=2 AND clean=0 AND end_utc_ms IS NULL") == 1, "recovered session overwritten");
    }
    // Future schema versions must be rejected without modification.
    const auto future = scratch.dir / "future.db";
    make_fixture(future, 5);
    {
        SqliteCycleSink current(future);
        current.close_session();
    }
    {
        RawDb raw(future);
        raw.exec(("PRAGMA user_version=" + std::to_string(schema_version + 1) + ";").c_str());
    }
    bool rejected = false;
    try { SqliteCycleSink sink(future); } catch (const std::runtime_error&) { rejected = true; }
    Reader reader(future);
    check(rejected && reader.scalar("PRAGMA user_version") == schema_version + 1, "future schema not rejected or modified");
}
}
int main() {
    try { test_targets(); test_storage(); test_sessions(); test_history(); test_history_reader(); test_migrations(); }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
