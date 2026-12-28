#pragma once

#include "mnm/core/probe.hpp"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

struct sqlite3;

namespace mnm {
struct StoredHistorySample {
    std::string target_id;
    std::chrono::system_clock::time_point completed_utc{};
    ProbeStatus status = ProbeStatus::Success;
    std::optional<std::chrono::nanoseconds> latency;
};

// Bounded, chronological slice of stored samples. Time bounds are inclusive.
// Results are ordered by UTC time, cycle ID and probe-result insertion order.
inline constexpr std::size_t max_history_page_size = 500;

struct HistoryQuery {
    std::optional<std::string> target_id;
    std::optional<std::chrono::system_clock::time_point> from_utc;
    std::optional<std::chrono::system_clock::time_point> to_utc;
    std::size_t offset = 0;
    std::size_t limit = 100;
};

struct HistoryPage {
    std::vector<StoredHistorySample> samples;
    std::size_t offset = 0;
    std::size_t limit = 0;
    // True when at least one more matching row exists after this page.
    bool has_more = false;
    // True when the optional cancellation predicate stopped the query. In that
    // case samples is empty so callers never mistake a partial page for data.
    bool cancelled = false;
};

// Bounded, read-only session listing. Time bounds are inclusive and match any
// session whose active interval overlaps [from_utc, to_utc].
inline constexpr std::size_t max_history_session_page_size = 100;

// Active is reported only for the caller-owned live session. A row whose end
// timestamp is missing but which is not owned by the caller is Unfinished
// (for example a session left behind by an interrupted process).
enum class HistorySessionState { Active, Clean, Unclean, Unfinished };

struct HistorySessionQuery {
    std::optional<std::chrono::system_clock::time_point> from_utc;
    std::optional<std::chrono::system_clock::time_point> to_utc;
    std::size_t offset = 0;
    std::size_t limit = 20;
    // Current session owned by the caller's live MonitoringSession; 0 when none
    // is known. Only this ID can be classified as Active.
    std::int64_t owner_session_id = 0;
};

struct StoredHistorySession {
    std::int64_t id = 0;
    std::chrono::system_clock::time_point started_utc{};
    std::optional<std::chrono::system_clock::time_point> ended_utc;
    HistorySessionState state = HistorySessionState::Active;
};

struct HistorySessionPage {
    std::vector<StoredHistorySession> sessions;
    std::size_t offset = 0;
    std::size_t limit = 0;
    bool has_more = false;
    bool cancelled = false;
};

// Earliest/latest stored sample timestamps across the whole database.
struct HistoryTimeBounds {
    std::optional<std::chrono::system_clock::time_point> earliest_utc;
    std::optional<std::chrono::system_clock::time_point> latest_utc;
};

// Abstract read-only history access. The background HistoryService depends on
// this seam so cancellation and failures can be tested deterministically.
class HistorySource {
public:
    virtual ~HistorySource() = default;
    [[nodiscard]] virtual HistoryPage load_page(const HistoryQuery& query,
                                                const std::function<bool()>& cancelled) const = 0;
    [[nodiscard]] virtual HistorySessionPage load_sessions(
        const HistorySessionQuery& query, const std::function<bool()>& cancelled) const = 0;
    [[nodiscard]] virtual HistoryTimeBounds load_time_bounds(
        const std::function<bool()>& cancelled) const = 0;
};

// Read-only history access. Opening this reader never migrates the schema,
// changes journal mode, closes sessions, or inserts monitoring records.
class HistoryReader final : public HistorySource {
public:
    explicit HistoryReader(const std::filesystem::path& file,
                           std::chrono::milliseconds busy_timeout = std::chrono::milliseconds{5000});
    ~HistoryReader() override;
    HistoryReader(const HistoryReader&) = delete;
    HistoryReader& operator=(const HistoryReader&) = delete;

    // Returns stored probe results with UTC timestamps in chronological order.
    // Legacy rows without a stored UTC timestamp are omitted.
    [[nodiscard]] std::vector<StoredHistorySample> load_samples() const;
    // Returns at most query.limit rows. query.limit must be in 1..500.
    [[nodiscard]] HistoryPage load_page(
        const HistoryQuery& query,
        const std::function<bool()>& cancelled = {}) const override;
    [[nodiscard]] HistorySessionPage load_sessions(
        const HistorySessionQuery& query,
        const std::function<bool()>& cancelled = {}) const override;
    [[nodiscard]] HistoryTimeBounds load_time_bounds(
        const std::function<bool()>& cancelled = {}) const override;

private:
    struct Close {
        void operator()(sqlite3*) const noexcept;
    };
    std::unique_ptr<sqlite3, Close> db_;
};
}
