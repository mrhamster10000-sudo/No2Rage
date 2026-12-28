#include "mnm/app/history_service.hpp"
#include "mnm/infrastructure/sqlite_cycle_sink.hpp"

#include <sqlite3.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace mnm;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

constexpr auto wait_limit = std::chrono::seconds{5};

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

struct Scratch {
    fs::path dir = "history-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    Scratch() { check(fs::create_directory(dir), "scratch directory already exists"); }
    ~Scratch() {
        std::error_code ignored;
        fs::remove_all(dir, ignored);
    }
};

struct RawDb {
    sqlite3* db = nullptr;
    RawDb(const fs::path& file, int flags) {
        check(sqlite3_open_v2(file.string().c_str(), &db, flags, nullptr) == SQLITE_OK, "cannot open raw database");
    }
    ~RawDb() {
        if (db) sqlite3_close(db);
    }
    RawDb(const RawDb&) = delete;
    RawDb& operator=(const RawDb&) = delete;

    void exec(const char* sql) {
        char* message = nullptr;
        const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &message);
        const std::string error = message ? message : "raw SQL failed";
        sqlite3_free(message);
        if (rc != SQLITE_OK) throw std::runtime_error(error);
    }
    int scalar(const char* sql) {
        sqlite3_stmt* stmt = nullptr;
        check(sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK, "raw prepare failed");
        const int rc = sqlite3_step(stmt);
        const int result = rc == SQLITE_ROW ? sqlite3_column_int(stmt, 0) : -1;
        sqlite3_finalize(stmt);
        check(rc == SQLITE_ROW, "raw scalar failed");
        return result;
    }
};

template <class Exception, class Function>
void expect_throws(Function&& function, const char* why) {
    bool threw = false;
    try {
        function();
    } catch (const Exception&) {
        threw = true;
    }
    check(threw, why);
}

std::chrono::system_clock::time_point utc_at(int hour, int minute = 0) {
    const std::chrono::year_month_day date{std::chrono::year{2025}, std::chrono::month{1},
                                           std::chrono::day{15}};
    return std::chrono::system_clock::time_point{std::chrono::sys_days{date} +
                                                 std::chrono::hours{hour} +
                                                 std::chrono::minutes{minute}};
}

HistoryResult take(HistoryService& service, std::chrono::milliseconds timeout = wait_limit) {
    HistoryResult result;
    check(service.wait_take(result, timeout), "timed out waiting for history result");
    return result;
}

class ControlledSource final : public HistorySource {
public:
    HistoryPage load_page(const HistoryQuery& query, const std::function<bool()>& cancelled) const override {
        const std::string id = query.target_id.value_or("all");
        {
            std::lock_guard lock(mutex);
            ++calls;
            queries.push_back(query);
            cv.notify_all();
        }
        if (id == "slow") {
            while (!(cancelled && cancelled())) {
                std::unique_lock lock(mutex);
                cv.wait_for(lock, 1ms);
            }
            HistoryPage page;
            page.offset = query.offset;
            page.limit = query.limit;
            page.cancelled = true;
            return page;
        }
        if (id == "fail") throw std::runtime_error("source failed");
        HistoryPage page;
        page.offset = query.offset;
        page.limit = query.limit;
        StoredHistorySample sample;
        sample.target_id = id;
        sample.completed_utc = std::chrono::system_clock::time_point{std::chrono::seconds{calls}};
        sample.status = ProbeStatus::Success;
        sample.latency = 1ms;
        page.samples.push_back(std::move(sample));
        return page;
    }

    HistorySessionPage load_sessions(const HistorySessionQuery& query,
                                     const std::function<bool()>&) const override {
        HistorySessionPage page;
        page.offset = query.offset;
        page.limit = query.limit;
        return page;
    }

    HistoryTimeBounds load_time_bounds(const std::function<bool()>&) const override {
        return {};
    }

    bool wait_for_calls(int count) const {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, wait_limit, [&] { return calls >= count; });
    }

    mutable std::mutex mutex;
    mutable std::condition_variable cv;
    mutable int calls = 0;
    mutable std::vector<HistoryQuery> queries;
};

