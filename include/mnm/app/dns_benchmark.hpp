#pragma once

#include "mnm/app/dns_types.hpp"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace mnm {
inline constexpr std::chrono::milliseconds dns_benchmark_min_duration{2000};
inline constexpr std::chrono::milliseconds dns_benchmark_max_duration{60000};
inline constexpr std::chrono::milliseconds dns_benchmark_default_duration{10000};
inline constexpr std::chrono::milliseconds dns_benchmark_min_query_timeout{100};
inline constexpr std::chrono::milliseconds dns_benchmark_max_query_timeout{5000};
inline constexpr std::chrono::milliseconds dns_benchmark_default_query_timeout{1000};
inline constexpr std::size_t dns_benchmark_min_concurrency = 1;
inline constexpr std::size_t dns_benchmark_max_concurrency = 8;
inline constexpr std::size_t dns_benchmark_default_concurrency = 4;

struct DnsBenchmarkTarget {
    // Literal server address, never a hostname resolved through Windows DNS.
    std::string server_address;
    DnsProtocol protocol = DnsProtocol::Ipv4;
    std::string label;
};

struct DnsBenchmarkPlan {
    std::vector<DnsBenchmarkTarget> targets;
    std::chrono::milliseconds duration = dns_benchmark_default_duration;
    std::chrono::milliseconds query_timeout = dns_benchmark_default_query_timeout;
    std::size_t concurrency = dns_benchmark_default_concurrency;
    bool icmp_enabled = false;
    // ASCII DNS name (punycode for IDNs); one trailing dot is accepted.
    std::string query_name = "example.com";
};

// Clamps duration to 2000..60000 ms, query timeout to 100..5000 ms and
// concurrency to 1..8. Empty query names become example.com. Target order,
// protocols and labels are preserved; no target is silently discarded.
[[nodiscard]] DnsBenchmarkPlan normalize_dns_benchmark_plan(DnsBenchmarkPlan plan);
// Structural validation only. The runner normalizes durations and concurrency
// before validation, so callers may supply unclamped custom values.
[[nodiscard]] bool validate_dns_benchmark_plan(const DnsBenchmarkPlan& plan,
                                               std::string* error = nullptr);
[[nodiscard]] bool is_valid_dns_query_name(std::string_view name) noexcept;

enum class DnsQueryStatus { Success, Timeout, Error, Cancelled, Unsupported };
using DnsBenchmarkLatency = std::chrono::steady_clock::duration;

struct DnsQueryRequest {
    DnsBenchmarkTarget target;
    std::string query_name = "example.com";
    std::chrono::milliseconds timeout = dns_benchmark_default_query_timeout;
};

struct DnsQueryResult {
    DnsQueryStatus status = DnsQueryStatus::Error;
    // Elapsed time, including the direct server wait. Must be non-negative.
    std::optional<DnsBenchmarkLatency> response_time;
    std::optional<std::uint8_t> rcode;
    std::string error;
};

class DnsQueryClient {
public:
    virtual ~DnsQueryClient() = default;
    [[nodiscard]] virtual DnsQueryResult query(const DnsQueryRequest& request,
                                               std::stop_token stop) = 0;
    // Thread-safe, non-throwing and reusable. Must promptly unblock every
    // pending query on this client. The engine invokes it on cancellation.
    virtual void cancel_pending() noexcept = 0;
};

enum class IcmpEchoStatus { Success, Timeout, Error, Cancelled, Unsupported };

struct IcmpEchoRequest {
    DnsBenchmarkTarget target;
    std::chrono::milliseconds timeout = dns_benchmark_default_query_timeout;
};

struct IcmpEchoResult {
    IcmpEchoStatus status = IcmpEchoStatus::Error;
    // Round-trip time. Must be non-negative when supplied for a success.
    std::optional<DnsBenchmarkLatency> rtt;
    std::string error;
};

class IcmpEchoClient {
public:
    virtual ~IcmpEchoClient() = default;
    [[nodiscard]] virtual IcmpEchoResult echo(const IcmpEchoRequest& request,
                                              std::stop_token stop) = 0;
    // Same cancellation contract as DnsQueryClient::cancel_pending(). ICMP
    // failure or Unsupported must not affect the direct DNS query result.
    virtual void cancel_pending() noexcept = 0;
};

struct DnsBenchmarkDnsMetrics {
    std::optional<double> latest_response_ms;
    std::optional<double> average_response_ms;
    // Mean absolute difference between consecutive successful samples. Failed
    // and cancelled queries are not latency samples.
    std::optional<double> jitter_ms;
    std::uint64_t successful_queries = 0;
    std::uint64_t failed_queries = 0;
    // Excluded from successful + failed and from the failure denominator.
    std::uint64_t cancelled_queries = 0;
    double failure_percent = 0.0;
    std::string last_error;
};

struct DnsBenchmarkIcmpMetrics {
    // Cancelled and Unsupported attempts are excluded from all three packet
    // counters. Timeout and Error attempts are sent and lost.
    std::uint64_t sent = 0;
    std::uint64_t received = 0;
    std::uint64_t lost = 0;
    std::uint64_t cancelled = 0;
    std::uint64_t unsupported = 0;
    double loss_percent = 0.0;
    std::optional<double> latest_rtt_ms;
    std::optional<double> average_rtt_ms;
    // Consecutive successful RTT samples, as for DNS jitter.
    std::optional<double> jitter_ms;
    std::string last_error;
};

