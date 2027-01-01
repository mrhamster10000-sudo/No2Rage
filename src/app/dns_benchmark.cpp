#include "mnm/app/dns_benchmark.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <exception>
#include <deque>
#include <limits>
#include <stdexcept>
#include <utility>

namespace mnm {
namespace {
using Clock = DnsBenchmarkClock;

void set_error(std::string* error, std::string message) {
    if (error) *error = std::move(message);
}

std::string client_error(const std::string& supplied, std::string fallback) {
    return supplied.empty() ? std::move(fallback) : supplied;
}

std::string exception_text(const std::exception& error, std::string_view prefix) {
    return std::string(prefix) + error.what();
}

std::uint64_t expected_requests_per_target(const DnsBenchmarkPlan& plan) {
    std::uint64_t expected = 0;
    if (plan.udp_enabled) expected += plan.dns_queries_per_server;
    if (plan.tcp_enabled) expected += plan.dns_queries_per_server;
    if (plan.icmp_enabled) expected += plan.icmp_probes_per_server;
    return expected;
}

std::size_t total_rounds(const DnsBenchmarkPlan& plan) {
    const std::size_t dns_rounds =
        (plan.udp_enabled || plan.tcp_enabled) ? plan.dns_queries_per_server : 0;
    const std::size_t icmp_rounds = plan.icmp_enabled ? plan.icmp_probes_per_server : 0;
    return std::max(dns_rounds, icmp_rounds);
}

DnsBenchmarkSnapshot initial_snapshot(const DnsBenchmarkPlan& plan, DnsBenchmarkStatus status) {
    DnsBenchmarkSnapshot snapshot;
    snapshot.status = status;
    snapshot.plan = plan;
    snapshot.targets.reserve(plan.targets.size());
    const std::uint64_t expected = expected_requests_per_target(plan);
    for (const DnsBenchmarkTarget& target : plan.targets) {
        DnsBenchmarkTargetMetrics metrics;
        metrics.target = target;
        if (metrics.target.label.empty()) metrics.target.label = metrics.target.server_address;
        metrics.expected_requests = expected;
        snapshot.targets.push_back(std::move(metrics));
    }
    snapshot.expected_requests = expected * static_cast<std::uint64_t>(plan.targets.size());
    return snapshot;
}

void invoke_progress(const std::function<void(const DnsBenchmarkSnapshot&)>& callback,
                     const DnsBenchmarkSnapshot& snapshot) noexcept {
    if (!callback) return;
    try {
        callback(snapshot);
    } catch (...) {
        // A presentation callback must not terminate a worker or replace metrics.
    }
}

double milliseconds_from_latency(DnsBenchmarkLatency latency) {
    return std::chrono::duration<double, std::milli>(latency).count();
}

std::optional<double> valid_latency(const std::optional<DnsBenchmarkLatency>& latency) {
    if (!latency) return std::nullopt;
    const double value = milliseconds_from_latency(*latency);
    if (!std::isfinite(value) || value < 0.0) return std::nullopt;
    return value;
}

struct SampleAccumulator {
    std::optional<double> previous;
    long double total = 0.0L;
    long double jitter_total = 0.0L;
    std::uint64_t jitter_samples = 0;
    long double subsequent_total = 0.0L;
    std::vector<double> subsequent_values;
};

std::optional<double> median_of(const std::vector<double>& values) {
    if (values.empty()) return std::nullopt;
    std::vector<double> sorted = values;
    std::sort(sorted.begin(), sorted.end());
    const std::size_t middle = sorted.size() / 2;
    if (sorted.size() % 2 != 0) return sorted[middle];
    return (sorted[middle - 1] + sorted[middle]) * 0.5;
}

DnsResponseClass map_rcode_class(std::uint8_t rcode) noexcept {
    switch (rcode) {
    case 2: return DnsResponseClass::ServFail;
    case 3: return DnsResponseClass::NxDomain;
    case 5: return DnsResponseClass::Refused;
    default: return DnsResponseClass::OtherRcode;
    }
}

DnsResponseClass classify_dns_result(const DnsQueryResult& result) noexcept {
    if (result.response_class != DnsResponseClass::None) return result.response_class;
    if (result.status == DnsQueryStatus::Timeout) return DnsResponseClass::Timeout;
    if (result.status == DnsQueryStatus::Success) return DnsResponseClass::Answer;
    if (result.status == DnsQueryStatus::Error) {
        if (result.rcode && *result.rcode != 0) return map_rcode_class(*result.rcode);
        return DnsResponseClass::TransportError;
    }
    return DnsResponseClass::None;
}

const char* dns_class_fallback_message(DnsResponseClass response_class) noexcept {
    switch (response_class) {
    case DnsResponseClass::NoData:
        return "DNS server returned NOERROR without the requested answer (NODATA).";
    case DnsResponseClass::NxDomain:
        return "DNS server reported that the name does not exist (rcode 3, NXDOMAIN).";
    case DnsResponseClass::ServFail:
        return "DNS server reported server failure (rcode 2, SERVFAIL).";
    case DnsResponseClass::Refused:
        return "DNS server refused the query (rcode 5, REFUSED).";
    case DnsResponseClass::Truncated:
        return "DNS response is truncated; TCP fallback is not available.";
    case DnsResponseClass::OtherRcode:
        return "DNS server returned a non-zero response code.";
    case DnsResponseClass::MalformedOrMismatch:
        return "DNS response was malformed or did not match the query.";
    case DnsResponseClass::Answer:
        return "DNS client returned an invalid response time.";
    case DnsResponseClass::Timeout:
        return "DNS query timed out.";
    case DnsResponseClass::TransportError:
        return "DNS query failed.";
    case DnsResponseClass::None:
        return "DNS query failed.";
    }
    return "DNS query failed.";
}

void add_sample(SampleAccumulator& accumulator, double value, std::optional<double>& latest,
                std::optional<double>& average, std::optional<double>& jitter,
                std::uint64_t successful_samples, std::optional<double>* minimum = nullptr,
                std::optional<double>* maximum = nullptr) {
    latest = value;
    accumulator.total += static_cast<long double>(value);
    average = static_cast<double>(accumulator.total /
                                  static_cast<long double>(successful_samples));
    if (minimum && (!*minimum || value < **minimum)) *minimum = value;
    if (maximum && (!*maximum || value > **maximum)) *maximum = value;
    if (accumulator.previous) {
        accumulator.jitter_total +=
            static_cast<long double>(std::abs(value - *accumulator.previous));
        ++accumulator.jitter_samples;
        jitter = static_cast<double>(accumulator.jitter_total /
                                     static_cast<long double>(accumulator.jitter_samples));
    }
    accumulator.previous = value;
}

double percentage(std::uint64_t part, std::uint64_t whole) {
    if (whole == 0) return 0.0;
    return 100.0 * static_cast<double>(part) / static_cast<double>(whole);
}

struct ExecutionState {
    std::mutex mutex;
    DnsBenchmarkSnapshot snapshot;
    std::vector<SampleAccumulator> dns_samples;
    std::vector<SampleAccumulator> tcp_samples;
    std::vector<SampleAccumulator> icmp_samples;
    // Only the worker that currently owns a target advances its round index.
    std::vector<std::size_t> next_round;
    Clock::time_point start;
};

std::chrono::milliseconds elapsed_at(const ExecutionState& state, Clock::time_point now) {
    if (now <= state.start) return std::chrono::milliseconds{0};
    return std::chrono::duration_cast<std::chrono::milliseconds>(now - state.start);
}

void update_progress_locked(ExecutionState& state, Clock::time_point now) {
    // Elapsed time is informational; there is no duration-based cutoff.
    state.snapshot.elapsed = elapsed_at(state, now);
    const std::uint64_t expected = state.snapshot.expected_requests;
    double progress = expected > 0
                          ? static_cast<double>(state.snapshot.completed_requests) /
                                static_cast<double>(expected)
                          : 0.0;
    if (!std::isfinite(progress)) progress = 0.0;
    state.snapshot.progress = std::clamp(progress, 0.0, 1.0);
}

void publish(ExecutionState& state, Clock::time_point now,
             const std::function<void(const DnsBenchmarkSnapshot&)>& callback) {
    DnsBenchmarkSnapshot copy;
    {
        std::lock_guard lock(state.mutex);
        update_progress_locked(state, now);
        ++state.snapshot.revision;
        copy = state.snapshot;
    }
    invoke_progress(callback, copy);
}

void begin_request(ExecutionState& state, std::size_t index, Clock::time_point now,
                   const std::function<void(const DnsBenchmarkSnapshot&)>& callback) {
    {
        std::lock_guard lock(state.mutex);
        ++state.snapshot.attempted_requests;
        ++state.snapshot.targets[index].attempted_requests;
    }
    publish(state, now, callback);
}

void record_query(ExecutionState& state, std::size_t index, const DnsQueryResult& result,
                  bool stop_requested, Clock::time_point now,
                  const std::function<void(const DnsBenchmarkSnapshot&)>& callback, bool tcp) {
    const std::optional<double> sample = valid_latency(result.response_time);
    {
        std::lock_guard lock(state.mutex);
        DnsBenchmarkTargetMetrics& target = state.snapshot.targets[index];
        DnsBenchmarkDnsMetrics& metrics = tcp ? target.tcp : target.dns;
        SampleAccumulator& samples = tcp ? state.tcp_samples[index] : state.dns_samples[index];
        const bool cancelled =
            result.status == DnsQueryStatus::Cancelled ||
            (stop_requested &&
             (result.status != DnsQueryStatus::Success || !sample.has_value()));
        if (cancelled) {
            ++metrics.cancelled_queries;
            target.cancelled = true;
            target.completed = false;
        } else {
            ++target.completed_requests;
            ++state.snapshot.completed_requests;
            if (result.status == DnsQueryStatus::Success && sample) {
                ++metrics.successful_queries;
                if (!metrics.first_response_ms) {
                    metrics.first_response_ms = *sample;
                } else {
                    ++metrics.subsequent_successful_queries;
                    samples.subsequent_total += static_cast<long double>(*sample);
                    samples.subsequent_values.push_back(*sample);
                    metrics.subsequent_average_response_ms = static_cast<double>(
                        samples.subsequent_total /
                        static_cast<long double>(metrics.subsequent_successful_queries));
                    metrics.subsequent_median_response_ms =
                        median_of(samples.subsequent_values);
                }
                add_sample(samples, *sample, metrics.latest_response_ms,
                           metrics.average_response_ms, metrics.jitter_ms,
                           metrics.successful_queries, &metrics.min_response_ms,
                           &metrics.max_response_ms);
            } else if (result.status == DnsQueryStatus::Unsupported) {
                ++metrics.unsupported_queries;
                metrics.last_error = client_error(result.error, "DNS query is unsupported.");
            } else {
                ++metrics.failed_queries;
                if (result.rcode) metrics.last_rcode = result.rcode;
                const DnsResponseClass response_class =
                    result.status == DnsQueryStatus::Success
                        ? DnsResponseClass::MalformedOrMismatch
                        : classify_dns_result(result);
                if (response_class == DnsResponseClass::Timeout) {
                    ++metrics.timeouts;
                    metrics.last_error = client_error(result.error, "DNS query timed out.");
                } else {
                    ++metrics.errors;
                    switch (response_class) {
                    case DnsResponseClass::NoData: ++metrics.nodata_responses; break;
                    case DnsResponseClass::NxDomain: ++metrics.nxdomain_responses; break;
                    case DnsResponseClass::ServFail: ++metrics.servfail_responses; break;
                    case DnsResponseClass::Refused: ++metrics.refused_responses; break;
                    case DnsResponseClass::Truncated: ++metrics.truncated_responses; break;
                    case DnsResponseClass::OtherRcode: ++metrics.other_rcode_responses; break;
                    case DnsResponseClass::MalformedOrMismatch:
                    case DnsResponseClass::Answer:
                        ++metrics.malformed_responses;
                        break;
                    case DnsResponseClass::TransportError:
                    default:
                        ++metrics.transport_errors;
                        break;
                    }
                    metrics.last_error = client_error(
                        result.error, dns_class_fallback_message(response_class));
                }
            }
        }
        const std::uint64_t attempted = metrics.successful_queries + metrics.failed_queries;
        metrics.failure_percent = percentage(metrics.failed_queries, attempted);
    }
    publish(state, now, callback);
}

void record_dns(ExecutionState& state, std::size_t index, const DnsQueryResult& result,
                bool stop_requested, Clock::time_point now,
                const std::function<void(const DnsBenchmarkSnapshot&)>& callback) {
    record_query(state, index, result, stop_requested, now, callback, false);
}

void record_tcp(ExecutionState& state, std::size_t index, const DnsQueryResult& result,
                bool stop_requested, Clock::time_point now,
                const std::function<void(const DnsBenchmarkSnapshot&)>& callback) {
    record_query(state, index, result, stop_requested, now, callback, true);
}

void record_icmp(ExecutionState& state, std::size_t index, const IcmpEchoResult& result,
                 bool stop_requested, Clock::time_point now,
                 const std::function<void(const DnsBenchmarkSnapshot&)>& callback) {
    const std::optional<double> sample = valid_latency(result.rtt);
    {
        std::lock_guard lock(state.mutex);
        DnsBenchmarkTargetMetrics& target = state.snapshot.targets[index];
        DnsBenchmarkIcmpMetrics& metrics = target.icmp;
        const bool cancelled =
            result.status == IcmpEchoStatus::Cancelled ||
            (stop_requested &&
             (result.status != IcmpEchoStatus::Success || !sample.has_value()));
        if (cancelled) {
            ++metrics.cancelled;
            target.cancelled = true;
            target.completed = false;
        } else if (result.status == IcmpEchoStatus::Unsupported) {
            ++target.completed_requests;
            ++state.snapshot.completed_requests;
            ++metrics.unsupported;
            metrics.last_error = client_error(result.error, "ICMP echo is unsupported.");
        } else if (result.status == IcmpEchoStatus::AccessDenied) {
            ++target.completed_requests;
            ++state.snapshot.completed_requests;
            ++metrics.access_denied;
            metrics.last_error =
                client_error(result.error, "ICMP echo is blocked by policy; direct DNS is unaffected.");
        } else if (result.status == IcmpEchoStatus::NotSent) {
            ++target.completed_requests;
            ++state.snapshot.completed_requests;
            ++metrics.not_sent;
            metrics.last_error =
                client_error(result.error, "ICMP echo was not sent; direct DNS is unaffected.");
        } else if (result.status == IcmpEchoStatus::Success && sample) {
            ++target.completed_requests;
            ++state.snapshot.completed_requests;
            ++metrics.sent;
            ++metrics.received;
            add_sample(state.icmp_samples[index], *sample, metrics.latest_rtt_ms,
                       metrics.average_rtt_ms, metrics.jitter_ms, metrics.received,
                       &metrics.min_rtt_ms, &metrics.max_rtt_ms);
        } else {
            ++target.completed_requests;
            ++state.snapshot.completed_requests;
            // Only probes that actually left the host count as sent/lost.
            if (result.transmitted) {
                ++metrics.sent;
                ++metrics.lost;
                if (result.status == IcmpEchoStatus::Timeout) {
                    ++metrics.timeouts;
                    metrics.last_error = client_error(result.error, "ICMP echo timed out.");
                } else if (result.status == IcmpEchoStatus::NetworkUnreachable) {
                    ++metrics.network_unreachable;
                    metrics.last_error =
                        client_error(result.error, "ICMP destination network unreachable.");
                } else if (result.status == IcmpEchoStatus::Success) {
                    ++metrics.errors;
                    metrics.last_error = "ICMP client returned an invalid RTT.";
                } else {
                    ++metrics.errors;
                    metrics.last_error = client_error(result.error, "ICMP echo failed.");
                }
            } else {
                ++metrics.not_sent;
                metrics.last_error =
                    client_error(result.error, "ICMP echo was not sent; direct DNS is unaffected.");
            }
        }
        metrics.loss_percent = percentage(metrics.lost, metrics.sent);
    }
    publish(state, now, callback);
}

bool target_attempted(const DnsBenchmarkTargetMetrics& target) noexcept {
    return target.attempted_requests > 0 || target.completed_requests > 0 ||
           target.dns.successful_queries != 0 || target.dns.failed_queries != 0 ||
           target.dns.cancelled_queries != 0 || target.dns.unsupported_queries != 0 ||
           target.tcp.successful_queries != 0 || target.tcp.failed_queries != 0 ||
           target.tcp.cancelled_queries != 0 || target.tcp.unsupported_queries != 0 ||
           target.icmp.sent != 0 || target.icmp.unsupported != 0 || target.icmp.cancelled != 0 ||
           target.icmp.access_denied != 0 || target.icmp.not_sent != 0;
}

void mark_finished(ExecutionState& state, std::size_t index, Clock::time_point now,
                   const std::function<void(const DnsBenchmarkSnapshot&)>& callback) {
    {
        std::lock_guard lock(state.mutex);
        DnsBenchmarkTargetMetrics& target = state.snapshot.targets[index];
        target.completed = target.expected_requests > 0 &&
                           target.attempted_requests >= target.expected_requests;
    }
    publish(state, now, callback);
}

void mark_interrupted_targets(DnsBenchmarkSnapshot& snapshot) noexcept {
    for (DnsBenchmarkTargetMetrics& target : snapshot.targets) {
        if (target.completed) continue;
        if (target_attempted(target)) target.cancelled = true;
    }
}

class TargetQueue {
public:
    explicit TargetQueue(std::size_t target_count) {
        for (std::size_t index = 0; index < target_count; ++index) ready_.push_back(index);
    }

