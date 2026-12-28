#pragma once

#include "mnm/infrastructure/history_reader.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

namespace mnm {
using HistoryRequestId = std::uint64_t;

struct HistoryResult {
    HistoryRequestId request_id = 0;
    HistoryPage page;
    // Empty when the query completed successfully or was cancelled.
    std::string error;
    bool cancelled = false;

    [[nodiscard]] bool ok() const noexcept { return error.empty() && !cancelled; }
};

// Serial background executor for read-only HistoryReader queries. Queries run
// away from the UI/monitoring threads, can be cancelled cooperatively, and use
// bounded offsets/limits. Completed results, including failures and
// cancellations, are retrieved with try_take() or wait_take(); no user callback
// runs on the worker thread, so stop() cannot deadlock on client code.
//
// Ownership: the service owns its HistorySource. Scalar path construction opens
// HistoryReader in read-only mode and never creates or migrates a database.
class HistoryService {
public:
    explicit HistoryService(const std::filesystem::path& file,
                            std::chrono::milliseconds busy_timeout = std::chrono::milliseconds{5000});
    // Test/integration seam. source must be non-null and outlive only its ownership.
    explicit HistoryService(std::unique_ptr<HistorySource> source);
    ~HistoryService();

    HistoryService(const HistoryService&) = delete;
    HistoryService& operator=(const HistoryService&) = delete;

    // Validates and queues a query. Throws std::invalid_argument for a bad
    // page size/offset or reversed time range, and std::logic_error after stop().
    [[nodiscard]] HistoryRequestId submit(HistoryQuery query);
    // Marks a queued or running request cancelled. Returns false if it already
    // completed, was already cancelled, or is unknown. A cancellation result is
    // still published for requests that are not discarded by stop().
    bool cancel(HistoryRequestId request_id);
    // Cancels all queued/running work and returns how many requests were newly
    // marked cancelled.
    std::size_t cancel_all();

    // Retrieves one completed result in request order. try_take never blocks.
    [[nodiscard]] std::optional<HistoryResult> try_take();
    // Waits up to timeout for a completed result. Zero performs a non-blocking
    // poll. Returns false on timeout.
    bool wait_take(HistoryResult& out, std::chrono::milliseconds timeout);

    // Queued requests plus the request currently running.
    [[nodiscard]] std::size_t pending_count() const;

    // Cancels outstanding work, waits for the worker, and is idempotent.
    // Subsequent submit() calls throw std::logic_error. Called from the
    // worker (inside a HistorySource query) it only requests stop and returns;
    // a later external stop() or destruction joins.
    void stop() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
