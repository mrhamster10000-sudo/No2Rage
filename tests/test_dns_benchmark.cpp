#include "mnm/app/dns_benchmark.hpp"

#ifdef _WIN32
#include "mnm/infrastructure/windows_dns_query.hpp"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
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
    plan.duration = 2000ms;
    plan.query_timeout = 500ms;
    plan.concurrency = 1;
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
    check(defaults.duration == 10000ms && defaults.query_timeout == 1000ms &&
              defaults.concurrency == 4 && !defaults.icmp_enabled &&
              defaults.query_name == "example.com",
          "default plan mismatch");
    defaults.targets = {target("192.0.2.1"), target("2001:db8::1", DnsProtocol::Ipv6, "six")};

    DnsBenchmarkPlan low = defaults;
    low.duration = 1ms;
    low.query_timeout = 1ms;
    low.concurrency = 0;
    low.query_name.clear();
    const DnsBenchmarkPlan normalized_low = normalize_dns_benchmark_plan(low);
    check(normalized_low.duration == 2000ms && normalized_low.query_timeout == 100ms &&
              normalized_low.concurrency == 1 && normalized_low.query_name == "example.com",
          "lower bounds must clamp and an empty query name must use the default");
    check(normalized_low.targets.size() == 2 &&
              normalized_low.targets[0].server_address == "192.0.2.1" &&
              normalized_low.targets[1].protocol == DnsProtocol::Ipv6 &&
              normalized_low.targets[1].label == "six",
          "normalization must preserve every target and its order");

    DnsBenchmarkPlan high = defaults;
    high.duration = 120000ms;
    high.query_timeout = 20000ms;
    high.concurrency = 99;
    const DnsBenchmarkPlan normalized_high = normalize_dns_benchmark_plan(high);
    check(normalized_high.duration == 60000ms && normalized_high.query_timeout == 5000ms &&
              normalized_high.concurrency == 8,
          "upper bounds must clamp duration, query timeout and concurrency");

    high.duration = 5000ms;
    high.concurrency = 3;
    check(normalize_dns_benchmark_plan(high).duration == 5000ms &&
              normalize_dns_benchmark_plan(high).concurrency == 3,
          "5000 and 10000 ms presets and custom in-range values must be retained");
    high.duration = 10000ms;
    high.query_timeout = 234ms;
    check(normalize_dns_benchmark_plan(high).duration == 10000ms &&
              normalize_dns_benchmark_plan(high).query_timeout == 234ms,
          "10000 ms and custom query timeouts must be retained");
    high.duration = 3333ms;
    check(normalize_dns_benchmark_plan(high).duration == 3333ms,
          "custom duration within bounds must be retained");

    std::string error;
    DnsBenchmarkPlan invalid = defaults;
    invalid.targets.clear();
    check(!validate_dns_benchmark_plan(invalid, &error) && !error.empty(),
          "empty target list must be rejected");
    invalid.targets = {target("")};
    check(!validate_dns_benchmark_plan(invalid, &error), "empty target address must be rejected");
    invalid.targets = {target("192.0.2.1", static_cast<DnsProtocol>(9))};
    check(!validate_dns_benchmark_plan(invalid, &error), "invalid protocol must be rejected");
    check(validate_dns_benchmark_plan(defaults, &error) && error.empty(),
          "valid targets must validate and clear a stale error");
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
                  request.timeout > 0ms && request.timeout <= plan.query_timeout,
              "direct query requests must preserve target/name and remain bounded");
    }
    check(progress.size() >= 6 && progress.front().status == DnsBenchmarkStatus::Running &&
              progress.front().targets[0].dns.successful_queries == 0 &&
              progress.back().status == DnsBenchmarkStatus::Completed,
          "progress must include an initial empty Running snapshot and a final snapshot");
    for (std::size_t index = 1; index < progress.size(); ++index) {
        check(progress[index].revision > progress[index - 1].revision,
              "progress snapshot revisions must increase");
    }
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
        check(metrics.dns.failed_queries == 0 || metrics.dns.failed_queries == 5,
              "each deterministic target must receive five DNS queries");
    }
    const DnsBenchmarkTargetMetrics& a = result.targets[0];
    const DnsBenchmarkTargetMetrics& b = result.targets[1];
    const DnsBenchmarkTargetMetrics& c = result.targets[2];
    const DnsBenchmarkTargetMetrics& d = result.targets[3];
    check(a.dns.failed_queries == 5 && a.dns.failure_percent == 100.0 &&
              a.icmp.sent == 5 && a.icmp.received == 5 && a.icmp.lost == 0 &&
              a.icmp.loss_percent == 0.0,
          "DNS errors must not increment ICMP loss");
    check(d.dns.failed_queries == 5 && d.icmp.sent == 5 && d.icmp.received == 5 &&
              d.icmp.lost == 0,
          "DNS timeouts must not increment ICMP loss");
    check(b.dns.successful_queries == 5 && b.dns.failed_queries == 0 &&
              b.icmp.sent == 5 && b.icmp.lost == 5 && b.icmp.loss_percent == 100.0,
          "blocked ICMP must be lost without failing DNS");
    check(c.dns.successful_queries == 5 && c.dns.failed_queries == 0 &&
              c.icmp.sent == 0 && c.icmp.lost == 0 && c.icmp.unsupported == 5,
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
        plan.icmp_enabled = true;
        DnsBenchmarkRunner runner(dns, &icmp, &clock);
        const DnsBenchmarkSnapshot result = runner.run(plan);
        const DnsBenchmarkIcmpMetrics& metrics = result.targets[0].icmp;
        check(icmp.calls == 7 && result.targets[0].dns.successful_queries == 7,
              "seven deterministic DNS and ICMP samples must be attempted");
        check(metrics.sent == 5 && metrics.received == 3 && metrics.lost == 2 &&
                  metrics.cancelled == 1 && metrics.unsupported == 1,
              "ICMP sent/received/lost/cancelled/unsupported counters mismatch");
        check_close(metrics.loss_percent, 40.0, "ICMP loss percentage mismatch");
        check_close(*metrics.latest_rtt_ms, 20.0, "latest ICMP RTT mismatch");
        check_close(*metrics.average_rtt_ms, 20.0, "average ICMP RTT mismatch");
        check_close(*metrics.jitter_ms, 15.0, "ICMP jitter must use successful RTT samples only");
        check(result.targets[0].dns.failed_queries == 0,
              "ICMP timeout/error must not create DNS failures");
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
                  disabled.targets[0].icmp.unsupported == 0,
              "disabled ICMP must not call the echo client");
        ManualClock unavailable_clock;
        ScriptedDnsClient unavailable_dns(&unavailable_clock);
        unavailable_dns.advance_each = 1000ms;
        plan.icmp_enabled = true;
        DnsBenchmarkRunner unavailable_runner(unavailable_dns, nullptr, &unavailable_clock);
        const DnsBenchmarkSnapshot unavailable = unavailable_runner.run(plan);
        check(unavailable.status == DnsBenchmarkStatus::Completed &&
                  unavailable.targets[0].dns.successful_queries == 2 &&
                  unavailable.targets[0].dns.failed_queries == 0 &&
                  unavailable.targets[0].icmp.unsupported == 1 &&
                  unavailable.targets[0].icmp.sent == 0 &&
                  unavailable.targets[0].icmp.lost == 0,
              "missing optional ICMP support must be Unsupported, never a DNS failure");
    }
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
                  result.elapsed == 0ms && result.progress == 0.0,
              "pre-cancelled run must be immediately marked Cancelled");
        check(result.targets.size() == 2 && result.targets[0].cancelled &&
                  result.targets[1].cancelled && !result.targets[0].completed &&
                  !result.targets[1].completed,
              "pre-cancelled partial targets must be flagged cancelled");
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
            check(metrics.cancelled && !metrics.completed,
                  "every partial target must be marked cancelled and incomplete");
        }
    }
}