    bool push(std::size_t index, std::stop_token stop) {
        {
            std::lock_guard lock(mutex_);
            if (closed_ || stop.stop_requested()) return false;
            ready_.push_back(index);
        }
        cv_.notify_one();
        return true;
    }

    std::optional<std::size_t> pop(std::stop_token external, std::stop_token worker) {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [&] {
            return closed_ || !ready_.empty() || external.stop_requested() ||
                   worker.stop_requested();
        });
        if (closed_ || external.stop_requested() || worker.stop_requested() || ready_.empty()) {
            return std::nullopt;
        }
        const std::size_t result = ready_.front();
        ready_.pop_front();
        return result;
    }

    void close() noexcept {
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
        }
        cv_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::size_t> ready_;
    bool closed_ = false;
};

struct BenchmarkControl {
    explicit BenchmarkControl(std::size_t target_count)
        : queue(target_count), unfinished_targets(target_count) {}
    TargetQueue queue;
    std::atomic<bool> external_cancelled{false};
    std::atomic<std::size_t> unfinished_targets{0};
    std::mutex error_mutex;
    std::string error;

    // Called exactly once per target when all of its rounds are done. Without
    // a global deadline, closing the queue here is what lets workers finish.
    void target_finished() noexcept {
        if (unfinished_targets.fetch_sub(1, std::memory_order_acq_rel) == 1) queue.close();
    }