void test_bounded_paginated_read_only_history() {
    Scratch scratch;
    const auto db = scratch.dir / "history.db";
    const Target a{"A", "Alpha", "192.0.2.1"};
    const Target b{"B", "Beta", "192.0.2.2"};
    {
        SqliteCycleSink sink(db);
        for (const auto& target : sink.load_targets().list()) {
            check(sink.remove_target(target.id), "cannot remove default target");
        }
        sink.add_target(a);
        sink.add_target(b);
        for (int i = 0; i < 3; ++i) {
            const auto at = utc_at(10 + i);
            CycleEvent event;
            event.cycle_id = static_cast<CycleId>(i + 1);
            event.completed_at = std::chrono::steady_clock::time_point{std::chrono::seconds{i + 1}};
            event.completed_utc = at;
            event.outcomes.push_back({a, ProbeResult{a.ipv4, ProbeStatus::Success, 10ms + 1ms * i}});
            event.outcomes.push_back({b, ProbeResult{b.ipv4, ProbeStatus::Success, 20ms + 1ms * i}});
            check(sink.deliver(event), "cannot store fixture cycle");
        }
        check(sink.close_session(), "cannot close fixture session");
    }

    HistoryService service(db);
    check(service.pending_count() == 0, "new service should have no pending work");
    {
        HistoryResult timeout_result;
        check(!service.wait_take(timeout_result, 5ms), "empty service wait should time out");
        check(!service.try_take().has_value(), "empty service try_take should be empty");
    }

    HistoryQuery first;
    first.limit = 2;
    const auto id1 = service.submit(first);
    HistoryQuery second;
    second.limit = 2;
    second.offset = 2;
    const auto id2 = service.submit(second);
    HistoryQuery third;
    third.limit = 2;
    third.offset = 4;
    const auto id3 = service.submit(third);
    check(id1 == 1 && id2 == 2 && id3 == 3, "request IDs must be monotonic");

    const auto r1 = take(service);
    check(r1.request_id == id1 && r1.ok() && r1.page.offset == 0 && r1.page.limit == 2 &&
              r1.page.samples.size() == 2 && r1.page.has_more && !r1.page.cancelled,
          "first page metadata mismatch");
    check(r1.page.samples[0].target_id == "A" && r1.page.samples[0].completed_utc == utc_at(10) &&
              r1.page.samples[1].target_id == "B" && r1.page.samples[1].completed_utc == utc_at(10),
          "first page ordering mismatch");
    const auto r2 = take(service);
    check(r2.request_id == id2 && r2.ok() && r2.page.samples.size() == 2 && r2.page.has_more &&
              r2.page.samples[0].completed_utc == utc_at(11) && r2.page.samples[1].target_id == "B",
          "second page mismatch");
    const auto r3 = take(service);
    check(r3.request_id == id3 && r3.ok() && r3.page.samples.size() == 2 && !r3.page.has_more &&
              r3.page.samples[0].completed_utc == utc_at(12) && r3.page.samples[1].latency == 22ms,
          "third page mismatch");

    HistoryQuery by_target;
    by_target.target_id = "A";
    by_target.limit = 10;
    const auto target_id = service.submit(by_target);
    const auto by_target_result = take(service);
    check(by_target_result.request_id == target_id && by_target_result.ok() &&
              by_target_result.page.samples.size() == 3 && !by_target_result.page.has_more,
          "target filter page mismatch");
    for (const auto& sample : by_target_result.page.samples) {
        check(sample.target_id == "A", "target filter leaked another target");
    }

    HistoryQuery by_time;
    by_time.from_utc = utc_at(11);
    by_time.to_utc = utc_at(12);
    by_time.limit = 10;
    const auto time_id = service.submit(by_time);
    const auto by_time_result = take(service);
    check(by_time_result.request_id == time_id && by_time_result.ok() &&
              by_time_result.page.samples.size() == 4 && by_time_result.page.samples.front().completed_utc == utc_at(11) &&
              by_time_result.page.samples.back().completed_utc == utc_at(12) && !by_time_result.page.has_more,
          "inclusive time filter page mismatch");

    HistoryQuery past_end;
    past_end.offset = 99;
    past_end.limit = 2;
    const auto past_id = service.submit(past_end);
    const auto past_result = take(service);
    check(past_result.request_id == past_id && past_result.ok() && past_result.page.samples.empty() &&
              !past_result.page.has_more,
          "page beyond end mismatch");

    HistoryQuery invalid;
    invalid.limit = 0;
    expect_throws<std::invalid_argument>([&] { (void)service.submit(invalid); }, "zero limit must be rejected");
    invalid.limit = max_history_page_size + 1;
    expect_throws<std::invalid_argument>([&] { (void)service.submit(invalid); }, "oversized limit must be rejected");
    HistoryQuery reversed;
    reversed.from_utc = utc_at(12);
    reversed.to_utc = utc_at(11);
    expect_throws<std::invalid_argument>([&] { (void)service.submit(reversed); }, "reversed range must be rejected");

    service.stop();
    check(service.pending_count() == 0, "stopped service still reports pending work");
    expect_throws<std::logic_error>([&] { (void)service.submit(HistoryQuery{}); }, "submit after stop must throw");
    service.stop();

    RawDb verify(db, SQLITE_OPEN_READONLY);
    check(verify.scalar("PRAGMA user_version") == 5, "history service changed schema version");
    check(verify.scalar("SELECT count(*) FROM app_sessions") == 1 &&
              verify.scalar("SELECT count(*) FROM app_sessions WHERE clean=1 AND end_utc_ms IS NOT NULL") == 1,
          "history service changed app sessions");
    check(verify.scalar("SELECT count(*) FROM monitor_cycles") == 3, "history service changed cycles");
    check(verify.scalar("SELECT count(*) FROM probe_results") == 6, "history service changed results");
    check(verify.scalar("SELECT count(*) FROM targets") == 2, "history service changed targets");
}