void test_bounded_worker_pool() {
    ManualClock clock;
    ConcurrencyDnsClient dns(clock, 8);
    std::vector<DnsBenchmarkTarget> targets;
    for (int index = 0; index < 8; ++index) {
        targets.push_back(target("dns-" + std::to_string(index)));
    }
    DnsBenchmarkPlan plan = plan_for(std::move(targets));
    plan.concurrency = 99;
    DnsBenchmarkRunner runner(dns, nullptr, &clock);
    const DnsBenchmarkSnapshot result = runner.run(plan);
    check(result.plan.concurrency == 8 && result.status == DnsBenchmarkStatus::Completed,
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
    plan.duration = 60000ms;
    plan.query_timeout = 5000ms;
    plan.icmp_enabled = true;
    std::string error;
    check(session->start(plan, &error) && error.empty(), "blocking DNS benchmark must start");
    check(dns->wait_until_entered(), "blocking DNS query must enter the injected client");
    check(session->snapshot().status == DnsBenchmarkStatus::Running && session->running(),
          "session must expose a Running snapshot while a query is pending");

    const auto start = std::chrono::steady_clock::now();
    session->cancel();
    const auto cancel_elapsed = std::chrono::steady_clock::now() - start;
    check(cancel_elapsed < 500ms, "cancel must promptly unblock an injected DNS client");
    check(session->wait_for(1000ms), "cancelled DNS session must finish promptly");
    const DnsBenchmarkSnapshot result = session->snapshot();
    check(result.status == DnsBenchmarkStatus::Cancelled && result.cancelled &&
              result.targets[0].cancelled,
          "stopped DNS run must retain a Cancelled snapshot");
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
    plan.duration = 60000ms;
    plan.icmp_enabled = true;
    check(session->start(plan), "blocking ICMP benchmark must start");
    check(icmp->wait_until_entered(), "ICMP query must enter the blocking fake");
    const DnsBenchmarkSnapshot partial = session->snapshot();
    check(partial.status == DnsBenchmarkStatus::Running &&
              partial.targets[0].dns.successful_queries == 1 &&
              partial.targets[0].dns.failed_queries == 0,
          "DNS success must be visible before supplementary ICMP completes");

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
              result.targets[0].icmp.sent == 0 && result.targets[0].icmp.lost == 0,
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
        plan.duration = 10000ms;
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
        check(partial.elapsed == 250ms && partial.progress > 0.0 && partial.progress < 1.0 &&
                  !partial.targets[0].completed,
              "progress snapshot must contain elapsed duration and fractional progress");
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
                  cancelled.elapsed == 250ms,
              "cancelled snapshot must retain partial metrics and progress");
        check(dns->active == 0 && dns->calls == 2, "progress client calls must be balanced");
    }
    {
        auto clock = std::make_shared<ManualClock>();
        auto dns = std::make_shared<ScriptedDnsClient>(clock.get());
        dns->advance_each = 2000ms;
        DnsBenchmarkSession session(dns, std::shared_ptr<IcmpEchoClient>{}, {}, clock);
        const DnsBenchmarkPlan plan = plan_for({target("reuse.test")});
        check(session.start(plan) && session.wait_for(1000ms), "first reusable run must complete");
        check(session.snapshot().targets[0].dns.successful_queries == 1,
              "first run must contain one sample");
        check(session.start(plan) && session.wait_for(1000ms), "completed session must restart");
        const DnsBenchmarkSnapshot second = session.snapshot();
        check(second.status == DnsBenchmarkStatus::Completed &&
                  second.targets[0].dns.successful_queries == 1 &&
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
                  result.targets[0].cancelled && !result.targets[0].completed &&
                  result.targets[0].dns.successful_queries == 1,
              "cancellation racing the final notification must remain Cancelled and consistent");
    }
}

