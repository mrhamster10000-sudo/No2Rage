#include "mnm/app/diagnostics_engine.hpp"

#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <initializer_list>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace mnm;
using namespace std::chrono_literals;

constexpr auto base = std::chrono::steady_clock::time_point{std::chrono::hours{1}};
constexpr auto wait_limit = std::chrono::seconds{5};

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

ProbeResult success(std::string id, std::chrono::milliseconds latency) {
    return ProbeResult{std::move(id), ProbeStatus::Success, latency};
}

ProbeResult timeout(std::string id) {
    return ProbeResult{std::move(id), ProbeStatus::Timeout};
}

ProbeResult error(std::string id) {
    return ProbeResult{std::move(id), ProbeStatus::Error, {}, std::make_error_code(std::errc::io_error)};
}

ProbeResult cancelled(std::string id) {
    return ProbeResult{std::move(id), ProbeStatus::Cancelled};
}

Target target_a() {
    return Target{"a", "Alpha", "192.0.2.1", true, 300ms};
}

Target target_b() {
    return Target{"b", "Beta", "192.0.2.2", true, 300ms};
}

Target target_disabled() {
    return Target{"off", "Disabled", "192.0.2.3", false, 300ms};
}

CycleEvent single_event(CycleId id, std::chrono::steady_clock::time_point at, const Target& target,
                        const ProbeResult& result) {
    CycleEvent event;
    event.cycle_id = id;
    event.completed_at = at;
    event.outcomes.push_back(TargetProbeOutcome{target, result});
    return event;
}

CycleEvent multi_event(CycleId id, std::chrono::steady_clock::time_point at,
                       std::initializer_list<TargetProbeOutcome> outcomes) {
    CycleEvent event;
    event.cycle_id = id;
    event.completed_at = at;
    for (const auto& outcome : outcomes) event.outcomes.push_back(outcome);
    return event;
}

void expect_one_cycle(DiagnosticEngine& engine, MonitoringStatistics& stats, CycleId id,
                      std::chrono::steady_clock::time_point at, const Target& target,
                      const ProbeResult& result) {
    stats.record(target.id, result);
    engine.process(single_event(id, at, target, result), stats);
}

const DiagnosticFinding* find_finding(const std::vector<DiagnosticFinding>& findings,
                                      DiagnosticCategory category, DiagnosticState state,
                                      const std::string& scope_id) {
    for (const auto& finding : findings) {
        if (finding.category == category && finding.state == state && finding.scope_id == scope_id) {
            return &finding;
        }
    }
    return nullptr;
}

bool contains_bad_cause_claim(const std::string& text) {
    std::string lowered;
    lowered.reserve(text.size());
    for (const unsigned char c : text) lowered.push_back(static_cast<char>(std::tolower(c)));
    return lowered.find("isp") != std::string::npos || lowered.find("modem") != std::string::npos ||
           lowered.find("gateway") != std::string::npos || lowered.find("dns") != std::string::npos;
}

DiagnosticConfig connectivity_only_config() {
    DiagnosticConfig config;
    config.connectivity_failure_threshold = 2;
    config.simultaneous_failure_threshold = 0;
    config.high_packet_loss_percent = 0.0;
    config.high_jitter_threshold = ProbeLatency{0};
    config.high_latency_threshold = ProbeLatency{0};
    return config;
}

