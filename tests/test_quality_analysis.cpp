#include "mnm/app/quality_analysis.hpp"

#include <chrono>
#include <cmath>
#include <ctime>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {
using namespace mnm;
using namespace std::chrono_literals;

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

std::chrono::system_clock::time_point utc(int day, int hour, int minute = 0) {
    const std::chrono::year_month_day date{std::chrono::year{2025}, std::chrono::month{1},
                                           std::chrono::day{static_cast<unsigned>(day)}};
    return std::chrono::system_clock::time_point{
        std::chrono::sys_days{date} + std::chrono::hours{hour} + std::chrono::minutes{minute}};
}

// Deterministic fixed UTC+02:00 mapper for unit tests.
LocalTime plus_two(std::chrono::system_clock::time_point point) {
    const auto local = point + std::chrono::hours{2};
    const auto day = std::chrono::floor<std::chrono::days>(local);
    const std::chrono::year_month_day date{day};
    const auto hour = std::chrono::duration_cast<std::chrono::hours>(local - day).count();
    return LocalTime{static_cast<int>(date.year()), static_cast<unsigned>(date.month()),
                     static_cast<unsigned>(date.day()), static_cast<unsigned>(hour)};
}

AnalysisSample sample(std::string target, std::chrono::system_clock::time_point at, ProbeStatus status,
                      std::optional<std::chrono::milliseconds> latency = std::nullopt) {
    AnalysisSample result;
    result.target_id = std::move(target);
    result.completed_utc = at;
    result.status = status;
    if (latency) result.latency = std::chrono::duration_cast<std::chrono::nanoseconds>(*latency);
    return result;
}

void check_close(double actual, double expected, const char* why) {
    if (std::fabs(actual - expected) > 0.001) throw std::runtime_error(why);
}

double ms(std::optional<ProbeLatency> value) {
    if (!value) throw std::runtime_error("expected latency value");
    return std::chrono::duration<double, std::milli>(*value).count();
}

