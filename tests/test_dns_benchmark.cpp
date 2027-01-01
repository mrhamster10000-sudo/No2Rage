#include "mnm/app/dns_benchmark.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include "mnm/infrastructure/windows_dns_query.hpp"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace mnm;
using namespace std::chrono_literals;

std::string current_test;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(current_test + ": " + message);
}

void check_close(double actual, double expected, const char* message) {
    if (std::abs(actual - expected) > 0.000001) {
        throw std::runtime_error(current_test + ": " + message + " (got " + std::to_string(actual) +
                                 ", expected " + std::to_string(expected) + ")");
    }
}

DnsBenchmarkTarget target(std::string address, DnsProtocol protocol = DnsProtocol::Ipv4,
                          std::string label = {}) {
    return {std::move(address), protocol, std::move(label)};
}

DnsBenchmarkPlan plan_for(std::vector<DnsBenchmarkTarget> targets) {
    DnsBenchmarkPlan plan;
    plan.targets = std::move(targets);
    plan.dns_queries_per_server = 4;
    plan.icmp_probes_per_server = 4;
    plan.query_timeout = 500ms;
    plan.concurrency = 1;
    plan.udp_enabled = true;
    plan.tcp_enabled = false;
    plan.icmp_enabled = false;
    plan.query_name = "example.com";
    return plan;
}

DnsQueryResult dns_success(double milliseconds) {
    DnsQueryResult result;
    result.status = DnsQueryStatus::Success;
    result.response_time = std::chrono::duration_cast<DnsBenchmarkLatency>(
        std::chrono::duration<double, std::milli>(milliseconds));
    result.rcode = static_cast<std::uint8_t>(0);
    return result;
}

DnsQueryResult dns_failure(DnsQueryStatus status, std::string error = {}) {
    DnsQueryResult result;
    result.status = status;
    result.error = std::move(error);
    return result;
}

IcmpEchoResult icmp_success(double milliseconds) {
    IcmpEchoResult result;
    result.status = IcmpEchoStatus::Success;
    result.rtt = std::chrono::duration_cast<DnsBenchmarkLatency>(
        std::chrono::duration<double, std::milli>(milliseconds));
    return result;
}

IcmpEchoResult icmp_failure(IcmpEchoStatus status, std::string error = {}) {
    IcmpEchoResult result;
    result.status = status;
    result.error = std::move(error);
    return result;
}

IcmpEchoResult icmp_not_transmitted(IcmpEchoStatus status, std::string error = {}) {
    IcmpEchoResult result = icmp_failure(status, std::move(error));
    result.transmitted = false;
    return result;
}

class ManualClock final : public DnsBenchmarkClock {
public:
    time_point now() const override {
        std::lock_guard lock(mutex_);
        return now_;
    }

    bool wait_until(time_point deadline, std::stop_token stop) override {
        std::lock_guard lock(mutex_);
        if (stop.stop_requested() || stopped_) return false;
        if (deadline > now_) now_ = deadline;
        return true;
    }

    void advance(std::chrono::milliseconds amount) {
        std::lock_guard lock(mutex_);
        now_ += amount;
    }

private:
    mutable std::mutex mutex_;
    time_point now_{};
    bool stopped_ = false;
};

class ScriptedDnsClient final : public DnsQueryClient {
public:
    explicit ScriptedDnsClient(ManualClock* clock = nullptr) : clock_(clock) {}

    DnsQueryResult query(const DnsQueryRequest& request, std::stop_token stop) override {
        std::lock_guard lock(mutex_);
        ++calls;
        ++in_flight;
        maximum_in_flight = std::max(maximum_in_flight, in_flight);
        requests.push_back(request);
        if (order) order->push_back(tag);
        if (stop.stop_requested()) {
            --in_flight;
            return dns_failure(DnsQueryStatus::Cancelled);
        }
        DnsQueryResult result = default_response;
        const auto scripted = scripts.find(request.target.server_address);
        if (scripted != scripts.end() && !scripted->second.empty()) {
            result = scripted->second.front();
            scripted->second.pop_front();
        } else {
            const auto by_address = address_defaults.find(request.target.server_address);
            if (by_address != address_defaults.end()) result = by_address->second;
        }
        if (clock_ && advance_each > 0ms) clock_->advance(advance_each);
        --in_flight;
        return result;
    }

    void cancel_pending() noexcept override {
        ++cancel_calls;
    }

    void script(std::string address, std::initializer_list<DnsQueryResult> results) {
        std::lock_guard lock(mutex_);
        auto& queue = scripts[std::move(address)];
        for (const DnsQueryResult& result : results) queue.push_back(result);
    }

    void set_default(std::string address, DnsQueryResult result) {
        std::lock_guard lock(mutex_);
        address_defaults[std::move(address)] = std::move(result);
    }

    DnsQueryResult default_response = dns_success(1.0);
    std::chrono::milliseconds advance_each{0};
    std::atomic<int> calls{0};
    std::atomic<int> cancel_calls{0};
    int in_flight = 0;
    int maximum_in_flight = 0;
    std::vector<DnsQueryRequest> requests;
    // Optional shared call-order probe used by scheduling tests.
    std::string tag;
    std::vector<std::string>* order = nullptr;

private:
    ManualClock* clock_;
    std::mutex mutex_;
    std::map<std::string, std::deque<DnsQueryResult>> scripts;
    std::map<std::string, DnsQueryResult> address_defaults;
};

class ScriptedIcmpClient final : public IcmpEchoClient {
public:
    explicit ScriptedIcmpClient(ManualClock* clock = nullptr) : clock_(clock) {}

    IcmpEchoResult echo(const IcmpEchoRequest& request, std::stop_token stop) override {
        std::lock_guard lock(mutex_);
        ++calls;
        requests.push_back(request);
        if (order) order->push_back(tag);
        if (stop.stop_requested()) return icmp_failure(IcmpEchoStatus::Cancelled);
        IcmpEchoResult result = default_response;
        const auto scripted = scripts.find(request.target.server_address);
        if (scripted != scripts.end() && !scripted->second.empty()) {
            result = scripted->second.front();
            scripted->second.pop_front();
        } else {
            const auto by_address = address_defaults.find(request.target.server_address);
            if (by_address != address_defaults.end()) result = by_address->second;
        }
        if (clock_ && advance_each > 0ms) clock_->advance(advance_each);
        return result;
    }

    void cancel_pending() noexcept override {
        ++cancel_calls;
    }

    void script(std::string address, std::initializer_list<IcmpEchoResult> results) {
        std::lock_guard lock(mutex_);
        auto& queue = scripts[std::move(address)];
        for (const IcmpEchoResult& result : results) queue.push_back(result);
    }

    void set_default(std::string address, IcmpEchoResult result) {
        std::lock_guard lock(mutex_);
        address_defaults[std::move(address)] = std::move(result);
    }

    IcmpEchoResult default_response = icmp_success(2.0);
    std::chrono::milliseconds advance_each{0};
    std::atomic<int> calls{0};
    std::atomic<int> cancel_calls{0};
    std::vector<IcmpEchoRequest> requests;
    std::string tag;
    std::vector<std::string>* order = nullptr;

private:
    ManualClock* clock_;
    std::mutex mutex_;
    std::map<std::string, std::deque<IcmpEchoResult>> scripts;
    std::map<std::string, IcmpEchoResult> address_defaults;
};

struct BlockingState {
    std::mutex mutex;
    std::condition_variable cv;
    bool entered = false;
    bool released = false;
    bool destroyed = false;
    int active = 0;
    int calls = 0;
    int cancel_calls = 0;
};

class BlockingDnsClient final : public DnsQueryClient {
public:
    BlockingDnsClient() : state(std::make_shared<BlockingState>()) {}
    ~BlockingDnsClient() override {
        std::lock_guard lock(state->mutex);
        state->destroyed = true;
    }

    DnsQueryResult query(const DnsQueryRequest&, std::stop_token stop) override {
        {
            std::lock_guard lock(state->mutex);
            ++state->calls;
            ++state->active;
            state->entered = true;
        }
        state->cv.notify_all();
        std::stop_callback callback(stop, [this] { cancel_pending(); });
        std::unique_lock lock(state->mutex);
        state->cv.wait(lock, [this] { return state->released; });
        --state->active;
        return dns_failure(DnsQueryStatus::Cancelled);
    }

    void cancel_pending() noexcept override {
        {
            std::lock_guard lock(state->mutex);
            ++state->cancel_calls;
            state->released = true;
        }
        state->cv.notify_all();
    }

    bool wait_until_entered() {
        std::unique_lock lock(state->mutex);
        return state->cv.wait_for(lock, 1000ms, [this] { return state->entered; });
    }

    std::shared_ptr<BlockingState> state;
};

class BlockingIcmpClient final : public IcmpEchoClient {
public:
    BlockingIcmpClient() : state(std::make_shared<BlockingState>()) {}
    ~BlockingIcmpClient() override {
        std::lock_guard lock(state->mutex);
        state->destroyed = true;
    }

    IcmpEchoResult echo(const IcmpEchoRequest&, std::stop_token stop) override {
        {
            std::lock_guard lock(state->mutex);
            ++state->calls;
            ++state->active;
            state->entered = true;
        }
        state->cv.notify_all();
        std::stop_callback callback(stop, [this] { cancel_pending(); });
        std::unique_lock lock(state->mutex);
        state->cv.wait(lock, [this] { return state->released; });
        --state->active;
        return icmp_failure(IcmpEchoStatus::Cancelled);
    }

    void cancel_pending() noexcept override {
        {
            std::lock_guard lock(state->mutex);
            ++state->cancel_calls;
            state->released = true;
        }
        state->cv.notify_all();
    }

    bool wait_until_entered() {
        std::unique_lock lock(state->mutex);
        return state->cv.wait_for(lock, 1000ms, [this] { return state->entered; });
    }

    std::shared_ptr<BlockingState> state;
};

class StopOnSecondDnsClient final : public DnsQueryClient {
public:
    explicit StopOnSecondDnsClient(std::stop_source& source) : source_(source) {}

    DnsQueryResult query(const DnsQueryRequest&, std::stop_token) override {
        ++calls;
        if (calls == 1) return dns_success(4.0);
        source_.request_stop();
        return dns_failure(DnsQueryStatus::Cancelled);
    }

    void cancel_pending() noexcept override { ++cancel_calls; }

    int calls = 0;
    int cancel_calls = 0;

private:
    std::stop_source& source_;
};

class StopOnFirstDnsClient final : public DnsQueryClient {
public:
    explicit StopOnFirstDnsClient(std::stop_source& source) : source_(source) {}

    DnsQueryResult query(const DnsQueryRequest&, std::stop_token) override {
        ++calls;
        source_.request_stop();
        return dns_failure(DnsQueryStatus::Cancelled);
    }

    void cancel_pending() noexcept override { ++cancel_calls; }

    int calls = 0;
    int cancel_calls = 0;

private:
    std::stop_source& source_;
};

class GatedProgressDnsClient final : public DnsQueryClient {
public:
    explicit GatedProgressDnsClient(ManualClock& clock) : clock_(clock) {}

    DnsQueryResult query(const DnsQueryRequest&, std::stop_token stop) override {
        std::unique_lock lock(mutex_);
        ++calls;
        ++active;
        if (calls == 1) {
            --active;
            lock.unlock();
            clock_.advance(250ms);
            return dns_success(7.0);
        }
        second_entered_ = true;
        cv_.notify_all();
        std::stop_callback callback(stop, [this] { cancel_pending(); });
        cv_.wait(lock, [this] { return released_; });
        --active;
        return dns_failure(DnsQueryStatus::Cancelled);
    }

    void cancel_pending() noexcept override {
        {
            std::lock_guard lock(mutex_);
            ++cancel_calls;
            released_ = true;
        }
        cv_.notify_all();
    }

    bool wait_for_second_query() {
        std::unique_lock lock(mutex_);
        return cv_.wait_for(lock, 1000ms, [this] { return second_entered_; });
    }

    int calls = 0;
    int active = 0;
    int cancel_calls = 0;

private:
    ManualClock& clock_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool second_entered_ = false;
    bool released_ = false;
};

class ConcurrencyDnsClient final : public DnsQueryClient {
public:
    ConcurrencyDnsClient(ManualClock& clock, int expected)
        : clock_(clock), expected_(expected) {}

    DnsQueryResult query(const DnsQueryRequest&, std::stop_token stop) override {
        std::unique_lock lock(mutex_);
        ++calls;
        ++active;
        maximum = std::max(maximum, active);
        if (active == expected_) {
            clock_.advance(2000ms);
            released_ = true;
            cv_.notify_all();
        }
        std::stop_callback callback(stop, [this] { cancel_pending(); });
        cv_.wait(lock, [this] { return released_; });
        --active;
        return dns_success(1.0);
    }

    void cancel_pending() noexcept override {
        {
            std::lock_guard lock(mutex_);
            released_ = true;
        }
        cv_.notify_all();
    }

    int calls = 0;
    int active = 0;
    int maximum = 0;

private:
    ManualClock& clock_;
    int expected_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool released_ = false;
};

void test_plan_normalization_and_validation() {
    DnsBenchmarkPlan defaults;
    check(defaults.dns_queries_per_server == 5 && defaults.icmp_probes_per_server == 5 &&
              defaults.query_timeout == 1000ms && defaults.concurrency == 4 &&
              defaults.udp_enabled && !defaults.tcp_enabled && !defaults.icmp_enabled &&
              defaults.query_name == "example.com",
          "default plan mismatch");
    defaults.targets = {target("192.0.2.1"), target("2001:db8::1", DnsProtocol::Ipv6, "six")};

    DnsBenchmarkPlan low = defaults;
    low.dns_queries_per_server = 0;
    low.icmp_probes_per_server = 0;
    low.query_timeout = 1ms;
    low.concurrency = 0;
    low.query_name.clear();
    const DnsBenchmarkPlan normalized_low = normalize_dns_benchmark_plan(low);
    check(normalized_low.dns_queries_per_server == 1 &&
              normalized_low.icmp_probes_per_server == 1 &&
              normalized_low.query_timeout == 100ms && normalized_low.concurrency == 1 &&
              normalized_low.query_name == "example.com",
          "lower bounds must clamp and an empty query name must use the default");
    check(normalized_low.targets.size() == 2 &&
              normalized_low.targets[0].server_address == "192.0.2.1" &&
              normalized_low.targets[1].protocol == DnsProtocol::Ipv6 &&
              normalized_low.targets[1].label == "six",
          "normalization must preserve every target and its order");

    DnsBenchmarkPlan high = defaults;
    high.dns_queries_per_server = 1000;
    high.icmp_probes_per_server = 1000;
    high.query_timeout = 20000ms;
    high.concurrency = 99;
    const DnsBenchmarkPlan normalized_high = normalize_dns_benchmark_plan(high);
    check(normalized_high.dns_queries_per_server == 100 &&
              normalized_high.icmp_probes_per_server == 100 &&
              normalized_high.query_timeout == 5000ms && normalized_high.concurrency == 8,
          "upper bounds must clamp both request counts, query timeout and concurrency");

    high.dns_queries_per_server = 37;
    high.icmp_probes_per_server = 51;
    high.query_timeout = 234ms;
    high.concurrency = 3;
    const DnsBenchmarkPlan normalized_in_range = normalize_dns_benchmark_plan(high);
    check(normalized_in_range.dns_queries_per_server == 37 &&
              normalized_in_range.icmp_probes_per_server == 51 &&
              normalized_in_range.query_timeout == 234ms &&
              normalized_in_range.concurrency == 3,
          "in-range per-server counts, query timeout and concurrency must be retained");

    std::string error;
    DnsBenchmarkPlan invalid = defaults;
    invalid.targets.clear();
    check(!validate_dns_benchmark_plan(invalid, &error) && !error.empty(),
          "empty target list must be rejected");
    invalid.targets = {target("")};
    check(!validate_dns_benchmark_plan(invalid, &error), "empty target address must be rejected");
    invalid.targets = {target("192.0.2.1", static_cast<DnsProtocol>(9))};
    check(!validate_dns_benchmark_plan(invalid, &error), "invalid protocol must be rejected");
    DnsBenchmarkPlan no_transport = defaults;
    no_transport.udp_enabled = false;
    no_transport.tcp_enabled = false;
    check(!validate_dns_benchmark_plan(no_transport, &error) &&
              error.find("at least one DNS transport") != std::string::npos,
          "a plan with both UDP and TCP disabled must be rejected");
    check(validate_dns_benchmark_plan(defaults, &error) && error.empty(),
          "valid targets must validate and clear a stale error");
    DnsBenchmarkPlan tcp_only = defaults;
    tcp_only.udp_enabled = false;
    tcp_only.tcp_enabled = true;
    check(validate_dns_benchmark_plan(tcp_only, &error) && error.empty(),
          "TCP-only and UDP-only plans must both be valid");
    DnsBenchmarkPlan udp_only = defaults;
    udp_only.udp_enabled = true;
    udp_only.tcp_enabled = false;
    check(validate_dns_benchmark_plan(udp_only, &error),
          "UDP-only plans must remain valid");
    check(is_valid_dns_query_name("example.com") && is_valid_dns_query_name("example.com.") &&
              is_valid_dns_query_name(".") && is_valid_dns_query_name("a-b.example"),
          "valid DNS query names must be accepted");
    for (const std::string invalid_name : {std::string(""), std::string("bad name"),
                                            std::string("-bad.example"), std::string("bad-.example"),
                                            std::string("bad..example"), std::string("bad.example..")}) {
        check(!is_valid_dns_query_name(invalid_name), "invalid DNS query name must be rejected");
    }
    check(!is_valid_dns_query_name(std::string(64, 'a') + ".com"),
          "an overlong DNS label must be rejected");

    ManualClock clock;
    ScriptedDnsClient dns(&clock);
    DnsBenchmarkRunner runner(dns, nullptr, &clock);
    const DnsBenchmarkSnapshot failed = runner.run(invalid);
    check(failed.status == DnsBenchmarkStatus::Failed && !failed.error.empty() && dns.calls == 0,
          "invalid synchronous plans must fail without invoking a client");
}