void test_target_connectivity_clearing_and_recovery() {
    DiagnosticEngine engine(connectivity_only_config());
    MonitoringStatistics stats;
    const auto target = target_a();

    auto active = [&](CycleId id, auto at, ProbeResult result) {
        stats.record(target.id, result);
        return engine.process(single_event(id, at, target, result), stats);
    };

    auto findings = active(1, base, timeout("a"));
    check(findings.empty() && engine.findings().empty(), "single failure must not trigger diagnosis");

    findings = active(2, base + 1s, error("a"));
    check(findings.size() == 1, "connectivity finding missing at threshold");
    const auto& connectivity = findings[0];
    check(connectivity.category == DiagnosticCategory::TargetConnectivity &&
              connectivity.severity == DiagnosticSeverity::Warning &&
              connectivity.basis == DiagnosticBasis::Confirmed &&
              connectivity.state == DiagnosticState::Active && connectivity.scope_id == "a" &&
              connectivity.target_label == "Alpha (a) 192.0.2.1",
          "connectivity finding metadata mismatch");
    check(connectivity.explanation == "Confirmed: 2 consecutive failed probes (latest: error).",
          "connectivity explanation mismatch");
    check(connectivity.first_seen == base + 1s && connectivity.last_seen == base + 1s,
          "connectivity timestamps mismatch");
    check(!contains_bad_cause_claim(connectivity.explanation), "explanation made an unsupported cause claim");

    findings = active(3, base + 2s, error("a"));
    check(findings.size() == 1 && findings[0].first_seen == base + 1s &&
              findings[0].last_seen == base + 2s &&
              findings[0].explanation.find("3 consecutive failed probes") != std::string::npos,
          "connectivity finding must update instead of duplicating");
    check(engine.findings().size() == 1, "repeated cycle created duplicate findings");

    findings = active(4, base + 3s, timeout("a"));
    check(findings.size() == 1 && findings[0].first_seen == base + 1s &&
              findings[0].explanation ==
                  "Confirmed: 4 consecutive failed probes (latest: timeout).",
          "timeout update of connectivity finding mismatch");
    check(stats.snapshot("a").attempted == 4, "diagnostic engine modified statistics");

    findings = active(5, base + 4s, cancelled("a"));
    check(findings.size() == 1 && findings[0].last_seen == base + 3s &&
              engine.findings().size() == 1,
          "cancelled probe must not alter diagnostic state");

    findings = active(6, base + 5s, success("a", 10ms));
    check(findings.size() == 1 && findings[0].category == DiagnosticCategory::ConnectivityRecovery &&
              findings[0].severity == DiagnosticSeverity::Info &&
              findings[0].basis == DiagnosticBasis::Confirmed &&
              findings[0].state == DiagnosticState::Active && findings[0].scope_id == "a",
          "target recovery finding missing");
    check(findings[0].explanation ==
              "Confirmed: connection recovered after 4 consecutive failed probes; latest probe succeeded.",
          "recovery explanation mismatch");
    auto all = engine.findings();
    check(all.size() == 2, "recovery cycle must include active recovery and cleared connectivity");
    const auto* cleared = find_finding(all, DiagnosticCategory::TargetConnectivity,
                                       DiagnosticState::Cleared, "a");
    check(cleared != nullptr && cleared->explanation.find("4 consecutive failed probes") != std::string::npos,
          "cleared connectivity state missing");
    const auto* recovery = find_finding(all, DiagnosticCategory::ConnectivityRecovery,
                                        DiagnosticState::Active, "a");
    check(recovery != nullptr && recovery->first_seen == base + 5s,
          "active recovery finding missing after clear");

    findings = active(7, base + 6s, success("a", 10ms));
    check(findings.size() == 1 && findings[0].category == DiagnosticCategory::ConnectivityRecovery &&
              findings[0].first_seen == base + 5s && findings[0].last_seen == base + 6s,
          "stable recovery must update without duplicating");
    check(engine.findings().size() == 1, "cleared state must not persist as a duplicate");

    findings = active(8, base + 7s, error("a"));
    check(findings.empty(), "single failure below threshold must clear recovery state");
    all = engine.findings();
    check(all.size() == 1 && all[0].category == DiagnosticCategory::ConnectivityRecovery &&
              all[0].state == DiagnosticState::Cleared,
          "cleared recovery state missing");

    findings = active(9, base + 8s, success("a", 10ms));
    check(findings.empty() && engine.findings().empty(),
          "success without a prior active connectivity problem must not report recovery");

    expect_one_cycle(engine, stats, 10, base + 9s, target, timeout("a"));
    expect_one_cycle(engine, stats, 11, base + 10s, target, timeout("a"));
    findings = engine.active_findings();
    check(findings.size() == 1 && findings[0].category == DiagnosticCategory::TargetConnectivity &&
              findings[0].first_seen == base + 10s,
          "new connectivity episode must replace the cleared state");
}

