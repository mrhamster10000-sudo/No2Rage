#include "mnm/app/connection_info_controller.hpp"

#include <exception>
#include <stdexcept>
#include <utility>

namespace mnm {
ConnectionInfoController::ConnectionInfoController(
    std::unique_ptr<ConnectionLookupProvider> provider, std::function<void()> notify,
    std::function<Clock::time_point()> now)
    : provider_(std::move(provider)), notify_(std::move(notify)), now_(std::move(now)) {
    if (!provider_) throw std::invalid_argument("connection controller requires a provider");
    if (!now_) now_ = [] { return Clock::now(); };
    worker_ = std::thread(&ConnectionInfoController::worker_main, this);
}

ConnectionInfoController::~ConnectionInfoController() {
    stop();
}

std::uint64_t ConnectionInfoController::request(bool force_refresh) {
    bool notify_now = false;
    std::uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_) throw std::logic_error("connection controller is stopped");

        if (!force_refresh && has_cache_) {
            generation = ++latest_generation_;
            pending_.reset();
            ConnectionInfoUpdate update = cache_;
            update.generation = generation;
            update.from_cache = true;
            result_ = std::move(update);
            has_result_ = true;
            notify_now = true;
        } else if (!force_refresh && (pending_.has_value() || active_)) {
            // A lookup is already running or queued; do not duplicate it.
            return latest_generation_;
        } else {
            generation = ++latest_generation_;
            pending_ = Job{generation};
        }
    }
    if (notify_now) {
        result_cv_.notify_all();
        if (notify_) notify_();
        return generation;
    }
    job_cv_.notify_one();
    return generation;
}

void ConnectionInfoController::stop() noexcept {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_) return;
        stopped_ = true;
        pending_.reset();
    }
    job_cv_.notify_all();
    result_cv_.notify_all();
    if (worker_.joinable()) {
        if (worker_.get_id() == std::this_thread::get_id()) {
            worker_.detach();
        } else {
            worker_.join();
        }
    }
}

std::optional<ConnectionInfoUpdate> ConnectionInfoController::try_take() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!has_result_) return std::nullopt;
    ConnectionInfoUpdate update = std::move(result_);
    result_ = ConnectionInfoUpdate{};
    has_result_ = false;
    return update;
}

bool ConnectionInfoController::wait_take(ConnectionInfoUpdate& out,
                                         std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!result_cv_.wait_for(lock, timeout, [this] { return has_result_ || stopped_; })) {
        return false;
    }
    if (!has_result_) return false;
    out = std::move(result_);
    result_ = ConnectionInfoUpdate{};
    has_result_ = false;
    return true;
}

std::uint64_t ConnectionInfoController::latest_generation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return latest_generation_;
}

std::size_t ConnectionInfoController::stale_results_dropped() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stale_results_dropped_;
}

int ConnectionInfoController::provider_calls() const noexcept {
    return provider_calls_.load(std::memory_order_relaxed);
}

void ConnectionInfoController::worker_main() {
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            job_cv_.wait(lock, [this] { return stopped_ || pending_.has_value(); });
            if (stopped_) return;
            job = *pending_;
            pending_.reset();
            active_ = true;
        }

        ConnectionLookupResult result;
        try {
            result = provider_->lookup();
            provider_calls_.fetch_add(1, std::memory_order_relaxed);
        } catch (const std::exception& exception) {
            result = ConnectionLookupResult{};
            result.ok = false;
            result.error = std::string("Connection lookup failed: ") + exception.what();
        } catch (...) {
            result = ConnectionLookupResult{};
            result.ok = false;
            result.error = "Connection lookup failed unexpectedly.";
        }

        ConnectionInfoUpdate update;
        update.generation = job.generation;
        update.result = std::move(result);
        update.completed_at = now_();

        bool publish = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            active_ = false;
            if (stopped_ || job.generation != latest_generation_) {
                ++stale_results_dropped_;
            } else {
                if (update.result.ok) {
                    cache_ = update;
                    has_cache_ = true;
                }
                result_ = update;
                has_result_ = true;
                publish = true;
            }
        }
        if (publish) {
            result_cv_.notify_all();
            if (notify_) notify_();
        }
    }
}
}  // namespace mnm