void test_success_timeout_error_cancelled_metrics() {
    ManualClock clock;
    ScriptedDnsClient dns(&clock);
    dns.script("dns.test", {dns_success(10.0),
                            dns_failure(DnsQueryStatus::Timeout, "slow server"),
                            dns_failure(DnsQueryStatus::Error, "server refused"),
                            dns_failure(DnsQueryStatus::Cancelled, "cancelled query")});
    dns.advance_each = 500ms;
    DnsBenchmarkPlan plan = plan_for({target("dns.test")});
    std::vector<DnsBenchmarkSnapshot> progress;
    DnsBenchmarkRunner runner(dns, nullptr, &clock);
    const DnsBenchmarkSnapshot result =
        runner.run(plan, {}, [&progress](const DnsBenchmarkSnapshot& snapshot) {
            progress.push_back(snapshot);
        });

    check(result.status == DnsBenchmarkStatus::Completed && !result.cancelled &&
              result.error.empty(),
          "a completed run may contain failed and cancelled queries");
    const DnsBenchmarkTargetMetrics& metrics = result.targets[0];
    check(metrics.target.label == "dns.test", "an empty target label must fall back to the address");
    check(metrics.completed && metrics.cancelled, "cancelled sample must be flagged on its target");
    check(metrics.dns.successful_queries == 1 && metrics.dns.failed_queries == 2 &&
              metrics.dns.cancelled_queries == 1,
          ("success/timeout/error/cancelled counts: success=" +
           std::to_string(metrics.dns.successful_queries) + ", failed=" +
           std::to_string(metrics.dns.failed_queries) + ", cancelled=" +
           std::to_string(metrics.dns.cancelled_queries))
              .c_str());
    check_close(metrics.dns.failure_percent, 200.0 / 3.0,
                "cancelled queries must be excluded from the DNS failure denominator");
    check(metrics.dns.latest_response_ms && metrics.dns.average_response_ms &&
              !metrics.dns.jitter_ms,
          "one successful response must have latest/average but no jitter");
    check_close(*metrics.dns.latest_response_ms, 10.0, "latest successful DNS response mismatch");
    check_close(*metrics.dns.average_response_ms, 10.0, "average successful DNS response mismatch");
    check(metrics.dns.last_error == "server refused", "last DNS failure detail must be retained");
    check(dns.calls == 4 && dns.requests.size() == 4, "the deterministic run must make four calls");
    for (const DnsQueryRequest& request : dns.requests) {
        check(request.target.server_address == "dns.test" && request.query_name == "example.com" &&
                  request.timeout == plan.query_timeout,
              "direct query requests must preserve target/name and the per-request timeout");
    }
    check(result.expected_requests == 4 && result.attempted_requests == 4 &&
              result.completed_requests == 3 && result.progress == 1.0 &&
              metrics.expected_requests == 4 && metrics.attempted_requests == 4 &&
              metrics.completed_requests == 3,
          "count-based snapshot must expose expected, attempted and completed requests");
    check(progress.size() >= 6 && progress.front().status == DnsBenchmarkStatus::Running &&
              progress.front().targets[0].dns.successful_queries == 0 &&
              progress.back().status == DnsBenchmarkStatus::Completed,
          "progress must include an initial empty Running snapshot and a final snapshot");
    bool saw_attempt_before_completion = false;
    bool saw_completed_request = false;
    for (std::size_t index = 1; index < progress.size(); ++index) {
        check(progress[index].revision > progress[index - 1].revision,
              "progress snapshot revisions must increase");
        const DnsBenchmarkSnapshot& snapshot = progress[index];
        check(snapshot.attempted_requests >= progress[index - 1].attempted_requests &&
                  snapshot.completed_requests >= progress[index - 1].completed_requests,
              "request progress counters must never move backwards");
        if (snapshot.status == DnsBenchmarkStatus::Running) {
            check(snapshot.attempted_requests <= snapshot.expected_requests &&
                      snapshot.completed_requests <= snapshot.attempted_requests,
                  "request progress must be internally consistent");
            check_close(snapshot.progress,
                        static_cast<double>(snapshot.completed_requests) /
                            static_cast<double>(snapshot.expected_requests),
                        "running progress must equal completed/expected requests");
            if (snapshot.attempted_requests == 1 && snapshot.completed_requests == 0) {
                saw_attempt_before_completion = true;
            }
            if (snapshot.attempted_requests == 1 && snapshot.completed_requests == 1) {
                saw_completed_request = true;
            }
        }
    }
    check(saw_attempt_before_completion && saw_completed_request,
          "progress must publish an attempted request before its completion");
}

void test_average_and_consecutive_jitter() {
    ManualClock clock;
    ScriptedDnsClient dns(&clock);
    dns.script("jitter.test", {dns_success(10.0), dns_success(20.0), dns_success(14.0),
                               dns_success(50.0)});
    dns.advance_each = 500ms;
    DnsBenchmarkPlan plan = plan_for({target("jitter.test")});
    std::vector<DnsBenchmarkSnapshot> progress;
    DnsBenchmarkRunner runner(dns, nullptr, &clock);
    const DnsBenchmarkSnapshot result =
        runner.run(plan, {}, [&progress](const DnsBenchmarkSnapshot& snapshot) {
            progress.push_back(snapshot);
        });
    const DnsBenchmarkDnsMetrics& metrics = result.targets[0].dns;
    check(metrics.successful_queries == 4 && metrics.failed_queries == 0,
          "all successful jitter samples must count as successes");
    check_close(*metrics.latest_response_ms, 50.0, "latest jitter sample mismatch");
    check_close(*metrics.average_response_ms, 23.5, "DNS average response mismatch");
    check_close(*metrics.jitter_ms, (10.0 + 6.0 + 36.0) / 3.0,
                "DNS jitter must be mean absolute consecutive successful differences");
    bool saw_first_without_jitter = false;
    bool saw_two_with_jitter = false;
    for (const DnsBenchmarkSnapshot& snapshot : progress) {
        const DnsBenchmarkDnsMetrics& current = snapshot.targets[0].dns;
        if (current.successful_queries == 1) saw_first_without_jitter = !current.jitter_ms.has_value();
        if (current.successful_queries == 2) {
            saw_two_with_jitter = current.jitter_ms.has_value() && *current.jitter_ms == 10.0;
        }
    }
    check(saw_first_without_jitter && saw_two_with_jitter,
          "jitter must appear only after the second successful sample");
}

void test_dns_and_icmp_failures_are_independent() {
    ManualClock clock;
    ScriptedDnsClient dns(&clock);
    ScriptedIcmpClient icmp(&clock);
    dns.set_default("a", dns_failure(DnsQueryStatus::Error, "DNS broken"));
    dns.set_default("b", dns_success(3.0));
    dns.set_default("c", dns_success(3.0));
    dns.set_default("d", dns_failure(DnsQueryStatus::Timeout, "DNS timeout"));
    dns.advance_each = 50ms;
    icmp.advance_each = 50ms;
    icmp.set_default("a", icmp_success(4.0));
    icmp.set_default("b", icmp_failure(IcmpEchoStatus::Error, "ICMP blocked"));
    icmp.set_default("c", icmp_failure(IcmpEchoStatus::Unsupported, "IPv6 unsupported"));
    icmp.set_default("d", icmp_success(4.0));

    DnsBenchmarkPlan plan = plan_for({target("a"), target("b"), target("c"), target("d")});
    plan.icmp_enabled = true;
    DnsBenchmarkRunner runner(dns, &icmp, &clock);
    const DnsBenchmarkSnapshot result = runner.run(plan);
    check(result.status == DnsBenchmarkStatus::Completed && result.targets.size() == 4,
          "independent DNS/ICMP failures must not fail the benchmark engine");
    for (const DnsBenchmarkTargetMetrics& metrics : result.targets) {
        check(metrics.dns.failed_queries == 0 || metrics.dns.failed_queries == 4,
              "each deterministic target must receive four DNS queries");
        check(metrics.expected_requests == 8 && metrics.attempted_requests == 8 &&
                  metrics.completed_requests == 8 && metrics.completed,
              "each target must complete all four DNS queries and four ICMP probes");
    }
    check(result.expected_requests == 32 && result.attempted_requests == 32 &&
              result.completed_requests == 32,
          "snapshot totals must sum the per-target DNS and ICMP requests");
    const DnsBenchmarkTargetMetrics& a = result.targets[0];
    const DnsBenchmarkTargetMetrics& b = result.targets[1];
    const DnsBenchmarkTargetMetrics& c = result.targets[2];
    const DnsBenchmarkTargetMetrics& d = result.targets[3];
    check(a.dns.failed_queries == 4 && a.dns.failure_percent == 100.0 &&
              a.icmp.sent == 4 && a.icmp.received == 4 && a.icmp.lost == 0 &&
              a.icmp.timeouts == 0 && a.icmp.errors == 0 && a.icmp.loss_percent == 0.0 &&
              a.icmp.min_rtt_ms && *a.icmp.min_rtt_ms == 4.0 && a.icmp.max_rtt_ms &&
              *a.icmp.max_rtt_ms == 4.0,
          "DNS errors must not increment ICMP loss");
    check(d.dns.failed_queries == 4 && d.icmp.sent == 4 && d.icmp.received == 4 &&
              d.icmp.lost == 0 && d.icmp.errors == 0,
          "DNS timeouts must not increment ICMP loss");
    check(b.dns.successful_queries == 4 && b.dns.failed_queries == 0 &&
              b.icmp.sent == 4 && b.icmp.lost == 4 && b.icmp.errors == 4 &&
              b.icmp.timeouts == 0 && b.icmp.loss_percent == 100.0,
          "blocked/error ICMP must be lost without failing DNS");
    check(c.dns.successful_queries == 4 && c.dns.failed_queries == 0 &&
              c.icmp.sent == 0 && c.icmp.lost == 0 && c.icmp.unsupported == 4,
          "unsupported ICMP must not count as loss or mark DNS failed");
    check(a.icmp.average_rtt_ms && *a.icmp.average_rtt_ms == 4.0,
          "independent ICMP RTT metrics must remain available after DNS failures");
}

void test_icmp_metrics_and_optional_operation() {
    {
        ManualClock clock;
        ScriptedDnsClient dns;
        dns.default_response = dns_success(1.0);
        ScriptedIcmpClient icmp(&clock);
        icmp.script("echo.test", {icmp_success(10.0),
                                  icmp_failure(IcmpEchoStatus::Timeout, "echo timeout"),
                                  icmp_success(30.0),
                                  icmp_failure(IcmpEchoStatus::Error, "blocked"),
                                  icmp_failure(IcmpEchoStatus::Cancelled),
                                  icmp_failure(IcmpEchoStatus::Unsupported, "not supported"),
                                  icmp_success(20.0)});
        icmp.advance_each = 300ms;
        DnsBenchmarkPlan plan = plan_for({target("echo.test")});
        plan.dns_queries_per_server = 7;
        plan.icmp_probes_per_server = 7;
        plan.icmp_enabled = true;
        DnsBenchmarkRunner runner(dns, &icmp, &clock);
        const DnsBenchmarkSnapshot result = runner.run(plan);
        const DnsBenchmarkIcmpMetrics& metrics = result.targets[0].icmp;
        check(icmp.calls == 7 && result.targets[0].dns.successful_queries == 7,
              "seven deterministic DNS and ICMP samples must be attempted");
        check(metrics.sent == 5 && metrics.received == 3 && metrics.lost == 2 &&
                  metrics.timeouts == 1 && metrics.errors == 1 && metrics.cancelled == 1 &&
                  metrics.unsupported == 1 && metrics.network_unreachable == 0 &&
                  metrics.access_denied == 0 && metrics.not_sent == 0,
              "ICMP sent/received/lost/timeout/error/cancelled/unsupported counters mismatch");
        check_close(metrics.loss_percent, 40.0, "ICMP loss percentage mismatch");
        check_close(*metrics.latest_rtt_ms, 20.0, "latest ICMP RTT mismatch");
        check_close(*metrics.min_rtt_ms, 10.0, "minimum ICMP RTT mismatch");
        check_close(*metrics.average_rtt_ms, 20.0, "average ICMP RTT mismatch");
        check_close(*metrics.max_rtt_ms, 30.0, "maximum ICMP RTT mismatch");
        check_close(*metrics.jitter_ms, 15.0, "ICMP jitter must use successful RTT samples only");
        check(result.targets[0].dns.failed_queries == 0,
              "ICMP timeout/error must not create DNS failures");
        check(result.targets[0].expected_requests == 14 &&
                  result.targets[0].attempted_requests == 14 &&
                  result.targets[0].completed_requests == 13 &&
                  result.targets[0].completed && result.targets[0].cancelled,
              "a cancelled sample is attempted but not completed while the target still completes");
    }
    {
        ManualClock clock;
        ScriptedDnsClient dns(&clock);
        dns.advance_each = 2000ms;
        ScriptedIcmpClient icmp;
        DnsBenchmarkPlan plan = plan_for({target("optional.test")});
        DnsBenchmarkRunner runner(dns, &icmp, &clock);
        const DnsBenchmarkSnapshot disabled = runner.run(plan);
        check(icmp.calls == 0 && disabled.targets[0].icmp.sent == 0 &&
                  disabled.targets[0].icmp.unsupported == 0 &&
                  disabled.targets[0].expected_requests == 4 &&
                  disabled.targets[0].attempted_requests == 4 &&
                  disabled.targets[0].completed_requests == 4,
              "disabled ICMP must not call the echo client or add planned requests");
        ManualClock unavailable_clock;
        ScriptedDnsClient unavailable_dns(&unavailable_clock);
        unavailable_dns.advance_each = 1000ms;
        plan.icmp_enabled = true;
        DnsBenchmarkRunner unavailable_runner(unavailable_dns, nullptr, &unavailable_clock);
        const DnsBenchmarkSnapshot unavailable = unavailable_runner.run(plan);
        check(unavailable.status == DnsBenchmarkStatus::Completed &&
                  unavailable.targets[0].dns.successful_queries == 4 &&
                  unavailable.targets[0].dns.failed_queries == 0 &&
                  unavailable.targets[0].icmp.unsupported == 4 &&
                  unavailable.targets[0].icmp.sent == 0 &&
                  unavailable.targets[0].icmp.lost == 0 &&
                  unavailable.targets[0].expected_requests == 8 &&
                  unavailable.targets[0].attempted_requests == 8 &&
                  unavailable.targets[0].completed_requests == 8 &&
                  unavailable.targets[0].completed,
              "missing optional ICMP support must be Unsupported, never a DNS failure");
    }
}

struct BarrierState {
    explicit BarrierState(ManualClock& manual_clock, int expected, std::chrono::milliseconds step)
        : clock(&manual_clock), expected_(expected), step_(step) {}

    void arrive_and_wait() {
        std::unique_lock lock(mutex);
        const int observed_round = round;
        ++arrived;
        if (arrived == expected_) {
            arrived = 0;
            ++round;
            clock->advance(step_);
            cv.notify_all();
        } else {
            cv.wait(lock, [&] { return round != observed_round; });
        }
    }

    ManualClock* clock;
    std::mutex mutex;
    std::condition_variable cv;
    int arrived = 0;
    int round = 0;

private:
    int expected_;
    std::chrono::milliseconds step_;
};

class ConcurrentDnsClient final : public DnsQueryClient {
public:
    ConcurrentDnsClient(BarrierState& barrier,
                        std::map<std::string, DnsQueryResult> responses)
        : barrier_(barrier), responses_(std::move(responses)) {}

    DnsQueryResult query(const DnsQueryRequest& request, std::stop_token stop) override {
        if (stop.stop_requested()) return dns_failure(DnsQueryStatus::Cancelled);
        ++calls;
        barrier_.arrive_and_wait();
        return responses_.at(request.target.server_address);
    }

    void cancel_pending() noexcept override {}

    std::atomic<int> calls{0};

private:
    BarrierState& barrier_;
    std::map<std::string, DnsQueryResult> responses_;
};

class ConcurrentIcmpClient final : public IcmpEchoClient {
public:
    ConcurrentIcmpClient(BarrierState& barrier,
                         std::map<std::string, IcmpEchoResult> responses)
        : barrier_(barrier), responses_(std::move(responses)) {}

    IcmpEchoResult echo(const IcmpEchoRequest& request, std::stop_token stop) override {
        if (stop.stop_requested()) return icmp_failure(IcmpEchoStatus::Cancelled);
        ++calls;
        barrier_.arrive_and_wait();
        return responses_.at(request.target.server_address);
    }

    void cancel_pending() noexcept override {}

    std::atomic<int> calls{0};

private:
    BarrierState& barrier_;
    std::map<std::string, IcmpEchoResult> responses_;
};

