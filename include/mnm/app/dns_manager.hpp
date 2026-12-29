#pragma once

#include "mnm/app/dns_address.hpp"
#include "mnm/app/dns_types.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mnm {
// ---- Adapter models ---------------------------------------------------------
struct NetworkAdapter {
    // Stable Windows interface GUID, canonical uppercase form
    // "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}". Never an interface index,
    // alias, or description.
    std::string guid;
    std::wstring name;
    std::wstring description;
    std::wstring status;
    std::uint32_t if_index = 0;
    std::uint32_t if_type = 0;
    bool ipv4_enabled = false;
    bool ipv6_enabled = false;
    bool is_up = false;
};

struct AdapterListResult {
    bool ok = false;
    std::vector<NetworkAdapter> adapters;
    std::uint32_t error_code = 0;
    std::string error;
};

// ---- System/elevation interfaces (mockable in tests) ------------------------
struct DnsApiResult {
    bool ok = false;
    std::uint32_t error_code = 0;
    std::string error;
    // True when Windows refused the write because the process lacks
    // administrator rights; the caller may then request explicit elevation.
    bool elevation_required = false;
};

struct DnsProtocolReadResult {
    bool ok = false;
    DnsServerConfig config;
    std::uint32_t error_code = 0;
    std::string error;
};

class DnsSystemApi {
public:
    virtual ~DnsSystemApi() = default;
    [[nodiscard]] virtual AdapterListResult list_adapters() = 0;
    [[nodiscard]] virtual DnsProtocolReadResult read_dns(const std::string& adapter_guid,
                                                         DnsProtocol protocol) = 0;
    [[nodiscard]] virtual DnsApiResult write_dns(const std::string& adapter_guid,
                                                 const DnsServerConfig& config) = 0;
};

struct DnsFlushResult {
    bool ok = false;
    bool cancelled = false;
    bool timed_out = false;
    bool elevation_required = false;
    bool elevation_used = false;
    int exit_code = -1;
    std::string output;
    std::string error;
};

class DnsFlushRunner {
public:
    virtual ~DnsFlushRunner() = default;
    // Runs the documented system ipconfig.exe /flushdns without elevation and
    // reports the exact process result.
    [[nodiscard]] virtual DnsFlushResult run_flush() = 0;
};

class DnsElevationRunner {
public:
    virtual ~DnsElevationRunner() = default;
    // Runs one narrowly scoped, UAC-elevated DNS write for exactly one
    // protocol and confirms it inside the elevated helper.
    [[nodiscard]] virtual DnsApiResult write_dns_elevated(const std::string& adapter_guid,
                                                          const DnsServerConfig& config) = 0;
    // Runs the documented system ipconfig.exe /flushdns in the elevated helper.
    [[nodiscard]] virtual DnsFlushResult flush_dns_elevated() = 0;
};

// ---- Rollback persistence ---------------------------------------------------
struct DnsRollbackRecord {
    std::string adapter_guid;
    std::wstring adapter_name;
    DnsProtocol protocol = DnsProtocol::Ipv4;
    DnsServerConfig previous;
    std::int64_t saved_at_utc_ms = 0;
};

class DnsRollbackStore {
public:
    // Missing file loads as an empty store (success). Malformed content fails
    // without creating or overwriting the file.
    [[nodiscard]] bool load(const std::filesystem::path& path, std::string* error = nullptr);
    [[nodiscard]] bool save(const std::filesystem::path& path,
                            std::string* error = nullptr) const;
    [[nodiscard]] const std::vector<DnsRollbackRecord>& records() const noexcept { return records_; }
    [[nodiscard]] std::optional<DnsRollbackRecord> find(const std::string& adapter_guid,
                                                        DnsProtocol protocol) const;
    [[nodiscard]] std::vector<DnsRollbackRecord> for_adapter(
        const std::string& adapter_guid) const;
    void put(DnsRollbackRecord record);
    void erase(const std::string& adapter_guid, DnsProtocol protocol);
    void clear() noexcept { records_.clear(); }
    [[nodiscard]] bool empty() const noexcept { return records_.empty(); }

private:
    std::vector<DnsRollbackRecord> records_;
};

