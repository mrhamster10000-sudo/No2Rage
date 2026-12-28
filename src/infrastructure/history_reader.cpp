#include "mnm/infrastructure/history_reader.hpp"

#include <sqlite3.h>
#include <algorithm>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

namespace mnm {
namespace {
void check_sqlite(int rc, sqlite3* db, const char* action) {
    if (rc == SQLITE_OK || rc == SQLITE_DONE || rc == SQLITE_ROW) return;
    const char* message = db ? sqlite3_errmsg(db) : "unknown SQLite error";
    throw std::runtime_error(std::string(action) + ": " + (message ? message : "unknown SQLite error"));
}

class Statement final {
public:
    Statement(sqlite3* db, const std::string& sql) : db_(db) {
        check_sqlite(sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt_, nullptr), db_,
                     "cannot prepare history query");
    }
    ~Statement() {
        if (stmt_) sqlite3_finalize(stmt_);
    }
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;

    bool next() {
        const int rc = sqlite3_step(stmt_);
        if (rc == SQLITE_ROW) return true;
        if (rc == SQLITE_DONE) return false;
        check_sqlite(rc, db_, "cannot read monitoring history");
        return false;
    }
    bool null_at(int col) const { return sqlite3_column_type(stmt_, col) == SQLITE_NULL; }
    sqlite3_int64 int_at(int col) const { return sqlite3_column_int64(stmt_, col); }
    std::string string_at(int col) const {
        const unsigned char* text = sqlite3_column_text(stmt_, col);
        return text ? std::string(reinterpret_cast<const char*>(text)) : std::string{};
    }
    void bind_text(int index, std::string_view value) {
        check_sqlite(sqlite3_bind_text(stmt_, index, value.data(), static_cast<int>(value.size()),
                                       SQLITE_TRANSIENT),
                     db_, "cannot bind history filter");
    }
    void bind_int64(int index, std::int64_t value) {
        check_sqlite(sqlite3_bind_int64(stmt_, index, value), db_, "cannot bind history filter");
    }

private:
    sqlite3* db_ = nullptr;
    sqlite3_stmt* stmt_ = nullptr;
};

ProbeStatus status_from_text(std::string_view text) {
    if (text == "Success") return ProbeStatus::Success;
    if (text == "Timeout") return ProbeStatus::Timeout;
    if (text == "Error") return ProbeStatus::Error;
    if (text == "Cancelled") return ProbeStatus::Cancelled;
    throw std::runtime_error("stored history contains an unknown probe status");
}

StoredHistorySample read_sample(const Statement& stmt) {
    StoredHistorySample sample;
    sample.completed_utc = std::chrono::system_clock::time_point{
        std::chrono::milliseconds{stmt.int_at(0)}};
    sample.target_id = stmt.string_at(1);
    sample.status = status_from_text(stmt.string_at(2));
    if (!stmt.null_at(3)) sample.latency = std::chrono::nanoseconds{stmt.int_at(3)};
    return sample;
}
}

void HistoryReader::Close::operator()(sqlite3* db) const noexcept {
    if (db) sqlite3_close(db);
}

HistoryReader::HistoryReader(const std::filesystem::path& file, std::chrono::milliseconds busy_timeout) {
    sqlite3* raw = nullptr;
    const auto utf8 = file.u8string();
    const int rc = sqlite3_open_v2(reinterpret_cast<const char*>(utf8.c_str()), &raw,
                                   SQLITE_OPEN_READONLY, nullptr);
    if (rc != SQLITE_OK) {
        const std::string message = raw ? sqlite3_errmsg(raw) : "unable to open database file";
        if (raw) sqlite3_close(raw);
        throw std::runtime_error(message);
    }
    db_.reset(raw);
    const auto timeout = std::min<std::int64_t>(busy_timeout.count(), std::numeric_limits<int>::max());
    sqlite3_busy_timeout(db_.get(), static_cast<int>(timeout));
}