void test_all_icmp_timeouts_and_unavailable_are_not_fake_zero() {
    {
        ManualClock clock;
        ScriptedDnsClient dns(&clock);
        dns.default_response = dns_success(1.0);
        ScriptedIcmpClient icmp(&clock);
        icmp.set_default("timeout.test", icmp_failure(IcmpEchoStatus::Timeout, "echo timeout"));
        dns.advance_each = 0ms;
        icmp.advance_each = 500ms;
        DnsBenchmarkPlan plan = plan_for({target("timeout.test")});
        plan.icmp_enabled = true;
        DnsBenchmarkRunner runner(dns, &icmp, &clock);
        const DnsBenchmarkSnapshot result = runner.run(plan);
        const DnsBenchmarkTargetMetrics& metrics = result.targets[0];
        check(result.status == DnsBenchmarkStatus::Completed,
              "an all-timeout ICMP run must still complete");
        check(metrics.dns.successful_queries == 4 && metrics.dns.failed_queries == 0,
              "ICMP timeouts must not fail independent DNS queries");
        check(metrics.icmp.sent == 4 && metrics.icmp.received == 0 &&
                  metrics.icmp.lost == 4 && metrics.icmp.timeouts == 4 &&
                  metrics.icmp.errors == 0 && metrics.icmp.loss_percent == 100.0,
              "all-timeout ICMP must report 100% unanswered loss with timeout breakdown");
        check(!metrics.icmp.min_rtt_ms && !metrics.icmp.average_rtt_ms &&
                  !metrics.icmp.max_rtt_ms && !metrics.icmp.jitter_ms,
              "all-timeout ICMP must leave latency and jitter unavailable, not zero");
        check(metrics.icmp.last_error == "echo timeout",
              "all-timeout ICMP must retain the last timeout detail");
    }
    {
        ManualClock clock;
        ScriptedDnsClient dns(&clock);
        dns.default_response = dns_success(1.0);
        dns.advance_each = 1000ms;
        ScriptedIcmpClient icmp(&clock);
        icmp.advance_each = 1000ms;
        icmp.set_default("one.test", icmp_success(12.0));
        DnsBenchmarkPlan plan = plan_for({target("one.test")});
        plan.dns_queries_per_server = 1;
        plan.icmp_probes_per_server = 1;
        plan.icmp_enabled = true;
        DnsBenchmarkRunner runner(dns, &icmp, &clock);
        const DnsBenchmarkSnapshot result = runner.run(plan);
        const DnsBenchmarkTargetMetrics& metrics = result.targets[0];
        check(metrics.dns.successful_queries == 1 && metrics.expected_requests == 2 &&
                  metrics.attempted_requests == 2 && metrics.completed_requests == 2 &&
                  metrics.completed,
              "one DNS query and one ICMP probe must be scheduled exactly once each");
        check(metrics.icmp.sent == 1 && metrics.icmp.received == 1 &&
                  metrics.icmp.lost == 0 && metrics.icmp.loss_percent == 0.0 &&
                  metrics.icmp.min_rtt_ms && *metrics.icmp.min_rtt_ms == 12.0 &&
                  metrics.icmp.average_rtt_ms && *metrics.icmp.average_rtt_ms == 12.0 &&
                  metrics.icmp.max_rtt_ms && *metrics.icmp.max_rtt_ms == 12.0,
              "one successful ICMP sample must produce min/average/max RTT");
        check(!metrics.icmp.jitter_ms,
              "one ICMP sample must leave jitter unavailable, not zero");
    }
    {
        ManualClock clock;
        ScriptedDnsClient dns(&clock);
        dns.default_response = dns_success(3.0);
        ScriptedIcmpClient icmp(&clock);
        icmp.advance_each = 500ms;
        icmp.set_default("blocked.test",
                         icmp_failure(IcmpEchoStatus::Unsupported, "blocked by policy"));
        DnsBenchmarkPlan plan = plan_for({target("blocked.test")});
        plan.icmp_enabled = true;
        DnsBenchmarkRunner runner(dns, &icmp, &clock);
        const DnsBenchmarkSnapshot result = runner.run(plan);
        const DnsBenchmarkTargetMetrics& metrics = result.targets[0];
        check(metrics.dns.successful_queries == 4 && metrics.dns.failed_queries == 0,
              "ICMP blocked by policy must not mark successful DNS queries as failed");
        check(metrics.icmp.sent == 0 && metrics.icmp.lost == 0 &&
                  metrics.icmp.unsupported == 4 && metrics.icmp.timeouts == 0 &&
                  metrics.icmp.errors == 0,
              "unavailable ICMP must not be counted as sent packets or packet loss");
        check(!metrics.icmp.min_rtt_ms && !metrics.icmp.average_rtt_ms &&
                  !metrics.icmp.max_rtt_ms && !metrics.icmp.jitter_ms,
              "unavailable ICMP must leave RTT and jitter unavailable");
    }
}

void test_no_global_cutoff_schedules_every_target_request() {
    ManualClock clock;
    ScriptedDnsClient dns(&clock);
    dns.default_response = dns_success(2.0);
    // Virtual time advances by two seconds per query. Total virtual elapsed
    // time is far larger than any old duration limit, yet every request is made.
    dns.advance_each = 2000ms;
    DnsBenchmarkPlan plan =
        plan_for({target("first.test"), target("second.test"), target("third.test")});
    plan.dns_queries_per_server = 3;
    DnsBenchmarkRunner runner(dns, nullptr, &clock);
    const DnsBenchmarkSnapshot result = runner.run(plan);
    check(result.status == DnsBenchmarkStatus::Completed && result.targets.size() == 3,
          "a slow run without a global duration limit must complete every target");
    check(dns.calls == 9 && result.expected_requests == 9 &&
              result.attempted_requests == 9 && result.completed_requests == 9 &&
              result.progress == 1.0 && result.elapsed == 18000ms,
          "exactly three queries per target must be attempted despite large elapsed time");
    for (const DnsBenchmarkTargetMetrics& metrics : result.targets) {
        check(metrics.completed && !metrics.cancelled &&
                  metrics.dns.successful_queries == 3 && metrics.dns.failed_queries == 0 &&
                  metrics.expected_requests == 3 && metrics.attempted_requests == 3 &&
                  metrics.completed_requests == 3,
              "every target must finish its configured count without deadline skipping");
    }
    for (const DnsQueryRequest& request : dns.requests) {
        check(request.timeout == plan.query_timeout,
              "a per-request timeout must never be shortened by a global deadline");
    }
}

void test_concurrent_servers_keep_metrics_separate() {
    ManualClock clock;
    BarrierState barrier(clock, 3, 600ms);
    ConcurrentDnsClient dns(
        barrier, {{"a.test", dns_success(1.0)},
                  {"b.test", dns_success(2.0)},
                  {"c.test", dns_success(3.0)}});
    ConcurrentIcmpClient icmp(
        barrier, {{"a.test", icmp_success(11.0)},
                  {"b.test", icmp_success(22.0)},
                  {"c.test", icmp_success(33.0)}});
    DnsBenchmarkPlan plan = plan_for({target("a.test"), target("b.test"), target("c.test")});
    plan.dns_queries_per_server = 2;
    plan.icmp_probes_per_server = 2;
    plan.concurrency = 3;
    plan.icmp_enabled = true;
    DnsBenchmarkRunner runner(dns, &icmp, &clock);
    const DnsBenchmarkSnapshot result = runner.run(plan);
    check(result.status == DnsBenchmarkStatus::Completed &&
              result.targets.size() == 3,
          "the concurrent multi-server benchmark must complete all targets");
    check(result.expected_requests == 12 && result.attempted_requests == 12 &&
              result.completed_requests == 12,
          "each concurrent target must account for two DNS queries and two ICMP probes");
    const double dns_values[] = {1.0, 2.0, 3.0};
    const double icmp_values[] = {11.0, 22.0, 33.0};
    for (std::size_t index = 0; index < 3; ++index) {
        const DnsBenchmarkTargetMetrics& metrics = result.targets[index];
        check(metrics.completed && !metrics.cancelled,
              "each concurrent target must complete independently");
        check(metrics.dns.successful_queries == 2 && metrics.dns.failed_queries == 0 &&
                  metrics.dns.average_response_ms &&
                  *metrics.dns.average_response_ms == dns_values[index],
              "concurrent DNS samples must remain on their own target");
        check(metrics.icmp.sent == 2 && metrics.icmp.received == 2 &&
                  metrics.icmp.lost == 0 && metrics.icmp.loss_percent == 0.0 &&
                  metrics.icmp.min_rtt_ms && *metrics.icmp.min_rtt_ms == icmp_values[index] &&
                  metrics.icmp.average_rtt_ms &&
                  *metrics.icmp.average_rtt_ms == icmp_values[index] &&
                  metrics.icmp.max_rtt_ms && *metrics.icmp.max_rtt_ms == icmp_values[index] &&
                  metrics.icmp.jitter_ms && *metrics.icmp.jitter_ms == 0.0,
              "concurrent ICMP samples and aggregates must remain on their own target");
    }
    check(dns.calls == 6 && icmp.calls == 6,
          "each concurrent target must receive its own DNS and ICMP calls");
}

void test_cancellation_excluded_and_partial_results() {
    {
        ManualClock clock;
        ScriptedDnsClient dns(&clock);
        dns.script("cancel.test", {dns_success(5.0), dns_failure(DnsQueryStatus::Cancelled),
                                   dns_failure(DnsQueryStatus::Timeout),
                                   dns_failure(DnsQueryStatus::Error)});
        dns.advance_each = 500ms;
        DnsBenchmarkRunner runner(dns, nullptr, &clock);
        const DnsBenchmarkSnapshot result = runner.run(plan_for({target("cancel.test")}));
        const DnsBenchmarkDnsMetrics& metrics = result.targets[0].dns;
        check(metrics.successful_queries == 1 && metrics.failed_queries == 2 &&
                  metrics.cancelled_queries == 1,
              "cancelled query must not become a DNS failure");
        check_close(metrics.failure_percent, 200.0 / 3.0,
                    "cancelled DNS query must be excluded from failure percentage");
    }
    {
        std::stop_source stop;
        stop.request_stop();
        ManualClock clock;
        ScriptedDnsClient dns(&clock);
        ScriptedIcmpClient icmp;
        DnsBenchmarkPlan plan = plan_for({target("one"), target("two")});
        plan.icmp_enabled = true;
        DnsBenchmarkRunner runner(dns, &icmp, &clock);
        const DnsBenchmarkSnapshot result = runner.run(plan, stop.get_token());
        check(result.status == DnsBenchmarkStatus::Cancelled && result.cancelled &&
                  result.elapsed == 0ms && result.progress == 0.0 &&
                  result.expected_requests == 16 && result.attempted_requests == 0 &&
                  result.completed_requests == 0,
              "pre-cancelled run must be immediately marked Cancelled with zero progress");
        check(result.targets.size() == 2 && !result.targets[0].cancelled &&
                  !result.targets[1].cancelled && !result.targets[0].completed &&
                  !result.targets[1].completed &&
                  result.targets[0].attempted_requests == 0 &&
                  result.targets[1].attempted_requests == 0,
              "pre-cancelled untouched targets must stay Not tested, not cancelled");
        check(dns.calls == 0 && icmp.calls == 0 && result.targets[0].dns.failed_queries == 0 &&
                  result.targets[0].icmp.sent == 0,
              "pre-cancelled run must not query either protocol");
    }
    {
        std::stop_source stop;
        ManualClock clock;
        StopOnSecondDnsClient dns(stop);
        ScriptedIcmpClient icmp;
        DnsBenchmarkPlan plan = plan_for({target("one"), target("two")});
        plan.icmp_enabled = true;
        DnsBenchmarkRunner runner(dns, &icmp, &clock);
        const DnsBenchmarkSnapshot result = runner.run(plan, stop.get_token());
        check(result.status == DnsBenchmarkStatus::Cancelled && result.cancelled,
              "external cancellation must flag the result and partial targets");
        check(dns.calls == 2 && icmp.calls == 1,
              "cancellation after DNS must suppress the next DNS/ICMP operations");
        check(result.targets[0].dns.successful_queries == 1 &&
                  result.targets[0].dns.failed_queries == 0 &&
                  result.targets[0].icmp.sent == 1 &&
                  result.targets[0].icmp.received == 1 &&
                  result.targets[0].icmp.lost == 0,
              "completed partial DNS/ICMP results must be retained");
        check(result.targets[1].dns.cancelled_queries == 1 &&
                  result.targets[1].dns.failed_queries == 0 &&
                  result.targets[1].icmp.sent == 0,
              "cancelled DNS query must not increment DNS failure or ICMP loss");
        for (const DnsBenchmarkTargetMetrics& metrics : result.targets) {
            check(metrics.cancelled && !metrics.completed &&
                      metrics.expected_requests == 8 &&
                      metrics.attempted_requests >= metrics.completed_requests &&
                      metrics.attempted_requests < metrics.expected_requests,
                  "every partial target must be marked cancelled and incomplete");
        }
        check(result.targets[0].attempted_requests == 2 &&
                  result.targets[0].completed_requests == 2 &&
                  result.targets[1].attempted_requests == 1 &&
                  result.targets[1].completed_requests == 0,
              "a target interrupted between requests keeps its two completed samples; the cancelled query is attempted but incomplete");
        check(result.expected_requests == 16 && result.attempted_requests == 3 &&
                  result.completed_requests == 2 &&
                  result.targets[0].attempted_requests == 2 &&
                  result.targets[0].completed_requests == 2 &&
                  result.targets[1].attempted_requests == 1 &&
                  result.targets[1].completed_requests == 0,
              "partial request accounting must retain completed DNS/ICMP work");
    }
    {
        // Cancellation during the first target leaves the remaining targets
        // untouched: they must stay Not tested rather than Cancelled.
        std::stop_source stop;
        ManualClock clock;
        StopOnFirstDnsClient dns(stop);
        ScriptedIcmpClient icmp;
        DnsBenchmarkPlan plan = plan_for({target("one"), target("two"), target("three")});
        plan.icmp_enabled = true;
        DnsBenchmarkRunner runner(dns, &icmp, &clock);
        const DnsBenchmarkSnapshot result = runner.run(plan, stop.get_token());
        check(result.status == DnsBenchmarkStatus::Cancelled && result.cancelled &&
                  dns.calls == 1 && icmp.calls == 0,
              "cancellation during the first query must stop before any other target");
        const DnsBenchmarkTargetMetrics& first = result.targets[0];
        check(first.cancelled && !first.completed && first.attempted_requests == 1 &&
                  first.completed_requests == 0 && first.expected_requests == 8 &&
                  first.dns.cancelled_queries == 1 && first.icmp.cancelled == 0,
              "the interrupting target is cancelled with no completed request");
        for (std::size_t index = 1; index < result.targets.size(); ++index) {
            const DnsBenchmarkTargetMetrics& untouched = result.targets[index];
            check(!untouched.completed && !untouched.cancelled &&
                      untouched.attempted_requests == 0 && untouched.completed_requests == 0 &&
                      untouched.expected_requests == 8 &&
                      untouched.dns.successful_queries == 0 &&
                      untouched.dns.failed_queries == 0 &&
                      untouched.dns.cancelled_queries == 0 &&
                      untouched.icmp.sent == 0 && untouched.icmp.cancelled == 0,
                  "targets never started before cancellation must be Not tested");
        }
        check(result.expected_requests == 24 && result.attempted_requests == 1 &&
                  result.completed_requests == 0 && result.progress == 0.0,
              "partial cancellation snapshot must show one attempted request out of all planned work");
    }
}

void test_tcp_disabled_unsupported_and_not_tested_states() {
    {
        ManualClock clock;
        ScriptedDnsClient udp(&clock);
        ScriptedDnsClient tcp(&clock);
        udp.advance_each = 1000ms;
        DnsBenchmarkPlan plan = plan_for({target("tcp-disabled.test")});
        plan.udp_enabled = true;
        plan.tcp_enabled = false;
        DnsBenchmarkRunner runner(udp, nullptr, &clock, &tcp);
        const DnsBenchmarkSnapshot result = runner.run(plan);
        const DnsBenchmarkTargetMetrics& metrics = result.targets[0];
        check(result.status == DnsBenchmarkStatus::Completed && result.plan.udp_enabled &&
                  !result.plan.tcp_enabled && udp.calls == 4 && tcp.calls == 0,
              "disabled TCP must never invoke the TCP client");
        check(metrics.dns.successful_queries == 4 && metrics.tcp.successful_queries == 0 &&
                  metrics.tcp.failed_queries == 0 && metrics.tcp.unsupported_queries == 0 &&
                  metrics.tcp.cancelled_queries == 0 && metrics.tcp.last_error.empty() &&
                  !metrics.tcp.average_response_ms && !metrics.tcp.min_response_ms &&
                  !metrics.tcp.max_response_ms && metrics.completed &&
                  metrics.expected_requests == 4 && metrics.attempted_requests == 4 &&
                  metrics.completed_requests == 4,
              "disabled TCP must leave empty TCP metrics without errors or fake zero latency");
    }
    {
        ManualClock clock;
        ScriptedDnsClient udp(&clock);
        ScriptedDnsClient tcp(&clock);
        tcp.advance_each = 1000ms;
        tcp.script("tcp-only.test", {dns_success(25.0),
                                     dns_failure(DnsQueryStatus::Timeout, "tcp timeout")});
        DnsBenchmarkPlan plan = plan_for({target("tcp-only.test")});
        plan.dns_queries_per_server = 2;
        plan.udp_enabled = false;
        plan.tcp_enabled = true;
        DnsBenchmarkRunner runner(udp, nullptr, &clock, &tcp);
        const DnsBenchmarkSnapshot result = runner.run(plan);
        const DnsBenchmarkTargetMetrics& metrics = result.targets[0];
        check(result.status == DnsBenchmarkStatus::Completed && !result.plan.udp_enabled &&
                  result.plan.tcp_enabled && udp.calls == 0 && tcp.calls == 2,
              "a TCP-only plan must skip UDP entirely and query only TCP");
        check(metrics.tcp.successful_queries == 1 && metrics.tcp.failed_queries == 1 &&
                  metrics.tcp.timeouts == 1 && metrics.tcp.errors == 0 &&
                  metrics.tcp.average_response_ms && *metrics.tcp.average_response_ms == 25.0 &&
                  metrics.tcp.min_response_ms && *metrics.tcp.min_response_ms == 25.0 &&
                  metrics.tcp.max_response_ms && *metrics.tcp.max_response_ms == 25.0 &&
                  metrics.tcp.last_error == "tcp timeout" && metrics.completed &&
                  metrics.expected_requests == 2 && metrics.attempted_requests == 2 &&
                  metrics.completed_requests == 2,
              "TCP-only results must populate only TCP metrics");
        check(metrics.dns.successful_queries == 0 && metrics.dns.failed_queries == 0 &&
                  metrics.dns.cancelled_queries == 0 && metrics.dns.unsupported_queries == 0 &&
                  metrics.dns.last_error.empty() && !metrics.dns.average_response_ms,
              "a disabled UDP transport must remain untouched when TCP runs");
    }
    {
        ManualClock clock;
        ScriptedDnsClient udp(&clock);
        udp.advance_each = 1000ms;
        DnsBenchmarkPlan plan = plan_for({target("no-tcp-client.test")});
        plan.udp_enabled = true;
        plan.tcp_enabled = true;
        DnsBenchmarkRunner runner(udp, nullptr, &clock, nullptr);
        const DnsBenchmarkSnapshot result = runner.run(plan);
        const DnsBenchmarkTargetMetrics& metrics = result.targets[0];
        check(result.status == DnsBenchmarkStatus::Completed && udp.calls == 4 &&
                  metrics.dns.successful_queries == 4,
              "missing TCP client must not disturb the enabled UDP transport");
        check(metrics.tcp.unsupported_queries == 4 && metrics.tcp.successful_queries == 0 &&
                  metrics.tcp.failed_queries == 0 && metrics.tcp.timeouts == 0 &&
                  metrics.tcp.errors == 0 &&
                  metrics.tcp.last_error.find("Direct TCP/53 DNS client is unavailable") !=
                      std::string::npos &&
                  !metrics.tcp.average_response_ms && metrics.completed &&
                  metrics.expected_requests == 8 && metrics.attempted_requests == 8 &&
                  metrics.completed_requests == 8,
              "an unavailable TCP client must be reported as Unsupported, not a query failure");
    }
    {
        auto udp = std::make_shared<ScriptedDnsClient>();
        auto tcp = std::make_shared<ScriptedDnsClient>();
        auto session = std::make_unique<DnsBenchmarkSession>(
            udp, std::shared_ptr<IcmpEchoClient>{}, std::function<void()>{},
            std::shared_ptr<DnsBenchmarkClock>{}, tcp);
        DnsBenchmarkPlan plan = plan_for({target("no-transport.test")});
        plan.udp_enabled = false;
        plan.tcp_enabled = false;
        std::string error;
        check(!session->start(plan, &error) &&
                  error.find("Enable at least one DNS transport") != std::string::npos,
              "the session must reject a plan with both transports disabled");
        check(udp->calls == 0 && tcp->calls == 0,
              "a plan with no enabled transport must not invoke either client");
    }
}

