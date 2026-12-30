#include "mnm/app/history_quality_controller.hpp"
#include "mnm/app/quality_presentation.hpp"
#include "mnm/infrastructure/sqlite_cycle_sink.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <filesystem>
#include <iostream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace mnm;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

std::chrono::system_clock::time_point utc(int day, int hour, int minute = 0) {
    const std::chrono::year_month_day date{std::chrono::year{2025}, std::chrono::month{1},
                                           std::chrono::day{static_cast<unsigned>(day)}};
    return std::chrono::system_clock::time_point{
        std::chrono::sys_days{date} + std::chrono::hours{hour} + std::chrono::minutes{minute}};
}

LocalTime plus_two(std::chrono::system_clock::time_point point) {
    const auto local = point + std::chrono::hours{2};
    const auto day = std::chrono::floor<std::chrono::days>(local);
    const std::chrono::year_month_day date{day};
    const auto hour = std::chrono::duration_cast<std::chrono::hours>(local - day).count();
    return LocalTime{static_cast<int>(date.year()), static_cast<unsigned>(date.month()),
                     static_cast<unsigned>(date.day()), static_cast<unsigned>(hour)};
}

StoredHistorySample sample(std::string target, std::chrono::system_clock::time_point at,
                           ProbeStatus status, std::optional<std::chrono::milliseconds> latency) {
    StoredHistorySample out;
    out.target_id = std::move(target);
    out.completed_utc = at;
    out.status = status;
    if (latency) out.latency = std::chrono::duration_cast<std::chrono::nanoseconds>(*latency);
    return out;
}

StoredHistorySession session(std::int64_t id, int start_hour) {
    StoredHistorySession out;
    out.id = id;
    out.started_utc = utc(16, start_hour % 24);
    out.ended_utc = out.started_utc + 30min;
    out.state = HistorySessionState::Clean;
    return out;
}

class FakeSource final : public HistorySource {
public:
    HistoryPage load_page(const HistoryQuery& query,
                          const std::function<bool()>& cancelled) const override {
        const bool slow = slow_once.exchange(false);
        {
            std::lock_guard lock(mutex);
            page_queries.push_back(query);
        }
        entered.store(true, std::memory_order_release);
        if (slow) {
            if (slow_ignores_cancel) {
                std::this_thread::sleep_for(120ms);
            } else {
                while (!(cancelled && cancelled())) {
                    std::unique_lock lock(mutex);
                    cv.wait_for(lock, 1ms);
                }
            }
        }
        HistoryPage page;
        page.offset = query.offset;
        page.limit = query.limit;
        if (cancelled && cancelled()) {
            page.cancelled = true;
            return page;
        }
        std::vector<StoredHistorySample> matching;
        for (const auto& item : samples) {
            if (query.target_id && *query.target_id != item.target_id) continue;
            if (query.from_utc && item.completed_utc < *query.from_utc) continue;
            if (query.to_utc && item.completed_utc > *query.to_utc) continue;
            matching.push_back(item);
        }
        if (query.offset < matching.size()) {
            const std::size_t end = std::min(matching.size(), query.offset + query.limit);
            page.samples.assign(matching.begin() + static_cast<std::ptrdiff_t>(query.offset),
                                matching.begin() + static_cast<std::ptrdiff_t>(end));
            page.has_more = end < matching.size();
        }
        return page;
    }

    HistorySessionPage load_sessions(const HistorySessionQuery& query,
                                     const std::function<bool()>& cancelled) const override {
        {
            std::lock_guard lock(mutex);
            session_queries.push_back(query);
        }
        HistorySessionPage page;
        page.offset = query.offset;
        page.limit = query.limit;
        if (cancelled && cancelled()) {
            page.cancelled = true;
            return page;
        }
        std::vector<StoredHistorySession> matching;
        for (const auto& item : sessions) {
            if (query.from_utc && item.ended_utc && *item.ended_utc < *query.from_utc) continue;
            if (query.to_utc && item.started_utc > *query.to_utc) continue;
            matching.push_back(item);
        }
        if (query.offset < matching.size()) {
            const std::size_t end = std::min(matching.size(), query.offset + query.limit);
            page.sessions.assign(matching.begin() + static_cast<std::ptrdiff_t>(query.offset),
                                 matching.begin() + static_cast<std::ptrdiff_t>(end));
            page.has_more = end < matching.size();
        }
        return page;
    }