    void fail(std::string message) noexcept {
        try {
            std::lock_guard lock(error_mutex);
            if (error.empty()) error = std::move(message);
        } catch (...) {
        }
    }

    std::string failure() {
        std::lock_guard lock(error_mutex);
        return error;
    }
};

DnsQueryResult run_dns_query(DnsQueryClient* client, const DnsBenchmarkPlan& plan,
                             const DnsBenchmarkTarget& target, std::stop_token stop,
                             const char* unavailable_message, const char* exception_prefix) {
    DnsQueryResult result;
    if (client == nullptr) {
        result.status = DnsQueryStatus::Unsupported;
        result.error = unavailable_message;
        return result;
    }
    DnsQueryRequest request;
    request.target = target;
    request.query_name = plan.query_name;
    request.timeout = plan.query_timeout;
    try {
        result = client->query(request, stop);
    } catch (const std::exception& error) {
        result.status = DnsQueryStatus::Error;
        result.error = exception_text(error, exception_prefix);
    } catch (...) {
        result.status = DnsQueryStatus::Error;
        result.error = std::string(exception_prefix) + "unknown exception.";
    }
    return result;
}

IcmpEchoResult run_icmp_echo(IcmpEchoClient* client, const DnsBenchmarkPlan& plan,
                             const DnsBenchmarkTarget& target, std::stop_token stop) {
    IcmpEchoResult result;
    if (client == nullptr) {
        result.status = IcmpEchoStatus::Unsupported;
        result.transmitted = false;
        result.error = "Supplementary ICMP echo client is unavailable.";
        return result;
    }
    IcmpEchoRequest request;
    request.target = target;
    request.timeout = plan.query_timeout;
    try {
        result = client->echo(request, stop);
    } catch (const std::exception& error) {
        result = IcmpEchoResult{};
        result.status = IcmpEchoStatus::Error;
        result.transmitted = false;
        result.error = exception_text(error, "ICMP client failed: ");
    } catch (...) {
        result = IcmpEchoResult{};
        result.status = IcmpEchoStatus::Error;
        result.transmitted = false;
        result.error = "ICMP client failed with an unknown exception.";
    }
    return result;
}

// Executes one request for each enabled transport for this round. A UTP/TCP
// round is skipped once the DNS query count has been reached, and an ICMP
// round is skipped once the ICMP probe count has been reached. There is no
// global deadline: every planned request is attempted unless cancellation is
// requested.
bool execute_round(std::size_t index, std::size_t round,
                   const std::vector<DnsBenchmarkTarget>& targets, const DnsBenchmarkPlan& plan,
                   DnsQueryClient* dns, DnsQueryClient* tcp, IcmpEchoClient* icmp, Clock& clock,
                   ExecutionState& state, std::stop_token stop,
                   const std::function<void(const DnsBenchmarkSnapshot&)>& callback) {
    if (stop.stop_requested()) return false;
    const DnsBenchmarkTarget& target = targets[index];

    if (plan.udp_enabled && round < plan.dns_queries_per_server) {
        begin_request(state, index, clock.now(), callback);
        DnsQueryResult result = run_dns_query(dns, plan, target, stop,
                                              "Direct UDP/53 DNS client is unavailable.",
                                              "DNS client failed: ");
        record_dns(state, index, result, stop.stop_requested(), clock.now(), callback);
        if (stop.stop_requested()) return false;
    }

    if (plan.tcp_enabled && round < plan.dns_queries_per_server) {
        begin_request(state, index, clock.now(), callback);
        DnsQueryResult result = run_dns_query(tcp, plan, target, stop,
                                              "Direct TCP/53 DNS client is unavailable.",
                                              "TCP DNS client failed: ");
        record_tcp(state, index, result, stop.stop_requested(), clock.now(), callback);
        if (stop.stop_requested()) return false;
    }

    if (plan.icmp_enabled && round < plan.icmp_probes_per_server) {
        begin_request(state, index, clock.now(), callback);
        IcmpEchoResult result = run_icmp_echo(icmp, plan, target, stop);
        record_icmp(state, index, result, stop.stop_requested(), clock.now(), callback);
        if (stop.stop_requested()) return false;
    }

    return true;
}

class WorkersGuard {
public:
    WorkersGuard(std::vector<std::jthread>& workers, BenchmarkControl& control,
                 std::stop_source& stop, DnsQueryClient& dns, DnsQueryClient* tcp,
                 IcmpEchoClient* icmp)
        : workers_(workers), control_(control), stop_(stop), dns_(dns), tcp_(tcp), icmp_(icmp) {}