void test_tcp_metrics_and_independent_udp_tcp_aggregation() {
    ManualClock clock;
    ScriptedDnsClient udp(&clock);
    ScriptedDnsClient tcp(&clock);
    udp.advance_each = 250ms;
    tcp.advance_each = 250ms;
    udp.script("a.test", {dns_success(10.0), dns_success(20.0)});
    tcp.script("a.test", {dns_success(100.0),
                          dns_failure(DnsQueryStatus::Timeout, "TCP connect timed out")});
    udp.script("b.test", {dns_failure(DnsQueryStatus::Timeout, "UDP blocked"),
                          dns_failure(DnsQueryStatus::Error, "UDP error")});
    tcp.script("b.test", {dns_success(30.0), dns_success(50.0)});

    DnsBenchmarkPlan plan = plan_for({target("a.test"), target("b.test")});
    plan.dns_queries_per_server = 2;
    plan.udp_enabled = true;
    plan.tcp_enabled = true;
    DnsBenchmarkRunner runner(udp, nullptr, &clock, &tcp);
    const DnsBenchmarkSnapshot result = runner.run(plan);

    check(result.status == DnsBenchmarkStatus::Completed &&
              result.plan.udp_enabled && result.plan.tcp_enabled &&
              udp.calls == 4 && tcp.calls == 4 &&
              udp.requests.size() == 4 && tcp.requests.size() == 4 &&
              result.expected_requests == 8 && result.attempted_requests == 8 &&
              result.completed_requests == 8,
          "both enabled transports must make independent deterministic query rounds");
    for (std::size_t index = 0; index < udp.requests.size(); ++index) {
        check(udp.requests[index].target.server_address ==
                  tcp.requests[index].target.server_address &&
                  udp.requests[index].query_name == "example.com" &&
                  tcp.requests[index].query_name == "example.com" &&
                  udp.requests[index].timeout == plan.query_timeout &&
                  tcp.requests[index].timeout == plan.query_timeout,
              "UDP and TCP requests must keep target/name and the per-request timeout");
    }

    const DnsBenchmarkTargetMetrics& a = result.targets[0];
    check(a.completed && a.dns.successful_queries == 2 && a.dns.failed_queries == 0 &&
              a.dns.timeouts == 0 && a.dns.errors == 0 && a.dns.failure_percent == 0.0 &&
              a.dns.average_response_ms && *a.dns.average_response_ms == 15.0 &&
              a.dns.min_response_ms && *a.dns.min_response_ms == 10.0 &&
              a.dns.max_response_ms && *a.dns.max_response_ms == 20.0 &&
              a.dns.jitter_ms && *a.dns.jitter_ms == 10.0 && a.dns.last_error.empty(),
          "UDP metrics for target A must contain only its UDP samples");
    check(a.tcp.successful_queries == 1 && a.tcp.failed_queries == 1 &&
              a.tcp.timeouts == 1 && a.tcp.errors == 0 && a.tcp.failure_percent == 50.0 &&
              a.tcp.average_response_ms && *a.tcp.average_response_ms == 100.0 &&
              a.tcp.min_response_ms && *a.tcp.min_response_ms == 100.0 &&
              a.tcp.max_response_ms && *a.tcp.max_response_ms == 100.0 &&
              !a.tcp.jitter_ms && a.tcp.last_error == "TCP connect timed out",
          "TCP timeout metrics for target A must stay separate from UDP success");

    const DnsBenchmarkTargetMetrics& b = result.targets[1];
    check(b.completed && b.dns.successful_queries == 0 && b.dns.failed_queries == 2 &&
              b.dns.timeouts == 1 && b.dns.errors == 1 && b.dns.failure_percent == 100.0 &&
              !b.dns.average_response_ms && !b.dns.min_response_ms &&
              !b.dns.max_response_ms && !b.dns.jitter_ms &&
              b.dns.last_error == "UDP error",
          "failed UDP queries must never inherit TCP success or fake latency");
    check(b.tcp.successful_queries == 2 && b.tcp.failed_queries == 0 &&
              b.tcp.timeouts == 0 && b.tcp.errors == 0 && b.tcp.failure_percent == 0.0 &&
              b.tcp.average_response_ms && *b.tcp.average_response_ms == 40.0 &&
              b.tcp.min_response_ms && *b.tcp.min_response_ms == 30.0 &&
              b.tcp.max_response_ms && *b.tcp.max_response_ms == 50.0 &&
              b.tcp.jitter_ms && *b.tcp.jitter_ms == 20.0 && b.tcp.last_error.empty(),
          "TCP metrics for target B must contain only its TCP samples");
}

void test_tcp_count_based_scheduling_and_cancellation() {
    {
        ManualClock clock;
        ScriptedDnsClient udp(&clock);
        ScriptedDnsClient tcp(&clock);
        tcp.advance_each = 1000ms;
        tcp.default_response = dns_success(40.0);
        DnsBenchmarkPlan plan = plan_for({target("t1"), target("t2"), target("t3")});
        plan.dns_queries_per_server = 2;
        plan.udp_enabled = false;
        plan.tcp_enabled = true;
        plan.query_timeout = 1500ms;
        DnsBenchmarkRunner runner(udp, nullptr, &clock, &tcp);
        const DnsBenchmarkSnapshot result = runner.run(plan);

        check(result.status == DnsBenchmarkStatus::Completed && udp.calls == 0 &&
                  tcp.calls == 6 && tcp.requests.size() == 6 &&
                  result.expected_requests == 6 && result.attempted_requests == 6 &&
                  result.completed_requests == 6 && result.elapsed == 6000ms,
              "a slow TCP-only run must still issue both planned queries per target");
        for (const DnsBenchmarkTargetMetrics& metrics : result.targets) {
            check(metrics.completed && !metrics.cancelled &&
                      metrics.tcp.successful_queries == 2 &&
                      metrics.tcp.failed_queries == 0 &&
                      metrics.expected_requests == 2 && metrics.attempted_requests == 2 &&
                      metrics.completed_requests == 2,
                  "every TCP target must receive exactly two queries regardless of elapsed time");
        }
        for (const DnsQueryRequest& request : tcp.requests) {
            check(request.timeout == plan.query_timeout,
                  "every TCP query must keep the full per-request timeout");
        }
    }
    {
        auto udp = std::make_shared<ScriptedDnsClient>();
        auto tcp = std::make_shared<BlockingDnsClient>();
        const std::shared_ptr<BlockingState> tcp_state = tcp->state;
        auto clock = std::make_shared<ManualClock>();
        std::atomic<int> notifications{0};
        auto session = std::make_unique<DnsBenchmarkSession>(
            udp, std::shared_ptr<IcmpEchoClient>{},
            [&notifications] { ++notifications; }, clock, tcp);
        DnsBenchmarkPlan plan = plan_for({target("blocking-tcp")});
        plan.query_timeout = 5000ms;
        plan.udp_enabled = false;
        plan.tcp_enabled = true;
        std::string error;
        check(session->start(plan, &error) && error.empty(),
              "blocking TCP-only benchmark must start");
        check(tcp->wait_until_entered(), "blocking TCP query must enter the injected client");
        check(session->snapshot().status == DnsBenchmarkStatus::Running && session->running(),
              "session must expose Running while a TCP query is pending");

        const auto start = std::chrono::steady_clock::now();
        session->cancel();
        check(std::chrono::steady_clock::now() - start < 500ms,
              "cancel must promptly unblock an injected TCP client");
        check(session->wait_for(1000ms), "cancelled TCP session must finish promptly");
        const DnsBenchmarkSnapshot result = session->snapshot();
        check(result.status == DnsBenchmarkStatus::Cancelled && result.cancelled &&
                  result.targets[0].cancelled && !result.targets[0].completed &&
                  result.targets[0].expected_requests == 4 &&
                  result.targets[0].attempted_requests == 1 &&
                  result.targets[0].completed_requests == 0 &&
                  result.expected_requests == 4 && result.attempted_requests == 1 &&
                  result.completed_requests == 0,
              "stopped TCP run must retain a Cancelled snapshot with partial request accounting");
        check(result.targets[0].tcp.cancelled_queries == 1 &&
                  result.targets[0].tcp.successful_queries == 0 &&
                  result.targets[0].tcp.failed_queries == 0 &&
                  result.targets[0].tcp.timeouts == 0 &&
                  result.targets[0].tcp.errors == 0 &&
                  result.targets[0].dns.cancelled_queries == 0 &&
                  result.targets[0].dns.failed_queries == 0 && udp->calls == 0,
              "cancelled TCP must not become a TCP failure or touch disabled UDP");
        check(tcp_state->active == 0 && tcp_state->cancel_calls >= 1 && notifications > 0,
              "cancel_pending must release the pending TCP call and notify the UI");
        session.reset();
        udp.reset();
        tcp.reset();
        clock.reset();
        check(tcp_state->destroyed && tcp_state->active == 0,
              "session destruction must join TCP workers and release the client");
    }
}

void test_tcp_concurrent_multi_server_separation() {
    ManualClock clock;
    ScriptedDnsClient udp(&clock);
    ConcurrencyDnsClient tcp(clock, 3);
    DnsBenchmarkPlan plan = plan_for({target("tcp-a"), target("tcp-b"), target("tcp-c")});
    plan.dns_queries_per_server = 1;
    plan.concurrency = 3;
    plan.udp_enabled = true;
    plan.tcp_enabled = true;
    DnsBenchmarkRunner runner(udp, nullptr, &clock, &tcp);
    const DnsBenchmarkSnapshot result = runner.run(plan);

    check(result.status == DnsBenchmarkStatus::Completed && udp.calls == 3 &&
              tcp.calls == 3 && tcp.maximum == 3 && tcp.active == 0 &&
              result.expected_requests == 6 && result.attempted_requests == 6 &&
              result.completed_requests == 6,
          "three concurrent TCP queries must reach all three servers for each enabled transport");
    for (const DnsBenchmarkTargetMetrics& metrics : result.targets) {
        check(metrics.completed && metrics.dns.successful_queries == 1 &&
                  metrics.dns.failed_queries == 0 && metrics.dns.average_response_ms &&
                  *metrics.dns.average_response_ms == 1.0 &&
                  metrics.tcp.successful_queries == 1 && metrics.tcp.failed_queries == 0 &&
                  metrics.tcp.average_response_ms &&
                  *metrics.tcp.average_response_ms == 1.0 && metrics.tcp.last_error.empty(),
              "concurrent TCP and UDP samples must remain on their own target and transport");
    }
}

void test_icmp_transmission_classification_and_loss() {
    ManualClock clock;
    ScriptedDnsClient dns(&clock);
    dns.default_response = dns_success(1.0);
    ScriptedIcmpClient icmp(&clock);
    icmp.script("classify.test",
                {icmp_success(10.0),
                 icmp_failure(IcmpEchoStatus::Timeout, "timeout after send"),
                 icmp_not_transmitted(IcmpEchoStatus::Timeout, "not sent timeout"),
                 icmp_failure(IcmpEchoStatus::NetworkUnreachable, "network unreachable"),
                 icmp_not_transmitted(IcmpEchoStatus::NetworkUnreachable, "not sent unreachable"),
                 icmp_not_transmitted(IcmpEchoStatus::AccessDenied, "access denied"),
                 icmp_not_transmitted(IcmpEchoStatus::NotSent, "not sent"),
                 icmp_not_transmitted(IcmpEchoStatus::Unsupported, "unsupported"),
                 icmp_failure(IcmpEchoStatus::Error, "echo error after send"),
                 icmp_not_transmitted(IcmpEchoStatus::Error, "echo error before send")});
    DnsBenchmarkPlan plan = plan_for({target("classify.test")});
    plan.dns_queries_per_server = 1;
    plan.icmp_probes_per_server = 10;
    plan.icmp_enabled = true;
    DnsBenchmarkRunner runner(dns, &icmp, &clock);
    const DnsBenchmarkSnapshot result = runner.run(plan);
    const DnsBenchmarkTargetMetrics& classified = result.targets[0];
    const DnsBenchmarkIcmpMetrics& metrics = classified.icmp;
    check(result.status == DnsBenchmarkStatus::Completed && classified.completed &&
              classified.expected_requests == 11 && classified.attempted_requests == 11 &&
              classified.completed_requests == 11 && classified.dns.successful_queries == 1 &&
              icmp.calls == 10,
          "all ten ICMP outcomes and the DNS query must finish as a completed target");
    check(metrics.sent == 4 && metrics.received == 1 && metrics.lost == 3 &&
              metrics.timeouts == 1 && metrics.network_unreachable == 1 &&
              metrics.errors == 1 && metrics.access_denied == 1 &&
              metrics.not_sent == 4 && metrics.unsupported == 1 && metrics.cancelled == 0,
          "only transmitted probes may count as sent/lost; pre-send outcomes are excluded");
    check_close(metrics.loss_percent, 75.0, "ICMP loss must use transmitted probes only");
    check(metrics.sent == metrics.received + metrics.lost,
          "sent must equal received plus lost");
    check(metrics.min_rtt_ms && *metrics.min_rtt_ms == 10.0 &&
              metrics.average_rtt_ms && *metrics.average_rtt_ms == 10.0 &&
              metrics.max_rtt_ms && *metrics.max_rtt_ms == 10.0 && !metrics.jitter_ms &&
              metrics.latest_rtt_ms && *metrics.latest_rtt_ms == 10.0,
          "only the successful transmitted probe may contribute RTT samples");
    {
        ManualClock blocked_clock;
        ScriptedDnsClient blocked_dns(&blocked_clock);
        blocked_dns.default_response = dns_success(2.0);
        ScriptedIcmpClient blocked_icmp(&blocked_clock);
        blocked_icmp.default_response =
            icmp_not_transmitted(IcmpEchoStatus::AccessDenied, "policy blocked");
        DnsBenchmarkPlan blocked_plan = plan_for({target("blocked.test")});
        blocked_plan.dns_queries_per_server = 1;
        blocked_plan.icmp_probes_per_server = 3;
        blocked_plan.icmp_enabled = true;
        DnsBenchmarkRunner blocked_runner(blocked_dns, &blocked_icmp, &blocked_clock);
        const DnsBenchmarkSnapshot blocked_result = blocked_runner.run(blocked_plan);
        const DnsBenchmarkTargetMetrics& blocked = blocked_result.targets[0];
        check(blocked.completed && blocked.icmp.sent == 0 && blocked.icmp.lost == 0 &&
                  blocked.icmp.timeouts == 0 && blocked.icmp.network_unreachable == 0 &&
                  blocked.icmp.errors == 0 && blocked.icmp.access_denied == 3 &&
                  blocked.icmp.loss_percent == 0.0 && !blocked.icmp.min_rtt_ms &&
                  blocked.dns.successful_queries == 1,
              "policy-blocked ICMP must not be counted as packet loss or DNS failure");
    }
}