    HistoryTimeBounds load_time_bounds(const std::function<bool()>& cancelled) const override {
        HistoryTimeBounds bounds;
        if (cancelled && cancelled()) return bounds;
        for (const auto& item : samples) {
            if (!bounds.earliest_utc || item.completed_utc < *bounds.earliest_utc) {
                bounds.earliest_utc = item.completed_utc;
            }
            if (!bounds.latest_utc || item.completed_utc > *bounds.latest_utc) {
                bounds.latest_utc = item.completed_utc;
            }
        }
        return bounds;
    }

    std::vector<StoredHistorySample> samples;
    std::vector<StoredHistorySession> sessions;
    mutable std::mutex mutex;
    mutable std::condition_variable cv;
    mutable std::vector<HistoryQuery> page_queries;
    mutable std::vector<HistorySessionQuery> session_queries;
    mutable std::atomic<bool> slow_once{false};
    bool slow_ignores_cancel = false;
    mutable std::atomic<bool> entered{false};
};

bool wait_until(const std::function<bool()>& predicate, std::chrono::milliseconds timeout = 5000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        std::this_thread::sleep_for(2ms);
    }
    return predicate();
}

void test_paginated_history_and_chart_bounds() {
    auto owned = std::make_unique<FakeSource>();
    FakeSource& source = *owned;
    const auto anchor = utc(16, 12);
    for (int i = 0; i < 1205; ++i) {
        const bool timeout = i % 10 == 0;
        source.samples.push_back(sample(
            i % 2 == 0 ? "a" : "b", anchor - std::chrono::minutes{i},
            timeout ? ProbeStatus::Timeout : ProbeStatus::Success,
            timeout ? std::nullopt
                    : std::optional<std::chrono::milliseconds>{
                          std::chrono::milliseconds{10 + (i % 5)}}));
    }
    for (int i = 0; i < 12; ++i) source.sessions.push_back(session(12 - i, i));

    HistoryQualityController controller(std::move(owned));
    const auto gen = controller.request_history(HistoryRangePreset::Last24Hours, 0);
    HistoryViewData page1;
    check(controller.wait_take_history(page1, 5000ms), "history result timeout");
    check(page1.generation == gen && page1.error.empty() && !page1.cancelled,
          "history result metadata mismatch");
    check(page1.sessions.size() == history_session_page_size && page1.sessions_has_more,
          "first session page must be bounded");
    check(page1.from_utc && page1.to_utc && *page1.to_utc == anchor &&
              *page1.to_utc - *page1.from_utc == 24h,
          "history range bounds mismatch");
    check(page1.chart.bucket_start_utc.size() == history_chart_buckets &&
              page1.chart.attempts.size() == history_chart_buckets &&
              page1.chart.packet_loss_percent.size() == history_chart_buckets,
          "chart bucket count mismatch");
    std::uint64_t total_attempts = 0;
    for (auto count : page1.chart.attempts) total_attempts += count;
    check(total_attempts == 1205 && page1.samples_scanned == 1205,
          "chart attempts or scanned samples mismatch");
    check(page1.chart.latency_series.size() == 2, "latency series missing");
    bool has_latency = false;
    for (const auto& series : page1.chart.latency_series) {
        for (const auto& value : series.average_latency_ms) {
            if (value) has_latency = true;
        }
    }
    check(has_latency, "latency series has no values");
    {
        std::lock_guard lock(source.mutex);
        check(source.page_queries.size() == 3, "expected three bounded sample pages");
        check(source.page_queries[0].offset == 0 && source.page_queries[1].offset == 500 &&
                  source.page_queries[2].offset == 1000 &&
                  source.page_queries[0].limit <= max_history_page_size,
              "sample pagination offsets/limit mismatch");
        check(source.session_queries.size() == 1 &&
                  source.session_queries[0].limit == history_session_page_size,
              "session query bound mismatch");
    }

    const auto gen2 = controller.request_history(HistoryRangePreset::Last24Hours, 8);
    HistoryViewData page2;
    check(controller.wait_take_history(page2, 5000ms), "second session page timeout");
    check(page2.generation == gen2 && page2.session_offset == 8 && page2.sessions.size() == 4 &&
              !page2.sessions_has_more,
          "second session page mismatch");
    controller.stop();
}