    ~WorkersGuard() {
        if (!joined_) stop_and_join();
    }

    void stop_and_join() noexcept {
        stop_.request_stop();
        control_.queue.close();
        try {
            dns_.cancel_pending();
        } catch (...) {
        }
        if (tcp_) {
            try {
                tcp_->cancel_pending();
            } catch (...) {
            }
        }
        if (icmp_) {
            try {
                icmp_->cancel_pending();
            } catch (...) {
            }
        }
        for (std::jthread& worker : workers_) {
            worker.request_stop();
            if (worker.joinable()) worker.join();
        }
        joined_ = true;
    }

    void join() {
        for (std::jthread& worker : workers_) {
            if (worker.joinable()) worker.join();
        }
        joined_ = true;
    }

private:
    std::vector<std::jthread>& workers_;
    BenchmarkControl& control_;
    std::stop_source& stop_;
    DnsQueryClient& dns_;
    DnsQueryClient* tcp_;
    IcmpEchoClient* icmp_;
    bool joined_ = false;
};

class SteadyDnsBenchmarkClock final : public DnsBenchmarkClock {
public:
    time_point now() const override { return std::chrono::steady_clock::now(); }

    bool wait_until(time_point deadline, std::stop_token stop) override {
        if (stop.stop_requested()) return false;
        std::mutex mutex;
        std::condition_variable cv;
        bool notified = false;
        std::stop_callback callback(stop, [&] {
            {
                std::lock_guard lock(mutex);
                notified = true;
            }
            cv.notify_all();
        });
        std::unique_lock lock(mutex);
        cv.wait_until(lock, deadline, [&] { return notified || stop.stop_requested(); });
        return !stop.stop_requested();
    }
};
}  // namespace