struct DnsBenchmarkTargetMetrics {
    DnsBenchmarkTarget target;
    DnsBenchmarkDnsMetrics dns;
    DnsBenchmarkIcmpMetrics icmp;
    // completed means the target reached the deadline. cancelled records a
    // cancelled sample or an interrupted run; counters remain partial results,
    // not failed attempts or failed targets. Both flags can be true when a
    // client cancels one query but the duration-based run otherwise completes.
    bool completed = false;
    bool cancelled = false;
};

enum class DnsBenchmarkStatus { Idle, Running, Completed, Cancelled, Failed };

struct DnsBenchmarkSnapshot {
    DnsBenchmarkStatus status = DnsBenchmarkStatus::Idle;
    bool cancelled = false;
    DnsBenchmarkPlan plan;
    std::chrono::milliseconds elapsed{0};
    // elapsed / requested duration, clamped to [0, 1]. Completed is always 1.
    double progress = 0.0;
    std::vector<DnsBenchmarkTargetMetrics> targets;
    std::string error;  // Only invalid plans / engine failures, not query failures.
    std::uint64_t revision = 0;
};

// Optional deterministic execution seam. Implementations must honor the stop
// token promptly in wait_until(). A null clock uses steady_clock and an
// interruptible condition-variable wait.
class DnsBenchmarkClock {
public:
    using time_point = std::chrono::steady_clock::time_point;
    virtual ~DnsBenchmarkClock() = default;
    [[nodiscard]] virtual time_point now() const = 0;
    [[nodiscard]] virtual bool wait_until(time_point deadline, std::stop_token stop) = 0;
};

// Portable, synchronous core. At most one worker per target is active, with a
// round-robin queue and no more than eight workers overall. Query timeout is
// shortened to the remaining duration. No adapter DNS APIs or elevation APIs
// are used. A client exception becomes a failed query for that target.
class DnsBenchmarkRunner final {
public:
    explicit DnsBenchmarkRunner(DnsQueryClient& dns, IcmpEchoClient* icmp = nullptr,
                                DnsBenchmarkClock* clock = nullptr);
    [[nodiscard]] DnsBenchmarkSnapshot run(
        const DnsBenchmarkPlan& plan, std::stop_token stop = {},
        const std::function<void(const DnsBenchmarkSnapshot&)>& on_progress = {}) const;

private:
    DnsQueryClient& dns_;
    IcmpEchoClient* icmp_;
    DnsBenchmarkClock* clock_;
};

// Owning asynchronous front end. The session retains shared ownership of
// its clients and optional clock. Destruction cancels, unblocks and joins all
// benchmark workers.
// The notify callback must post/queue UI work, not destroy or join this session.
// start/wait/stop are intended for one owning UI thread; snapshot and cancel
// are thread-safe. A completed session can be started again.
class DnsBenchmarkSession final {
public:
    explicit DnsBenchmarkSession(std::shared_ptr<DnsQueryClient> dns,
                                 std::shared_ptr<IcmpEchoClient> icmp = {},
                                 std::function<void()> notify = {},
                                 std::shared_ptr<DnsBenchmarkClock> clock = {});
    ~DnsBenchmarkSession();
    DnsBenchmarkSession(const DnsBenchmarkSession&) = delete;
    DnsBenchmarkSession& operator=(const DnsBenchmarkSession&) = delete;
    DnsBenchmarkSession(DnsBenchmarkSession&&) = delete;
    DnsBenchmarkSession& operator=(DnsBenchmarkSession&&) = delete;

    // False when invalid, missing a DNS client, or a benchmark is still active.
    [[nodiscard]] bool start(DnsBenchmarkPlan plan, std::string* error = nullptr);
    // Prompt, idempotent cancellation; the final snapshot remains observable.
    void cancel() noexcept;
    void stop();  // cancel() + wait(), retaining the final snapshot.
    void wait();
    [[nodiscard]] bool wait_for(std::chrono::milliseconds timeout);
    [[nodiscard]] DnsBenchmarkSnapshot snapshot() const;
    [[nodiscard]] bool running() const;

private:
    void worker_main(DnsBenchmarkPlan plan);
    void update_progress(DnsBenchmarkSnapshot progress);
    void notify() noexcept;
    void join_finished(std::uint64_t generation);

    std::shared_ptr<DnsQueryClient> dns_;
    std::shared_ptr<IcmpEchoClient> icmp_;
    std::shared_ptr<DnsBenchmarkClock> clock_;
    std::function<void()> notify_;

    mutable std::mutex lifecycle_mutex_;
    mutable std::mutex mutex_;
    std::condition_variable finished_cv_;
    DnsBenchmarkSnapshot state_;
    std::stop_source stop_source_;
    bool running_ = false;
    std::uint64_t generation_ = 0;
    std::jthread worker_;
};
}  // namespace mnm
