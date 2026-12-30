#include "mnm/app/dns_controller.hpp"

#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <utility>

namespace mnm {
namespace {
std::int64_t system_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
}  // namespace

DnsController::DnsController(std::shared_ptr<DnsSystemApi> system,
                             std::shared_ptr<DnsElevationRunner> elevation,
                             std::shared_ptr<DnsFlushRunner> flush,
                             std::shared_ptr<DnsRollbackStore> rollback, std::function<void()> notify,
                             std::function<std::int64_t()> now_ms,
                             std::filesystem::path rollback_path)
    : system_(std::move(system)),
      elevation_(std::move(elevation)),
      flush_(std::move(flush)),
      rollback_(std::move(rollback)),
      rollback_path_(std::move(rollback_path)),
      notify_(std::move(notify)),
      now_ms_(std::move(now_ms)) {
    if (!system_) throw std::invalid_argument("DNS controller requires a system API");
    if (!now_ms_) now_ms_ = system_now_ms;
    if (rollback_ && !rollback_path_.empty()) {
        std::string load_error;
        // A missing file is the normal first-run state. Malformed content is
        // reported through the adapter snapshot so the UI can show it.
        if (!rollback_->load(rollback_path_, &load_error) && !load_error.empty()) {
            state_.adapter.rollback_error =
                "Saved DNS rollback data could not be loaded: " + load_error;
        } else {
            state_.rollback_records = rollback_->records();
        }
    }
    worker_ = std::thread(&DnsController::worker_main, this);
}

DnsController::~DnsController() {
    stop();
}

void DnsController::request_refresh() {
    publish([](DnsManagerSnapshot& state) {
        state.adapter.loading = true;
        state.adapter.error.clear();
    });
    enqueue(Job{JobKind::Refresh, {}, {}, true});
}

void DnsController::request_select_adapter(std::string adapter_guid) {
    publish([&](DnsManagerSnapshot& state) {
        state.adapter.dns_loading = true;
        state.adapter.error.clear();
        state.adapter.selected_guid = adapter_guid;
        state.adapter.current_ipv4.reset();
        state.adapter.current_ipv6.reset();
        state.adapter.ipv4_error.clear();
        state.adapter.ipv6_error.clear();
    });
    enqueue(Job{JobKind::SelectAdapter, std::move(adapter_guid), {}, true});
}

void DnsController::request_apply(DnsApplyPlan plan, bool allow_elevation) {
    publish([](DnsManagerSnapshot& state) {
        state.operation.busy = true;
        state.operation.kind = DnsOperationKind::Apply;
        state.operation.message = "Applying DNS settings...";
        state.operation.error = false;
        state.operation.success = false;
        state.operation.elevation_cancelled = false;
        state.operation.last_apply = DnsApplyReport{};
    });
    Job job;
    job.kind = JobKind::Apply;
    job.plan = std::move(plan);
    job.allow_elevation = allow_elevation;
    enqueue(std::move(job));
}

void DnsController::request_restore_previous(std::string adapter_guid, bool allow_elevation) {
    publish([](DnsManagerSnapshot& state) {
        state.operation.busy = true;
        state.operation.kind = DnsOperationKind::RestorePrevious;
        state.operation.message = "Restoring the previous DNS configuration...";
        state.operation.error = false;
        state.operation.success = false;
        state.operation.elevation_cancelled = false;
        state.operation.last_apply = DnsApplyReport{};
    });
    Job job;
    job.kind = JobKind::RestorePrevious;
    job.guid = std::move(adapter_guid);
    job.allow_elevation = allow_elevation;
    enqueue(std::move(job));
}

void DnsController::request_flush(bool allow_elevation) {
    publish([](DnsManagerSnapshot& state) {
        state.operation.busy = true;
        state.operation.kind = DnsOperationKind::FlushDns;
        state.operation.message = "Flushing the DNS cache...";
        state.operation.error = false;
        state.operation.success = false;
        state.operation.elevation_cancelled = false;
        state.operation.last_flush = DnsFlushResult{};
    });
    Job job;
    job.kind = JobKind::FlushDns;
    job.allow_elevation = allow_elevation;
    enqueue(std::move(job));
}

DnsManagerSnapshot DnsController::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

void DnsController::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_) return;
        stopped_ = true;
        jobs_.clear();
    }
    job_cv_.notify_all();
    if (worker_.joinable()) {
        if (worker_.get_id() == std::this_thread::get_id()) {
            worker_.detach();
        } else {
            worker_.join();
        }
    }
}

