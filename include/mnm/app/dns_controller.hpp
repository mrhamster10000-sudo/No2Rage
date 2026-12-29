#pragma once

#include "mnm/app/dns_manager.hpp"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace mnm {
enum class DnsOperationKind { None, Refresh, SelectAdapter, Apply, RestorePrevious, FlushDns };

struct DnsAdapterSnapshot {
    bool loaded = false;
    bool loading = false;
    std::vector<NetworkAdapter> adapters;
    std::string selected_guid;
    bool dns_loading = false;
    std::optional<DnsServerConfig> current_ipv4;
    std::optional<DnsServerConfig> current_ipv6;
    std::string ipv4_error;
    std::string ipv6_error;
    std::string error;
    std::string rollback_error;
};

struct DnsOperationSnapshot {
    bool busy = false;
    DnsOperationKind kind = DnsOperationKind::None;
    std::string message;
    bool error = false;
    bool success = false;
    bool elevation_cancelled = false;
    DnsApplyReport last_apply;
    DnsFlushResult last_flush;
};

struct DnsManagerSnapshot {
    DnsAdapterSnapshot adapter;
    DnsOperationSnapshot operation;
    std::vector<DnsRollbackRecord> rollback_records;
};

// Single background worker for the DNS page. All Windows adapter/DNS calls,
// UAC elevation waits, and ipconfig process waits happen here, never on the UI
// thread. The UI requests jobs and reads immutable snapshots after the notify
// callback posts a window message. Monitoring is never stopped or restarted.
class DnsController final {
public:
    DnsController(std::shared_ptr<DnsSystemApi> system, std::shared_ptr<DnsElevationRunner> elevation,
                  std::shared_ptr<DnsFlushRunner> flush, std::shared_ptr<DnsRollbackStore> rollback,
                  std::function<void()> notify,
                  std::function<std::int64_t()> now_ms = {},
                  std::filesystem::path rollback_path = {});
    ~DnsController();
    DnsController(const DnsController&) = delete;
    DnsController& operator=(const DnsController&) = delete;

    void request_refresh();
    void request_select_adapter(std::string adapter_guid);
    void request_apply(DnsApplyPlan plan, bool allow_elevation);
    void request_restore_previous(std::string adapter_guid, bool allow_elevation);
    void request_flush(bool allow_elevation);
    [[nodiscard]] DnsManagerSnapshot snapshot() const;
    void stop();

private:
    enum class JobKind { Refresh, SelectAdapter, Apply, RestorePrevious, FlushDns };
    struct Job {
        JobKind kind = JobKind::Refresh;
        std::string guid;
        DnsApplyPlan plan;
        bool allow_elevation = true;
    };

    void enqueue(Job job);
    void worker_main();
    void execute_refresh(const std::string& requested_guid);
    void execute_select(const std::string& guid);
    void execute_apply(const DnsApplyPlan& plan, bool allow_elevation);
    void execute_restore(const std::string& guid, bool allow_elevation);
    void execute_flush(bool allow_elevation);
    void read_selected_dns(const std::string& guid);
    void persist_rollback(std::string& message);
    void publish(std::function<void(DnsManagerSnapshot&)> update);
    void notify();

    std::shared_ptr<DnsSystemApi> system_;
    std::shared_ptr<DnsElevationRunner> elevation_;
    std::shared_ptr<DnsFlushRunner> flush_;
    std::shared_ptr<DnsRollbackStore> rollback_;
    std::filesystem::path rollback_path_;
    std::function<void()> notify_;
    std::function<std::int64_t()> now_ms_;

    mutable std::mutex mutex_;
    std::condition_variable job_cv_;
    std::deque<Job> jobs_;
    DnsManagerSnapshot state_;
    bool stopped_ = false;
    std::thread worker_;
};
}  // namespace mnm