void test_per_server_counts_and_round_order() {
    ManualClock clock;
    std::vector<std::string> order;
    ScriptedDnsClient udp(&clock);
    ScriptedDnsClient tcp(&clock);
    ScriptedIcmpClient icmp(&clock);
    udp.default_response = dns_success(4.0);
    tcp.default_response = dns_success(8.0);
    icmp.default_response = icmp_success(12.0);
    udp.tag = "UDP";
    tcp.tag = "TCP";
    icmp.tag = "ICMP";
    udp.order = tcp.order = icmp.order = &order;
    DnsBenchmarkPlan plan = plan_for({target("counts.test")});
    plan.dns_queries_per_server = 3;
    plan.icmp_probes_per_server = 5;
    plan.udp_enabled = true;
    plan.tcp_enabled = true;
    plan.icmp_enabled = true;
    plan.query_timeout = 750ms;
    DnsBenchmarkRunner runner(udp, &icmp, &clock, &tcp);
    const DnsBenchmarkSnapshot result = runner.run(plan);
    const std::vector<std::string> expected_order{"UDP", "TCP", "ICMP", "UDP", "TCP", "ICMP",
                                                  "UDP", "TCP", "ICMP", "ICMP", "ICMP"};
    check(order == expected_order,
          "rounds must issue UDP, TCP and ICMP together until the DNS count is exhausted");
    const DnsBenchmarkTargetMetrics& metrics = result.targets[0];
    check(result.status == DnsBenchmarkStatus::Completed && metrics.completed &&
              metrics.expected_requests == 11 && metrics.attempted_requests == 11 &&
              metrics.completed_requests == 11 && result.expected_requests == 11 &&
              result.attempted_requests == 11 && result.completed_requests == 11 &&
              result.progress == 1.0 &&
              metrics.dns.successful_queries == 3 && metrics.tcp.successful_queries == 3 &&
              metrics.icmp.sent == 5 && metrics.icmp.received == 5 &&
              metrics.dns.average_response_ms && *metrics.dns.average_response_ms == 4.0 &&
              metrics.tcp.average_response_ms && *metrics.tcp.average_response_ms == 8.0 &&
              metrics.icmp.average_rtt_ms && *metrics.icmp.average_rtt_ms == 12.0,
          "each enabled transport must receive exactly its configured per-target count");
    for (const DnsQueryRequest& request : udp.requests) {
        check(request.timeout == 750ms, "every UDP query must use the per-request timeout");
    }
    for (const DnsQueryRequest& request : tcp.requests) {
        check(request.timeout == 750ms, "every TCP query must use the per-request timeout");
    }
    for (const IcmpEchoRequest& request : icmp.requests) {
        check(request.timeout == 750ms, "every ICMP probe must use the per-request timeout");
    }
    {
        // Reverse count combination: DNS continues after ICMP probes end.
        ManualClock reverse_clock;
        std::vector<std::string> reverse_order;
        ScriptedDnsClient reverse_udp(&reverse_clock);
        ScriptedDnsClient reverse_tcp(&reverse_clock);
        ScriptedIcmpClient reverse_icmp(&reverse_clock);
        reverse_udp.default_response = dns_success(1.0);
        reverse_tcp.default_response = dns_success(2.0);
        reverse_udp.tag = "UDP";
        reverse_tcp.tag = "TCP";
        reverse_icmp.tag = "ICMP";
        reverse_udp.order = reverse_tcp.order = reverse_icmp.order = &reverse_order;
        DnsBenchmarkPlan reverse_plan = plan_for({target("reverse.test")});
        reverse_plan.dns_queries_per_server = 5;
        reverse_plan.icmp_probes_per_server = 2;
        reverse_plan.udp_enabled = true;
        reverse_plan.tcp_enabled = true;
        reverse_plan.icmp_enabled = true;
        DnsBenchmarkRunner reverse_runner(reverse_udp, &reverse_icmp, &reverse_clock,
                                          &reverse_tcp);
        const DnsBenchmarkSnapshot reverse_result = reverse_runner.run(reverse_plan);
        const std::vector<std::string> expected_reverse{
            "UDP", "TCP", "ICMP", "UDP", "TCP", "ICMP", "UDP", "TCP", "UDP", "TCP", "UDP", "TCP"};
        check(reverse_order == expected_reverse,
              "ICMP must stop at its own count while UDP and TCP finish theirs");
        check(reverse_result.status == DnsBenchmarkStatus::Completed &&
                  reverse_result.expected_requests == 12 &&
                  reverse_result.attempted_requests == 12 &&
                  reverse_result.completed_requests == 12 &&
                  reverse_udp.calls == 5 && reverse_tcp.calls == 5 &&
                  reverse_icmp.calls == 2 &&
                  reverse_result.targets[0].completed_requests == 12,
              "different per-transport counts must be accounted exactly");
    }
}

void test_mixed_target_results_and_request_accounting() {
    ManualClock clock;
    ScriptedDnsClient udp(&clock);
    ScriptedDnsClient tcp(&clock);
    ScriptedIcmpClient icmp(&clock);
    udp.default_response = dns_success(5.0);
    udp.set_default("fail.test", dns_failure(DnsQueryStatus::Timeout, "UDP timeout"));
    tcp.default_response = dns_success(9.0);
    tcp.set_default("fail.test", dns_failure(DnsQueryStatus::Timeout, "TCP timeout"));
    icmp.default_response = icmp_success(3.0);
    icmp.set_default("fail.test", icmp_failure(IcmpEchoStatus::Timeout, "ICMP timeout"));
    icmp.set_default("mixed.test",
                     icmp_not_transmitted(IcmpEchoStatus::Unsupported, "ICMP unsupported"));

    class ThrowingTcpClient final : public DnsQueryClient {
    public:
        explicit ThrowingTcpClient(DnsQueryClient& inner) : inner_(inner) {}
        DnsQueryResult query(const DnsQueryRequest& request, std::stop_token stop) override {
            if (request.target.server_address == "mixed.test") {
                throw std::runtime_error("injected TCP failure");
            }
            return inner_.query(request, stop);
        }
        void cancel_pending() noexcept override { inner_.cancel_pending(); }

    private:
        DnsQueryClient& inner_;
    } throwing_tcp(tcp);

    DnsBenchmarkPlan plan =
        plan_for({target("ok.test"), target("fail.test"), target("mixed.test")});
    plan.dns_queries_per_server = 2;
    plan.icmp_probes_per_server = 2;
    plan.udp_enabled = true;
    plan.tcp_enabled = true;
    plan.icmp_enabled = true;
    std::vector<DnsBenchmarkSnapshot> progress;
    DnsBenchmarkRunner runner(udp, &icmp, &clock, &throwing_tcp);
    const DnsBenchmarkSnapshot result =
        runner.run(plan, {}, [&progress](const DnsBenchmarkSnapshot& snapshot) {
            progress.push_back(snapshot);
        });
    check(result.status == DnsBenchmarkStatus::Completed && result.targets.size() == 3 &&
              result.expected_requests == 18 && result.attempted_requests == 18 &&
              result.completed_requests == 18 && result.progress == 1.0 &&
              udp.calls == 6 && tcp.calls == 4 && icmp.calls == 6,
          "mixed per-target results must still complete every planned request");
    for (const DnsBenchmarkTargetMetrics& metrics : result.targets) {
        check(metrics.completed && !metrics.cancelled && metrics.expected_requests == 6 &&
                  metrics.attempted_requests == 6 && metrics.completed_requests == 6,
              "each mixed target must account for all six of its requests");
    }
    const DnsBenchmarkTargetMetrics& ok = result.targets[0];
    check(ok.dns.successful_queries == 2 && ok.tcp.successful_queries == 2 &&
              ok.icmp.sent == 2 && ok.icmp.received == 2 && ok.icmp.loss_percent == 0.0 &&
              ok.dns.average_response_ms && *ok.dns.average_response_ms == 5.0 &&
              ok.tcp.average_response_ms && *ok.tcp.average_response_ms == 9.0 &&
              ok.icmp.average_rtt_ms && *ok.icmp.average_rtt_ms == 3.0,
          "the all-success target must keep its own UDP, TCP and ICMP metrics");
    const DnsBenchmarkTargetMetrics& fail = result.targets[1];
    check(fail.dns.successful_queries == 0 && fail.dns.failed_queries == 2 &&
              fail.dns.timeouts == 2 && fail.dns.failure_percent == 100.0 &&
              fail.tcp.successful_queries == 0 && fail.tcp.failed_queries == 2 &&
              fail.tcp.timeouts == 2 && fail.tcp.last_error == "TCP timeout" &&
              fail.icmp.sent == 2 && fail.icmp.lost == 2 && fail.icmp.timeouts == 2 &&
              fail.icmp.loss_percent == 100.0 && !fail.dns.average_response_ms &&
              !fail.tcp.average_response_ms && !fail.icmp.average_rtt_ms,
          "the timeout target must report total DNS/TCP/ICMP loss without fake latency");
    const DnsBenchmarkTargetMetrics& mixed = result.targets[2];
    check(mixed.dns.successful_queries == 2 && mixed.dns.failed_queries == 0 &&
              mixed.tcp.successful_queries == 0 && mixed.tcp.failed_queries == 2 &&
              mixed.tcp.timeouts == 0 && mixed.tcp.errors == 2 &&
              mixed.tcp.last_error.find("injected TCP failure") != std::string::npos &&
              mixed.icmp.sent == 0 && mixed.icmp.lost == 0 && mixed.icmp.unsupported == 2 &&
              mixed.icmp.loss_percent == 0.0 &&
              mixed.dns.successful_queries + mixed.tcp.successful_queries +
                      mixed.tcp.failed_queries + mixed.icmp.unsupported ==
                  6,
          "the mixed target must keep UDP success separate from TCP errors and ICMP unsupported");
    check(!progress.empty() && progress.back().status == DnsBenchmarkStatus::Completed &&
              progress.back().completed_requests == 18 &&
              progress.back().revision == result.revision,
          "the final progress snapshot must match the returned completed snapshot");
}

void test_bounded_worker_pool() {
    ManualClock clock;
    ConcurrencyDnsClient dns(clock, 8);
    std::vector<DnsBenchmarkTarget> targets;
    for (int index = 0; index < 8; ++index) {
        targets.push_back(target("dns-" + std::to_string(index)));
    }
    DnsBenchmarkPlan plan = plan_for(std::move(targets));
    plan.dns_queries_per_server = 1;
    plan.concurrency = 99;
    DnsBenchmarkRunner runner(dns, nullptr, &clock);
    const DnsBenchmarkSnapshot result = runner.run(plan);
    check(result.plan.concurrency == 8 && result.status == DnsBenchmarkStatus::Completed &&
              result.expected_requests == 8 && result.completed_requests == 8,
          "concurrency must be clamped to eight and the run must complete");
    check(dns.maximum == 8 && dns.maximum <= 8 && dns.active == 0,
          "the bounded pool must reach eight but never exceed eight active queries");
    check(dns.calls == 8, "the deterministic full-pool gate must release exactly one call per worker");
    for (const DnsBenchmarkTargetMetrics& metrics : result.targets) {
        check(metrics.dns.successful_queries == 1 && metrics.dns.failed_queries == 0,
              "every target must retain separate successful metrics in the bounded run");
    }

    ManualClock sequential_clock;
    ScriptedDnsClient sequential_dns(&sequential_clock);
    sequential_dns.advance_each = 700ms;
    DnsBenchmarkPlan sequential_plan =
        plan_for({target("a"), target("b"), target("c")});
    sequential_plan.dns_queries_per_server = 1;
    sequential_plan.concurrency = 0;
    DnsBenchmarkRunner sequential_runner(sequential_dns, nullptr, &sequential_clock);
    const DnsBenchmarkSnapshot sequential_result = sequential_runner.run(sequential_plan);
    check(sequential_result.plan.concurrency == 1 &&
              sequential_dns.maximum_in_flight == 1 && sequential_dns.calls == 3,
          "zero concurrency must clamp to one and serialize target queries");
}

void test_dns_stop_unblocks_and_balances_lifecycle() {
    auto dns = std::make_shared<BlockingDnsClient>();
    const std::shared_ptr<BlockingState> dns_state = dns->state;
    auto icmp = std::make_shared<ScriptedIcmpClient>();
    auto clock = std::make_shared<ManualClock>();
    std::atomic<int> notifications{0};
    auto session = std::make_unique<DnsBenchmarkSession>(
        dns, icmp, [&notifications] { ++notifications; }, clock);
    DnsBenchmarkPlan plan = plan_for({target("blocking-dns")});
    plan.query_timeout = 5000ms;
    plan.icmp_enabled = true;
    std::string error;
    check(session->start(plan, &error) && error.empty(), "blocking DNS benchmark must start");
    check(dns->wait_until_entered(), "blocking DNS query must enter the injected client");
    check(session->snapshot().status == DnsBenchmarkStatus::Running && session->running() &&
              session->snapshot().attempted_requests == 1 &&
              session->snapshot().completed_requests == 0 &&
              session->snapshot().expected_requests == 8,
          "session must expose a Running snapshot with one in-flight request");

    const auto start = std::chrono::steady_clock::now();
    session->cancel();
    const auto cancel_elapsed = std::chrono::steady_clock::now() - start;
    check(cancel_elapsed < 500ms, "cancel must promptly unblock an injected DNS client");
    check(session->wait_for(1000ms), "cancelled DNS session must finish promptly");
    const DnsBenchmarkSnapshot result = session->snapshot();
    check(result.status == DnsBenchmarkStatus::Cancelled && result.cancelled &&
              result.targets[0].cancelled && !result.targets[0].completed &&
              result.targets[0].expected_requests == 8 &&
              result.targets[0].attempted_requests == 1 &&
              result.targets[0].completed_requests == 0,
          "stopped DNS run must retain a Cancelled snapshot with partial request accounting");
    check(result.targets[0].dns.cancelled_queries == 1 &&
              result.targets[0].dns.successful_queries == 0 &&
              result.targets[0].dns.failed_queries == 0 &&
              result.targets[0].icmp.sent == 0 && icmp->calls == 0,
          "cancelled DNS must not create DNS failure or ICMP loss");
    check(dns_state->active == 0 && dns_state->cancel_calls >= 1,
          "cancel_pending must release every pending DNS call");
    check(notifications > 0, "progress and cancellation must notify the owning UI");

    session.reset();
    dns.reset();
    icmp.reset();
    clock.reset();
    check(dns_state->destroyed && dns_state->active == 0,
          "session destruction must join workers and release injected clients");
}

void test_icmp_stop_unblocks_without_dns_failure() {
    auto dns = std::make_shared<ScriptedDnsClient>();
    dns->default_response = dns_success(3.0);
    auto icmp = std::make_shared<BlockingIcmpClient>();
    const std::shared_ptr<BlockingState> icmp_state = icmp->state;
    auto clock = std::make_shared<ManualClock>();
    auto session =
        std::make_unique<DnsBenchmarkSession>(dns, icmp, std::function<void()>{}, clock);
    DnsBenchmarkPlan plan = plan_for({target("blocking-icmp")});
    plan.icmp_enabled = true;
    check(session->start(plan), "blocking ICMP benchmark must start");
    check(icmp->wait_until_entered(), "ICMP query must enter the blocking fake");
    const DnsBenchmarkSnapshot partial = session->snapshot();
    check(partial.status == DnsBenchmarkStatus::Running &&
              partial.targets[0].dns.successful_queries == 1 &&
              partial.targets[0].dns.failed_queries == 0 &&
              partial.targets[0].expected_requests == 8 &&
              partial.targets[0].attempted_requests == 2 &&
              partial.targets[0].completed_requests == 1,
          "DNS success must be visible while the second request (ICMP) is in flight");

    const auto start = std::chrono::steady_clock::now();
    session->cancel();
    check(std::chrono::steady_clock::now() - start < 500ms,
          "cancel must promptly unblock an injected ICMP client");
    check(session->wait_for(1000ms), "cancelled ICMP session must finish promptly");
    const DnsBenchmarkSnapshot result = session->snapshot();
    check(result.status == DnsBenchmarkStatus::Cancelled &&
              result.targets[0].dns.successful_queries == 1 &&
              result.targets[0].dns.failed_queries == 0 &&
              result.targets[0].icmp.cancelled == 1 &&
              result.targets[0].icmp.sent == 0 && result.targets[0].icmp.lost == 0 &&
              result.targets[0].cancelled && !result.targets[0].completed &&
              result.targets[0].attempted_requests == 2 &&
              result.targets[0].completed_requests == 1,
          "cancelled ICMP must retain DNS success and never create DNS failure");
    check(icmp_state->active == 0 && icmp_state->cancel_calls >= 1,
          "cancel_pending must release every pending ICMP call");
    session.reset();
    dns.reset();
    icmp.reset();
    clock.reset();
    check(icmp_state->destroyed && icmp_state->active == 0,
          "ICMP client and its worker lifetime must end cleanly");
}