void DnsController::enqueue(Job job) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_) return;
        jobs_.push_back(std::move(job));
    }
    job_cv_.notify_one();
}

void DnsController::notify() {
    if (notify_) notify_();
}

void DnsController::publish(std::function<void(DnsManagerSnapshot&)> update) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        update(state_);
    }
    notify();
}

void DnsController::worker_main() {
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            job_cv_.wait(lock, [this] { return stopped_ || !jobs_.empty(); });
            if (stopped_) return;
            job = std::move(jobs_.front());
            jobs_.pop_front();
        }
        switch (job.kind) {
        case JobKind::Refresh:
            execute_refresh(job.guid);
            break;
        case JobKind::SelectAdapter:
            execute_select(job.guid);
            break;
        case JobKind::Apply:
            execute_apply(job.plan, job.allow_elevation);
            break;
        case JobKind::RestorePrevious:
            execute_restore(job.guid, job.allow_elevation);
            break;
        case JobKind::FlushDns:
            execute_flush(job.allow_elevation);
            break;
        }
    }
}

void DnsController::execute_refresh(const std::string& requested_guid) {
    const AdapterListResult listed = system_->list_adapters();
    std::string selected_guid = requested_guid;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (selected_guid.empty()) selected_guid = state_.adapter.selected_guid;
    }
    if (!listed.ok) {
        publish([&](DnsManagerSnapshot& state) {
            state.adapter.loaded = true;
            state.adapter.loading = false;
            state.adapter.error = listed.error.empty() ? "Could not enumerate network adapters."
                                                       : listed.error;
            state.adapter.dns_loading = false;
        });
        return;
    }

    std::vector<NetworkAdapter> adapters = listed.adapters;
    auto exists = [&adapters](const std::string& guid) {
        return !guid.empty() &&
               std::any_of(adapters.begin(), adapters.end(),
                           [&](const NetworkAdapter& adapter) { return adapter.guid == guid; });
    };
    // Never select an adapter automatically. The user must explicitly choose
    // one before any current DNS details are shown or any change is enabled.
    if (!exists(selected_guid)) selected_guid.clear();

    publish([&](DnsManagerSnapshot& state) {
        state.adapter.loaded = true;
        state.adapter.loading = false;
        state.adapter.adapters = adapters;
        state.adapter.selected_guid = selected_guid;
        state.adapter.error.clear();
        state.adapter.dns_loading = !selected_guid.empty();
    });
    read_selected_dns(selected_guid);
}

void DnsController::execute_select(const std::string& guid) {
    read_selected_dns(guid);
}

void DnsController::read_selected_dns(const std::string& guid) {
    if (guid.empty()) {
        publish([](DnsManagerSnapshot& state) {
            state.adapter.dns_loading = false;
            state.adapter.current_ipv4.reset();
            state.adapter.current_ipv6.reset();
        });
        return;
    }
    const DnsProtocolReadResult ipv4 = system_->read_dns(guid, DnsProtocol::Ipv4);
    const DnsProtocolReadResult ipv6 = system_->read_dns(guid, DnsProtocol::Ipv6);
    publish([&](DnsManagerSnapshot& state) {
        state.adapter.dns_loading = false;
        state.adapter.selected_guid = guid;
        state.adapter.current_ipv4 = ipv4.ok ? std::optional<DnsServerConfig>(ipv4.config)
                                             : std::nullopt;
        state.adapter.current_ipv6 = ipv6.ok ? std::optional<DnsServerConfig>(ipv6.config)
                                             : std::nullopt;
        state.adapter.ipv4_error = ipv4.ok ? std::string() : ipv4.error;
        state.adapter.ipv6_error = ipv6.ok ? std::string() : ipv6.error;
    });
}