void test_simultaneous_failures_and_global_recovery() {
    DiagnosticConfig config = connectivity_only_config();
    config.connectivity_failure_threshold = 0;
    config.simultaneous_failure_threshold = 2;
    DiagnosticEngine engine(config);
    MonitoringStatistics stats;
    const auto a = target_a();
    const auto b = target_b();
    const auto off = target_disabled();

    stats.record("a", timeout("a"));
    stats.record("b", error("b"));
    stats.record("off", timeout("off"));
    auto findings = engine.process(
        multi_event(1, base,
                    {TargetProbeOutcome{a, timeout("a")}, TargetProbeOutcome{b, error("b")},
                     TargetProbeOutcome{off, timeout("off")}}),
        stats);
    check(findings.size() == 1 && findings[0].category == DiagnosticCategory::SimultaneousFailures &&
              findings[0].severity == DiagnosticSeverity::Critical &&
              findings[0].basis == DiagnosticBasis::Probable &&
              findings[0].state == DiagnosticState::Active && findings[0].scope_id.empty() &&
              findings[0].target_label == "Enabled targets",
          "simultaneous failure finding metadata mismatch");
    check(findings[0].explanation.find("Probable: 2 enabled targets failed in the same cycle") !=
              std::string::npos &&
              findings[0].explanation.find("Alpha (a) 192.0.2.1") != std::string::npos &&
              findings[0].explanation.find("Beta (b) 192.0.2.2") != std::string::npos &&
              findings[0].explanation.find("not confirmed") != std::string::npos,
          "simultaneous failure explanation mismatch");
    check(findings[0].explanation.find("Disabled") == std::string::npos,
          "disabled target must not count toward simultaneous failures");
    check(!contains_bad_cause_claim(findings[0].explanation),
          "simultaneous finding made an unsupported cause claim");

    stats.record("a", timeout("a"));
    stats.record("b", success("b", 5ms));
    findings = engine.process(
        multi_event(2, base + 1s,
                    {TargetProbeOutcome{a, timeout("a")}, TargetProbeOutcome{b, success("b", 5ms)}}),
        stats);
    check(findings.size() == 1 && findings[0].category == DiagnosticCategory::ConnectivityRecovery &&
              findings[0].severity == DiagnosticSeverity::Info &&
              findings[0].basis == DiagnosticBasis::Confirmed && findings[0].scope_id.empty(),
          "global recovery finding missing");
    check(findings[0].explanation ==
              "Confirmed: simultaneous failures cleared; 1 enabled target(s) succeeded in the latest cycle.",
          "global recovery explanation mismatch");
    auto all = engine.findings();
    check(all.size() == 2 &&
              find_finding(all, DiagnosticCategory::SimultaneousFailures, DiagnosticState::Cleared, "") !=
                  nullptr &&
              find_finding(all, DiagnosticCategory::ConnectivityRecovery, DiagnosticState::Active, "") !=
                  nullptr,
          "simultaneous cleared state missing");

    stats.record("a", success("a", 5ms));
    stats.record("b", timeout("b"));
    findings = engine.process(
        multi_event(3, base + 2s,
                    {TargetProbeOutcome{a, success("a", 5ms)}, TargetProbeOutcome{b, timeout("b")}}),
        stats);
    check(findings.size() == 1 && findings[0].category == DiagnosticCategory::ConnectivityRecovery &&
              findings[0].first_seen == base + 1s && findings[0].last_seen == base + 2s,
          "global recovery must persist while simultaneous failures are absent");

    stats.record("a", timeout("a"));
    stats.record("b", timeout("b"));
    findings = engine.process(
        multi_event(4, base + 3s,
                    {TargetProbeOutcome{a, timeout("a")}, TargetProbeOutcome{b, timeout("b")}}),
        stats);
    check(findings.size() == 1 && findings[0].category == DiagnosticCategory::SimultaneousFailures &&
              findings[0].first_seen == base + 3s,
          "new simultaneous failure episode must replace recovery");
    all = engine.findings();
    check(all.size() == 2 &&
              find_finding(all, DiagnosticCategory::ConnectivityRecovery, DiagnosticState::Cleared, "") !=
                  nullptr &&
              find_finding(all, DiagnosticCategory::SimultaneousFailures, DiagnosticState::Active, "") !=
                  nullptr,
          "cleared global recovery state missing");

    DiagnosticEngine single_engine(config);
    MonitoringStatistics single_stats;
    single_stats.record("a", timeout("a"));
    single_stats.record("off", timeout("off"));
    findings = single_engine.process(
        multi_event(1, base,
                    {TargetProbeOutcome{a, timeout("a")}, TargetProbeOutcome{off, timeout("off")}}),
        single_stats);
    check(findings.empty(), "disabled target must not satisfy simultaneous failure threshold");
}