void test_progress_snapshots_and_session_reuse() {
    {
        auto clock = std::make_shared<ManualClock>();
        auto dns = std::make_shared<GatedProgressDnsClient>(*clock);
        std::atomic<int> notifications{0};
        auto session = std::make_unique<DnsBenchmarkSession>(
            dns, std::shared_ptr<IcmpEchoClient>{}, [&notifications] { ++notifications; }, clock);
        DnsBenchmarkPlan plan = plan_for({target("primary", DnsProtocol::Ipv4, "Primary")});
        check(session->start(plan), "progress benchmark must start");
        check(dns->wait_for_second_query(), "progress gate must reach the second query");
        DnsBenchmarkSnapshot partial = session->snapshot();
        check(partial.status == DnsBenchmarkStatus::Running && !partial.cancelled &&
                  partial.revision > 1 && partial.targets.size() == 1,
              "Running snapshot must be published during execution");
        check(partial.targets[0].dns.successful_queries == 1 &&
                  partial.targets[0].dns.failed_queries == 0 &&
                  partial.targets[0].dns.latest_response_ms &&
                  *partial.targets[0].dns.latest_response_ms == 7.0,
              "progress snapshot must contain the first completed DNS sample");
        check(partial.elapsed == 250ms && partial.expected_requests == 4 &&
                  partial.attempted_requests == 2 && partial.completed_requests == 1 &&
                  std::abs(partial.progress - 0.25) < 0.000001 &&
                  partial.targets[0].expected_requests == 4 &&
                  partial.targets[0].attempted_requests == 2 &&
                  partial.targets[0].completed_requests == 1 &&
                  !partial.targets[0].completed,
              "progress snapshot must contain elapsed time and request-based fractional progress");
        const std::string original_label = partial.targets[0].target.label;
        partial.targets[0].target.label = "mutated copy";
        partial.targets[0].dns.successful_queries = 999;
        const DnsBenchmarkSnapshot unchanged = session->snapshot();
        check(unchanged.targets[0].target.label == original_label &&
                  unchanged.targets[0].dns.successful_queries == 1,
              "snapshots must be independent value copies");
        check(notifications > 1, "initial and metric progress must notify the UI");
        session->cancel();
        check(session->wait_for(1000ms), "gated progress run must cancel promptly");
        const DnsBenchmarkSnapshot cancelled = session->snapshot();
        check(cancelled.status == DnsBenchmarkStatus::Cancelled && cancelled.cancelled &&
                  cancelled.targets[0].dns.successful_queries == 1 &&
                  cancelled.targets[0].dns.cancelled_queries == 1 &&
                  cancelled.elapsed == 250ms && cancelled.expected_requests == 4 &&
                  cancelled.attempted_requests == 2 && cancelled.completed_requests == 1 &&
                  std::abs(cancelled.progress - 0.25) < 0.000001 &&
                  cancelled.targets[0].cancelled && !cancelled.targets[0].completed,
              "cancelled snapshot must retain partial metrics and request progress");
        check(dns->active == 0 && dns->calls == 2, "progress client calls must be balanced");
    }
    {
        auto clock = std::make_shared<ManualClock>();
        auto dns = std::make_shared<ScriptedDnsClient>(clock.get());
        dns->advance_each = 2000ms;
        DnsBenchmarkSession session(dns, std::shared_ptr<IcmpEchoClient>{}, {}, clock);
        const DnsBenchmarkPlan plan = plan_for({target("reuse.test")});
        check(session.start(plan) && session.wait_for(1000ms), "first reusable run must complete");
        check(session.snapshot().targets[0].dns.successful_queries == 4,
              "first run must contain the configured four samples");
        check(session.start(plan) && session.wait_for(1000ms), "completed session must restart");
        const DnsBenchmarkSnapshot second = session.snapshot();
        check(second.status == DnsBenchmarkStatus::Completed &&
                  second.targets[0].dns.successful_queries == 4 &&
                  second.targets[0].dns.failed_queries == 0,
              "restarted session must not accumulate stale metrics");
        session.cancel();
        session.cancel();
        session.wait();
        check(session.snapshot().status == DnsBenchmarkStatus::Completed,
              "cancel and wait on an already completed session must be harmless");
    }
    {
        auto clock = std::make_shared<ManualClock>();
        auto dns = std::make_shared<ScriptedDnsClient>(clock.get());
        dns->advance_each = 2000ms;
        std::unique_ptr<DnsBenchmarkSession> session;
        bool cancel_sent = false;
        auto notify = [&] {
            if (!session || cancel_sent) return;
            const DnsBenchmarkSnapshot current = session->snapshot();
            if (current.status == DnsBenchmarkStatus::Completed && session->running()) {
                cancel_sent = true;
                session->cancel();
            }
        };
        session = std::make_unique<DnsBenchmarkSession>(
            dns, std::shared_ptr<IcmpEchoClient>{}, notify, clock);
        check(session->start(plan_for({target("completion-race")})),
              "completion-race benchmark must start");
        check(session->wait_for(1000ms), "completion-race cancellation must join promptly");
        const DnsBenchmarkSnapshot result = session->snapshot();
        check(cancel_sent && result.status == DnsBenchmarkStatus::Cancelled && result.cancelled &&
                  result.targets[0].completed && !result.targets[0].cancelled &&
                  result.targets[0].dns.successful_queries == 4 &&
                  result.targets[0].attempted_requests == 4 &&
                  result.targets[0].completed_requests == 4,
              "cancellation racing the final notification must keep the finished target complete");
    }
}

DnsQueryResult dns_classified_failure(DnsResponseClass response_class, DnsQueryStatus status,
                                      std::optional<std::uint8_t> rcode = std::nullopt,
                                      std::string error = {}) {
    DnsQueryResult result = dns_failure(status, std::move(error));
    result.response_class = response_class;
    result.rcode = rcode;
    return result;
}

void test_first_success_and_subsequent_sample_aggregation() {
    ManualClock clock;
    ScriptedDnsClient dns(&clock);
    dns.script("first.test", {dns_success(10.0), dns_success(20.0), dns_success(50.0),
                              dns_success(30.0)});
    dns.script("late.test", {dns_failure(DnsQueryStatus::Timeout, "cold timeout"),
                             dns_success(15.0), dns_success(25.0), dns_success(5.0)});
    DnsBenchmarkPlan plan = plan_for({target("first.test"), target("late.test")});
    plan.dns_queries_per_server = 4;
    const std::string custom_query = "Custom.EXAMPLE.net.";
    plan.query_name = custom_query;
    DnsBenchmarkRunner runner(dns, nullptr, &clock);
    const DnsBenchmarkSnapshot result = runner.run(plan);
    check(result.status == DnsBenchmarkStatus::Completed && result.targets.size() == 2 &&
              result.completed_requests == 8 && result.plan.query_name == custom_query,
          "configured query hostname must be preserved in the completed plan");
    for (const DnsQueryRequest& request : dns.requests) {
        check(request.query_name == custom_query,
              "every UDP/TCP query request must carry the configured hostname");
    }
    const DnsBenchmarkDnsMetrics& first = result.targets[0].dns;
    check(first.successful_queries == 4 && first.first_response_ms &&
              *first.first_response_ms == 10.0 && first.subsequent_successful_queries == 3 &&
              first.subsequent_average_response_ms &&
              std::abs(*first.subsequent_average_response_ms - 100.0 / 3.0) < 0.000001 &&
              first.subsequent_median_response_ms &&
              *first.subsequent_median_response_ms == 30.0 &&
              first.average_response_ms && *first.average_response_ms == 27.5,
          "first response must be recorded separately from mean/median of subsequent samples");
    const DnsBenchmarkDnsMetrics& late = result.targets[1].dns;
    check(late.timeouts == 1 && late.failed_queries == 1 && late.successful_queries == 3 &&
              late.first_response_ms && *late.first_response_ms == 15.0 &&
              late.subsequent_successful_queries == 2 &&
              late.subsequent_average_response_ms &&
              *late.subsequent_average_response_ms == 15.0 &&
              late.subsequent_median_response_ms && *late.subsequent_median_response_ms == 15.0,
          "the first successful sample excludes earlier failures; subsequent samples are 25 and 5");
}

void test_dns_response_classification_metrics_independent_transports() {
    ManualClock clock;
    ScriptedDnsClient udp(&clock);
    ScriptedDnsClient tcp(&clock);
    udp.script("classes.test",
               {dns_success(10.0),
                dns_classified_failure(DnsResponseClass::NoData, DnsQueryStatus::Error,
                                       std::uint8_t{0},
                                       "NOERROR without requested answer (NODATA)"),
                dns_classified_failure(DnsResponseClass::NxDomain, DnsQueryStatus::Error,
                                       std::uint8_t{3}, "NXDOMAIN"),
                dns_classified_failure(DnsResponseClass::ServFail, DnsQueryStatus::Error,
                                       std::uint8_t{2}, "SERVFAIL"),
                dns_classified_failure(DnsResponseClass::Refused, DnsQueryStatus::Error,
                                       std::uint8_t{5}, "REFUSED"),
                dns_classified_failure(DnsResponseClass::Truncated, DnsQueryStatus::Error,
                                       std::uint8_t{0}, "truncated UDP response"),
                dns_classified_failure(DnsResponseClass::Timeout, DnsQueryStatus::Timeout),
                dns_classified_failure(DnsResponseClass::TransportError, DnsQueryStatus::Error),
                dns_classified_failure(DnsResponseClass::MalformedOrMismatch,
                                       DnsQueryStatus::Error, std::uint8_t{0},
                                       "malformed answer"),
                dns_classified_failure(DnsResponseClass::OtherRcode, DnsQueryStatus::Error,
                                       std::uint8_t{4}, "NOTIMP")});
    tcp.script("classes.test",
               {dns_success(30.0),
                dns_classified_failure(DnsResponseClass::Refused, DnsQueryStatus::Error,
                                       std::uint8_t{5}, "TCP REFUSED"),
                dns_classified_failure(DnsResponseClass::Refused, DnsQueryStatus::Error,
                                       std::uint8_t{5}, "TCP REFUSED"),
                dns_classified_failure(DnsResponseClass::Refused, DnsQueryStatus::Error,
                                       std::uint8_t{5}, "TCP REFUSED"),
                dns_classified_failure(DnsResponseClass::Refused, DnsQueryStatus::Error,
                                       std::uint8_t{5}, "TCP REFUSED"),
                dns_classified_failure(DnsResponseClass::MalformedOrMismatch, DnsQueryStatus::Error,
                                       std::uint8_t{0}, "truncated TCP response is malformed"),
                dns_classified_failure(DnsResponseClass::Timeout, DnsQueryStatus::Timeout),
                dns_classified_failure(DnsResponseClass::TransportError, DnsQueryStatus::Error),
                dns_classified_failure(DnsResponseClass::MalformedOrMismatch,
                                       DnsQueryStatus::Error, std::uint8_t{0},
                                       "malformed TCP response"),
                dns_classified_failure(DnsResponseClass::ServFail, DnsQueryStatus::Error,
                                       std::uint8_t{2}, "TCP SERVFAIL")});
    DnsBenchmarkPlan plan = plan_for({target("classes.test")});
    plan.dns_queries_per_server = 10;
    plan.udp_enabled = true;
    plan.tcp_enabled = true;
    DnsBenchmarkRunner runner(udp, nullptr, &clock, &tcp);
    const DnsBenchmarkSnapshot result = runner.run(plan);
    check(result.status == DnsBenchmarkStatus::Completed && udp.calls == 10 && tcp.calls == 10,
          "classification benchmark must schedule every UDP and TCP request independently");
    const DnsBenchmarkTargetMetrics& metrics = result.targets[0];
    check(metrics.dns.successful_queries == 1 && metrics.dns.failed_queries == 9 &&
              metrics.dns.timeouts == 1 && metrics.dns.errors == 8 &&
              metrics.dns.nodata_responses == 1 && metrics.dns.nxdomain_responses == 1 &&
              metrics.dns.servfail_responses == 1 && metrics.dns.refused_responses == 1 &&
              metrics.dns.truncated_responses == 1 && metrics.dns.other_rcode_responses == 1 &&
              metrics.dns.malformed_responses == 1 && metrics.dns.transport_errors == 1 &&
              metrics.dns.last_rcode && *metrics.dns.last_rcode == 4 &&
              metrics.dns.failure_percent == 90.0 && metrics.dns.last_error == "NOTIMP",
          "UDP metrics must classify every non-answer response without folding it into one error");
    check(metrics.tcp.successful_queries == 1 && metrics.tcp.failed_queries == 9 &&
              metrics.tcp.timeouts == 1 && metrics.tcp.errors == 8 &&
              metrics.tcp.refused_responses == 4 && metrics.tcp.truncated_responses == 0 &&
              metrics.tcp.malformed_responses == 2 && metrics.tcp.transport_errors == 1 &&
              metrics.tcp.servfail_responses == 1 && metrics.tcp.nodata_responses == 0 &&
              metrics.tcp.nxdomain_responses == 0 && metrics.tcp.other_rcode_responses == 0 &&
              metrics.tcp.failure_percent == 90.0 &&
              metrics.tcp.first_response_ms && *metrics.tcp.first_response_ms == 30.0,
          "TCP classifications and failure counts must remain independent from UDP");
}

#ifdef _WIN32
class TestWinsock {
public:
    TestWinsock() {
        WSADATA data{};
        ok = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }
    ~TestWinsock() {
        if (ok) WSACleanup();
    }
    TestWinsock(const TestWinsock&) = delete;
    TestWinsock& operator=(const TestWinsock&) = delete;
    bool ok = false;
};

// Local-only TCP DNS server for deterministic transport tests. No external
// network traffic is generated; every connection uses 127.0.0.x loopback.
class LoopbackTcpServer {
public:
    using Handler = std::function<void(SOCKET, const std::vector<std::uint8_t>&)>;

    LoopbackTcpServer(const char* address, std::uint16_t requested_port, Handler handler)
        : handler_(std::move(handler)) {
        if (!winsock_.ok) fail("Winsock startup failed");
        listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener_ == INVALID_SOCKET) fail("socket creation failed");
        sockaddr_in endpoint{};
        endpoint.sin_family = AF_INET;
        endpoint.sin_port = htons(requested_port);
        if (InetPtonA(AF_INET, address, &endpoint.sin_addr) != 1) {
            fail("invalid loopback IPv4 address");
        }
        if (bind(listener_, reinterpret_cast<const sockaddr*>(&endpoint),
                 static_cast<int>(sizeof(endpoint))) == SOCKET_ERROR) {
            fail("bind failed");
        }
        sockaddr_in bound{};
        int bound_length = static_cast<int>(sizeof(bound));
        if (getsockname(listener_, reinterpret_cast<sockaddr*>(&bound), &bound_length) ==
            SOCKET_ERROR) {
            fail("getsockname failed");
        }
        port_ = ntohs(bound.sin_port);
        if (listen(listener_, SOMAXCONN) == SOCKET_ERROR) fail("listen failed");
        try {
            thread_ = std::thread([this] { run(); });
        } catch (const std::exception& error) {
            closesocket(listener_);
            listener_ = INVALID_SOCKET;
            throw std::runtime_error(std::string("test loopback server thread: ") + error.what());
        }
    }

    ~LoopbackTcpServer() {
        stop_.store(true);
        if (thread_.joinable()) thread_.join();
        if (listener_ != INVALID_SOCKET) {
            closesocket(listener_);
            listener_ = INVALID_SOCKET;
        }
    }

    LoopbackTcpServer(const LoopbackTcpServer&) = delete;
    LoopbackTcpServer& operator=(const LoopbackTcpServer&) = delete;

    std::uint16_t port() const noexcept { return port_; }

    static bool send_all(SOCKET socket_value, const void* data, std::size_t size) {
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        std::size_t sent_total = 0;
        while (sent_total < size) {
            const int chunk = static_cast<int>(std::min<std::size_t>(size - sent_total, 1u << 20));
            const int sent = send(socket_value,
                                  reinterpret_cast<const char*>(bytes + sent_total), chunk, 0);
            if (sent <= 0) return false;
            sent_total += static_cast<std::size_t>(sent);
        }
        return true;
    }

    static bool send_prefix(SOCKET socket_value, std::uint16_t value) {
        const std::uint8_t prefix[2] = {static_cast<std::uint8_t>(value >> 8),
                                        static_cast<std::uint8_t>(value & 0xffu)};
        return send_all(socket_value, prefix, sizeof(prefix));
    }

    static bool send_framed(SOCKET socket_value, const std::vector<std::uint8_t>& payload) {
        return send_prefix(socket_value, static_cast<std::uint16_t>(payload.size())) &&
               send_all(socket_value, payload.data(), payload.size());
    }

private:
    [[noreturn]] void fail(const char* message) {
        const int code = WSAGetLastError();
        if (listener_ != INVALID_SOCKET) {
            closesocket(listener_);
            listener_ = INVALID_SOCKET;
        }
        throw std::runtime_error(std::string("test loopback server: ") + message +
                                 " (Winsock " + std::to_string(code) + ")");
    }

    static bool receive_all(SOCKET socket_value, std::uint8_t* data, std::size_t size) {
        std::size_t received_total = 0;
        while (received_total < size) {
            const int chunk =
                static_cast<int>(std::min<std::size_t>(size - received_total, 1u << 20));
            const int received =
                recv(socket_value, reinterpret_cast<char*>(data + received_total), chunk, 0);
            if (received <= 0) return false;
            received_total += static_cast<std::size_t>(received);
        }
        return true;
    }

    void run() {
        while (!stop_.load()) {
            fd_set read_set;
            FD_ZERO(&read_set);
            FD_SET(listener_, &read_set);
            timeval wait{};
            wait.tv_usec = 20000;
            const int ready = select(0, &read_set, nullptr, nullptr, &wait);
            if (ready <= 0) continue;
            sockaddr_in peer{};
            int peer_length = static_cast<int>(sizeof(peer));
            const SOCKET client =
                accept(listener_, reinterpret_cast<sockaddr*>(&peer), &peer_length);
            if (client == INVALID_SOCKET) {
                if (stop_.load()) break;
                continue;
            }
            std::uint8_t prefix[2]{};
            if (receive_all(client, prefix, sizeof(prefix))) {
                const std::uint16_t length = static_cast<std::uint16_t>(
                    (static_cast<std::uint16_t>(prefix[0]) << 8) |
                    static_cast<std::uint16_t>(prefix[1]));
                std::vector<std::uint8_t> query(length);
                if (length > 0 && receive_all(client, query.data(), query.size())) {
                    try {
                        handler_(client, query);
                    } catch (...) {
                    }
                }
            }
            shutdown(client, SD_BOTH);
            closesocket(client);
        }
    }

    TestWinsock winsock_;
    SOCKET listener_ = INVALID_SOCKET;
    std::uint16_t port_ = 0;
    std::atomic<bool> stop_{false};
    Handler handler_;
    std::thread thread_;
};

