#include "mnm/infrastructure/sqlite_cycle_sink.hpp"
#include <sqlite3.h>
#include <algorithm>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace mnm {
namespace {
void require(sqlite3* db, int rc, int expected = SQLITE_OK) {
    if (rc != expected) throw std::runtime_error(sqlite3_errmsg(db));
}
void exec(sqlite3* db, const char* sql) {
    require(db, sqlite3_exec(db, sql, nullptr, nullptr, nullptr));
}
struct Transaction {
    sqlite3* db;
    explicit Transaction(sqlite3* connection) : db(connection) { exec(db, "BEGIN IMMEDIATE"); }
    ~Transaction() {
        if (!sqlite3_get_autocommit(db)) sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    }
    void commit() { exec(db, "COMMIT"); }
};
class Statement {
public:
    Statement(sqlite3* db, const char* sql) : db_(db) {
        require(db_, sqlite3_prepare_v2(db_, sql, -1, &stmt_, nullptr));
    }
    Statement(const Statement&) = delete;
    ~Statement() { sqlite3_finalize(stmt_); }
    bool next() {
        const int rc = sqlite3_step(stmt_);
        if (rc == SQLITE_ROW) return true;
        require(db_, rc, SQLITE_DONE);
        return false;
    }
    std::string string_at(int col) const {
        const auto* value = sqlite3_column_text(stmt_, col);
        if (!value) throw std::runtime_error("unexpected NULL text column");
        return {reinterpret_cast<const char*>(value), static_cast<std::size_t>(sqlite3_column_bytes(stmt_, col))};
    }
    sqlite3_int64 int_at(int col) const { return sqlite3_column_int64(stmt_, col); }
    bool null_at(int col) const { return sqlite3_column_type(stmt_, col) == SQLITE_NULL; }
    int version() {
        require(db_, sqlite3_step(stmt_), SQLITE_ROW);
        return sqlite3_column_int(stmt_, 0);
    }
    void number(int index, sqlite3_int64 value) { require(db_, sqlite3_bind_int64(stmt_, index, value)); }
    void text(int index, std::string_view value) {
        require(db_, sqlite3_bind_text64(stmt_, index, value.data(), value.size(), SQLITE_TRANSIENT, SQLITE_UTF8));
    }
    void insert() {
        require(db_, sqlite3_step(stmt_), SQLITE_DONE);
        require(db_, sqlite3_reset(stmt_));
        require(db_, sqlite3_clear_bindings(stmt_)); // absent optional fields remain NULL
    }
private:
    sqlite3* db_;
    sqlite3_stmt* stmt_ = nullptr;
};

void bind_target(Statement& s, const Target& t) {
    s.text(1,t.id); s.text(2,t.display_name); s.text(3,t.ipv4); s.number(4,t.enabled); s.number(5,t.timeout.count());
}
void insert_target(sqlite3* db, const Target& t) {
    Statement s(db,"INSERT INTO targets(id,name,ipv4,enabled,timeout_ms) VALUES(?,?,?,?,?)");
    bind_target(s,t); s.insert();
}
void ensure_unique_address(sqlite3* db, std::string_view address, std::string_view excluded_id = {}) {
    Statement s(db, "SELECT id,ipv4 FROM targets");
    while (s.next()) {
        if (!excluded_id.empty() && s.string_at(0) == excluded_id) continue;
        if (same_target_address(s.string_at(1), address))
            throw std::invalid_argument("duplicate target address: " + std::string(address));
    }
}
const char* status_name(ProbeStatus status) {
    switch (status) {
    case ProbeStatus::Success: return "Success";
    case ProbeStatus::Timeout: return "Timeout";
    case ProbeStatus::Error: return "Error";
    case ProbeStatus::Cancelled: return "Cancelled";
    }
    throw std::invalid_argument("unknown probe status");
}
sqlite3_int64 now_utc_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}
std::chrono::system_clock::time_point utc_from_ms(sqlite3_int64 value) {
    return std::chrono::system_clock::time_point{std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::milliseconds{value})};
}
sqlite3_int64 limit_to_int64(std::size_t limit) {
    return static_cast<sqlite3_int64>(std::min<std::size_t>(limit, static_cast<std::size_t>(std::numeric_limits<sqlite3_int64>::max())));
}
ProbeStatus status_from_text(std::string_view text) {
    if (text == "Success") return ProbeStatus::Success;
    if (text == "Timeout") return ProbeStatus::Timeout;
    if (text == "Error") return ProbeStatus::Error;
    if (text == "Cancelled") return ProbeStatus::Cancelled;
    throw std::runtime_error("unknown stored probe status");
}
StoredProbeResult read_result(const Statement& s, int col) {
    StoredProbeResult r;
    r.target_id = s.string_at(col);
    r.status = status_from_text(s.string_at(col + 1));
    if (!s.null_at(col + 2)) r.latency = std::chrono::nanoseconds{s.int_at(col + 2)};
    if (!s.null_at(col + 3)) r.error_category = s.string_at(col + 3);
    if (!s.null_at(col + 4)) r.error_code = static_cast<int>(s.int_at(col + 4));
    if (!s.null_at(col + 5)) r.error_message = s.string_at(col + 5);
    return r;
}
CycleRecord read_cycle(const Statement& s, int col) {
    CycleRecord c;
    c.row_id = s.int_at(col);
    if (!s.null_at(col + 1)) c.session_id = s.int_at(col + 1);
    c.cycle_id = static_cast<CycleId>(s.int_at(col + 2));
    c.completed_steady = std::chrono::steady_clock::time_point{std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds{s.int_at(col + 3)})};
    if (!s.null_at(col + 4)) c.completed_utc = utc_from_ms(s.int_at(col + 4));
    return c;
}
SessionRecord read_session(const Statement& s) {
    SessionRecord r;
    r.id = s.int_at(0);
    r.started_utc = utc_from_ms(s.int_at(1));
    if (!s.null_at(2)) r.ended_utc = utc_from_ms(s.int_at(2));
    if (s.null_at(3)) r.state = SessionState::Active;
    else r.state = s.int_at(3) != 0 ? SessionState::Clean : SessionState::Unclean;
    return r;
}
}