void test_overall_per_target_metrics_and_jitter() {
    const auto t1 = utc(15, 12);
    const auto t2 = utc(15, 13);
    const auto t3 = utc(15, 14);
    const auto t4 = utc(15, 15);
    const auto t5 = utc(15, 16);
    const auto t6 = utc(15, 17);
    std::vector<AnalysisSample> samples{
        sample("a", t1, ProbeStatus::Success, 10ms),
        sample("a", t2, ProbeStatus::Timeout),
        sample("a", t3, ProbeStatus::Error),
        sample("a", t4, ProbeStatus::Success, 20ms),
        sample("a", t5, ProbeStatus::Cancelled, 999ms),
        sample("a", t6, ProbeStatus::Success, 30ms),
        sample("b", t1, ProbeStatus::Success, 100ms),
        sample("b", t2, ProbeStatus::Success, 80ms),
        sample("b", t3, ProbeStatus::Timeout),
        sample("b", t6, ProbeStatus::Success, 60ms),
    };
    QualityAnalysisConfig config;
    config.period = 24h;
    const auto result = analyze_quality(samples, config, plus_two);
    check(result.has_samples && result.has_current_data && !result.has_previous_data,
          "period data flags mismatch");
    check(!result.history_sufficient, "short history must be marked insufficient");
    check(result.coverage_span == 5h, "coverage span mismatch");
    check(result.targets.size() == 2 && result.targets[0].target_id == "a" &&
              result.targets[1].target_id == "b",
          "target ordering mismatch");

    const auto& overall = result.current_overall;
    check(overall.attempts == 9 && overall.successes == 6 && overall.latency_samples == 6 &&
              overall.jitter_samples == 4 && overall.local_days == 1,
          "overall sample counts mismatch");
    check_close(overall.packet_loss_percent, 100.0 / 3.0, "overall packet loss mismatch");
    check_close(ms(overall.min_latency), 10.0, "overall min latency mismatch");
    check_close(ms(overall.average_latency), 50.0, "overall average latency mismatch");
    check_close(ms(overall.max_latency), 100.0, "overall max latency mismatch");
    check_close(ms(overall.average_jitter), 15.0, "overall average jitter mismatch");
    check_close(ms(overall.max_jitter), 20.0, "overall max jitter mismatch");
    check(!result.previous_overall.average_latency && result.previous_overall.attempts == 0,
          "empty previous period mismatch");

    const auto& a = result.targets[0].current;
    check(a.attempts == 5 && a.successes == 3 && a.latency_samples == 3 && a.jitter_samples == 2,
          "target a sample counts mismatch");
    check_close(a.packet_loss_percent, 40.0, "target a packet loss mismatch");
    check_close(ms(a.min_latency), 10.0, "target a min latency mismatch");
    check_close(ms(a.average_latency), 20.0, "target a average latency mismatch");
    check_close(ms(a.max_latency), 30.0, "target a max latency mismatch");
    check_close(ms(a.average_jitter), 10.0, "target a average jitter mismatch");
    check_close(ms(a.max_jitter), 10.0, "target a max jitter mismatch");

    const auto& b = result.targets[1].current;
    check(b.attempts == 4 && b.successes == 3 && b.latency_samples == 3 && b.jitter_samples == 2,
          "target b sample counts mismatch");
    check_close(b.packet_loss_percent, 25.0, "target b packet loss mismatch");
    check_close(ms(b.min_latency), 60.0, "target b min latency mismatch");
    check_close(ms(b.average_latency), 80.0, "target b average latency mismatch");
    check_close(ms(b.max_latency), 100.0, "target b max latency mismatch");
    check_close(ms(b.average_jitter), 20.0, "target b average jitter mismatch");
    check_close(ms(b.max_jitter), 20.0, "target b max jitter mismatch");

    // UTC 12:00 maps to local 14:00 under the injected +02:00 mapper.
    const auto& hour14 = result.overall_hourly[14];
    check(hour14.hour == 14 && hour14.metrics.attempts == 2 && hour14.metrics.successes == 2 &&
              hour14.metrics.jitter_samples == 0 && hour14.metrics.local_days == 1,
          "overall hour 14 metrics mismatch");
    check_close(ms(hour14.metrics.average_latency), 55.0, "hour 14 average latency mismatch");
    const auto& hour15 = result.overall_hourly[15];
    check(hour15.metrics.attempts == 2 && hour15.metrics.successes == 1 &&
              hour15.metrics.jitter_samples == 1,
          "overall hour 15 metrics mismatch");
    check_close(ms(hour15.metrics.average_jitter), 20.0, "hour 15 jitter mismatch");
    const auto& hour19 = result.overall_hourly[19];
    check(hour19.metrics.attempts == 2 && hour19.metrics.successes == 2 &&
              hour19.metrics.jitter_samples == 2,
          "overall hour 19 metrics mismatch");
    check_close(ms(hour19.metrics.average_jitter), 15.0, "hour 19 jitter mismatch");
    for (unsigned hour = 0; hour < 24; ++hour) {
        if (hour != 14 && hour != 15 && hour != 16 && hour != 17 && hour != 19) {
            check(result.overall_hourly[hour].metrics.attempts == 0 &&
                      result.overall_hourly[hour].status == QualityStatus::InsufficientData,
                  "empty hour must be insufficient");
        }
    }
}

void test_local_hour_grouping_across_midnight() {
    const auto before_midnight = utc(15, 21, 30);  // local 23:30 on Jan 15
    const auto after_midnight = utc(15, 22, 30);   // local 00:30 on Jan 16
    std::vector<AnalysisSample> samples{
        sample("a", before_midnight, ProbeStatus::Success, 10ms),
        sample("a", after_midnight, ProbeStatus::Success, 20ms),
        sample("a", utc(16, 12), ProbeStatus::Success, 30ms),
    };
    QualityAnalysisConfig config;
    config.period = 24h;
    const auto result = analyze_quality(samples, config, plus_two);
    check(result.anchor_utc == utc(16, 12), "anchor must be latest sample");
    check(result.current_start_utc == utc(15, 12), "current window start mismatch");
    check(result.previous_end_utc == result.current_start_utc, "previous end mismatch");
    check(result.previous_start_utc == utc(14, 12), "previous window start mismatch");
    check(result.overall_hourly[23].metrics.attempts == 1 &&
              result.overall_hourly[23].metrics.local_days == 1,
          "local hour 23 grouping mismatch");
    check(result.overall_hourly[0].metrics.attempts == 1 &&
              result.overall_hourly[0].metrics.local_days == 1,
          "local midnight grouping mismatch");
    const auto& target = result.targets[0];
    check(target.hourly[23].metrics.attempts == 1 && target.hourly[0].metrics.attempts == 1,
          "per-target local grouping mismatch");
    // Jitter is 10ms at local 00:30, and abs(30 - 20) = 10ms at local 14:00.
    check_close(ms(target.hourly[0].metrics.average_jitter), 10.0,
                "jitter must be attributed to later local hour");
    check_close(ms(target.hourly[14].metrics.average_jitter), 10.0,
                "later jitter pair local hour mismatch");
    // The first counted sample at local 23:30 and latest at local 14:00 are not
    // consecutive within a single local hour; overall continues across hours.
    check(target.current.jitter_samples == 2, "overall jitter pair count mismatch");
}

