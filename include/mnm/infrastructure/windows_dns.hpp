#pragma once

#include "mnm/app/dns_manager.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace mnm {
// Identity of the exact request file and operation directory created for one
// elevated helper launch. The caller keeps share-restricted handles open while
// consent is pending and passes this identity on the helper command line; the
// elevated helper refuses to act unless its opened paths have the same
// volume/file-index identity. This binds one consent prompt to one request.
struct DnsOperationFileIdentity {
    std::uint32_t volume_serial = 0;
    std::uint64_t file_index = 0;
    [[nodiscard]] friend bool operator==(const DnsOperationFileIdentity&,
                                         const DnsOperationFileIdentity&) = default;
};

struct DnsOperationIdentity {
    DnsOperationFileIdentity request;
    DnsOperationFileIdentity directory;
    [[nodiscard]] friend bool operator==(const DnsOperationIdentity&,
                                         const DnsOperationIdentity&) = default;
};

[[nodiscard]] std::string encode_dns_operation_identity(const DnsOperationIdentity& identity);
[[nodiscard]] bool parse_dns_operation_identity(std::string_view token,
                                                DnsOperationIdentity& identity);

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
// validates the request file, verifies it still matches `identity` (the caller
// must supply one), performs exactly one allowlisted operation (apply_dns or
// flush_dns), writes the response file, and returns true when a response was
// written successfully (the response carries ok/error/exitCode).
[[nodiscard]] bool run_elevated_dns_operation(const std::filesystem::path& request_path,
                                              const std::filesystem::path& response_path,
                                              std::string* error = nullptr,
                                              const DnsOperationIdentity* identity = nullptr);
}  // namespace mnm