// ---- Apply / restore orchestration -----------------------------------------
struct DnsProtocolChange {
    DnsProtocol protocol = DnsProtocol::Ipv4;
    DnsServerConfig desired;
};

struct DnsApplyPlan {
    std::string adapter_guid;
    std::wstring adapter_name;
    // One protocol for the separate IPv4/IPv6 actions, or both for the
    // combined action. Order is preserved (IPv4 before IPv6 by convention).
    std::vector<DnsProtocolChange> changes;
};

enum class DnsApplyOutcomeStatus {
    NotAttempted,
    Applied,
    Failed,
    RolledBack,
    RollbackFailed,
    Cancelled
};

struct DnsProtocolApplyOutcome {
    DnsProtocol protocol = DnsProtocol::Ipv4;
    DnsApplyOutcomeStatus status = DnsApplyOutcomeStatus::NotAttempted;
    DnsServerConfig previous;
    std::string message;
    bool confirmed = false;
};

struct DnsApplyReport {
    bool ok = false;
    bool elevation_requested = false;
    bool elevation_cancelled = false;
    std::string error;
    std::vector<DnsProtocolApplyOutcome> outcomes;
};

// Validates one DNS server configuration for apply/static use. Automatic
// configurations must have no servers; static ones must contain one or two
// valid addresses of the configured protocol and no duplicates.
[[nodiscard]] bool validate_dns_server_config(const DnsServerConfig& config,
                                              std::string* error = nullptr);
[[nodiscard]] bool validate_dns_apply_plan(const DnsApplyPlan& plan,
                                           std::string* error = nullptr);
[[nodiscard]] bool is_valid_adapter_guid(std::string_view guid);
[[nodiscard]] std::string canonicalize_adapter_guid(std::string_view guid);

// Applies the requested protocol changes in order. The previous configuration
// of every requested protocol is read and persisted before the first write.
// A successful write is confirmed by reading it back through the same API;
// success is never reported without that confirmation. If any requested
// protocol fails, all previously applied protocols in this plan are rolled
// back to their saved previous configuration and each rollback is confirmed.
// Every protocol's exact outcome is reported. `allow_elevation` permits a
// UAC-elevated helper only after an explicit user confirmation; cancellation
// is reported and never treated as success.
[[nodiscard]] DnsApplyReport apply_dns_plan(DnsSystemApi& system, DnsElevationRunner* elevation,
                                            DnsRollbackStore* rollback,
                                            const DnsApplyPlan& plan, bool allow_elevation,
                                            const std::function<std::int64_t()>& now_ms = {});

// Restores every persisted previous configuration for one adapter, confirms
// each write by read-back, removes a record only after its restore succeeds,
// and keeps failed records so Restore Previous DNS can be retried.
[[nodiscard]] DnsApplyReport restore_previous_dns(
    DnsSystemApi& system, DnsElevationRunner* elevation, DnsRollbackStore& rollback,
    const std::string& adapter_guid, bool allow_elevation,
    const std::function<std::int64_t()>& now_ms = {});

// Runs ipconfig /flushdns first without elevation. If Windows reports that
// elevation is required and the user explicitly requested the operation, runs
// the same absolute System32 command in the narrowly scoped elevated helper.
[[nodiscard]] DnsFlushResult execute_flush_dns(DnsFlushRunner& runner, DnsElevationRunner* elevation,
                                               bool allow_elevation);
// Pure helper used by production and tests to turn a process result into an
// honest success/failure report (exit code and captured output included).
[[nodiscard]] DnsFlushResult parse_flush_process_result(int exit_code, bool timed_out,
                                                        std::string output);
}  // namespace mnm