DnsBenchmarkPlan normalize_dns_benchmark_plan(DnsBenchmarkPlan plan) {
    plan.dns_queries_per_server = std::clamp(plan.dns_queries_per_server,
                                             dns_benchmark_min_queries_per_server,
                                             dns_benchmark_max_queries_per_server);
    plan.icmp_probes_per_server = std::clamp(plan.icmp_probes_per_server,
                                             dns_benchmark_min_icmp_probes_per_server,
                                             dns_benchmark_max_icmp_probes_per_server);
    plan.query_timeout = std::clamp(plan.query_timeout, dns_benchmark_min_query_timeout,
                                    dns_benchmark_max_query_timeout);
    plan.concurrency = std::clamp(plan.concurrency, dns_benchmark_min_concurrency,
                                  dns_benchmark_max_concurrency);
    if (plan.query_name.empty()) plan.query_name = "example.com";
    return plan;
}

bool is_valid_dns_query_name(std::string_view name) noexcept {
    if (name == ".") return true;
    if (name.empty() || name.size() > 253) return false;
    if (name.back() == '.') name.remove_suffix(1);
    if (name.empty() || name.back() == '.') return false;
    std::size_t label_start = 0;
    for (std::size_t index = 0; index <= name.size(); ++index) {
        if (index != name.size() && name[index] != '.') {
            const char value = name[index];
            const bool valid = (value >= 'a' && value <= 'z') ||
                               (value >= 'A' && value <= 'Z') ||
                               (value >= '0' && value <= '9') || value == '-';
            if (!valid) return false;
            continue;
        }
        const std::size_t length = index - label_start;
        if (length == 0 || length > 63) return false;
        if (name[label_start] == '-' || name[index - 1] == '-') return false;
        label_start = index + 1;
    }
    return true;
}