void test_high_packet_loss_rule_and_clearing() {
    DiagnosticConfig config = connectivity_only_config();
    config.connectivity_failure_threshold = 0;
    config.min_packet_loss_attempts = 2;
    config.high_packet_loss_percent = 50.0;
    DiagnosticEngine engine(config);
    MonitoringStatistics stats;
    const auto target = target_a();

    expect_one_cycle(engine, stats, 1, base, target, timeout("a"));
    check(engine.active_findings().empty(), "insufficient attempts must not trigger high packet loss");

    expect_one_cycle(engine, stats, 2, base + 1s, target, timeout("a"));
    auto findings = engine.active_findings();
    check(findings.size() == 1 && findings[0].category == DiagnosticCategory::HighPacketLoss &&
              findings[0].severity == DiagnosticSeverity::Warning &&
              findings[0].basis == DiagnosticBasis::Confirmed &&
              findings[0].explanation ==
                  "Confirmed: packet loss 100.00% over 2 attempts (threshold 50.00%).",
          "high packet loss finding mismatch");

    stats.record(target.id, success("a", 10ms));
    findings = engine.process(single_event(3, base + 2s, target, success("a", 10ms)), stats);
    check(findings.size() == 1 && findings[0].first_seen == base + 1s &&
              findings[0].explanation.find("66.67% over 3 attempts") != std::string::npos,
          "high packet loss must update without duplicating");

    expect_one_cycle(engine, stats, 4, base + 3s, target, success("a", 10ms));
    expect_one_cycle(engine, stats, 5, base + 4s, target, success("a", 10ms));
    findings = engine.active_findings();
    check(findings.empty(), "packet loss below threshold must clear finding");
    const auto all = engine.findings();
    check(all.size() == 1 && all[0].category == DiagnosticCategory::HighPacketLoss &&
              all[0].state == DiagnosticState::Cleared,
          "cleared high packet loss state missing");
}

void test_high_jitter_rule_and_clearing() {
    DiagnosticConfig config = connectivity_only_config();
    config.min_jitter_samples = 2;
    config.high_jitter_threshold = 50ms;
    DiagnosticEngine engine(config);
    MonitoringStatistics stats;
    const auto target = target_a();

    expect_one_cycle(engine, stats, 1, base, target, success("a", 100ms));
    expect_one_cycle(engine, stats, 2, base + 1s, target, success("a", 150ms));
    check(engine.active_findings().empty(), "single jitter sample must not trigger high jitter");

    stats.record(target.id, success("a", 200ms));
    auto findings = engine.process(single_event(3, base + 2s, target, success("a", 200ms)), stats);
    check(findings.size() == 1 && findings[0].category == DiagnosticCategory::HighJitter &&
              findings[0].severity == DiagnosticSeverity::Warning &&
              findings[0].basis == DiagnosticBasis::Confirmed &&
              findings[0].explanation ==
                  "Confirmed: average jitter 50.00 ms over 2 samples (threshold 50.00 ms).",
          "high jitter finding mismatch");

    expect_one_cycle(engine, stats, 4, base + 3s, target, success("a", 200ms));
    check(engine.active_findings().empty(), "average jitter below threshold must clear finding");
    const auto all = engine.findings();
    check(all.size() == 1 && all[0].category == DiagnosticCategory::HighJitter &&
              all[0].state == DiagnosticState::Cleared,
          "cleared high jitter state missing");
}