class SelfStoppingSource final : public HistorySource {
public:
    HistoryPage load_page(const HistoryQuery& query, const std::function<bool()>&) const override {
        ++calls;
        entered.store(true, std::memory_order_release);
        if (service) service->stop();
        HistoryPage page;
        page.offset = query.offset;
        page.limit = query.limit;
        page.cancelled = true;
        return page;
    }

    HistorySessionPage load_sessions(const HistorySessionQuery& query,
                                     const std::function<bool()>&) const override {
        HistorySessionPage page;
        page.offset = query.offset;
        page.limit = query.limit;
        return page;
    }

    HistoryTimeBounds load_time_bounds(const std::function<bool()>&) const override {
        return {};
    }

    mutable std::atomic<int> calls{0};
    mutable std::atomic<bool> entered{false};
    HistoryService* service = nullptr;
};

void test_stop_from_worker_source_does_not_deadlock() {
    auto owned = std::make_unique<SelfStoppingSource>();
    auto* source = owned.get();
    HistoryService service(std::move(owned));
    source->service = &service;

    HistoryQuery query;
    query.limit = 3;
    (void)service.submit(query);
    const auto deadline = std::chrono::steady_clock::now() + wait_limit;
    while (!source->entered.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    check(source->entered.load(std::memory_order_acquire), "self-stopping source did not start");

    // External stop must join without deadlocking against the source's own
    // stop() call on the worker thread.
    service.stop();
    check(service.pending_count() == 0, "self-stop left pending work");
    check(source->calls.load() == 1, "self-stop launched another source call");
    HistoryResult result;
    check(!service.wait_take(result, 5ms), "self-stopped service unexpectedly published a result");
    expect_throws<std::logic_error>([&] { (void)service.submit(query); }, "submit after self-stop must throw");
    service.stop();
}

void test_missing_and_invalid_databases_fail_cleanly() {
    Scratch scratch;
    const auto missing = scratch.dir / "missing.db";
    expect_throws<std::runtime_error>([&] { HistoryService service(missing); },
                                      "missing database must fail to open");
    check(!fs::exists(missing), "history service created a missing database");

    const auto invalid = scratch.dir / "invalid.db";
    {
        RawDb raw(invalid, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
        raw.exec("CREATE TABLE unrelated(x INTEGER)");
    }
    HistoryService service(invalid);
    const auto id = service.submit(HistoryQuery{});
    const auto result = take(service);
    check(result.request_id == id && !result.ok() && !result.cancelled && !result.error.empty(),
          "invalid schema failure not reported");
    check(result.error.find("history query") != std::string::npos || result.error.find("no such table") != std::string::npos,
          "invalid schema error lost context");
    HistoryQuery good;
    good.limit = 1;
    const auto next_id = service.submit(good);
    const auto second = take(service);
    check(second.request_id == next_id && !second.ok(), "worker did not survive a query failure");
    service.stop();
}

void test_cancellation_ordering_and_stop() {
    auto owned = std::make_unique<ControlledSource>();
    auto* source = owned.get();
    HistoryService service(std::move(owned));

    HistoryQuery slow;
    slow.target_id = "slow";
    slow.limit = 5;
    const auto slow_id = service.submit(slow);
    check(source->wait_for_calls(1), "slow source call did not start");

    HistoryQuery queued;
    queued.target_id = "queued";
    queued.limit = 7;
    const auto queued_id = service.submit(queued);
    check(service.cancel(queued_id), "queued cancellation should succeed");
    check(!service.cancel(queued_id), "already-cancelled queued request should return false");
    HistoryQuery fast;
    fast.target_id = "fast";
    fast.limit = 2;
    const auto fast_id = service.submit(fast);
    check(service.cancel(slow_id), "active cancellation should succeed");

    const auto first = take(service);
    check(first.request_id == slow_id && first.cancelled && !first.ok() && first.error.empty() &&
              first.page.samples.empty() && first.page.offset == 0 && first.page.limit == 5,
          "active cancellation result mismatch");
    const auto second = take(service);
    check(second.request_id == queued_id && second.cancelled && second.page.samples.empty() &&
              second.page.limit == 7,
          "queued cancellation result mismatch");
    const auto third = take(service);
    check(third.request_id == fast_id && third.ok() && third.page.samples.size() == 1 &&
              third.page.samples[0].target_id == "fast",
          "query after cancellation failed");
    check(source->calls == 2, "cancelled queued request must not reach the source");
    check(source->queries[1].target_id == "fast", "unexpected source call order");
    check(!service.cancel(slow_id) && !service.cancel(9999), "cancel after completion must return false");
    check(service.pending_count() == 0, "completed queue should be empty");

    // cancel_all marks the active and every queued request, in order.
    const auto all_slow = service.submit(slow);
    check(source->wait_for_calls(3), "second slow call did not start");
    const auto all_q1 = service.submit(queued);
    const auto all_q2 = service.submit(queued);
    check(service.cancel_all() == 3, "cancel_all count mismatch");
    check(service.cancel_all() == 0, "second cancel_all should find nothing pending");
    const auto c1 = take(service);
    const auto c2 = take(service);
    const auto c3 = take(service);
    check(c1.request_id == all_slow && c1.cancelled && c2.request_id == all_q1 && c2.cancelled &&
              c3.request_id == all_q2 && c3.cancelled,
          "cancel_all results mismatch");
    check(source->calls == 3, "cancel_all queued requests should not reach the source");
    check(service.pending_count() == 0, "cancel_all left pending work");

    // Source failures are reported and do not kill the worker.
    HistoryQuery fail;
    fail.target_id = "fail";
    const auto fail_id = service.submit(fail);
    const auto failed = take(service);
    check(failed.request_id == fail_id && !failed.ok() && !failed.cancelled &&
              failed.error == "source failed",
          "source failure result mismatch");
    HistoryQuery ok;
    ok.target_id = "ok";
    const auto ok_id = service.submit(ok);
    const auto ok_result = take(service);
    check(ok_result.request_id == ok_id && ok_result.ok() &&
              ok_result.page.samples[0].target_id == "ok",
          "worker did not recover after source failure");

    // stop() cancels an active query, joins the worker, and is idempotent.
    const auto stop_slow = service.submit(slow);
    check(source->wait_for_calls(6), "stop test slow call did not start");
    service.stop();
    check(service.pending_count() == 0, "stop left queued work");
    HistoryResult after_stop;
    check(!service.wait_take(after_stop, 5ms), "stopped service unexpectedly published a result");
    check(source->calls == 6, "stop launched another source call");
    expect_throws<std::logic_error>([&] { (void)service.submit(ok); }, "submit after stop must throw");
    service.stop();
    (void)stop_slow;
}
}

int main() {
    try {
        test_bounded_paginated_read_only_history();
        test_stop_from_worker_source_does_not_deadlock();
        test_missing_and_invalid_databases_fail_cleanly();
        test_cancellation_ordering_and_stop();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