void SqliteCycleSink::Close::operator()(sqlite3* db) const noexcept { sqlite3_close(db); }

SqliteCycleSink::SqliteCycleSink(const std::filesystem::path& file, std::chrono::milliseconds busy_timeout) {
    if (busy_timeout.count() < 0) throw std::invalid_argument("busy timeout must not be negative");
    const auto utf8 = file.u8string();
    sqlite3* db = nullptr;
    const int rc = sqlite3_open_v2(reinterpret_cast<const char*>(utf8.c_str()), &db,
                                   SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    db_.reset(db);
    require(db, rc);
    // Wait for concurrent writers up to the configured budget instead of
    // failing immediately; WAL lets readers proceed during a writer transaction.
    sqlite3_busy_timeout(db, static_cast<int>(std::min<std::int64_t>(busy_timeout.count(), std::numeric_limits<int>::max())));
    exec(db, "PRAGMA journal_mode=WAL");
    exec(db, "PRAGMA foreign_keys=ON");
    Transaction tx(db);
    int version = Statement(db, "PRAGMA user_version").version();
    if (version == 0) {
        exec(db, R"sql(
            CREATE TABLE monitor_cycles (
                id INTEGER PRIMARY KEY, cycle_id INTEGER NOT NULL CHECK(cycle_id > 0),
                completed_steady_ns INTEGER NOT NULL
            );
            CREATE TABLE probe_results (
                id INTEGER PRIMARY KEY, cycle_fk INTEGER NOT NULL REFERENCES monitor_cycles(id),
                target_id TEXT NOT NULL, status TEXT NOT NULL, latency_ns INTEGER,
                error_category TEXT, error_code INTEGER, error_message TEXT,
                UNIQUE(cycle_fk, target_id)
            );
        )sql");
        exec(db, "PRAGMA user_version=1");
        version = 1;
    }
    if (version == 1) {
        // v1 has no mapping from its monotonic epoch to UTC. Leave legacy times NULL.
        exec(db, "ALTER TABLE monitor_cycles ADD COLUMN completed_utc_ms INTEGER");
        exec(db, "PRAGMA user_version=2");
        version = 2;
    }
    if (version == 2) {
        exec(db, "CREATE TABLE targets(position INTEGER PRIMARY KEY,id TEXT NOT NULL UNIQUE,name TEXT NOT NULL,ipv4 TEXT NOT NULL,enabled INTEGER NOT NULL CHECK(enabled IN(0,1)),timeout_ms INTEGER NOT NULL CHECK(timeout_ms>0))");
        for (const auto& t : TargetManager::with_default_targets().list()) insert_target(db, t);
        exec(db, "PRAGMA user_version=3");
        version = 3;
    }
    if (version == 3) {
        exec(db, "CREATE TABLE app_sessions(id INTEGER PRIMARY KEY, start_utc_ms INTEGER NOT NULL, end_utc_ms INTEGER, clean INTEGER CHECK(clean IN (0,1)))");
        exec(db, "PRAGMA user_version=4");
        version = 4;
    }
    if (version == 4) {
        // Legacy cycles keep session_fk NULL; new cycles link to their session.
        exec(db, "ALTER TABLE monitor_cycles ADD COLUMN session_fk INTEGER REFERENCES app_sessions(id)");
        // Controller cycle IDs restart at 1 per run; identity is (session_fk, cycle_id).
        exec(db, "CREATE UNIQUE INDEX ux_monitor_cycles_session_cycle ON monitor_cycles(session_fk, cycle_id) WHERE session_fk IS NOT NULL");
        exec(db, "CREATE INDEX ix_monitor_cycles_session ON monitor_cycles(session_fk)");
        exec(db, "CREATE INDEX ix_probe_results_target ON probe_results(target_id)");
        exec(db, "PRAGMA user_version=5");
        version = 5;
    }
    if (version != 5) {
        throw std::runtime_error("unsupported monitor database schema version");
    }
    // Sessions left unfinished by an earlier process are marked unclean before
    // the new active session is opened. All prior rows are preserved.
    exec(db, "UPDATE app_sessions SET clean=0 WHERE end_utc_ms IS NULL AND clean IS NULL");
    {
        Statement insert(db, "INSERT INTO app_sessions(start_utc_ms, clean) VALUES(?, NULL)");
        insert.number(1, now_utc_ms());
        insert.insert();
    }
    session_id_ = sqlite3_last_insert_rowid(db);
    tx.commit();
}

SqliteCycleSink::~SqliteCycleSink() {
    close_session();
}

std::int64_t SqliteCycleSink::session_id() const {
    std::lock_guard lock(mutex_);
    return session_id_;
}

bool SqliteCycleSink::close_session() noexcept {
    std::lock_guard lock(mutex_);
    if (session_id_ == 0) return false;
    try {
        Transaction tx(db_.get());
        Statement s(db_.get(), "UPDATE app_sessions SET end_utc_ms=?, clean=1 WHERE id=? AND end_utc_ms IS NULL AND clean IS NULL");
        s.number(1, now_utc_ms());
        s.number(2, session_id_);
        s.insert();
        if (sqlite3_changes(db_.get()) == 0) {
            session_id_ = 0;
            last_error_ = "session was already closed or marked unclean";
            return false;
        }
        tx.commit();
        session_id_ = 0;
        last_error_.clear();
        return true;
    } catch (const std::exception& e) {
        last_error_ = e.what();
        return false;
    } catch (...) {
        last_error_ = "unknown storage error";
        return false;
    }
}

std::string SqliteCycleSink::last_error() const {
    std::lock_guard lock(mutex_);
    return last_error_;
}

std::uint64_t SqliteCycleSink::failure_count() const noexcept {
    return failures_.load(std::memory_order_relaxed);
}

TargetManager SqliteCycleSink::load_targets() {
    std::lock_guard lock(mutex_);
    Statement s(db_.get(),"SELECT id,name,ipv4,enabled,timeout_ms FROM targets ORDER BY position");
    TargetManager targets;
    while (s.next()) targets.add({s.string_at(0),s.string_at(1),s.string_at(2),s.int_at(3)!=0,std::chrono::milliseconds{s.int_at(4)}});
    return targets;
}
void SqliteCycleSink::add_target(const Target& t) {
    TargetManager{}.add(t); // Apply the core validation contract before writing.
    std::lock_guard lock(mutex_);
    Transaction tx(db_.get());
    Statement exists(db_.get(),"SELECT 1 FROM targets WHERE id=?");
    exists.text(1,t.id);
    if(exists.next()) throw std::invalid_argument("duplicate target id: " + t.id);
    ensure_unique_address(db_.get(), t.ipv4);
    insert_target(db_.get(),t);
    tx.commit();
}
void SqliteCycleSink::edit_target(const Target& t) {
    TargetManager{}.add(t);
    std::lock_guard lock(mutex_);
    Transaction tx(db_.get());
    ensure_unique_address(db_.get(), t.ipv4, t.id);
    Statement s(db_.get(),"UPDATE targets SET name=?2,ipv4=?3,enabled=?4,timeout_ms=?5 WHERE id=?1");
    bind_target(s,t); s.insert();
    if(!sqlite3_changes(db_.get())) throw std::out_of_range("unknown target id: " + t.id);
    tx.commit();
}
bool SqliteCycleSink::remove_target(std::string_view id) {
    std::lock_guard lock(mutex_);
    Statement s(db_.get(),"DELETE FROM targets WHERE id=?");
    s.text(1,id); s.insert(); return sqlite3_changes(db_.get())!=0;
}
bool SqliteCycleSink::set_enabled(std::string_view id,bool enabled) {
    std::lock_guard lock(mutex_);
    Statement s(db_.get(),"UPDATE targets SET enabled=? WHERE id=?");
    s.number(1,enabled); s.text(2,id); s.insert(); return sqlite3_changes(db_.get())!=0;
}
void SqliteCycleSink::set_all_timeouts(std::chrono::milliseconds timeout) {
    if (timeout <= std::chrono::milliseconds::zero())
        throw std::invalid_argument("probe timeout must be positive");
    std::lock_guard lock(mutex_);
    Transaction tx(db_.get());
    Statement s(db_.get(), "UPDATE targets SET timeout_ms=?");
    s.number(1, timeout.count());
    s.insert();
    tx.commit();
}

bool SqliteCycleSink::deliver(const CycleEvent& event) {
    std::lock_guard lock(mutex_);
    auto fail = [&](std::string message) {
        last_error_ = std::move(message);
        failures_.fetch_add(1, std::memory_order_relaxed);
        return false;
    };
    if (!event.cycle_id || event.cycle_id > static_cast<CycleId>(std::numeric_limits<sqlite3_int64>::max()))
        return fail("cycle id out of range");
    if (session_id_ == 0) return fail("no active session");
    auto* db = db_.get();
    try {
        Transaction tx(db);
        Statement cycle(db, "INSERT INTO monitor_cycles(cycle_id,completed_steady_ns,completed_utc_ms,session_fk) VALUES(?,?,?,?)");
        cycle.number(1, static_cast<sqlite3_int64>(event.cycle_id));
        cycle.number(2, std::chrono::duration_cast<std::chrono::nanoseconds>(event.completed_at.time_since_epoch()).count());
        cycle.number(3, std::chrono::duration_cast<std::chrono::milliseconds>(event.completed_utc.time_since_epoch()).count());
        cycle.number(4, session_id_);
        cycle.insert();
        // Link results to this database row, not the controller-local cycle ID.
        const auto key = sqlite3_last_insert_rowid(db);
        Statement row(db, "INSERT INTO probe_results(cycle_fk,target_id,status,latency_ns,error_category,error_code,error_message) VALUES(?,?,?,?,?,?,?)");
        for (const auto& outcome : event.outcomes) {
            const auto& result = outcome.result;
            row.number(1, key);
            row.text(2, outcome.target.id);
            row.text(3, status_name(result.status));
            if (result.latency) row.number(4, std::chrono::duration_cast<std::chrono::nanoseconds>(*result.latency).count());
            if (result.error) {
                row.text(5, result.error.category().name());
                row.number(6, result.error.value());
                row.text(7, result.error.message());
            }
            row.insert();
        }
        tx.commit();
        last_error_.clear();
        return true;
    } catch (const std::exception& e) {
        return fail(e.what());
    } catch (...) {
        return fail("unknown storage error");
    }
}

std::vector<SessionRecord> SqliteCycleSink::list_sessions() const {
    std::lock_guard lock(mutex_);
    Statement s(db_.get(), "SELECT id,start_utc_ms,end_utc_ms,clean FROM app_sessions ORDER BY id DESC");
    std::vector<SessionRecord> out;
    while (s.next()) out.push_back(read_session(s));
    return out;
}

std::optional<SessionRecord> SqliteCycleSink::find_session(SessionId id) const {
    std::lock_guard lock(mutex_);
    Statement s(db_.get(), "SELECT id,start_utc_ms,end_utc_ms,clean FROM app_sessions WHERE id=?");
    s.number(1, id);
    if (!s.next()) return std::nullopt;
    return read_session(s);
}

std::vector<CycleRecord> SqliteCycleSink::list_cycles(std::optional<SessionId> session, std::size_t limit) const {
    std::lock_guard lock(mutex_);
    std::vector<CycleRecord> out;
    if (limit == 0) return out;
    const char* sql = session
        ? "SELECT id,session_fk,cycle_id,completed_steady_ns,completed_utc_ms FROM monitor_cycles WHERE session_fk=? ORDER BY id DESC LIMIT ?"
        : "SELECT id,session_fk,cycle_id,completed_steady_ns,completed_utc_ms FROM monitor_cycles ORDER BY id DESC LIMIT ?";
    Statement s(db_.get(), sql);
    int index = 1;
    if (session) s.number(index++, *session);
    s.number(index, limit_to_int64(limit));
    while (s.next()) out.push_back(read_cycle(s, 0));
    return out;
}

std::vector<StoredProbeResult> SqliteCycleSink::list_cycle_results(std::int64_t cycle_row_id) const {
    std::lock_guard lock(mutex_);
    Statement s(db_.get(), "SELECT target_id,status,latency_ns,error_category,error_code,error_message FROM probe_results WHERE cycle_fk=? ORDER BY id");
    s.number(1, cycle_row_id);
    std::vector<StoredProbeResult> out;
    while (s.next()) out.push_back(read_result(s, 0));
    return out;
}

std::vector<TargetHistoryEntry> SqliteCycleSink::list_target_history(std::string_view target_id, std::size_t limit) const {
    std::lock_guard lock(mutex_);
    std::vector<TargetHistoryEntry> out;
    if (limit == 0) return out;
    Statement s(db_.get(),
        "SELECT c.id,c.session_fk,c.cycle_id,c.completed_steady_ns,c.completed_utc_ms,"
        "pr.target_id,pr.status,pr.latency_ns,pr.error_category,pr.error_code,pr.error_message "
        "FROM probe_results pr JOIN monitor_cycles c ON c.id=pr.cycle_fk "
        "WHERE pr.target_id=? ORDER BY c.id DESC, pr.id ASC LIMIT ?");
    s.text(1, target_id);
    s.number(2, limit_to_int64(limit));
    while (s.next()) {
        TargetHistoryEntry entry;
        entry.cycle = read_cycle(s, 0);
        entry.result = read_result(s, 5);
        out.push_back(std::move(entry));
    }
    return out;
}
}
