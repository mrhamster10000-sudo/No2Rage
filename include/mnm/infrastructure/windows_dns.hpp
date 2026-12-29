#pragma once

#include "mnm/app/dns_manager.hpp"

#include <filesystem>
#include <string>

namespace mnm {
[[nodiscard]] bool is_process_elevated() noexcept;
[[nodiscard]] std::filesystem::path windows_dns_ipconfig_path();

// Documented Windows IP Helper APIs only. These methods do not request UAC or
// perform read-back confirmation; DnsManager owns that orchestration.
class WindowsDnsSystemApi final : public DnsSystemApi {
public:
    [[nodiscard]] AdapterListResult list_adapters() override;
    [[nodiscard]] DnsProtocolReadResult read_dns(const std::string& adapter_guid,
                                                 DnsProtocol protocol) override;
    [[nodiscard]] DnsApiResult write_dns(const std::string& adapter_guid,
                                         const DnsServerConfig& config) override;
};

class WindowsDnsFlushRunner final : public DnsFlushRunner {
public:
    [[nodiscard]] DnsFlushResult run_flush() override;
};

// Launches only this executable with --dns-operation and an allowlisted request
// in <data_directory>/dns-operations. Windows displays the UAC consent prompt;
// cancellation never changes DNS settings.
class WindowsDnsElevationRunner final : public DnsElevationRunner {
public:
    WindowsDnsElevationRunner(std::filesystem::path data_directory, std::wstring executable_path);
    [[nodiscard]] DnsApiResult write_dns_elevated(const std::string& adapter_guid,
                                                  const DnsServerConfig& config) override;
    [[nodiscard]] DnsFlushResult flush_dns_elevated() override;

private:
    std::filesystem::path data_directory_;
    std::wstring executable_path_;
};

// Entry point used by wWinMain when launched with --dns-operation. Parses and
// validates the request file, performs exactly one allowlisted operation
// (apply_dns or flush_dns), writes the response file, and returns true when a
// response was written successfully (the response carries ok/error/exitCode).
[[nodiscard]] bool run_elevated_dns_operation(const std::filesystem::path& request_path,
                                              const std::filesystem::path& response_path,
                                              std::string* error = nullptr);
}  // namespace mnm