void test_recurring_poor_hours_and_insufficient_data() {
    const auto t = [](int day, int minute, const char* target, ProbeStatus status,
                      std::optional<std::chrono::milliseconds> latency = std::nullopt) {
        return sample(target, utc(day, 7, minute), status, latency);
    };
    std::vector<AnalysisSample> recurring{
        t(15, 0, "x", ProbeStatus::Success, 10ms), t(15, 1, "x", ProbeStatus::Timeout),
        t(15, 2, "x", ProbeStatus::Success, 10ms), t(15, 3, "x", ProbeStatus::Timeout),
        t(16, 0, "x", ProbeStatus::Success, 10ms), t(16, 1, "x", ProbeStatus::Timeout),
        t(16, 2, "x", ProbeStatus::Success, 10ms), t(16, 3, "x", ProbeStatus::Timeout),
    };
    QualityAnalysisConfig config;
    config.period = 48h;
    config.thresholds.min_period_attempts = 8;
    auto result = analyze_quality(recurring, config, plus_two);
    check(result.history_sufficient, "24h span with enough attempts should be sufficient");
    const auto& recurring_hour = result.overall_hourly[9];
    check(recurring_hour.metrics.attempts == 8 && recurring_hour.metrics.local_days == 2 &&
              recurring_hour.status == QualityStatus::RecurringPoor,
          "recurring poor hour not identified");
    check_close(recurring_hour.metrics.packet_loss_percent, 50.0, "poor hour loss mismatch");

    std::vector<AnalysisSample> one_day{
        t(15, 0, "x", ProbeStatus::Success, 10ms), t(15, 1, "x", ProbeStatus::Timeout),
        t(15, 2, "x", ProbeStatus::Success, 10ms), t(15, 3, "x", ProbeStatus::Timeout),
    };
    result = analyze_quality(one_day, config, plus_two);
    check(result.overall_hourly[9].metrics.local_days == 1 &&
              result.overall_hourly[9].status == QualityStatus::Poor,
          "single-day poor hour status mismatch");

    std::vector<AnalysisSample> too_few{
        t(15, 0, "x", ProbeStatus::Timeout), t(15, 1, "x", ProbeStatus::Timeout),
        t(15, 2, "x", ProbeStatus::Timeout),
    };
    config.thresholds.min_period_attempts = 1;
    config.thresholds.min_history_span = 0h;
    result = analyze_quality(too_few, config, plus_two);
    check(result.overall_hourly[9].metrics.attempts == 3 &&
              result.overall_hourly[9].status == QualityStatus::InsufficientData,
          "hour below minimum attempts must be insufficient");

    std::vector<AnalysisSample> good{
        t(15, 0, "x", ProbeStatus::Success, 10ms), t(15, 1, "x", ProbeStatus::Success, 10ms),
        t(15, 2, "x", ProbeStatus::Success, 10ms), t(15, 3, "x", ProbeStatus::Success, 10ms),
    };
    result = analyze_quality(good, config, plus_two);
    check(result.overall_hourly[9].status == QualityStatus::Good, "good hour status mismatch");

    std::vector<AnalysisSample> slow{
        t(15, 0, "x", ProbeStatus::Success, 250ms), t(15, 1, "x", ProbeStatus::Success, 250ms),
        t(15, 2, "x", ProbeStatus::Success, 250ms), t(15, 3, "x", ProbeStatus::Success, 250ms),
    };
    result = analyze_quality(slow, config, plus_two);
    check(result.overall_hourly[9].status == QualityStatus::Poor, "high-latency hour status mismatch");

    std::vector<AnalysisSample> jittery{
        t(15, 0, "x", ProbeStatus::Success, 10ms), t(15, 1, "x", ProbeStatus::Success, 200ms),
        t(15, 2, "x", ProbeStatus::Success, 10ms), t(15, 3, "x", ProbeStatus::Success, 200ms),
    };
    result = analyze_quality(jittery, config, plus_two);
    check(result.overall_hourly[9].metrics.jitter_samples == 3 &&
              result.overall_hourly[9].status == QualityStatus::Poor,
          "high-jitter hour status mismatch");

    QualityAnalysisConfig disabled = config;
    disabled.thresholds.poor_packet_loss_percent = 0.0;
    disabled.thresholds.poor_average_latency = 0ms;
    disabled.thresholds.poor_average_jitter = 0ms;
    result = analyze_quality(recurring, disabled, plus_two);
    check(result.overall_hourly[9].status == QualityStatus::Good,
          "zero poor-quality thresholds must disable poor classification");
}