void test_paginated_history_page_bound_and_cancellation() {
    auto owned = std::make_unique<FakeSource>();
    FakeSource& source = *owned;
    const auto anchor = utc(16, 12);
    source.samples.push_back(sample("a", anchor, ProbeStatus::Success, 15ms));
    source.samples.push_back(sample("b", anchor - 1min, ProbeStatus::Timeout, std::nullopt));
    check(source.samples.size() == 2, "fixture size mismatch");

    // Cancellation of an in-flight query produces no result.
    source.slow_once.store(true);
    HistoryQualityController controller(std::move(owned));
    const auto generation = controller.request_history(HistoryRangePreset::All, 0);
    check(generation == 1, "first generation mismatch");
    check(wait_until([&] { return source.entered.load(); }), "slow query did not start");
    controller.cancel_all();
    check(wait_until([&] { return controller.pending_count() == 0; }), "cancelled query left pending work");
    HistoryViewData cancelled;
    check(!controller.wait_take_history(cancelled, 20ms), "cancelled query published a result");
    check(controller.stale_results_dropped() >= 1, "cancelled query was not counted as stale");

    // A stale result is rejected even when the source ignores cancellation.
    source.entered.store(false);
    source.slow_once.store(true);
    source.slow_ignores_cancel = true;
    const auto stale_gen = controller.request_history(HistoryRangePreset::All, 0);
    check(wait_until([&] { return source.entered.load(); }), "slow stale query did not start");
    const auto fresh_gen = controller.request_history(HistoryRangePreset::Last24Hours, 0);
    check(fresh_gen == stale_gen + 1 && controller.latest_generation() == fresh_gen,
          "new request must replace generation");
    HistoryViewData fresh;
    check(controller.wait_take_history(fresh, 5000ms), "fresh result timeout");
    check(fresh.generation == fresh_gen && fresh.range == HistoryRangePreset::Last24Hours &&
              fresh.samples_scanned == 2,
          "only the fresh result may be published");
    check(controller.stale_results_dropped() >= 2, "stale result was not recorded");
    check(!controller.try_take_history().has_value(), "stale result leaked into UI slot");
    controller.stop();
}

