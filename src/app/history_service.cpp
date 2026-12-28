#include "mnm/app/history_service.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

namespace mnm {
namespace {
void validate_query(const HistoryQuery& query) {
    if (query.limit == 0 || query.limit > max_history_page_size)
        throw std::invalid_argument("history page limit must be between 1 and " +
                                    std::to_string(max_history_page_size));
    if (query.offset > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max()))
        throw std::invalid_argument("history page offset is out of range");
    if (query.from_utc && query.to_utc && *query.from_utc > *query.to_utc)
        throw std::invalid_argument("history time range is reversed");
}
}

struct HistoryService::Impl {
    struct Pending {
        HistoryRequestId id = 0;
        HistoryQuery query;
        bool cancelled = false;
    };

    explicit Impl(std::unique_ptr<HistorySource> source) : source(std::move(source)) {
        if (!this->source) throw std::invalid_argument("history source cannot be null");
        worker = std::thread([this] { run(); });
    }

    ~Impl() { stop(); }

    HistoryRequestId submit(HistoryQuery query) {
        validate_query(query);
        std::lock_guard lock(mutex);
        if (stopping.load(std::memory_order_acquire))
            throw std::logic_error("history service is stopped");
        const HistoryRequestId id = ++next_id;
        queue.push_back(Pending{id, std::move(query), false});
        cv.notify_all();
        return id;
    }

    bool cancel(HistoryRequestId request_id) {
        std::lock_guard lock(mutex);
        if (active_id == request_id && active_id != 0) {
            return !active_cancelled.exchange(true, std::memory_order_acq_rel);
        }
        for (auto& entry : queue) {
            if (entry.id == request_id) {
                if (entry.cancelled) return false;
                entry.cancelled = true;
                return true;
            }
        }
        return false;
    }

    std::size_t cancel_all() {
        std::lock_guard lock(mutex);
        std::size_t count = 0;
        if (active_id != 0 && !active_cancelled.exchange(true, std::memory_order_acq_rel)) ++count;
        for (auto& entry : queue) {
            if (!entry.cancelled) {
                entry.cancelled = true;
                ++count;
            }
        }
        return count;
    }

    std::optional<HistoryResult> try_take() {
        std::lock_guard lock(mutex);
        if (results.empty()) return std::nullopt;
        HistoryResult result = std::move(results.front());
        results.pop_front();
        return result;
    }

    bool wait_take(HistoryResult& out, std::chrono::milliseconds timeout) {
        if (timeout < std::chrono::milliseconds::zero()) timeout = std::chrono::milliseconds::zero();
        std::unique_lock lock(mutex);
        if (!result_cv.wait_for(lock, timeout, [&] { return !results.empty(); })) return false;
        out = std::move(results.front());
        results.pop_front();
        return true;
    }

    std::size_t pending_count() const {
        std::lock_guard lock(mutex);
        return queue.size() + (active_id != 0 ? 1U : 0U);
    }

    void request_stop() {
        {
            std::lock_guard lock(mutex);
            if (stopped) return;
            stopping.store(true, std::memory_order_release);
            active_cancelled.store(true, std::memory_order_release);
            for (auto& entry : queue) entry.cancelled = true;
        }
        cv.notify_all();
    }

    void stop() noexcept {
        // Called from the worker itself (for example by a HistorySource
        // calling stop()): request cancellation and leave the join for a
        // later external stop(). Checking worker_id before join_mutex avoids
        // deadlocking against an external stop() that is already joining.
        if (worker_id.load(std::memory_order_acquire) == std::this_thread::get_id()) {
            request_stop();
            return;
        }
        std::lock_guard join_lock(join_mutex);
        request_stop();
        if (worker.joinable()) {
            if (worker_id.load(std::memory_order_acquire) == std::this_thread::get_id()) return;
            worker.join();
        }
        std::lock_guard lock(mutex);
        stopped = true;
        queue.clear();
        result_cv.notify_all();
    }

    void run() {
        worker_id.store(std::this_thread::get_id(), std::memory_order_release);
        struct ClearWorkerId {
            Impl& impl;
            ~ClearWorkerId() { impl.worker_id.store(std::thread::id{}, std::memory_order_release); }
        } clear{*this};
        for (;;) {
            Pending pending;
            {
                std::unique_lock lock(mutex);
                cv.wait(lock, [&] {
                    return stopping.load(std::memory_order_acquire) || !queue.empty();
                });
                if (stopping.load(std::memory_order_acquire)) break;
                pending = std::move(queue.front());
                queue.pop_front();
                active_id = pending.id;
                active_cancelled.store(pending.cancelled, std::memory_order_release);
            }

            HistoryResult result;
            result.request_id = pending.id;
            result.page.offset = pending.query.offset;
            result.page.limit = pending.query.limit;
            const auto cancel_requested = [&] {
                return active_cancelled.load(std::memory_order_acquire) ||
                       stopping.load(std::memory_order_acquire);
            };
            if (cancel_requested()) {
                result.cancelled = true;
            } else {
                try {
                    result.page = source->load_page(pending.query, cancel_requested);
                    if (result.page.cancelled) result.cancelled = true;
                } catch (const std::exception& e) {
                    result.error = e.what();
                } catch (...) {
                    result.error = "unknown history error";
                }
            }

            {
                std::lock_guard lock(mutex);
                // Recheck cancellation under the same mutex cancel() uses, so a
                // request cancelled while load_page was finishing is reported as
                // cancelled and a late cancel() returns false.
                const bool cancelled = active_cancelled.load(std::memory_order_acquire) ||
                                       stopping.load(std::memory_order_acquire);
                active_id = 0;
                active_cancelled.store(false, std::memory_order_release);
                if (cancelled) {
                    result.cancelled = true;
                    result.page.samples.clear();
                    result.page.has_more = false;
                }
                if (stopping.load(std::memory_order_acquire)) continue;
                results.push_back(std::move(result));
            }
            result_cv.notify_all();
        }
    }

    std::unique_ptr<HistorySource> source;
    mutable std::mutex mutex;
    std::mutex join_mutex;
    std::condition_variable cv;
    std::condition_variable result_cv;
    std::deque<Pending> queue;
    std::deque<HistoryResult> results;
    HistoryRequestId next_id = 0;
    HistoryRequestId active_id = 0;
    std::atomic<bool> active_cancelled{false};
    std::atomic<bool> stopping{false};
    std::atomic<std::thread::id> worker_id{};
    bool stopped = false;
    std::thread worker;
};

HistoryService::HistoryService(const std::filesystem::path& file, std::chrono::milliseconds busy_timeout)
    : HistoryService(std::make_unique<HistoryReader>(file, busy_timeout)) {}

HistoryService::HistoryService(std::unique_ptr<HistorySource> source)
    : impl_(std::make_unique<Impl>(std::move(source))) {}

HistoryService::~HistoryService() {
    if (impl_) impl_->stop();
}

HistoryRequestId HistoryService::submit(HistoryQuery query) {
    return impl_->submit(std::move(query));
}

bool HistoryService::cancel(HistoryRequestId request_id) {
    return impl_->cancel(request_id);
}

std::size_t HistoryService::cancel_all() {
    return impl_->cancel_all();
}

std::optional<HistoryResult> HistoryService::try_take() {
    return impl_->try_take();
}

bool HistoryService::wait_take(HistoryResult& out, std::chrono::milliseconds timeout) {
    return impl_->wait_take(out, timeout);
}

std::size_t HistoryService::pending_count() const {
    return impl_->pending_count();
}

void HistoryService::stop() noexcept {
    if (impl_) impl_->stop();
}
}