void test_period_comparison_insufficient_and_formatting() {
    std::vector<AnalysisSample> samples{
        sample("a", utc(15, 11, 59), ProbeStatus::Success, 999ms),  // before previous period
        sample("a", utc(15, 13), ProbeStatus::Success, 100ms),
        sample("a", utc(15, 14), ProbeStatus::Success, 120ms),
        sample("a", utc(15, 15), ProbeStatus::Timeout),
        sample("a", utc(16, 12), ProbeStatus::Success, 50ms),
        sample("a", utc(16, 13), ProbeStatus::Success, 40ms),
        sample("a", utc(16, 14), ProbeStatus::Timeout),
        sample("a", utc(17, 12), ProbeStatus::Success, 30ms),
    };
    QualityAnalysisConfig config;
    config.period = 24h;
    config.thresholds.min_period_attempts = 4;
    const auto result = analyze_quality(samples, config, plus_two);
    check(result.history_sufficient, "24h span with enough attempts should be sufficient");
    check(result.has_current_data && result.has_previous_data, "period data flags mismatch");
    check(result.coverage_span == 24h, "current coverage span mismatch");
    check(result.current_overall.attempts == 4 && result.current_overall.successes == 3 &&
              result.current_overall.jitter_samples == 2,
          "current period metrics mismatch");
    check_close(ms(result.current_overall.average_latency), 40.0, "current avg latency mismatch");
    check_close(ms(result.current_overall.average_jitter), 10.0, "current avg jitter mismatch");
    check(result.previous_overall.attempts == 3 && result.previous_overall.successes == 2 &&
              result.previous_overall.jitter_samples == 1,
          "previous period metrics mismatch");
    check_close(ms(result.previous_overall.average_latency), 110.0, "previous avg latency mismatch");
    check_close(ms(result.previous_overall.average_jitter), 20.0, "previous avg jitter mismatch");

    const auto text = format_quality_analysis(result, "history.db");
    check(text.find("Internet quality time analysis") != std::string::npos &&
              text.find("Database: history.db") != std::string::npos,
          "analysis header missing");
    check(text.find("Timezone: Windows local timezone") != std::string::npos,
          "timezone label missing");
    check(text.find("Analysis period: last 24 hours") != std::string::npos &&
              text.find("Previous period:") != std::string::npos,
          "period labels missing");
    check(text.find("History span (current period): 24.00 hours across 2 local day(s)") !=
              std::string::npos,
          "history span summary mismatch");
    check(text.find("Recommendation: Sufficient history") != std::string::npos &&
              text.find("Insufficient history") == std::string::npos,
          "sufficient recommendation mismatch");
    check(text.find("Poor-quality criteria: at least 4 attempts") != std::string::npos &&
              text.find("packet loss >= 10.00%, average latency >= 200.00 ms (2+ samples), "
                        "or average jitter >= 50.00 ms (2+ samples)") != std::string::npos,
          "poor-quality criteria missing or wrong");
    check(result.previous_overall.local_days == 1 && result.previous_overall.attempts == 3,
          "previous-period local day/sample count mismatch");

    QualityAnalysisConfig longer = config;
    longer.period = 48h;
    const auto partial = analyze_quality(samples, longer, plus_two);
    const auto partial_text = format_quality_analysis(partial);
    check(partial.history_sufficient &&
              partial_text.find("Recommendation: Sufficient history for time-of-day summaries "
                                "(requested period is not fully covered).") != std::string::npos,
          "partial requested-period coverage note missing");
    check(text.find("Period comparison (current vs previous)") != std::string::npos &&
              text.find("Change") != std::string::npos,
          "period comparison missing");
    check(text.find("Hourly quality - overall (local hour of day)") != std::string::npos &&
              text.find("Hourly quality - target a") != std::string::npos,
          "hourly sections missing");
    check(text.find("Insufficient data") != std::string::npos,
          "insufficient-data hour marker missing");

    config.thresholds.min_period_attempts = 5;
    const auto insufficient = analyze_quality(samples, config, plus_two);
    check(!insufficient.history_sufficient, "too few attempts must be insufficient");
    const auto insufficient_text = format_quality_analysis(insufficient);
    check(insufficient_text.find(
              "Recommendation: Insufficient history; run continuous monitoring for at least 24 hours") !=
              std::string::npos,
          "24-hour monitoring recommendation missing");

    const auto empty = analyze_quality({}, config, plus_two);
    const auto empty_text = format_quality_analysis(empty);
    check(empty_text.find("No stored monitoring history") != std::string::npos &&
              empty_text.find("at least 24 hours") != std::string::npos,
          "empty-history recommendation missing");
}