#ifdef _WIN32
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
    detail::DnsResponseCheck valid = detail::validate_dns_response_packet(
        response, 0x1234, "Example.COM", DnsProtocol::Ipv4);
    check(valid.status == detail::DnsPacketStatus::Valid && valid.rcode && *valid.rcode == 0,
          "matching ID/QR/question/rcode must validate");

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
    check(detail::validate_dns_response_packet(response, 0x1234, "Example.COM",
                                               DnsProtocol::Ipv4)
                  .status == detail::DnsPacketStatus::Invalid,
          "truncated UDP responses must be rejected without pretending TCP fallback");
    response[2] = 0x81;
    check(detail::validate_dns_response_packet(response, 0x1234, "other.example",
                                               DnsProtocol::Ipv4)
                  .status == detail::DnsPacketStatus::Invalid,
          "mismatched response question names must be rejected");
    response[response.size() - 3] = 28;
    check(detail::validate_dns_response_packet(response, 0x1234, "Example.COM",
                                               DnsProtocol::Ipv4)
                  .status == detail::DnsPacketStatus::Invalid,
          "mismatched response question types must be rejected");

    std::vector<std::uint8_t> ipv6_query;
    check(detail::build_dns_query_packet("example.com", DnsProtocol::Ipv6, 7,
                                         ipv6_query) &&
              ipv6_query[ipv6_query.size() - 3] == 28,
          "IPv6 server query must request an AAAA record directly");
    ipv6_query[2] = 0x81;
    ipv6_query[3] = 0x80;
    check(detail::validate_dns_response_packet(ipv6_query, 7, "example.com",
                                               DnsProtocol::Ipv6)
                  .status == detail::DnsPacketStatus::Valid,
          "matching IPv6 AAAA response must validate");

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
    const IcmpEchoResult unsupported = direct_icmp.echo(ipv6_request, {});
    check(unsupported.status == IcmpEchoStatus::Unsupported &&
              unsupported.error.find("direct DNS is unaffected") != std::string::npos,
          "Win32 ICMP must honestly report IPv6 as unsupported without opening a handle");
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
        current_test = "cancellation and partial results";
        test_cancellation_excluded_and_partial_results();
        current_test = "bounded worker pool";
        test_bounded_worker_pool();
        current_test = "DNS stop and resource lifecycle";
        test_dns_stop_unblocks_and_balances_lifecycle();
        current_test = "ICMP stop and DNS independence";
        test_icmp_stop_unblocks_without_dns_failure();
        current_test = "progress snapshots and session reuse";
        test_progress_snapshots_and_session_reuse();
#ifdef _WIN32
        current_test = "Win32 packet validation without network";
        test_windows_dns_packet_validation_without_network();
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