bool validate_dns_benchmark_plan(const DnsBenchmarkPlan& plan, std::string* error) {
    if (plan.targets.empty()) {
        set_error(error, "Select at least one DNS server to benchmark.");
        return false;
    }
    if (!plan.udp_enabled && !plan.tcp_enabled) {
        set_error(error, "Enable at least one DNS transport (UDP/53 or TCP/53).");
        return false;
    }
    for (const DnsBenchmarkTarget& target : plan.targets) {
        if (target.protocol != DnsProtocol::Ipv4 && target.protocol != DnsProtocol::Ipv6) {
            set_error(error, "A DNS benchmark target has an invalid IP protocol.");
            return false;
        }
        if (target.server_address.empty()) {
            set_error(error, "A DNS benchmark target has an empty server address.");
            return false;
        }
    }
    if (!is_valid_dns_query_name(plan.query_name)) {
        set_error(error, "The DNS query name must be a valid ASCII DNS hostname.");
        return false;
    }
    set_error(error, {});
    return true;
}

DnsBenchmarkRunner::DnsBenchmarkRunner(DnsQueryClient& dns, IcmpEchoClient* icmp,
                                       DnsBenchmarkClock* clock, DnsQueryClient* tcp)
    : dns_(dns), icmp_(icmp), clock_(clock), tcp_(tcp) {}

DnsBenchmarkSnapshot DnsBenchmarkRunner::run(
    const DnsBenchmarkPlan& requested_plan, std::stop_token stop,
    const std::function<void(const DnsBenchmarkSnapshot&)>& on_progress) const {
    const DnsBenchmarkPlan plan = normalize_dns_benchmark_plan(requested_plan);
    std::string validation_error;
    if (!validate_dns_benchmark_plan(plan, &validation_error)) {
        DnsBenchmarkSnapshot failed = initial_snapshot(plan, DnsBenchmarkStatus::Failed);
        failed.error = std::move(validation_error);
        failed.revision = 1;
        invoke_progress(on_progress, failed);
        return failed;
    }

    SteadyDnsBenchmarkClock steady_clock;
    Clock& clock = clock_ ? *clock_ : steady_clock;
    Clock::time_point start;
    try {
        start = clock.now();
    } catch (const std::exception& error) {
        DnsBenchmarkSnapshot failed = initial_snapshot(plan, DnsBenchmarkStatus::Failed);
        failed.error = exception_text(error, "Benchmark clock failed: ");
        failed.revision = 1;
        invoke_progress(on_progress, failed);
        return failed;
    } catch (...) {
        DnsBenchmarkSnapshot failed = initial_snapshot(plan, DnsBenchmarkStatus::Failed);
        failed.error = "Benchmark clock failed with an unknown exception.";
        failed.revision = 1;
        invoke_progress(on_progress, failed);
        return failed;
    }

    ExecutionState state;
    state.snapshot = initial_snapshot(plan, DnsBenchmarkStatus::Running);
    state.snapshot.cancelled = stop.stop_requested();
    state.snapshot.revision = 1;
    state.dns_samples.resize(plan.targets.size());
    state.tcp_samples.resize(plan.targets.size());
    state.icmp_samples.resize(plan.targets.size());
    state.next_round.assign(plan.targets.size(), 0);
    state.start = start;
    invoke_progress(on_progress, state.snapshot);

    BenchmarkControl control(plan.targets.size());
    std::stop_source local_stop;
    if (stop.stop_requested()) {
        control.external_cancelled.store(true);
        local_stop.request_stop();
    }
    std::stop_callback external_callback(stop, [&] {
        control.external_cancelled.store(true);
        local_stop.request_stop();
    });
    std::stop_callback cancellation_callback(local_stop.get_token(), [&] {
        control.queue.close();
        try {
            dns_.cancel_pending();
        } catch (...) {
        }
        if (tcp_) {
            try {
                tcp_->cancel_pending();
            } catch (...) {
            }
        }
        if (icmp_) {
            try {
                icmp_->cancel_pending();
            } catch (...) {
            }
        }
    });

    std::vector<std::jthread> workers;
    WorkersGuard guard(workers, control, local_stop, dns_, tcp_, icmp_);
    const std::size_t worker_count = std::min(plan.concurrency, plan.targets.size());
    const std::size_t rounds = total_rounds(plan);
    try {
        workers.reserve(worker_count);
        for (std::size_t worker_index = 0; worker_index < worker_count; ++worker_index) {
            (void)worker_index;
            workers.emplace_back([&](std::stop_token actual_token) {
                (void)actual_token;
                try {
                    while (!local_stop.stop_requested() && !actual_token.stop_requested()) {
                        const std::stop_token token = local_stop.get_token();
                        const std::optional<std::size_t> index =
                            control.queue.pop(token, actual_token);
                        if (!index) break;
                        const std::size_t target_index = *index;
                        const std::size_t round = state.next_round[target_index];
                        if (round >= rounds) {
                            mark_finished(state, target_index, clock.now(), on_progress);
                            control.target_finished();
                            continue;
                        }
                        const bool completed_round =
                            execute_round(target_index, round, plan.targets, plan, &dns_, tcp_,
                                          icmp_, clock, state, token, on_progress);
                        if (!completed_round || local_stop.stop_requested() ||
                            actual_token.stop_requested()) {
                            break;
                        }
                        state.next_round[target_index] = round + 1;
                        if (round + 1 >= rounds) {
                            mark_finished(state, target_index, clock.now(), on_progress);
                            control.target_finished();
                        } else if (!control.queue.push(target_index, token)) {
                            break;
                        }
                    }
                } catch (const std::exception& error) {
                    control.fail(exception_text(error, "Benchmark worker failed: "));
                    local_stop.request_stop();
                    control.queue.close();
                } catch (...) {
                    control.fail("Benchmark worker failed with an unknown exception.");
                    local_stop.request_stop();
                    control.queue.close();
                }
            });
        }
    } catch (const std::exception& error) {
        control.fail(exception_text(error, "Could not start benchmark worker: "));
        local_stop.request_stop();
        control.queue.close();
    } catch (...) {
        control.fail("Could not start benchmark worker.");
        local_stop.request_stop();
        control.queue.close();
    }

    guard.join();

    Clock::time_point now = start;
    try {
        now = clock.now();
    } catch (const std::exception& error) {
        control.fail(exception_text(error, "Benchmark clock failed: "));
    } catch (...) {
        control.fail("Benchmark clock failed with an unknown exception.");
    }
    const bool externally_cancelled =
        stop.stop_requested() || control.external_cancelled.load();
    const std::string internal_error = control.failure();

    DnsBenchmarkSnapshot result;
    {
        std::lock_guard lock(state.mutex);
        update_progress_locked(state, now);
        if (!internal_error.empty()) {
            state.snapshot.status = DnsBenchmarkStatus::Failed;
            state.snapshot.error = internal_error;
            state.snapshot.cancelled = externally_cancelled;
            if (externally_cancelled) mark_interrupted_targets(state.snapshot);
        } else if (externally_cancelled) {
            state.snapshot.status = DnsBenchmarkStatus::Cancelled;
            state.snapshot.cancelled = true;
            // Targets that finished all planned requests keep their complete
            // results; partially attempted targets are Cancelled; untouched
            // targets stay neither completed nor cancelled (Not tested).
            mark_interrupted_targets(state.snapshot);
        } else {
            state.snapshot.status = DnsBenchmarkStatus::Completed;
            state.snapshot.cancelled = false;
            for (DnsBenchmarkTargetMetrics& target : state.snapshot.targets) {
                target.completed = target.expected_requests > 0 &&
                                   target.attempted_requests >= target.expected_requests;
            }
            state.snapshot.progress = 1.0;
        }
        ++state.snapshot.revision;
        result = state.snapshot;
    }
    invoke_progress(on_progress, result);
    return result;
}