void DnsController::persist_rollback(std::string& message) {
    if (!rollback_ || rollback_path_.empty()) return;
    std::string save_error;
    if (!rollback_->save(rollback_path_, &save_error)) {
        if (!message.empty()) message += " ";
        message += "Rollback information could not be saved: " + save_error;
    }
}

void DnsController::execute_apply(const DnsApplyPlan& plan, bool allow_elevation) {
    const DnsApplyReport report =
        apply_dns_plan(*system_, elevation_.get(), rollback_.get(), plan, allow_elevation, now_ms_);
    std::string message;
    if (report.ok) {
        message = "DNS settings applied and confirmed by Windows.";
    } else if (report.elevation_cancelled) {
        // A cancel can follow an earlier confirmed protocol or trigger a
        // rollback that itself needs another elevated prompt. Never promise
        // that nothing changed; include the per-protocol outcome instead.
        message = "Elevation was cancelled before the DNS operation completed.";
        if (!report.error.empty()) message += " " + report.error;
    } else if (!report.error.empty()) {
        message = report.error;
    } else {
        message = "The DNS change could not be applied.";
    }
    persist_rollback(message);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        state_.operation.busy = false;
        state_.operation.kind = DnsOperationKind::Apply;
        state_.operation.message = message;
        state_.operation.error = !report.ok;
        state_.operation.success = report.ok;
        state_.operation.elevation_cancelled = report.elevation_cancelled;
        state_.operation.last_apply = report;
        if (rollback_) state_.rollback_records = rollback_->records();
    }
    notify();
    read_selected_dns(plan.adapter_guid);
}

void DnsController::execute_restore(const std::string& guid, bool allow_elevation) {
    const DnsApplyReport report =
        rollback_ ? restore_previous_dns(*system_, elevation_.get(), *rollback_, guid, allow_elevation,
                                         now_ms_)
                  : DnsApplyReport{false, false, false, "No rollback storage is available.", {}};
    std::string message;
    if (report.ok) {
        message = "Previous DNS configuration restored and confirmed by Windows.";
    } else if (report.elevation_cancelled) {
        message = "Elevation was cancelled before the DNS restore completed.";
        if (!report.error.empty()) message += " " + report.error;
    } else if (!report.error.empty()) {
        message = report.error;
    } else {
        message = "The previous DNS configuration could not be restored.";
    }
    persist_rollback(message);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        state_.operation.busy = false;
        state_.operation.kind = DnsOperationKind::RestorePrevious;
        state_.operation.message = message;
        state_.operation.error = !report.ok;
        state_.operation.success = report.ok;
        state_.operation.elevation_cancelled = report.elevation_cancelled;
        state_.operation.last_apply = report;
        if (rollback_) state_.rollback_records = rollback_->records();
    }
    notify();
    read_selected_dns(guid);
}

void DnsController::execute_flush(bool allow_elevation) {
    DnsFlushResult result;
    if (flush_) {
        result = execute_flush_dns(*flush_, elevation_.get(), allow_elevation);
    } else {
        result.error = "The Flush DNS action is unavailable.";
    }
    std::string message;
    if (result.ok) {
        message = "DNS cache flushed successfully.";
    } else if (result.cancelled) {
        message = "Elevation was cancelled. The DNS cache was not flushed.";
    } else if (!result.error.empty()) {
        message = result.error;
    } else {
        message = "The DNS cache could not be flushed.";
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        state_.operation.busy = false;
        state_.operation.kind = DnsOperationKind::FlushDns;
        state_.operation.message = message;
        state_.operation.error = !result.ok;
        state_.operation.success = result.ok;
        state_.operation.elevation_cancelled = result.cancelled;
        state_.operation.last_flush = result;
    }
    notify();
}
}  // namespace mnm
