#pragma once

#include "mnm/app/monitor_event.hpp"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;

namespace mnm {
using SessionId = std::int64_t;

enum class SessionState { Active, Clean, Unclean };

struct SessionRecord {
    SessionId id = 0;
    std::chrono::system_clock::time_point started_utc{};
    std::optional<std::chrono::system_clock::time_point> ended_utc;
    SessionState state = SessionState::Active;
};

struct StoredProbeResult {
    std::string target_id;
    ProbeStatus status = ProbeStatus::Success;
    std::optional<std::chrono::nanoseconds> latency;
    std::string error_category;
    std::optional<int> error_code;
    std::string error_message;
};

// A cycle is identified across sessions by (session_id, cycle_id).
// session_id is 0 for legacy rows created before session association.
struct CycleRecord {
    std::int64_t row_id = 0;
    SessionId session_id = 0;
    CycleId cycle_id = 0;
    std::chrono::steady_clock::time_point completed_steady{};
    std::optional<std::chrono::system_clock::time_point> completed_utc;
};

struct TargetHistoryEntry {
    CycleRecord cycle;
    StoredProbeResult result;
};

// Construction opens/migrates the file and starts an application session.
// An unfinished session left by an earlier process is marked unclean.
// A failed delivery returns false without committing a partial cycle and
// records last_error(). The caller owns the parent directory.
class SqliteCycleSink final : public CycleEventSink {
public:
    explicit SqliteCycleSink(const std::filesystem::path& file,
                             std::chrono::milliseconds busy_timeout = std::chrono::milliseconds{5000});
    ~SqliteCycleSink() override;
    bool deliver(const CycleEvent& event) override;
    TargetManager load_targets();
    void add_target(const Target& target);
    void edit_target(const Target& target);
    bool remove_target(std::string_view id);
    bool set_enabled(std::string_view id, bool enabled);
    // Persists one probe timeout for every stored target in a single transaction.
    void set_all_timeouts(std::chrono::milliseconds timeout);

    // Persistent ID of the currently open session, or 0 after close_session().
    [[nodiscard]] std::int64_t session_id() const;
    // Closes the active session with a UTC end time and clean=1. Idempotent
    // in effect; returns false when no clean close was recorded.
    bool close_session() noexcept;
    // Most recent delivery or session-close error; cleared by a success.
    [[nodiscard]] std::string last_error() const;
    // Number of failed deliver() calls.
    [[nodiscard]] std::uint64_t failure_count() const noexcept;

    // History reads. Collections are newest first unless noted otherwise.
    [[nodiscard]] std::vector<SessionRecord> list_sessions() const;
    [[nodiscard]] std::optional<SessionRecord> find_session(SessionId id) const;
    [[nodiscard]] std::vector<CycleRecord> list_cycles(std::optional<SessionId> session = std::nullopt,
                                                       std::size_t limit = 100) const;
    // Results for one cycle in insertion order.
    [[nodiscard]] std::vector<StoredProbeResult> list_cycle_results(std::int64_t cycle_row_id) const;
    [[nodiscard]] std::vector<TargetHistoryEntry> list_target_history(std::string_view target_id,
                                                                     std::size_t limit = 100) const;
private:
    struct Close { void operator()(sqlite3*) const noexcept; };
    std::unique_ptr<sqlite3, Close> db_;
    mutable std::mutex mutex_;
    std::int64_t session_id_ = 0;
    mutable std::string last_error_;
    std::atomic<std::uint64_t> failures_{0};
};
}