std::uint16_t reserve_closed_loopback_port() {
    TestWinsock winsock;
    if (!winsock.ok) throw std::runtime_error("Winsock startup failed for test");
    const SOCKET probe = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (probe == INVALID_SOCKET) throw std::runtime_error("test probe socket failed");
    sockaddr_in endpoint{};
    endpoint.sin_family = AF_INET;
    endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    endpoint.sin_port = 0;
    if (bind(probe, reinterpret_cast<const sockaddr*>(&endpoint),
             static_cast<int>(sizeof(endpoint))) == SOCKET_ERROR) {
        closesocket(probe);
        throw std::runtime_error("test probe bind failed");
    }
    sockaddr_in bound{};
    int bound_length = static_cast<int>(sizeof(bound));
    if (getsockname(probe, reinterpret_cast<sockaddr*>(&bound), &bound_length) ==
        SOCKET_ERROR) {
        closesocket(probe);
        throw std::runtime_error("test probe getsockname failed");
    }
    const std::uint16_t port = ntohs(bound.sin_port);
    closesocket(probe);
    return port;
}

// A listening socket whose backlog is filled by one pending connection. A
// second non-blocking connect remains pending, exercising the connect wait
// deadline deterministically without sending anything beyond loopback.
class StalledTcpListener {
public:
    StalledTcpListener() {
        if (!winsock_.ok) throw std::runtime_error("Winsock startup failed for stalled listener");
        listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener_ == INVALID_SOCKET) throw std::runtime_error("stalled listener socket failed");
        sockaddr_in endpoint{};
        endpoint.sin_family = AF_INET;
        endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        endpoint.sin_port = 0;
        if (bind(listener_, reinterpret_cast<const sockaddr*>(&endpoint),
                 static_cast<int>(sizeof(endpoint))) == SOCKET_ERROR) {
            throw std::runtime_error("stalled listener bind failed");
        }
        sockaddr_in bound{};
        int bound_length = static_cast<int>(sizeof(bound));
        if (getsockname(listener_, reinterpret_cast<sockaddr*>(&bound), &bound_length) ==
            SOCKET_ERROR) {
            throw std::runtime_error("stalled listener getsockname failed");
        }
        port_ = ntohs(bound.sin_port);
        if (listen(listener_, 1) == SOCKET_ERROR) {
            throw std::runtime_error("stalled listener listen failed");
        }
        filler_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (filler_ == INVALID_SOCKET) throw std::runtime_error("filler socket failed");
        sockaddr_in destination{};
        destination.sin_family = AF_INET;
        destination.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        destination.sin_port = htons(port_);
        if (connect(filler_, reinterpret_cast<const sockaddr*>(&destination),
                    static_cast<int>(sizeof(destination))) == SOCKET_ERROR) {
            throw std::runtime_error("filler connect failed");
        }
    }

    ~StalledTcpListener() {
        if (filler_ != INVALID_SOCKET) closesocket(filler_);
        if (listener_ != INVALID_SOCKET) closesocket(listener_);
    }

    StalledTcpListener(const StalledTcpListener&) = delete;
    StalledTcpListener& operator=(const StalledTcpListener&) = delete;

    std::uint16_t port() const noexcept { return port_; }

private:
    TestWinsock winsock_;
    SOCKET listener_ = INVALID_SOCKET;
    SOCKET filler_ = INVALID_SOCKET;
    std::uint16_t port_ = 0;
};

DnsQueryRequest tcp_transport_request(std::chrono::milliseconds timeout) {
    DnsQueryRequest request;
    request.target = target("127.0.0.1");
    request.query_name = "example.com";
    request.timeout = timeout;
    return request;
}

std::vector<std::uint8_t> tcp_dns_response(const std::vector<std::uint8_t>& query) {
    std::vector<std::uint8_t> response = query;
    if (response.size() >= 12) {
        response[2] = 0x81;
        response[3] = 0x80;
        // Include one matching answer so the packet is a complete NOERROR answer
        // rather than a valid NOERROR/NODATA response.
        response[6] = 0x00;
        response[7] = 0x01;
        const std::uint16_t qtype =
            static_cast<std::uint16_t>((query[query.size() - 4] << 8) | query.back());
        const bool ipv6 = qtype == 28;
        const std::array<std::uint8_t, 12> rr_header{
            0xc0, 0x0c, 0x00, static_cast<std::uint8_t>(ipv6 ? 28 : 1),
            0x00, 0x01, 0x00, 0x00, 0x00, 0x3c, 0x00, static_cast<std::uint8_t>(ipv6 ? 16 : 4)};
        response.insert(response.end(), rr_header.begin(), rr_header.end());
        response.insert(response.end(), ipv6 ? 16 : 4, 0x00);
    }
    return response;
}

enum class TcpTestReply {
    ZeroLength,
    ShortHeader,
    WrongId,
    TruncatedFlag,
    Nxdomain,
    IncompleteBody,
    WrongQuestionName,
    QueryNotResponse,
};

void send_tcp_test_reply(SOCKET client, const std::vector<std::uint8_t>& query,
                         TcpTestReply reply) {
    std::vector<std::uint8_t> response = tcp_dns_response(query);
    switch (reply) {
    case TcpTestReply::ZeroLength:
        LoopbackTcpServer::send_prefix(client, 0);
        break;
    case TcpTestReply::ShortHeader: {
        const std::uint8_t body[5] = {query[0], query[1], 0x81, 0x80, 0x00};
        LoopbackTcpServer::send_prefix(client, static_cast<std::uint16_t>(sizeof(body)));
        LoopbackTcpServer::send_all(client, body, sizeof(body));
        break;
    }
    case TcpTestReply::WrongId:
        response[0] ^= 0xff;
        response[1] ^= 0xff;
        LoopbackTcpServer::send_framed(client, response);
        break;
    case TcpTestReply::TruncatedFlag:
        response[2] = 0x83;
        LoopbackTcpServer::send_framed(client, response);
        break;
    case TcpTestReply::Nxdomain:
        response[3] = 0x83;
        LoopbackTcpServer::send_framed(client, response);
        break;
    case TcpTestReply::IncompleteBody:
        LoopbackTcpServer::send_prefix(client, 60);
        LoopbackTcpServer::send_all(client, query.data(), std::min<std::size_t>(10, query.size()));
        break;
    case TcpTestReply::WrongQuestionName:
        if (query.size() > 13) response[13] = 'x';
        LoopbackTcpServer::send_framed(client, response);
        break;
    case TcpTestReply::QueryNotResponse:
        response[2] = 0x01;
        response[3] = 0x00;
        LoopbackTcpServer::send_framed(client, response);
        break;
    }
}

void test_tcp_transport_success_and_framing() {
    std::mutex mutex;
    std::vector<std::uint8_t> received;
    LoopbackTcpServer server(
        "127.0.0.1", 0,
        [&](SOCKET client, const std::vector<std::uint8_t>& query) {
            {
                std::lock_guard lock(mutex);
                received = query;
            }
            LoopbackTcpServer::send_framed(client, tcp_dns_response(query));
        });

    WindowsTcpDnsQueryClient client(server.port());
    const DnsQueryResult result = client.query(tcp_transport_request(1000ms), {});
    check(result.status == DnsQueryStatus::Success && result.rcode && *result.rcode == 0 &&
              result.error.empty() && result.response_time &&
              *result.response_time >= DnsBenchmarkLatency::zero(),
          "a valid length-prefixed TCP DNS response must succeed with measured latency");

    std::vector<std::uint8_t> query_copy;
    {
        std::lock_guard lock(mutex);
        query_copy = received;
    }
    std::vector<std::uint8_t> expected;
    check(detail::build_dns_query_packet("example.com", DnsProtocol::Ipv4, 0, expected) &&
              query_copy.size() == expected.size() && query_copy[2] == 0x01 &&
              query_copy[3] == 0x00 && query_copy[4] == 0 && query_copy[5] == 1 &&
              query_copy[query_copy.size() - 4] == 0 &&
              query_copy[query_copy.size() - 3] == 1 &&
              query_copy[query_copy.size() - 2] == 0 && query_copy.back() == 1,
          "the loopback server must receive one standard recursive A/IN DNS query");
    check(std::equal(expected.begin() + 2, expected.end(), query_copy.begin() + 2),
          "the TCP DNS payload must match the direct query format after the two-byte length prefix");
}

void test_tcp_transport_connection_failure_and_timeouts() {
    {
        const std::uint16_t closed_port = reserve_closed_loopback_port();
        WindowsTcpDnsQueryClient client(closed_port);
        const auto start = std::chrono::steady_clock::now();
        const DnsQueryResult result = client.query(tcp_transport_request(3000ms), {});
        check(result.status == DnsQueryStatus::Error && !result.response_time &&
                  result.error.find("Direct TCP DNS connection failed") != std::string::npos,
              "a refused TCP connection must be an Error with no response latency");
    }
    {
        LoopbackTcpServer server(
            "127.0.0.1", 0,
            [](SOCKET, const std::vector<std::uint8_t>&) {
                std::this_thread::sleep_for(300ms);
            });
        WindowsTcpDnsQueryClient client(server.port());
        const auto start = std::chrono::steady_clock::now();
        const DnsQueryResult result = client.query(tcp_transport_request(120ms), {});
        const auto elapsed = std::chrono::steady_clock::now() - start;
        check(result.status == DnsQueryStatus::Timeout && !result.response_time &&
                  result.error.find("timed out") != std::string::npos && elapsed < 1000ms,
              "a server that accepts but never answers must time out without a latency value");
    }
    {
        StalledTcpListener stalled;
        WindowsTcpDnsQueryClient client(stalled.port());
        const auto start = std::chrono::steady_clock::now();
        const DnsQueryResult result = client.query(tcp_transport_request(150ms), {});
        const auto elapsed = std::chrono::steady_clock::now() - start;
        check(result.status == DnsQueryStatus::Timeout && !result.response_time &&
                  result.error.find("connection timed out") != std::string::npos &&
                  elapsed < 1200ms,
              "a pending TCP connect must stop at the query deadline with a connection timeout");
    }
}

void test_tcp_transport_malformed_responses() {
    struct Case {
        TcpTestReply reply;
        DnsQueryStatus status;
        const char* error_part;
        std::optional<std::uint8_t> rcode;
        DnsResponseClass response_class;
        const char* description;
    };
    const std::vector<Case> cases{
        {TcpTestReply::ZeroLength, DnsQueryStatus::Error, "zero length", std::nullopt,
         DnsResponseClass::None, "zero-length TCP response prefix"},
        {TcpTestReply::ShortHeader, DnsQueryStatus::Error,
         "shorter than the 12-byte header", std::nullopt, DnsResponseClass::MalformedOrMismatch,
         "short TCP DNS header"},
        {TcpTestReply::WrongId, DnsQueryStatus::Error, "transaction ID does not match",
         std::nullopt, DnsResponseClass::MalformedOrMismatch,
         "mismatched TCP response transaction ID"},
        {TcpTestReply::TruncatedFlag, DnsQueryStatus::Error, "unexpectedly truncated",
         static_cast<std::uint8_t>(0), DnsResponseClass::MalformedOrMismatch,
         "TC flag on a TCP response"},
        {TcpTestReply::Nxdomain, DnsQueryStatus::Error, "NXDOMAIN",
         static_cast<std::uint8_t>(3), DnsResponseClass::NxDomain, "NXDOMAIN response code"},
        {TcpTestReply::IncompleteBody, DnsQueryStatus::Error,
         "closed before a complete response", std::nullopt, DnsResponseClass::None,
         "connection closed before full body"},
        {TcpTestReply::WrongQuestionName, DnsQueryStatus::Error,
         "question name does not match", static_cast<std::uint8_t>(0),
         DnsResponseClass::MalformedOrMismatch, "mismatched question name"},
        {TcpTestReply::QueryNotResponse, DnsQueryStatus::Error, "not a response", std::nullopt,
         DnsResponseClass::MalformedOrMismatch, "QR-clear TCP DNS packet"},
    };
    for (const Case& test_case : cases) {
        LoopbackTcpServer server(
            "127.0.0.1", 0,
            [reply = test_case.reply](SOCKET client, const std::vector<std::uint8_t>& query) {
                send_tcp_test_reply(client, query, reply);
            });
        WindowsTcpDnsQueryClient client(server.port());
        const DnsQueryResult result = client.query(tcp_transport_request(1000ms), {});
        check(result.status == test_case.status && !result.response_time &&
                  result.error.find(test_case.error_part) != std::string::npos &&
                  result.rcode == test_case.rcode &&
                  result.response_class == test_case.response_class,
              (std::string("malformed TCP DNS response: ") + test_case.description).c_str());
    }
}

void test_tcp_transport_cancellation() {
    {
        auto accepted = std::make_shared<std::promise<void>>();
        LoopbackTcpServer server(
            "127.0.0.1", 0,
            [accepted](SOCKET, const std::vector<std::uint8_t>&) {
                accepted->set_value();
                std::this_thread::sleep_for(200ms);
            });
        WindowsTcpDnsQueryClient client(server.port());
        DnsQueryResult result;
        std::thread worker([&] { result = client.query(tcp_transport_request(5000ms), {}); });
        check(accepted->get_future().wait_for(1500ms) == std::future_status::ready,
              "loopback server must receive the query before cancellation");
        const auto start = std::chrono::steady_clock::now();
        client.cancel_pending();
        worker.join();
        const auto elapsed = std::chrono::steady_clock::now() - start;
        check(result.status == DnsQueryStatus::Cancelled && !result.response_time &&
                  result.error.empty() && elapsed < 1000ms,
              "cancel_pending must close the pending TCP query promptly without latency");
    }
    {
        auto accepted = std::make_shared<std::promise<void>>();
        LoopbackTcpServer server(
            "127.0.0.1", 0,
            [accepted](SOCKET, const std::vector<std::uint8_t>&) {
                accepted->set_value();
                std::this_thread::sleep_for(200ms);
            });
        WindowsTcpDnsQueryClient client(server.port());
        std::stop_source source;
        DnsQueryResult result;
        std::thread worker(
            [&] { result = client.query(tcp_transport_request(5000ms), source.get_token()); });
        check(accepted->get_future().wait_for(1500ms) == std::future_status::ready,
              "loopback server must receive the stop-token query before cancellation");
        const auto start = std::chrono::steady_clock::now();
        source.request_stop();
        worker.join();
        const auto elapsed = std::chrono::steady_clock::now() - start;
        check(result.status == DnsQueryStatus::Cancelled && !result.response_time &&
                  elapsed < 1000ms,
              "stop-token cancellation must close the pending TCP query promptly");
    }
    {
        std::stop_source source;
        source.request_stop();
        const std::uint16_t closed_port = reserve_closed_loopback_port();
        WindowsTcpDnsQueryClient client(closed_port);
        const DnsQueryResult result =
            client.query(tcp_transport_request(1000ms), source.get_token());
        check(result.status == DnsQueryStatus::Cancelled && !result.response_time,
              "a pre-cancelled TCP query must not attempt a connection");
    }
}

void test_tcp_transport_concurrent_loopback_servers() {
    auto ready_a = std::make_shared<std::promise<void>>();
    auto ready_b = std::make_shared<std::promise<void>>();
    auto release = std::make_shared<std::promise<void>>();
    const std::shared_future<void> release_future = release->get_future().share();
    LoopbackTcpServer server_a(
        "127.0.0.2", 0,
        [ready_a, release_future](SOCKET client, const std::vector<std::uint8_t>& query) {
            ready_a->set_value();
            release_future.wait_for(5000ms);
            LoopbackTcpServer::send_framed(client, tcp_dns_response(query));
        });
    LoopbackTcpServer server_b(
        "127.0.0.3", server_a.port(),
        [ready_b, release_future](SOCKET client, const std::vector<std::uint8_t>& query) {
            ready_b->set_value();
            release_future.wait_for(5000ms);
            LoopbackTcpServer::send_framed(client, tcp_dns_response(query));
        });

    WindowsTcpDnsQueryClient client(server_a.port());
    DnsQueryRequest request_a = tcp_transport_request(2000ms);
    request_a.target = target("127.0.0.2");
    DnsQueryRequest request_b = tcp_transport_request(2000ms);
    request_b.target = target("127.0.0.3");
    DnsQueryResult result_a;
    DnsQueryResult result_b;
    std::thread worker_a([&] { result_a = client.query(request_a, {}); });
    std::thread worker_b([&] { result_b = client.query(request_b, {}); });

    const bool both_entered = ready_a->get_future().wait_for(1500ms) == std::future_status::ready &&
                              ready_b->get_future().wait_for(1500ms) == std::future_status::ready;
    release->set_value();
    worker_a.join();
    worker_b.join();
    check(both_entered,
          "two TCP queries to different loopback servers must be in flight concurrently");
    check(result_a.status == DnsQueryStatus::Success && result_a.response_time &&
              result_b.status == DnsQueryStatus::Success && result_b.response_time &&
              result_a.error.empty() && result_b.error.empty(),
          "concurrent TCP queries must both succeed on their own server address");
}