HistoryReader::~HistoryReader() = default;

std::vector<StoredHistorySample> HistoryReader::load_samples() const {
    if (!db_) throw std::runtime_error("history database is not open");
    Statement stmt(db_.get(),
                   "SELECT c.completed_utc_ms, pr.target_id, pr.status, pr.latency_ns "
                   "FROM probe_results pr JOIN monitor_cycles c ON c.id = pr.cycle_fk "
                   "WHERE c.completed_utc_ms IS NOT NULL "
                   "ORDER BY c.completed_utc_ms ASC, c.id ASC, pr.id ASC");
    std::vector<StoredHistorySample> out;
    while (stmt.next()) out.push_back(read_sample(stmt));
    return out;
}

HistoryPage HistoryReader::load_page(const HistoryQuery& query,
                                     const std::function<bool()>& cancelled) const {
    if (!db_) throw std::runtime_error("history database is not open");
    if (query.limit == 0 || query.limit > max_history_page_size)
        throw std::invalid_argument("history page limit must be between 1 and " +
                                    std::to_string(max_history_page_size));
    if (query.offset > static_cast<std::size_t>(std::numeric_limits<sqlite3_int64>::max()))
        throw std::invalid_argument("history page offset is out of range");
    HistoryPage page;
    page.offset = query.offset;
    page.limit = query.limit;
    const auto is_cancelled = [&] { return cancelled && cancelled(); };
    if (is_cancelled()) {
        page.cancelled = true;
        return page;
    }

    std::string sql =
        "SELECT c.completed_utc_ms, pr.target_id, pr.status, pr.latency_ns "
        "FROM probe_results pr JOIN monitor_cycles c ON c.id = pr.cycle_fk "
        "WHERE c.completed_utc_ms IS NOT NULL";
    if (query.target_id) sql += " AND pr.target_id = ?";
    if (query.from_utc) sql += " AND c.completed_utc_ms >= ?";
    if (query.to_utc) sql += " AND c.completed_utc_ms <= ?";
    sql += " ORDER BY c.completed_utc_ms ASC, c.id ASC, pr.id ASC LIMIT ? OFFSET ?";

    Statement stmt(db_.get(), sql);
    int index = 1;
    if (query.target_id) stmt.bind_text(index++, *query.target_id);
    if (query.from_utc) {
        stmt.bind_int64(index++, std::chrono::duration_cast<std::chrono::milliseconds>(
                                     query.from_utc->time_since_epoch())
                                     .count());
    }
    if (query.to_utc) {
        stmt.bind_int64(index++, std::chrono::duration_cast<std::chrono::milliseconds>(
                                     query.to_utc->time_since_epoch())
                                     .count());
    }
    stmt.bind_int64(index++, static_cast<std::int64_t>(query.limit + 1));
    stmt.bind_int64(index, static_cast<std::int64_t>(query.offset));

    page.samples.reserve(query.limit);
    while (stmt.next()) {
        if (is_cancelled()) {
            page.samples.clear();
            page.has_more = false;
            page.cancelled = true;
            return page;
        }
        if (page.samples.size() == query.limit) {
            page.has_more = true;
            break;
        }
        page.samples.push_back(read_sample(stmt));
    }
    if (is_cancelled()) {
        page.samples.clear();
        page.has_more = false;
        page.cancelled = true;
    }
    return page;
}