void test_high_latency_rule_and_clearing() {
    DiagnosticConfig config = connectivity_only_config();
    config.min_latency_successes = 2;
    config.high_latency_threshold = 100ms;
    DiagnosticEngine engine(config);
    MonitoringStatistics stats;
    const auto target = target_a();

    expect_one_cycle(engine, stats, 1, base, target, success("a", 100ms));
    check(engine.active_findings().empty(), "single success must not trigger high latency");

    stats.record(target.id, success("a", 100ms));
    auto findings = engine.process(single_event(2, base + 1s, target, success("a", 100ms)), stats);
    check(findings.size() == 1 && findings[0].category == DiagnosticCategory::HighLatency &&
              findings[0].severity == DiagnosticSeverity::Warning &&
              findings[0].basis == DiagnosticBasis::Confirmed &&
              findings[0].explanation ==
                  "Confirmed: average latency 100.00 ms over 2 successful probes (threshold 100.00 ms).",
          "high latency finding mismatch");

    expect_one_cycle(engine, stats, 3, base + 2s, target, success("a", 10ms));
    check(engine.active_findings().empty(), "average latency below threshold must clear finding");
    const auto all = engine.findings();
    check(all.size() == 1 && all[0].category == DiagnosticCategory::HighLatency &&
              all[0].state == DiagnosticState::Cleared,
          "cleared high latency state missing");
}

void test_concurrent_processing_deduplication_and_reset() {
    DiagnosticConfig config = connectivity_only_config();
    config.connectivity_failure_threshold = 1;
    DiagnosticEngine engine(config);
    MonitoringStatistics stats;
    const auto target = target_a();
    stats.record("a", timeout("a"));
    const auto event = single_event(1, base, target, timeout("a"));

    constexpr int workers = 8;
    std::atomic<int> ready{0};
    std::atomic<int> failures{0};
    std::mutex mutex;
    std::condition_variable cv;
    bool start = false;
    std::vector<std::jthread> threads;
    for (int i = 0; i < workers; ++i) {
        threads.emplace_back([&] {
            {
                std::unique_lock lock(mutex);
                ++ready;
                cv.notify_all();
                cv.wait_for(lock, wait_limit, [&] { return start; });
            }
            for (int iteration = 0; iteration < 5; ++iteration) {
                const auto active = engine.process(event, stats);
                const auto all = engine.findings();
                if (active.size() != 1 || active[0].category != DiagnosticCategory::TargetConnectivity ||
                    all.size() != 1 || active[0].first_seen != base) {
                    failures.fetch_add(1);
                }
            }
        });
    }
    {
        std::unique_lock lock(mutex);
        check(cv.wait_for(lock, wait_limit, [&] { return ready == workers; }),
              "diagnostic workers did not start");
        start = true;
        cv.notify_all();
    }
    threads.clear();
    check(failures.load() == 0, "concurrent diagnostic processing produced duplicates");
    check(engine.findings().size() == 1, "concurrent processing created extra findings");

    engine.reset();
    check(engine.findings().empty() && engine.active_findings().empty(),
          "reset must clear diagnostic state");
    const auto active = engine.process(single_event(2, base + 1s, target, timeout("a")), stats);
    check(active.size() == 1 && active[0].category == DiagnosticCategory::TargetConnectivity &&
              active[0].first_seen == base + 1s,
          "diagnostic state after reset mismatch");
}

