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
inline constexpr std::size_t dns_benchmark_min_queries_per_server = 1;
inline constexpr std::size_t dns_benchmark_max_queries_per_server = 100;
inline constexpr std::size_t dns_benchmark_default_queries_per_server = 5;
inline constexpr std::size_t dns_benchmark_min_icmp_probes_per_server = 1;
inline constexpr std::size_t dns_benchmark_max_icmp_probes_per_server = 100;
inline constexpr std::size_t dns_benchmark_default_icmp_probes_per_server = 5;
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
    // Exactly this many DNS queries are sent to every target for each enabled
    // DNS transport. There is no global duration limit that can skip targets.
    std::size_t dns_queries_per_server = dns_benchmark_default_queries_per_server;
    // Exactly this many ICMP echo probes are sent to every target when enabled.
    std::size_t icmp_probes_per_server = dns_benchmark_default_icmp_probes_per_server;
    // Per-request timeout; individual requests are never skipped because a
    // global benchmark duration expired.
    std::chrono::milliseconds query_timeout = dns_benchmark_default_query_timeout;
    std::size_t concurrency = dns_benchmark_default_concurrency;
    // UDP/53 is the existing default. TCP/53 is optional and never falls back
    // from UDP; each enabled transport is measured independently.
    bool udp_enabled = true;
    bool tcp_enabled = false;
    bool icmp_enabled = false;
    // ASCII DNS name (punycode for IDNs); one trailing dot is accepted.
    std::string query_name = "example.com";
};

// Clamps both per-server counts to 1..100, query timeout to 100..5000 ms and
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

// What a completed DNS attempt actually produced. Success is reserved for
// NOERROR responses with a matching answer of the requested type; every other
// response outcome remains distinct instead of being folded into "errors".
enum class DnsResponseClass {
    None,
    Answer,
    NoData,
    NxDomain,
    ServFail,
    Refused,
    Truncated,
    Timeout,
    TransportError,
    MalformedOrMismatch,
    OtherRcode
};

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
    // Additive classification for clients and metrics. None lets simple
    // scripted clients fall back to status-based classification.
    DnsResponseClass response_class = DnsResponseClass::None;
    // Raw response metadata retained when a packet was parsed.
    std::optional<std::uint16_t> answer_count;
    bool truncated = false;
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

enum class IcmpEchoStatus {
    Success,
    Timeout,
    NetworkUnreachable,
    AccessDenied,
    NotSent,
    Error,
    Cancelled,
    Unsupported
};

struct IcmpEchoRequest {
    DnsBenchmarkTarget target;
    std::chrono::milliseconds timeout = dns_benchmark_default_query_timeout;
};

struct IcmpEchoResult {
    IcmpEchoStatus status = IcmpEchoStatus::Error;
    // Round-trip time. Must be non-negative when supplied for a success.
    std::optional<DnsBenchmarkLatency> rtt;
    // True only when an echo request actually left the host. Timeout, network
    // unreachable and other error results count as sent/lost only when this is
    // true; AccessDenied, Unsupported, NotSent and Cancelled are never loss.
    bool transmitted = true;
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
    std::optional<double> min_response_ms;
    std::optional<double> max_response_ms;
    // First successful response, recorded separately from repeated samples.
    std::optional<double> first_response_ms;
    // Repeated successful samples are reported separately because a resolver
    // or cache may answer them without repeating cold recursive resolution.
    std::uint64_t subsequent_successful_queries = 0;
    std::optional<double> subsequent_average_response_ms;
    std::optional<double> subsequent_median_response_ms;
    // Mean absolute difference between consecutive successful samples. Failed
    // and cancelled queries are not latency samples.
    std::optional<double> jitter_ms;
    std::uint64_t successful_queries = 0;
    // failed_queries includes timeouts and errors, but not cancelled or
    // unsupported attempts (both are excluded from query loss).
    std::uint64_t failed_queries = 0;
    std::uint64_t timeouts = 0;
    std::uint64_t errors = 0;
    // Detailed classification of failed DNS attempts. errors equals the sum of
    // these response classes (timeouts are counted separately in timeouts).
    std::uint64_t nodata_responses = 0;
    std::uint64_t nxdomain_responses = 0;
    std::uint64_t servfail_responses = 0;
    std::uint64_t refused_responses = 0;
    std::uint64_t truncated_responses = 0;
    std::uint64_t other_rcode_responses = 0;
    std::uint64_t malformed_responses = 0;
    std::uint64_t transport_errors = 0;
    // Excluded from successful + failed and from the failure denominator.
    std::uint64_t cancelled_queries = 0;
    std::uint64_t unsupported_queries = 0;
    double failure_percent = 0.0;
    std::optional<std::uint8_t> last_rcode;
    std::string last_error;
};