DnsBenchmarkSession::DnsBenchmarkSession(std::shared_ptr<DnsQueryClient> dns,
                                         std::shared_ptr<IcmpEchoClient> icmp,
                                         std::function<void()> notify,
                                         std::shared_ptr<DnsBenchmarkClock> clock,
                                         std::shared_ptr<DnsQueryClient> tcp)
    : dns_(std::move(dns)), icmp_(std::move(icmp)), clock_(std::move(clock)),
      tcp_(std::move(tcp)), notify_(std::move(notify)) {
    state_.plan = normalize_dns_benchmark_plan(DnsBenchmarkPlan{});
}

DnsBenchmarkSession::~DnsBenchmarkSession() {
    cancel();
    std::jthread worker;
    {
        std::lock_guard lifecycle_lock(lifecycle_mutex_);
        worker = std::move(worker_);
    }
    if (worker.joinable()) {
        worker.request_stop();
        worker.join();
    }
}

bool DnsBenchmarkSession::start(DnsBenchmarkPlan requested_plan, std::string* error) {
    set_error(error, {});
    DnsBenchmarkPlan plan = normalize_dns_benchmark_plan(std::move(requested_plan));
    std::string validation_error;
    if (!validate_dns_benchmark_plan(plan, &validation_error)) {
        set_error(error, std::move(validation_error));
        return false;
    }
    if (!dns_) {
        set_error(error, "A DNS query client is required.");
        return false;
    }

    std::lock_guard lifecycle_lock(lifecycle_mutex_);
    {
        std::lock_guard lock(mutex_);
        if (running_) {
            set_error(error, "A DNS benchmark is already running.");
            return false;
        }
    }
    // running_ becomes false only after the worker's last session access.
    // Reaping the old thread here makes completed sessions reusable.
    if (worker_.joinable()) worker_.join();

    {
        std::lock_guard lock(mutex_);
        state_ = initial_snapshot(plan, DnsBenchmarkStatus::Running);
        state_.revision = 1;
        stop_source_ = std::stop_source{};
        running_ = true;
        ++generation_;
    }

    try {
        worker_ = std::jthread([this, plan] { worker_main(plan); });
    } catch (const std::exception& exception) {
        {
            std::lock_guard lock(mutex_);
            running_ = false;
            state_.status = DnsBenchmarkStatus::Failed;
            state_.error = exception_text(exception, "Could not start DNS benchmark: ");
            ++state_.revision;
        }
        set_error(error, state_.error);
        finished_cv_.notify_all();
        return false;
    } catch (...) {
        {
            std::lock_guard lock(mutex_);
            running_ = false;
            state_.status = DnsBenchmarkStatus::Failed;
            state_.error = "Could not start DNS benchmark worker.";
            ++state_.revision;
        }
        set_error(error, state_.error);
        finished_cv_.notify_all();
        return false;
    }
    notify();
    return true;
}