void test_forget_target_clears_only_target_runtime_findings() {
    DiagnosticConfig config = connectivity_only_config();
    config.connectivity_failure_threshold = 1;
    config.simultaneous_failure_threshold = 2;
    DiagnosticEngine engine(config);
    MonitoringStatistics stats;
    const auto a = target_a();
    const auto b = target_b();

    stats.record("a", timeout("a"));
    stats.record("b", timeout("b"));
    auto active = engine.process(
        multi_event(1, base,
                    {TargetProbeOutcome{a, timeout("a")}, TargetProbeOutcome{b, timeout("b")}}),
        stats);
    check(find_finding(active, DiagnosticCategory::TargetConnectivity, DiagnosticState::Active, "a") &&
              find_finding(active, DiagnosticCategory::TargetConnectivity, DiagnosticState::Active, "b") &&
              find_finding(active, DiagnosticCategory::SimultaneousFailures, DiagnosticState::Active, ""),
          "initial target/global diagnostics missing");

    stats.record("a", success("a", 10ms));
    stats.record("b", timeout("b"));
    engine.process(
        multi_event(2, base + 1s,
                    {TargetProbeOutcome{a, success("a", 10ms)}, TargetProbeOutcome{b, timeout("b")}}),
        stats);
    auto findings = engine.findings();
    check(find_finding(findings, DiagnosticCategory::TargetConnectivity, DiagnosticState::Cleared, "a") &&
              find_finding(findings, DiagnosticCategory::ConnectivityRecovery, DiagnosticState::Active, "a"),
          "target a active/cleared cleanup fixtures missing");

    engine.forget_target("a");
    findings = engine.findings();
    for (const auto& finding : findings) {
        check(finding.scope_id != "a", "forget_target retained a target-scoped finding");
    }
    active = engine.active_findings();
    check(find_finding(active, DiagnosticCategory::TargetConnectivity, DiagnosticState::Active, "b") &&
              find_finding(active, DiagnosticCategory::ConnectivityRecovery, DiagnosticState::Active, "") &&
              find_finding(findings, DiagnosticCategory::SimultaneousFailures, DiagnosticState::Cleared, ""),
          "forget_target changed unrelated target or network-wide diagnostics");
    const auto before_missing = findings.size();
    engine.forget_target("missing");
    check(engine.findings().size() == before_missing, "forgetting an unknown target changed diagnostics");

    // The forgotten failure count must not manufacture a recovery if the same
    // ID later succeeds after its statistics have been restarted.
    stats.forget("a");
    stats.record("a", success("a", 10ms));
    engine.process(single_event(3, base + 2s, a, success("a", 10ms)), stats);
    for (const auto& finding : engine.findings()) {
        check(finding.scope_id != "a", "old target diagnostic state reappeared after a new success");
    }
}

void test_config_validation() {
    auto expect_invalid = [](DiagnosticConfig config) {
        bool threw = false;
        try {
            DiagnosticEngine engine(config);
            (void)engine;
        } catch (const std::invalid_argument&) {
            threw = true;
        }
        check(threw, "invalid diagnostic configuration must be rejected");
    };
    DiagnosticConfig bad_loss;
    bad_loss.high_packet_loss_percent = 101.0;
    expect_invalid(bad_loss);
    DiagnosticConfig bad_simultaneous;
    bad_simultaneous.simultaneous_failure_threshold = 1;
    expect_invalid(bad_simultaneous);
    DiagnosticConfig negative_jitter;
    negative_jitter.high_jitter_threshold = -1ms;
    expect_invalid(negative_jitter);
    DiagnosticConfig negative_latency;
    negative_latency.high_latency_threshold = -1ms;
    expect_invalid(negative_latency);
}
}

int main() {
    try {
        test_target_connectivity_clearing_and_recovery();
        test_simultaneous_failures_and_global_recovery();
        test_high_packet_loss_rule_and_clearing();
        test_high_jitter_rule_and_clearing();
        test_high_latency_rule_and_clearing();
        test_concurrent_processing_deduplication_and_reset();
        test_forget_target_clears_only_target_runtime_findings();
        test_config_validation();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