void test_windows_dns_packet_validation_without_network() {
    std::vector<std::uint8_t> query;
    std::string error;
    check(detail::build_dns_query_packet("Example.COM.", DnsProtocol::Ipv4, 0x1234,
                                         query, &error) &&
              error.empty(),
          "direct DNS packet must build without a resolver");
    check(query.size() == 29 && query[0] == 0x12 && query[1] == 0x34 && query[2] == 0x01 &&
              query[3] == 0x00 && query[5] == 1,
          "DNS header must contain ID, recursive query flags and one question");
    check(query[query.size() - 4] == 0 && query[query.size() - 3] == 1 &&
              query[query.size() - 2] == 0 && query.back() == 1,
          "IPv4 server query must request an A record in IN");

    std::vector<std::uint8_t> response = query;
    response[2] = 0x81;
    response[3] = 0x80;
    detail::DnsResponseCheck no_data = detail::validate_dns_response_packet(
        response, 0x1234, "Example.COM", DnsProtocol::Ipv4);
    check(no_data.status == detail::DnsPacketStatus::NoData &&
              no_data.response_class == DnsResponseClass::NoData && no_data.rcode &&
              *no_data.rcode == 0 &&
              no_data.error.find("NODATA") != std::string::npos &&
              no_data.answer_count && *no_data.answer_count == 0,
          "NOERROR without a requested answer must be classified as NODATA");
    response[7] = 1;
    response.insert(response.end(), {0xc0, 0x0c, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00,
                                    0x3c, 0x00, 0x04, 192, 0, 2, 1});
    detail::DnsResponseCheck valid = detail::validate_dns_response_packet(
        response, 0x1234, "Example.COM", DnsProtocol::Ipv4);
    check(valid.status == detail::DnsPacketStatus::Valid && valid.rcode && *valid.rcode == 0 &&
              valid.response_class == DnsResponseClass::Answer && valid.answer_count &&
              *valid.answer_count == 1,
          "matching ID/QR/question/rcode and A answer must validate");

    response[2] = 0x01;
    response[3] = 0x00;
    check(detail::validate_dns_response_packet(response, 0x1234, "Example.COM",
                                               DnsProtocol::Ipv4)
                  .status == detail::DnsPacketStatus::Invalid,
          "QR-clear packets must be rejected");
    response[2] = 0x81;
    response[3] = 0x80;
    check(detail::validate_dns_response_packet(response, 0x4321, "Example.COM",
                                               DnsProtocol::Ipv4)
                  .status == detail::DnsPacketStatus::IdMismatch,
          "a response with the wrong ID must be ignored");
    response[3] = 0x83;
    detail::DnsResponseCheck nxdomain = detail::validate_dns_response_packet(
        response, 0x1234, "Example.COM", DnsProtocol::Ipv4);
    check(nxdomain.status == detail::DnsPacketStatus::ResponseError && nxdomain.rcode &&
              *nxdomain.rcode == 3 && nxdomain.error.find("NXDOMAIN") != std::string::npos,
          "nonzero rcode must be reported honestly");
    response[3] = 0x80;
    response[2] = 0x83;
    detail::DnsResponseCheck truncated = detail::validate_dns_response_packet(
        response, 0x1234, "Example.COM", DnsProtocol::Ipv4);
    check(truncated.status == detail::DnsPacketStatus::Truncated && truncated.truncated &&
              truncated.response_class == DnsResponseClass::Truncated &&
              truncated.error.find("truncated") != std::string::npos,
          "truncated UDP responses must be classified without pretending TCP fallback");
    check(detail::validate_dns_response_packet(response, 0x1234, "Example.COM",
                                               DnsProtocol::Ipv4, true)
                  .status == detail::DnsPacketStatus::Invalid,
          "a TC flag on TCP must remain a malformed response");
    response[2] = 0x81;
    check(detail::validate_dns_response_packet(response, 0x1234, "other.example",
                                               DnsProtocol::Ipv4)
                  .status == detail::DnsPacketStatus::Invalid,
          "mismatched response question names must be rejected");
    response[25] = 0;
    response[26] = 28;
    check(detail::validate_dns_response_packet(response, 0x1234, "Example.COM",
                                               DnsProtocol::Ipv4)
                  .status == detail::DnsPacketStatus::Invalid,
          "mismatched response question types must be rejected");
    response[25] = 0;
    response[26] = 1;

    std::vector<std::uint8_t> ipv6_query;
    check(detail::build_dns_query_packet("example.com", DnsProtocol::Ipv6, 7,
                                         ipv6_query) &&
              ipv6_query[ipv6_query.size() - 3] == 28,
          "IPv6 server query must request an AAAA record directly");
    ipv6_query[2] = 0x81;
    ipv6_query[3] = 0x80;
    ipv6_query[7] = 1;
    ipv6_query.insert(ipv6_query.end(), {0xc0, 0x0c, 0x00, 0x1c, 0x00, 0x01, 0x00, 0x00, 0x00,
                                         0x3c, 0x00, 0x10, 0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00,
                                         0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                         0x01});
    detail::DnsResponseCheck ipv6_valid = detail::validate_dns_response_packet(
        ipv6_query, 7, "example.com", DnsProtocol::Ipv6);
    check(ipv6_valid.status == detail::DnsPacketStatus::Valid &&
              ipv6_valid.response_class == DnsResponseClass::Answer,
          "matching IPv6 AAAA answer response must validate");

    const std::vector<std::uint8_t> pointer_cycle = {
        0x00, 0x07, 0x81, 0x80, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0xc0, 0x0c, 0x00, 0x01, 0x00, 0x01};
    check(detail::validate_dns_response_packet(pointer_cycle, 7, "example.com",
                                               DnsProtocol::Ipv4)
                  .status == detail::DnsPacketStatus::Invalid,
          "compressed-name pointer cycles must be rejected in bounded time");

    WindowsDnsQueryClient direct_dns;
    DnsQueryRequest invalid_query;
    invalid_query.target = target("not-an-ip-literal");
    invalid_query.query_name = "example.com";
    DnsQueryResult invalid_dns_result = direct_dns.query(invalid_query, {});
    check(invalid_dns_result.status == DnsQueryStatus::Error &&
              invalid_dns_result.error.find("system resolution was not used") != std::string::npos,
          "direct DNS must reject hostnames without using the Windows resolver");

    std::stop_source stopped;
    stopped.request_stop();
    invalid_query.target = target("192.0.2.1");
    check(direct_dns.query(invalid_query, stopped.get_token()).status == DnsQueryStatus::Cancelled,
          "a pre-cancelled direct DNS query must not create a socket");
    WindowsIcmpEchoClient direct_icmp;
    IcmpEchoRequest ipv6_request;
    ipv6_request.target = target("2001:db8::1", DnsProtocol::Ipv6);
    ipv6_request.timeout = 0ms;
    const IcmpEchoResult no_timeout = direct_icmp.echo(ipv6_request, {});
    check(no_timeout.status == IcmpEchoStatus::NotSent && !no_timeout.transmitted &&
              no_timeout.error.find("timeout must be positive") != std::string::npos,
          "a non-positive ICMP timeout must be NotSent before opening a handle");
    ipv6_request.timeout = 500ms;
    ipv6_request.target = target("not-an-ipv6-literal", DnsProtocol::Ipv6);
    const IcmpEchoResult invalid_ipv6 = direct_icmp.echo(ipv6_request, {});
    check(invalid_ipv6.status == IcmpEchoStatus::NotSent && !invalid_ipv6.transmitted &&
              invalid_ipv6.error.find("valid IPv6 literal") != std::string::npos,
          "IPv6 ICMP must reject hostnames as NotSent without network access or system resolution");
    IcmpEchoRequest ipv4_request;
    ipv4_request.target = target("not-an-ipv4-literal", DnsProtocol::Ipv4);
    ipv4_request.timeout = 500ms;
    const IcmpEchoResult invalid_ipv4 = direct_icmp.echo(ipv4_request, {});
    check(invalid_ipv4.status == IcmpEchoStatus::NotSent && !invalid_ipv4.transmitted &&
              invalid_ipv4.error.find("valid IPv4 literal") != std::string::npos,
          "IPv4 ICMP must reject hostnames as NotSent without opening a handle");
    stopped = std::stop_source{};
    stopped.request_stop();
    ipv6_request.target = target("::1", DnsProtocol::Ipv6);
    const IcmpEchoResult cancelled_ipv6 = direct_icmp.echo(ipv6_request, stopped.get_token());
    check(cancelled_ipv6.status == IcmpEchoStatus::Cancelled && !cancelled_ipv6.transmitted,
          "a pre-cancelled IPv6 ICMP probe must not open a handle");
}

void test_dns_packet_classifications_without_network() {
    std::vector<std::uint8_t> query;
    check(detail::build_dns_query_packet("example.com", DnsProtocol::Ipv4, 0x4242, query),
          "classification fixture query must build");
    const auto response_with_flags = [&](std::uint8_t low_flags) {
        std::vector<std::uint8_t> response = query;
        response[2] = 0x81;
        response[3] = low_flags;
        return response;
    };
    const auto classify = [&](const std::vector<std::uint8_t>& packet, bool tcp = false) {
        return detail::validate_dns_response_packet(packet, 0x4242, "example.com",
                                                    DnsProtocol::Ipv4, tcp);
    };

    const detail::DnsResponseCheck servfail = classify(response_with_flags(0x82));
    check(servfail.status == detail::DnsPacketStatus::ResponseError &&
              servfail.response_class == DnsResponseClass::ServFail && servfail.rcode &&
              *servfail.rcode == 2 && servfail.error.find("SERVFAIL") != std::string::npos,
          "SERVFAIL must be classified distinctly");
    const detail::DnsResponseCheck nxdomain = classify(response_with_flags(0x83));
    check(nxdomain.status == detail::DnsPacketStatus::ResponseError &&
              nxdomain.response_class == DnsResponseClass::NxDomain && nxdomain.rcode &&
              *nxdomain.rcode == 3 && nxdomain.error.find("NXDOMAIN") != std::string::npos,
          "NXDOMAIN must be classified distinctly");
    const detail::DnsResponseCheck refused = classify(response_with_flags(0x85));
    check(refused.status == detail::DnsPacketStatus::ResponseError &&
              refused.response_class == DnsResponseClass::Refused && refused.rcode &&
              *refused.rcode == 5 && refused.error.find("REFUSED") != std::string::npos,
          "REFUSED must be classified distinctly");
    const detail::DnsResponseCheck notimp = classify(response_with_flags(0x84));
    check(notimp.status == detail::DnsPacketStatus::ResponseError &&
              notimp.response_class == DnsResponseClass::OtherRcode && notimp.rcode &&
              *notimp.rcode == 4,
          "other non-zero response codes must stay distinct from SERVFAIL/NXDOMAIN/REFUSED");

    std::vector<std::uint8_t> truncated = query;
    truncated[2] = 0x83;
    truncated[3] = 0x80;
    const detail::DnsResponseCheck udp_truncated = classify(truncated);
    check(udp_truncated.status == detail::DnsPacketStatus::Truncated &&
              udp_truncated.response_class == DnsResponseClass::Truncated &&
              udp_truncated.truncated && udp_truncated.rcode && *udp_truncated.rcode == 0 &&
              udp_truncated.error.find("TCP fallback is not available") != std::string::npos,
          "truncated NOERROR UDP must be classified as truncated without transport fallback");
    const detail::DnsResponseCheck tcp_truncated = classify(truncated, true);
    check(tcp_truncated.status == detail::DnsPacketStatus::Invalid &&
              tcp_truncated.response_class == DnsResponseClass::MalformedOrMismatch &&
              tcp_truncated.truncated &&
              tcp_truncated.error.find("unexpectedly truncated") != std::string::npos,
          "a truncated TCP response must be malformed, not a retryable UDP truncation");

    std::vector<std::uint8_t> nodata = response_with_flags(0x80);
    const detail::DnsResponseCheck no_answer = classify(nodata);
    check(no_answer.status == detail::DnsPacketStatus::NoData &&
              no_answer.response_class == DnsResponseClass::NoData && no_answer.answer_count &&
              *no_answer.answer_count == 0,
          "well-formed NOERROR with zero answers must be NODATA");
    nodata[7] = 1;
    nodata.insert(nodata.end(), {0xc0, 0x0c, 0x00, 0x1c, 0x00, 0x01, 0x00, 0x00, 0x00, 0x3c,
                                 0x00, 0x10, 0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00, 0x00,
                                 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01});
    const detail::DnsResponseCheck wrong_type_answer = classify(nodata);
    check(wrong_type_answer.status == detail::DnsPacketStatus::NoData &&
              wrong_type_answer.response_class == DnsResponseClass::NoData &&
              wrong_type_answer.answer_count && *wrong_type_answer.answer_count == 1,
          "an answer of another type must not be counted as the requested A answer");

    std::vector<std::uint8_t> answer = response_with_flags(0x80);
    answer[7] = 1;
    answer.insert(answer.end(), {0xc0, 0x0c, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x3c,
                                 0x00, 0x04, 192, 0, 2, 10});
    const detail::DnsResponseCheck valid = classify(answer);
    check(valid.status == detail::DnsPacketStatus::Valid &&
              valid.response_class == DnsResponseClass::Answer && valid.answer_count &&
              *valid.answer_count == 1,
          "NOERROR with a matching well-formed A answer must classify as an answer");

    std::vector<std::uint8_t> truncated_answer = response_with_flags(0x80);
    truncated_answer[7] = 1;
    truncated_answer.insert(truncated_answer.end(), {0xc0, 0x0c, 0x00, 0x01, 0x00, 0x01, 0x00,
                                                     0x00, 0x00, 0x3c, 0x00, 0x04, 192, 0});
    const detail::DnsResponseCheck malformed_answer = classify(truncated_answer);
    check(malformed_answer.status == detail::DnsPacketStatus::Invalid &&
              malformed_answer.response_class == DnsResponseClass::MalformedOrMismatch &&
              malformed_answer.error.find("truncated") != std::string::npos,
          "answer data shorter than its RDLENGTH must be malformed");

    std::vector<std::uint8_t> malformed_rdlength = response_with_flags(0x80);
    malformed_rdlength[7] = 1;
    malformed_rdlength.insert(malformed_rdlength.end(), {0xc0, 0x0c, 0x00, 0x01, 0x00, 0x01, 0x00,
                                                         0x00, 0x00, 0x3c, 0x00, 0x02, 192, 0});
    const detail::DnsResponseCheck bad_a = classify(malformed_rdlength);
    check(bad_a.status == detail::DnsPacketStatus::Invalid &&
              bad_a.response_class == DnsResponseClass::MalformedOrMismatch &&
              bad_a.error.find("malformed address answer") != std::string::npos,
          "an A answer with the wrong RDLENGTH must be malformed rather than accepted");

    std::vector<std::uint8_t> mismatch = response_with_flags(0x80);
    mismatch[13] = 'x';
    const detail::DnsResponseCheck wrong_name = classify(mismatch);
    check(wrong_name.status == detail::DnsPacketStatus::Invalid &&
              wrong_name.response_class == DnsResponseClass::MalformedOrMismatch &&
              wrong_name.error.find("does not match") != std::string::npos,
          "a mismatched response question must be classified as malformed/mismatch");
    const detail::DnsResponseCheck wrong_id =
        detail::validate_dns_response_packet(mismatch, 0x9999, "example.com", DnsProtocol::Ipv4);
    check(wrong_id.status == detail::DnsPacketStatus::IdMismatch,
          "transaction ID mismatch must remain distinguishable for UDP filtering");
}
#endif
}  // namespace

int main() {
    try {
        current_test = "plan normalization and validation";
        test_plan_normalization_and_validation();
        current_test = "success timeout error and cancelled metrics";
        test_success_timeout_error_cancelled_metrics();
        current_test = "average and consecutive jitter";
        test_average_and_consecutive_jitter();
        current_test = "DNS and ICMP failure independence";
        test_dns_and_icmp_failures_are_independent();
        current_test = "ICMP metrics and optional operation";
        test_icmp_metrics_and_optional_operation();
        current_test = "all ICMP timeouts and unavailable";
        test_all_icmp_timeouts_and_unavailable_are_not_fake_zero();
        current_test = "unattempted targets not completed";
        test_no_global_cutoff_schedules_every_target_request();
        test_icmp_transmission_classification_and_loss();
        test_per_server_counts_and_round_order();
        test_mixed_target_results_and_request_accounting();
        current_test = "concurrent multi-server separation";
        test_concurrent_servers_keep_metrics_separate();
        current_test = "cancellation and partial results";
        test_cancellation_excluded_and_partial_results();
        current_test = "TCP disabled unsupported and not tested states";
        test_tcp_disabled_unsupported_and_not_tested_states();
        current_test = "independent UDP and TCP aggregation";
        test_tcp_metrics_and_independent_udp_tcp_aggregation();
        current_test = "TCP deadline and cancellation";
        test_tcp_count_based_scheduling_and_cancellation();
        current_test = "concurrent TCP multi-server separation";
        test_tcp_concurrent_multi_server_separation();
        current_test = "bounded worker pool";
        test_bounded_worker_pool();
        current_test = "DNS stop and resource lifecycle";
        test_dns_stop_unblocks_and_balances_lifecycle();
        current_test = "ICMP stop and DNS independence";
        test_icmp_stop_unblocks_without_dns_failure();
        current_test = "progress snapshots and session reuse";
        test_progress_snapshots_and_session_reuse();
        current_test = "first success and subsequent sample aggregation";
        test_first_success_and_subsequent_sample_aggregation();
        current_test = "DNS response classification metrics";
        test_dns_response_classification_metrics_independent_transports();
#ifdef _WIN32
        current_test = "TCP transport success and framing";
        test_tcp_transport_success_and_framing();
        current_test = "TCP transport connection failure and timeouts";
        test_tcp_transport_connection_failure_and_timeouts();
        current_test = "TCP transport malformed responses";
        test_tcp_transport_malformed_responses();
        current_test = "TCP transport cancellation";
        test_tcp_transport_cancellation();
        current_test = "TCP transport concurrent loopback servers";
        test_tcp_transport_concurrent_loopback_servers();
        current_test = "Win32 packet validation without network";
        test_windows_dns_packet_validation_without_network();
        current_test = "Win32 DNS packet classifications without network";
        test_dns_packet_classifications_without_network();
#endif
        std::cout << "DNS benchmark tests passed (no network used).\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    } catch (...) {
        std::cerr << "Unknown DNS benchmark test failure.\n";
        return 1;
    }
}