void DnsBenchmarkSession::cancel() noexcept {
    std::stop_source source;
    {
        std::lock_guard lock(mutex_);
        if (!running_) return;
        state_.cancelled = true;
        // Keep the final state consistent even if cancellation races the
        // worker's last progress notification before running_ becomes false.
        if (state_.status == DnsBenchmarkStatus::Running ||
            state_.status == DnsBenchmarkStatus::Completed) {
            state_.status = DnsBenchmarkStatus::Cancelled;
        }
        mark_interrupted_targets(state_);
        ++state_.revision;
        source = stop_source_;
    }
    source.request_stop();
    if (dns_) {
        try {
            dns_->cancel_pending();
        } catch (...) {
        }
    }
    if (tcp_) {
        try {
            tcp_->cancel_pending();
        } catch (...) {
        }
    }
    if (icmp_) {
        try {
            icmp_->cancel_pending();
        } catch (...) {
        }
    }
    notify();
}

void DnsBenchmarkSession::stop() {
    cancel();
    wait();
}

void DnsBenchmarkSession::wait() {
    std::uint64_t generation = 0;
    {
        std::unique_lock lock(mutex_);
        generation = generation_;
        finished_cv_.wait(lock, [&] { return !running_ || generation_ != generation; });
    }
    join_finished(generation);
}

bool DnsBenchmarkSession::wait_for(std::chrono::milliseconds timeout) {
    const auto now = std::chrono::steady_clock::now();
    const auto maximum = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::time_point::max() - now);
    const auto bounded = std::min(timeout, maximum);
    const auto deadline = now + bounded;
    std::uint64_t generation = 0;
    {
        std::unique_lock lock(mutex_);
        generation = generation_;
        if (!finished_cv_.wait_until(
                lock, deadline, [&] { return !running_ || generation_ != generation; })) {
            return false;
        }
    }
    join_finished(generation);
    return true;
}

DnsBenchmarkSnapshot DnsBenchmarkSession::snapshot() const {
    std::lock_guard lock(mutex_);
    return state_;
}

bool DnsBenchmarkSession::running() const {
    std::lock_guard lock(mutex_);
    return running_;
}

void DnsBenchmarkSession::worker_main(DnsBenchmarkPlan plan) {
    DnsBenchmarkSnapshot result;
    try {
        DnsBenchmarkRunner runner(*dns_, icmp_.get(), clock_.get(), tcp_.get());
        result = runner.run(plan, stop_source_.get_token(),
                            [this](const DnsBenchmarkSnapshot& progress) {
                                update_progress(progress);
                            });
    } catch (const std::exception& error) {
        std::lock_guard lock(mutex_);
        result = state_;
        result.status = DnsBenchmarkStatus::Failed;
        result.error = exception_text(error, "DNS benchmark failed: ");
        result.cancelled = stop_source_.stop_requested();
        ++result.revision;
    } catch (...) {
        std::lock_guard lock(mutex_);
        result = state_;
        result.status = DnsBenchmarkStatus::Failed;
        result.error = "DNS benchmark failed with an unknown exception.";
        result.cancelled = stop_source_.stop_requested();
        ++result.revision;
    }

    {
        std::lock_guard lock(mutex_);
        const bool cancellation_was_requested = state_.cancelled;
        state_ = std::move(result);
        if (cancellation_was_requested) {
            state_.cancelled = true;
            if (state_.status == DnsBenchmarkStatus::Completed) {
                state_.status = DnsBenchmarkStatus::Cancelled;
                mark_interrupted_targets(state_);
            }
        }
    }
    notify();
    {
        std::lock_guard lock(mutex_);
        running_ = false;
    }
    finished_cv_.notify_all();
}

void DnsBenchmarkSession::update_progress(DnsBenchmarkSnapshot progress) {
    {
        std::lock_guard lock(mutex_);
        const bool cancellation_was_requested =
            state_.cancelled || stop_source_.stop_requested();
        state_ = std::move(progress);
        if (cancellation_was_requested) {
            state_.cancelled = true;
            if (state_.status == DnsBenchmarkStatus::Running ||
                state_.status == DnsBenchmarkStatus::Completed) {
                state_.status = DnsBenchmarkStatus::Cancelled;
                mark_interrupted_targets(state_);
            }
        }
    }
    notify();
}

void DnsBenchmarkSession::notify() noexcept {
    if (!notify_) return;
    try {
        notify_();
    } catch (...) {
        // UI notifications cannot change benchmark state or leak a worker.
    }
}

void DnsBenchmarkSession::join_finished(std::uint64_t generation) {
    std::jthread worker;
    {
        std::lock_guard lifecycle_lock(lifecycle_mutex_);
        std::lock_guard lock(mutex_);
        if (generation == generation_ && !running_ && worker_.joinable()) {
            worker = std::move(worker_);
        }
    }
    if (worker.joinable()) worker.join();
}
}  // namespace mnm