#ifdef _WIN32
void test_windows_local_timezone_mapping() {
    const auto verify = [](std::chrono::system_clock::time_point point) {
        const std::time_t raw = std::chrono::system_clock::to_time_t(point);
        std::tm utc_parts{};
        check(gmtime_s(&utc_parts, &raw) == 0, "cannot prepare Windows timezone comparison");
        SYSTEMTIME utc_system{};
        utc_system.wYear = static_cast<WORD>(utc_parts.tm_year + 1900);
        utc_system.wMonth = static_cast<WORD>(utc_parts.tm_mon + 1);
        utc_system.wDay = static_cast<WORD>(utc_parts.tm_mday);
        utc_system.wHour = static_cast<WORD>(utc_parts.tm_hour);
        utc_system.wMinute = static_cast<WORD>(utc_parts.tm_min);
        utc_system.wSecond = static_cast<WORD>(utc_parts.tm_sec);
        SYSTEMTIME expected{};
        check(SystemTimeToTzSpecificLocalTime(nullptr, &utc_system, &expected) != 0,
              "Windows local timezone conversion failed");
        const auto actual = windows_local_time(point);
        check(actual.year == expected.wYear && actual.month == expected.wMonth &&
                  actual.day == expected.wDay && actual.hour == expected.wHour,
              "windows_local_time must use the Windows local timezone");
    };
    // Compare a winter and a summer timestamp so the mapping is not hard-coded
    // to a fixed offset and follows the Windows timezone/DST rules.
    verify(utc(15, 12, 30));
    const std::chrono::year_month_day summer{std::chrono::year{2025}, std::chrono::month{7},
                                             std::chrono::day{7}};
    verify(std::chrono::system_clock::time_point{std::chrono::sys_days{summer} +
                                                 std::chrono::hours{12} +
                                                 std::chrono::minutes{30}});
}
#endif

void test_config_and_mapper_validation() {
    auto expect_invalid = [](QualityAnalysisConfig config, const LocalTimeMapper& mapper) {
        bool threw = false;
        try {
            const auto result = analyze_quality({}, config, mapper);
            (void)result;
        } catch (const std::invalid_argument&) {
            threw = true;
        }
        check(threw, "invalid analysis configuration must be rejected");
    };
    QualityAnalysisConfig bad_period;
    bad_period.period = 0h;
    expect_invalid(bad_period, plus_two);
    QualityAnalysisConfig bad_loss;
    bad_loss.thresholds.poor_packet_loss_percent = 101.0;
    expect_invalid(bad_loss, plus_two);
    QualityAnalysisConfig nan_loss;
    nan_loss.thresholds.poor_packet_loss_percent = std::numeric_limits<double>::quiet_NaN();
    expect_invalid(nan_loss, plus_two);
    QualityAnalysisConfig bad_latency;
    bad_latency.thresholds.poor_average_latency = -1ms;
    expect_invalid(bad_latency, plus_two);
    QualityAnalysisConfig bad_jitter;
    bad_jitter.thresholds.poor_average_jitter = -1ms;
    expect_invalid(bad_jitter, plus_two);
    QualityAnalysisConfig bad_span;
    bad_span.thresholds.min_history_span = -1h;
    expect_invalid(bad_span, plus_two);

    const std::vector<AnalysisSample> one{sample("a", utc(15, 12), ProbeStatus::Success, 10ms)};
    bool threw = false;
    try {
        const auto result = analyze_quality(
            one, {}, [](std::chrono::system_clock::time_point) {
                return LocalTime{2025, 1, 15, 24};
            });
        (void)result;
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    check(threw, "invalid local hour must be rejected");
    const auto local = plus_two(utc(15, 23, 30));
    check(local.year == 2025 && local.month == 1 && local.day == 16 && local.hour == 1,
          "plus-two mapper test helper mismatch");
}
}

int main() {
    try {
        test_overall_per_target_metrics_and_jitter();
        test_local_hour_grouping_across_midnight();
        test_recurring_poor_hours_and_insufficient_data();
        test_period_comparison_insufficient_and_formatting();
#ifdef _WIN32
        test_windows_local_timezone_mapping();
#endif
        test_config_and_mapper_validation();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