struct DnsBenchmarkIcmpMetrics {
    // sent = received + lost. Only probes that actually left the host count as
    // sent/lost. Unsupported, access-denied, pre-send (not_sent) and cancelled
    // operations are excluded from sent, received, lost and loss_percent.
    // lost is split into timeouts, network_unreachable and other errors.
    std::uint64_t sent = 0;
    std::uint64_t received = 0;
    std::uint64_t lost = 0;
    std::uint64_t timeouts = 0;
    std::uint64_t network_unreachable = 0;
    std::uint64_t errors = 0;
    std::uint64_t access_denied = 0;
    std::uint64_t not_sent = 0;
    std::uint64_t cancelled = 0;
    std::uint64_t unsupported = 0;
    double loss_percent = 0.0;
    std::optional<double> latest_rtt_ms;
    // RTT values are absent until at least one valid successful sample exists.
    std::optional<double> min_rtt_ms;
    std::optional<double> average_rtt_ms;
    std::optional<double> max_rtt_ms;
    // Mean absolute difference between consecutive successful RTT samples.
    // Failed and cancelled probes are not samples and do not advance the
    // previous-success baseline. Absent until at least two valid samples exist.
    std::optional<double> jitter_ms;
    std::string last_error;
};

struct DnsBenchmarkTargetMetrics {
    DnsBenchmarkTarget target;
    // Historical field names retained for existing callers: dns is UDP/53 and
    // tcp is the independent optional TCP/53 transport.
    DnsBenchmarkDnsMetrics dns;
    DnsBenchmarkDnsMetrics tcp;
    DnsBenchmarkIcmpMetrics icmp;
    // Number of DNS queries and ICMP probes planned for this target across all
    // enabled transports. attempted counts operations started; completed counts
    // operations with a definitive non-cancelled outcome (success, timeout,
    // error, unsupported, access denied or pre-send failure).
    std::uint64_t expected_requests = 0;
    std::uint64_t attempted_requests = 0;
    std::uint64_t completed_requests = 0;
    // completed means every expected request for this target finished with a
    // non-cancelled outcome. cancelled records a cancelled sample or a partial
    // target interrupted by run cancellation (untouched targets stay neither
    // completed nor cancelled and are shown as Not tested). Both flags can be
    // true when a client cancels one sample but the target otherwise finishes.
    bool completed = false;
    bool cancelled = false;
};

enum class DnsBenchmarkStatus { Idle, Running, Completed, Cancelled, Failed };

struct DnsBenchmarkSnapshot {
    DnsBenchmarkStatus status = DnsBenchmarkStatus::Idle;
    bool cancelled = false;
    DnsBenchmarkPlan plan;
    // Informational wall time of the run; there is no duration-based cutoff.
    std::chrono::milliseconds elapsed{0};
    // completed_requests / expected_requests, clamped to [0, 1]. Completed is
    // always 1.
    double progress = 0.0;
    std::uint64_t expected_requests = 0;
    std::uint64_t attempted_requests = 0;
    std::uint64_t completed_requests = 0;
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
// round-robin queue and no more than eight workers overall. Every target gets
// exactly the configured number of queries per enabled DNS transport and ICMP
// probes per enabled ICMP run; there is no global duration cutoff. No adapter
// DNS APIs or elevation APIs are used. A client exception becomes a failed
// query for that target.
class DnsBenchmarkRunner final {
public:
    explicit DnsBenchmarkRunner(DnsQueryClient& dns, IcmpEchoClient* icmp = nullptr,
                                DnsBenchmarkClock* clock = nullptr,
                                DnsQueryClient* tcp = nullptr);
    [[nodiscard]] DnsBenchmarkSnapshot run(
        const DnsBenchmarkPlan& plan, std::stop_token stop = {},
        const std::function<void(const DnsBenchmarkSnapshot&)>& on_progress = {}) const;

private:
    DnsQueryClient& dns_;
    IcmpEchoClient* icmp_;
    DnsBenchmarkClock* clock_;
    DnsQueryClient* tcp_;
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
                                 std::shared_ptr<DnsBenchmarkClock> clock = {},
                                 std::shared_ptr<DnsQueryClient> tcp = {});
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
    std::shared_ptr<DnsQueryClient> tcp_;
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