void test_quality_presentation_and_streaming_accumulator() {
    const auto anchor = utc(16, 12);
    std::vector<AnalysisSample> samples;
    auto add_analysis = [&](const char* target, std::chrono::system_clock::time_point at,
                            ProbeStatus status, std::optional<std::chrono::milliseconds> latency) {
        AnalysisSample item;
        item.target_id = target;
        item.completed_utc = at;
        item.status = status;
        if (latency) item.latency = std::chrono::duration_cast<std::chrono::nanoseconds>(*latency);
        samples.push_back(std::move(item));
    };
    // Local hour 14:00 on two local days inside the inclusive 24h window.
    for (int i = 0; i < 4; ++i) add_analysis("a", utc(15, 12), ProbeStatus::Timeout, std::nullopt);
    for (int i = 0; i < 4; ++i) add_analysis("a", utc(16, 12), ProbeStatus::Timeout, std::nullopt);
    // Good hour with successes so the period is sufficient.
    for (int i = 0; i < 20; ++i) add_analysis("a", utc(15, 15), ProbeStatus::Success, 50ms);
    // Previous window successes for the comparison table.
    for (int i = 0; i < 4; ++i) add_analysis("a", utc(14, 15), ProbeStatus::Success, 20ms);

    QualityAnalysisConfig config;
    config.period = 24h;
    const auto batch = analyze_quality(samples, config, plus_two);
    QualityAnalysisAccumulator accumulator(anchor, config, plus_two);
    for (const auto& item : samples) accumulator.add(item);
    const auto streamed = accumulator.finish();
    check(batch.current_overall.attempts == streamed.current_overall.attempts &&
              batch.current_overall.successes == streamed.current_overall.successes &&
              batch.previous_overall.attempts == streamed.previous_overall.attempts &&
              batch.overall_hourly[14].status == streamed.overall_hourly[14].status,
          "streaming accumulator diverged from batch analysis");

    const auto presentation = build_quality_presentation(streamed);
    check(presentation.has_samples && presentation.history_sufficient,
          "sufficient history flag mismatch");
    check(presentation.recommendation.rfind("Sufficient history", 0) == 0,
          "recommendation text mismatch");
    check(presentation.hourly[14].status == QualityStatus::RecurringPoor &&
              presentation.hourly[14].status_text == "Recurring poor" &&
              presentation.hourly[17].status == QualityStatus::Good,
          "hourly classifications mismatch");
    check(presentation.recurring_poor_hours.size() == 1 &&
              presentation.recurring_poor_hours[0] == "14:00" &&
              presentation.poor_hours.size() == 1 &&
              presentation.poor_hours[0] == "14:00 (Recurring poor)",
          "recurring poor period presentation mismatch");
    bool found_loss = false;
    bool found_latency = false;
    for (const auto& row : presentation.comparison) {
        if (row.metric == "Packet loss") {
            found_loss = row.current == "28.57%" && row.previous == "0.00%" &&
                         row.change == "+28.57 pp";
        }
        if (row.metric == "Avg latency") {
            found_latency = row.current == "50.00 ms" && row.previous == "20.00 ms" &&
                            row.change == "+30.00 ms";
        }
    }
    check(found_loss && found_latency, "current-vs-previous comparison rows mismatch");
    check(presentation.comparison.size() == 6, "comparison row count mismatch");

    // The controller returns the same presentation data via bounded paging.
    auto source = std::make_unique<FakeSource>();
    source->samples = {
        sample("a", utc(15, 12), ProbeStatus::Timeout, std::nullopt),
        sample("a", utc(15, 12), ProbeStatus::Timeout, std::nullopt),
        sample("a", utc(16, 12), ProbeStatus::Timeout, std::nullopt),
        sample("a", utc(16, 12), ProbeStatus::Timeout, std::nullopt),
        sample("a", utc(15, 15), ProbeStatus::Success, 50ms),
    };
    HistoryQualityController controller(std::move(source), plus_two);
    const auto gen = controller.request_quality(QualityPeriodPreset::Last24Hours);
    QualityViewData quality;
    check(controller.wait_take_quality(quality, 5000ms), "quality result timeout");
    check(quality.generation == gen && quality.error.empty() && quality.period == QualityPeriodPreset::Last24Hours &&
              quality.result.has_samples && quality.result.current_overall.attempts == 5 &&
              quality.result.overall_hourly[14].status == QualityStatus::RecurringPoor,
          "controller quality result mismatch");
    controller.stop();
}