HistorySessionPage HistoryReader::load_sessions(const HistorySessionQuery& query,
                                                const std::function<bool()>& cancelled) const {
    if (!db_) throw std::runtime_error("history database is not open");
    if (query.limit == 0 || query.limit > max_history_session_page_size)
        throw std::invalid_argument("history session page limit must be between 1 and " +
                                    std::to_string(max_history_session_page_size));
    if (query.offset > static_cast<std::size_t>(std::numeric_limits<sqlite3_int64>::max()))
        throw std::invalid_argument("history session page offset is out of range");
    if (query.from_utc && query.to_utc && *query.from_utc > *query.to_utc)
        throw std::invalid_argument("history session time range is reversed");
    HistorySessionPage page;
    page.offset = query.offset;
    page.limit = query.limit;
    const auto is_cancelled = [&] { return cancelled && cancelled(); };
    if (is_cancelled()) {
        page.cancelled = true;
        return page;
    }

    std::string sql =
        "SELECT id, start_utc_ms, end_utc_ms, clean FROM app_sessions WHERE 1=1";
    if (query.to_utc) sql += " AND start_utc_ms <= ?";
    if (query.from_utc) sql += " AND (end_utc_ms IS NULL OR end_utc_ms >= ?)";
    sql += " ORDER BY start_utc_ms DESC, id DESC LIMIT ? OFFSET ?";

    Statement stmt(db_.get(), sql);
    int index = 1;
    if (query.to_utc) {
        stmt.bind_int64(index++, std::chrono::duration_cast<std::chrono::milliseconds>(
                                     query.to_utc->time_since_epoch())
                                     .count());
    }
    if (query.from_utc) {
        stmt.bind_int64(index++, std::chrono::duration_cast<std::chrono::milliseconds>(
                                     query.from_utc->time_since_epoch())
                                     .count());
    }
    stmt.bind_int64(index++, static_cast<std::int64_t>(query.limit + 1));
    stmt.bind_int64(index, static_cast<std::int64_t>(query.offset));

    page.sessions.reserve(query.limit);
    while (stmt.next()) {
        if (is_cancelled()) {
            page.sessions.clear();
            page.has_more = false;
            page.cancelled = true;
            return page;
        }
        if (page.sessions.size() == query.limit) {
            page.has_more = true;
            break;
        }
        StoredHistorySession session;
        session.id = stmt.int_at(0);
        session.started_utc = std::chrono::system_clock::time_point{
            std::chrono::milliseconds{stmt.int_at(1)}};
        if (!stmt.null_at(2)) {
            session.ended_utc = std::chrono::system_clock::time_point{
                std::chrono::milliseconds{stmt.int_at(2)}};
        }
        if (session.id == query.owner_session_id && stmt.null_at(2)) {
            session.state = HistorySessionState::Active;
        } else if (stmt.null_at(2)) {
            // No end timestamp and not the caller's live session: the process
            // that owned it did not close it cleanly (or ownership is unknown).
            session.state = HistorySessionState::Unfinished;
        } else if (!stmt.null_at(3) && stmt.int_at(3) != 0) {
            session.state = HistorySessionState::Clean;
        } else {
            session.state = HistorySessionState::Unclean;
        }
        page.sessions.push_back(std::move(session));
    }
    if (is_cancelled()) {
        page.sessions.clear();
        page.has_more = false;
        page.cancelled = true;
    }
    return page;
}

HistoryTimeBounds HistoryReader::load_time_bounds(const std::function<bool()>& cancelled) const {
    if (!db_) throw std::runtime_error("history database is not open");
    HistoryTimeBounds bounds;
    if (cancelled && cancelled()) return bounds;
    Statement stmt(db_.get(),
                   "SELECT MIN(c.completed_utc_ms), MAX(c.completed_utc_ms) "
                   "FROM probe_results pr JOIN monitor_cycles c ON c.id = pr.cycle_fk "
                   "WHERE c.completed_utc_ms IS NOT NULL");
    if (stmt.next()) {
        if (!stmt.null_at(0)) {
            bounds.earliest_utc = std::chrono::system_clock::time_point{
                std::chrono::milliseconds{stmt.int_at(0)}};
        }
        if (!stmt.null_at(1)) {
            bounds.latest_utc = std::chrono::system_clock::time_point{
                std::chrono::milliseconds{stmt.int_at(1)}};
        }
    }
    if (cancelled && cancelled()) return {};
    return bounds;
}
}
