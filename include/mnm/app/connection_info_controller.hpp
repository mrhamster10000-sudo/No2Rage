#pragma once

#include "mnm/app/connection_info.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace mnm {
// One completed Connection Information request. `generation` lets the UI drop
// superseded work; `completed_at` is the last successful update timestamp when
// result.ok is true.
struct ConnectionInfoUpdate {
    std::uint64_t generation = 0;
    bool from_cache = false;
    ConnectionLookupResult result;
    std::chrono::system_clock::time_point completed_at{};
};

// Single-worker asynchronous lookup controller. All network I/O runs on the
// worker thread; the UI polls try_take() after a notify callback posts a
// message. Requests are latest-wins. A successful result is kept in memory so
// non-forced requests are served from cache without contacting any provider;
// forced requests (the Refresh button) always perform a fresh lookup.
class ConnectionInfoController final {
public:
    using Clock = std::chrono::system_clock;

    explicit ConnectionInfoController(
        std::unique_ptr<ConnectionLookupProvider> provider,
        std::function<void()> notify = {},
        std::function<Clock::time_point()> now = {});
    ~ConnectionInfoController();
    ConnectionInfoController(const ConnectionInfoController&) = delete;
    ConnectionInfoController& operator=(const ConnectionInfoController&) = delete;

    // force_refresh == false serves a cached success immediately, coalesces
    // with an in-flight lookup, or starts the first lookup. force_refresh ==
    // true always queues a fresh provider lookup and supersedes older work.
    // Returns the generation to match in ConnectionInfoUpdate. Throws
    // std::logic_error after stop().
    std::uint64_t request(bool force_refresh);
    void stop() noexcept;

    [[nodiscard]] std::optional<ConnectionInfoUpdate> try_take();
    bool wait_take(ConnectionInfoUpdate& out, std::chrono::milliseconds timeout);

    [[nodiscard]] std::uint64_t latest_generation() const;
    [[nodiscard]] std::size_t stale_results_dropped() const;
    [[nodiscard]] int provider_calls() const noexcept;

private:
    struct Job {
        std::uint64_t generation = 0;
    };

    void worker_main();

    std::unique_ptr<ConnectionLookupProvider> provider_;
    std::function<void()> notify_;
    std::function<Clock::time_point()> now_;

    mutable std::mutex mutex_;
    std::condition_variable job_cv_;
    std::condition_variable result_cv_;
    std::optional<Job> pending_;
    bool active_ = false;
    bool stopped_ = false;
    bool has_cache_ = false;
    ConnectionInfoUpdate cache_;
    ConnectionInfoUpdate result_;
    bool has_result_ = false;
    std::uint64_t latest_generation_ = 0;
    std::size_t stale_results_dropped_ = 0;
    std::atomic<int> provider_calls_{0};
    std::thread worker_;
};
}  // namespace mnm