void test_real_reader_sessions_bounds_and_read_only_controller() {
    const fs::path dir = "history-quality-test-" +
                         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    check(fs::create_directory(dir), "scratch directory already exists");
    struct Cleanup {
        fs::path path;
        ~Cleanup() {
            std::error_code ignored;
            fs::remove_all(path, ignored);
        }
    } cleanup{dir};
    const auto db = dir / "history.db";
    std::chrono::system_clock::time_point at;
    {
        SqliteCycleSink sink(db);
        at = std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
        const auto targets = sink.load_targets().list();
        check(targets.size() == 2, "default target fixture mismatch");
        CycleEvent event;
        event.cycle_id = 1;
        event.completed_at = std::chrono::steady_clock::time_point{std::chrono::seconds{1}};
        event.completed_utc = at;
        event.outcomes.push_back({targets[0], ProbeResult{targets[0].ipv4, ProbeStatus::Success, 12ms}});
        event.outcomes.push_back({targets[1], ProbeResult{targets[1].ipv4, ProbeStatus::Timeout, std::nullopt}});
        check(sink.deliver(event), "cannot store fixture cycle");
        check(sink.close_session(), "cannot close fixture session");
    }

    HistoryReader reader(db);
    const auto bounds = reader.load_time_bounds();
    check(bounds.earliest_utc && bounds.latest_utc && *bounds.earliest_utc == at &&
              *bounds.latest_utc == at,
          "reader time bounds mismatch");
    HistorySessionQuery session_query;
    session_query.limit = 1;
    const auto sessions = reader.load_sessions(session_query);
    check(sessions.sessions.size() == 1 && sessions.sessions[0].state == HistorySessionState::Clean &&
              sessions.sessions[0].ended_utc,
          "reader session query mismatch");
    check(sessions.sessions[0].started_utc <= *sessions.sessions[0].ended_utc,
          "reader session start/end mismatch");

    HistoryQualityController controller(db, plus_two);
    const auto gen = controller.request_history(HistoryRangePreset::All, 0);
    HistoryViewData history;
    check(controller.wait_take_history(history, 5000ms), "real history result timeout");
    check(history.generation == gen && history.error.empty() &&
              history.sessions.size() == 1 && history.samples_scanned == 2,
          "real reader history metadata mismatch");
    check(history.chart.attempts.size() == 1 && history.chart.attempts[0] == 2 &&
              std::abs(history.chart.packet_loss_percent[0] - 50.0) < 0.01,
          "real reader history chart mismatch");
    const auto qgen = controller.request_quality(QualityPeriodPreset::Last24Hours);
    QualityViewData quality;
    check(controller.wait_take_quality(quality, 5000ms), "real quality result timeout");
    check(quality.generation == qgen && quality.error.empty() && quality.result.has_samples &&
              quality.result.current_overall.attempts == 2 &&
              quality.result.current_overall.successes == 1,
          "real reader quality controller mismatch");
    controller.stop();

    // Session classification: only the caller's own live session may be
    // Active; other rows without an end timestamp are Unfinished.
    {
        sqlite3* raw = nullptr;
        check(sqlite3_open_v2(db.string().c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK,
              "cannot open raw history database");
        const auto ms = [](std::chrono::system_clock::time_point point) {
            return std::chrono::duration_cast<std::chrono::milliseconds>(point.time_since_epoch()).count();
        };
        const auto live_start = at - std::chrono::hours{2};
        const auto old_start = at - std::chrono::hours{3};
        const auto old_end = at - std::chrono::hours{2} - std::chrono::minutes{30};
        const std::string sql =
            "INSERT INTO app_sessions(id, start_utc_ms, end_utc_ms, clean) VALUES"
            "(2, " + std::to_string(ms(live_start)) + ", NULL, 1),"
            "(3, " + std::to_string(ms(old_start)) + ", " + std::to_string(ms(old_end)) + ", 0)";
        check(sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK,
              "cannot insert session fixtures");
        sqlite3_close(raw);
    }
    {
        HistorySessionQuery query;
        query.from_utc = at - std::chrono::hours{10};
        query.limit = 10;
        const auto owned = reader.load_sessions(query);
        check(owned.sessions.size() == 3, "expected three sessions");
        check(owned.sessions[0].id == 1 && owned.sessions[0].state == HistorySessionState::Clean,
              "clean session classification mismatch");
        check(owned.sessions[1].id == 2 && owned.sessions[1].state == HistorySessionState::Unfinished &&
                  !owned.sessions[1].ended_utc,
              "unowned unfinished session must not be active");
        check(owned.sessions[2].id == 3 && owned.sessions[2].state == HistorySessionState::Unclean &&
                  owned.sessions[2].ended_utc,
              "unclean session classification mismatch");

        query.owner_session_id = 2;
        const auto active = reader.load_sessions(query);
        check(active.sessions.size() == 3 &&
                  active.sessions[1].state == HistorySessionState::Active &&
                  active.sessions[0].state == HistorySessionState::Clean &&
                  active.sessions[2].state == HistorySessionState::Unclean,
              "owner session must be the only active row");

        query.owner_session_id = 1;
        const auto other_owner = reader.load_sessions(query);
        check(other_owner.sessions[1].state == HistorySessionState::Unfinished,
              "another row's unfinished session was marked active");
    }
    {
        HistoryQualityController second(db, plus_two);
        const auto owned_gen = second.request_history(HistoryRangePreset::Last24Hours, 0, 2);
        HistoryViewData owned_view;
        check(second.wait_take_history(owned_view, 5000ms), "owner history result timeout");
        check(owned_view.generation == owned_gen && owned_view.error.empty() &&
                  owned_view.sessions.size() == 3 &&
                  owned_view.sessions[1].state == HistorySessionState::Active &&
                  owned_view.sessions[2].state == HistorySessionState::Unclean,
              "controller did not pass owner session id through");
        const auto unknown_gen = second.request_history(HistoryRangePreset::Last24Hours, 0, 0);
        HistoryViewData unknown_view;
        check(second.wait_take_history(unknown_view, 5000ms), "unknown-owner history result timeout");
        check(unknown_view.generation == unknown_gen && unknown_view.sessions.size() == 3 &&
                  unknown_view.sessions[1].state == HistorySessionState::Unfinished,
              "unknown owner must report unfinished rows honestly");
        second.stop();
    }
}

void test_targets_truncated_and_owner_passthrough() {
    auto owned = std::make_unique<FakeSource>();
    FakeSource& source = *owned;
    const auto anchor = utc(16, 12);
    for (int i = 0; i < 10; ++i) {
        source.samples.push_back(sample("target-" + std::to_string(i), anchor - std::chrono::minutes{i},
                                        ProbeStatus::Success, std::chrono::milliseconds{20 + i}));
    }
    HistoryQualityController controller(std::move(owned));
    const auto gen = controller.request_history(HistoryRangePreset::Last24Hours, 0, 42);
    HistoryViewData page;
    check(controller.wait_take_history(page, 5000ms), "truncated history result timeout");
    check(page.generation == gen && page.error.empty(), "truncated history metadata mismatch");
    check(page.chart.targets_truncated && page.chart.latency_series.size() == history_max_chart_targets,
          "chart did not report/bound truncated targets");
    {
        std::lock_guard lock(source.mutex);
        check(!source.session_queries.empty() && source.session_queries[0].owner_session_id == 42,
              "owner session id was not passed to the session query");
    }
    controller.stop();
}

void test_target_history_filter() {
    auto owned = std::make_unique<FakeSource>();
    FakeSource& source = *owned;
    const auto anchor = utc(16, 12);
    source.samples.push_back(sample("a", anchor, ProbeStatus::Success, 10ms));
    source.samples.push_back(sample("a", anchor - 1min, ProbeStatus::Timeout, std::nullopt));
    source.samples.push_back(sample("b", anchor - 2min, ProbeStatus::Success, 30ms));
    source.samples.push_back(sample("b", anchor - 3min, ProbeStatus::Error, std::nullopt));

    HistoryQualityController controller(std::move(owned));
    const auto filtered_generation = controller.request_history(HistoryRangePreset::Last24Hours, 0, 0, "a");
    HistoryViewData filtered;
    check(controller.wait_take_history(filtered, 5000ms), "target history result timeout");
    check(filtered.generation == filtered_generation && filtered.error.empty() && !filtered.cancelled &&
              filtered.target_id == "a",
          "target history metadata mismatch");
    check(filtered.samples_scanned == 2 && filtered.chart.latency_series.size() == 1 &&
              filtered.chart.latency_series[0].target_id == "a",
          "target filter did not isolate the requested latency series");
    std::uint64_t filtered_attempts = 0;
    std::uint64_t filtered_losses = 0;
    for (std::size_t i = 0; i < filtered.chart.attempts.size(); ++i) {
        filtered_attempts += filtered.chart.attempts[i];
        if (filtered.chart.attempts[i] > 0) {
            filtered_losses += static_cast<std::uint64_t>(
                filtered.chart.packet_loss_percent[i] * filtered.chart.attempts[i] / 100.0 + 0.5);
        }
    }
    check(filtered_attempts == 2 && filtered_losses == 1,
          "target filter did not isolate attempts and packet loss");

    const auto all_generation = controller.request_history(HistoryRangePreset::Last24Hours, 0);
    HistoryViewData all;
    check(controller.wait_take_history(all, 5000ms), "all-target history result timeout");
    check(all.generation == all_generation && all.error.empty() && all.target_id.empty() &&
              all.samples_scanned == 4 && all.chart.latency_series.size() == 2,
          "default history behavior changed when target_id was omitted");
    controller.stop();
}
}

int main() {
    try {
        test_paginated_history_and_chart_bounds();
        test_paginated_history_page_bound_and_cancellation();
        test_quality_presentation_and_streaming_accumulator();
        test_real_reader_sessions_bounds_and_read_only_controller();
        test_targets_truncated_and_owner_passthrough();
        test_target_history_filter();
    } catch (const std::exception& error) {
        std::cerr << "history quality test failed: " << error.what() << '\n';
        return 1;
    }
    std::cout << "history quality tests passed\n";
    return 0;
}
