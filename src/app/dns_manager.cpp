#include "mnm/app/dns_manager.hpp"

#include "mnm/app/json_lite.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
// The only platform operation in this file is the atomic replacement required
// by the rollback persistence contract. DNS access itself remains mockable.
#include <windows.h>
#endif

namespace mnm {
namespace {
constexpr std::size_t max_rollback_file_bytes = 4u * 1024u * 1024u;

void set_error(std::string* error, std::string message) {
    if (error) *error = std::move(message);
}

bool is_ascii_space(char value) noexcept {
    return value == ' ' || value == '\t' || value == '\r' || value == '\n' || value == '\f' ||
           value == '\v';
}

bool is_ascii_space(wchar_t value) noexcept {
    return value == L' ' || value == L'\t' || value == L'\r' || value == L'\n' ||
           value == L'\f' || value == L'\v';
}

std::string_view trim_ascii(std::string_view text) noexcept {
    while (!text.empty() && is_ascii_space(text.front())) text.remove_prefix(1);
    while (!text.empty() && is_ascii_space(text.back())) text.remove_suffix(1);
    return text;
}

int hex_value(char value) noexcept {
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

bool valid_protocol(DnsProtocol protocol) noexcept {
    return protocol == DnsProtocol::Ipv4 || protocol == DnsProtocol::Ipv6;
}

bool valid_mode(DnsConfigMode mode) noexcept {
    return mode == DnsConfigMode::Automatic || mode == DnsConfigMode::Static;
}

std::string protocol_text(DnsProtocol protocol) {
    if (protocol == DnsProtocol::Ipv4) return "IPv4";
    if (protocol == DnsProtocol::Ipv6) return "IPv6";
    return "invalid protocol";
}

bool valid_adapter_guid_shape(std::string_view text) noexcept {
    if (text.size() == 38) {
        if (text.front() != '{' || text.back() != '}') return false;
        text = text.substr(1, 36);
    } else if (text.size() != 36) {
        return false;
    }
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (text[i] != '-') return false;
        } else if (hex_value(text[i]) < 0) {
            return false;
        }
    }
    return true;
}

bool same_adapter_guid(const std::string& left, const std::string& right) {
    const std::string canonical_left = canonicalize_adapter_guid(left);
    const std::string canonical_right = canonicalize_adapter_guid(right);
    if (!canonical_left.empty() && !canonical_right.empty()) return canonical_left == canonical_right;
    return left == right;
}

bool has_server_whitespace(std::string_view address) noexcept {
    return std::any_of(address.begin(), address.end(),
                       [](char value) { return is_ascii_space(value); });
}

bool valid_display_server_address(DnsProtocol protocol, std::string_view address) {
    if (address.empty() || address.size() > 64 || has_server_whitespace(address)) return false;
    return is_valid_dns_address(protocol, address) &&
           !canonical_dns_address(protocol, address).empty();
}

// A successful Windows automatic-DNS read can include DHCP-provided addresses
// for display. Those addresses are not static settings, so unlike apply input
// they need not be empty, unique, or limited to the static one-or-two rule.
bool validate_observed_dns_config(const DnsServerConfig& config, std::string& error) {
    if (!valid_protocol(config.protocol)) {
        error = "The DNS configuration has an invalid protocol.";
        return false;
    }
    if (!valid_mode(config.mode)) {
        error = "The DNS configuration has an invalid mode.";
        return false;
    }
    if (config.mode == DnsConfigMode::Static) {
        return validate_dns_server_config(config, &error);
    }
    if (config.servers.size() > 64) {
        error = "The automatic DNS configuration contains too many displayed server addresses.";
        return false;
    }
    for (const std::string& address : config.servers) {
        if (!valid_display_server_address(config.protocol, address)) {
            error = "The automatic DNS configuration contains an invalid " +
                    protocol_text(config.protocol) + " server address.";
            return false;
        }
    }
    error.clear();
    return true;
}

bool append_utf8(std::uint32_t code_point, std::string& output) {
    if (code_point <= 0x7f) {
        output.push_back(static_cast<char>(code_point));
    } else if (code_point <= 0x7ff) {
        output.push_back(static_cast<char>(0xc0u | (code_point >> 6)));
        output.push_back(static_cast<char>(0x80u | (code_point & 0x3fu)));
    } else if (code_point <= 0xffff && !(code_point >= 0xd800 && code_point <= 0xdfff)) {
        output.push_back(static_cast<char>(0xe0u | (code_point >> 12)));
        output.push_back(static_cast<char>(0x80u | ((code_point >> 6) & 0x3fu)));
        output.push_back(static_cast<char>(0x80u | (code_point & 0x3fu)));
    } else if (code_point <= 0x10ffff) {
        output.push_back(static_cast<char>(0xf0u | (code_point >> 18)));
        output.push_back(static_cast<char>(0x80u | ((code_point >> 12) & 0x3fu)));
        output.push_back(static_cast<char>(0x80u | ((code_point >> 6) & 0x3fu)));
        output.push_back(static_cast<char>(0x80u | (code_point & 0x3fu)));
    } else {
        return false;
    }
    return true;
}

// Portable UTF conversion keeps the orchestration and rollback tests independent
// of the Windows DNS implementation. On Windows this also handles UTF-16
// surrogate pairs without deprecated codecvt conversions.
bool wide_to_utf8(std::wstring_view text, std::string& output) {
    output.clear();
    output.reserve(text.size());
    for (std::size_t i = 0; i < text.size();) {
        std::uint32_t code_point = static_cast<std::uint32_t>(text[i++]);
        if constexpr (sizeof(wchar_t) == 2) {
            if (code_point >= 0xd800 && code_point <= 0xdbff) {
                if (i >= text.size()) return false;
                const std::uint32_t low = static_cast<std::uint32_t>(text[i++]);
                if (low < 0xdc00 || low > 0xdfff) return false;
                code_point = 0x10000u + ((code_point - 0xd800u) << 10) + (low - 0xdc00u);
            }
        }
        if (code_point >= 0xd800 && code_point <= 0xdfff) return false;
        if (!append_utf8(code_point, output)) return false;
    }
    return true;
}

bool utf8_to_wstring(std::string_view text, std::wstring& output) {
    output.clear();
    output.reserve(text.size());
    for (std::size_t i = 0; i < text.size();) {
        const unsigned char first = static_cast<unsigned char>(text[i++]);
        std::uint32_t code_point = 0;
        std::size_t continuation_count = 0;
        std::uint32_t minimum = 0;
        if (first < 0x80) {
            code_point = first;
        } else if (first >= 0xc2 && first <= 0xdf) {
            code_point = first & 0x1fu;
            continuation_count = 1;
            minimum = 0x80;
        } else if (first >= 0xe0 && first <= 0xef) {
            code_point = first & 0x0fu;
            continuation_count = 2;
            minimum = 0x800;
        } else if (first >= 0xf0 && first <= 0xf4) {
            code_point = first & 0x07u;
            continuation_count = 3;
            minimum = 0x10000;
        } else {
            return false;
        }
        if (i + continuation_count > text.size()) return false;
        for (std::size_t j = 0; j < continuation_count; ++j) {
            const unsigned char next = static_cast<unsigned char>(text[i++]);
            if ((next & 0xc0u) != 0x80u) return false;
            code_point = (code_point << 6) | (next & 0x3fu);
        }
        if (code_point < minimum || code_point > 0x10ffff ||
            (code_point >= 0xd800 && code_point <= 0xdfff)) {
            return false;
        }
        if constexpr (sizeof(wchar_t) == 2) {
            if (code_point <= 0xffff) {
                output.push_back(static_cast<wchar_t>(code_point));
            } else {
                code_point -= 0x10000u;
                output.push_back(static_cast<wchar_t>(0xd800u + (code_point >> 10)));
                output.push_back(static_cast<wchar_t>(0xdc00u + (code_point & 0x3ffu)));
            }
        } else {
            output.push_back(static_cast<wchar_t>(code_point));
        }
    }
    return true;
}

bool read_json_integer(const json::Value& value, std::int64_t& result) noexcept {
    if (value.type != json::Value::Type::Number || !std::isfinite(value.number) ||
        std::trunc(value.number) != value.number) {
        return false;
    }
    const double minimum = static_cast<double>(std::numeric_limits<std::int64_t>::min());
    const double maximum = static_cast<double>(std::numeric_limits<std::int64_t>::max());
    if (value.number < minimum || value.number > maximum) return false;
    result = static_cast<std::int64_t>(value.number);
    return true;
}

bool strict_object_shape(const json::Value& value,
                         std::initializer_list<std::string_view> allowed,
                         std::initializer_list<std::string_view> required, std::string& error) {
    if (value.type != json::Value::Type::Object) {
        error = "expected a JSON object.";
        return false;
    }
    std::vector<std::string> keys;
    keys.reserve(value.object.size());
    for (const auto& [key, unused] : value.object) {
        (void)unused;
        if (std::find(allowed.begin(), allowed.end(), key) == allowed.end()) {
            error = "unknown field '" + key + "'.";
            return false;
        }
        if (std::find(keys.begin(), keys.end(), key) != keys.end()) {
            error = "duplicate field '" + key + "'.";
            return false;
        }
        keys.push_back(key);
    }
    for (const std::string_view key : required) {
        if (!value.has(key)) {
            error = "missing field '" + std::string(key) + "'.";
            return false;
        }
    }
    error.clear();
    return true;
}

std::atomic<std::uint64_t> temporary_file_counter{0};

std::optional<std::filesystem::path> unused_temporary_path(
    const std::filesystem::path& destination, std::string& error) {
    std::random_device random;
    for (unsigned attempt = 0; attempt < 32; ++attempt) {
        const std::uint64_t entropy =
            (static_cast<std::uint64_t>(random()) << 32) | static_cast<std::uint64_t>(random());
        std::filesystem::path temporary = destination;
        temporary += ".tmp-" + std::to_string(entropy) + "-" +
                     std::to_string(++temporary_file_counter);
        std::error_code ec;
        const bool exists = std::filesystem::exists(temporary, ec);
        if (ec) {
            error = "Could not inspect the temporary DNS rollback file: " + ec.message();
            return std::nullopt;
        }
        if (!exists) return temporary;
    }
    error = "Could not choose a temporary DNS rollback file name.";
    return std::nullopt;
}

bool serialize_rollback_records(const std::vector<DnsRollbackRecord>& records, std::string& text,
                                std::string& error) {
    json::Value root = json::make_object();
    json::set(root, "schemaVersion", json::make_number(1));
    json::Value array = json::make_array();
    for (const DnsRollbackRecord& record : records) {
        const std::string guid = canonicalize_adapter_guid(record.adapter_guid);
        if (guid.empty()) {
            error = "The DNS rollback store contains an invalid adapter GUID.";
            return false;
        }
        if (!valid_protocol(record.protocol) || record.previous.protocol != record.protocol) {
            error = "The DNS rollback store contains an invalid protocol record.";
            return false;
        }
        std::string config_error;
        if (!validate_observed_dns_config(record.previous, config_error)) {
            error = "The DNS rollback store contains an invalid previous DNS configuration: " +
                    config_error;
            return false;
        }
        std::string adapter_name;
        if (!wide_to_utf8(record.adapter_name, adapter_name)) {
            error = "The DNS rollback store contains an adapter name that is not valid Unicode.";
            return false;
        }
        json::Value item = json::make_object();
        json::set(item, "adapterGuid", json::make_string(guid));
        json::set(item, "adapterName", json::make_string(std::move(adapter_name)));
        json::set(item, "protocol", json::make_number(static_cast<int>(record.protocol)));
        json::set(item, "previousMode",
                  json::make_string(record.previous.mode == DnsConfigMode::Static ? "static"
                                                                                 : "automatic"));
        json::Value servers = json::make_array();
        for (const std::string& address : record.previous.servers) {
            servers.array.push_back(json::make_string(address));
        }
        json::set(item, "previousServers", std::move(servers));
        json::set(item, "savedAtUtcMs",
                  json::make_number(static_cast<double>(record.saved_at_utc_ms)));
        array.array.push_back(std::move(item));
    }
    json::set(root, "records", std::move(array));
    text = json::stringify(root, 2) + "\n";
    error.clear();
    return true;
}

bool write_rollback_file(const std::vector<DnsRollbackRecord>& records,
                         const std::filesystem::path& path, std::string& error) {
    if (path.empty() || path.filename().empty()) {
        error = "DNS rollback path must name a file.";
        return false;
    }
    std::string text;
    if (!serialize_rollback_records(records, text, error)) return false;

    const std::filesystem::path parent = path.parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
        if (ec || !std::filesystem::is_directory(parent, ec) || ec) {
            error = "Could not create the DNS rollback directory: " + ec.message();
            return false;
        }
    }
    const std::optional<std::filesystem::path> temporary = unused_temporary_path(path, error);
    if (!temporary) return false;
    {
        std::ofstream out(*temporary, std::ios::binary | std::ios::trunc);
        if (!out) {
            error = "Could not open a temporary DNS rollback file for writing.";
            return false;
        }
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.flush();
        if (!out) {
            error = "Could not write the temporary DNS rollback file.";
            out.close();
            std::error_code ignored;
            std::filesystem::remove(*temporary, ignored);
            return false;
        }
    }
#ifdef _WIN32
    if (!MoveFileExW(temporary->c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD code = GetLastError();
        error = "Could not replace the DNS rollback file: " +
                std::error_code(static_cast<int>(code), std::system_category()).message();
        std::error_code ignored;
        std::filesystem::remove(*temporary, ignored);
        return false;
    }
#else
    std::error_code ec;
    std::filesystem::rename(*temporary, path, ec);
    if (ec) {
        error = "Could not replace the DNS rollback file: " + ec.message();
        std::error_code ignored;
        std::filesystem::remove(*temporary, ignored);
        return false;
    }
#endif
    error.clear();
    return true;
}

bool same_rollback_record(const DnsRollbackRecord& left, const DnsRollbackRecord& right) {
    return left.adapter_guid == right.adapter_guid && left.adapter_name == right.adapter_name &&
           left.protocol == right.protocol && left.previous.protocol == right.previous.protocol &&
           left.previous.mode == right.previous.mode &&
           left.previous.servers == right.previous.servers &&
           left.saved_at_utc_ms == right.saved_at_utc_ms;
}

bool same_rollback_records(const std::vector<DnsRollbackRecord>& left,
                           const std::vector<DnsRollbackRecord>& right) {
    return left.size() == right.size() &&
           std::equal(left.begin(), left.end(), right.begin(), same_rollback_record);
}

// The authoritative API has no path member or path argument to apply/restore.
// Remembering the last successful load/save path for this exact store object
// preserves that API while still allowing durable pre-write rollback saves.
// Call load() once to bind a file; an unbound store deliberately stays in memory.
struct RollbackBinding {
    std::filesystem::path path;
    std::vector<DnsRollbackRecord> snapshot;
    const DnsRollbackRecord* storage = nullptr;
};

std::mutex rollback_bindings_mutex;
std::map<const DnsRollbackStore*, RollbackBinding> rollback_bindings;

bool rollback_binding_matches(const DnsRollbackStore& store, const RollbackBinding& binding) {
    if (store.records().data() != binding.storage) return false;
    if (same_rollback_records(store.records(), binding.snapshot)) return true;
    // clear() is inline in the authoritative header and cannot update a hidden
    // binding. A cleared vector retains its allocation, so keep that binding for
    // the next apply/save while still rejecting reused objects with a new vector.
    return store.records().empty() && binding.storage != nullptr;
}

std::optional<std::filesystem::path> matching_bound_rollback_path(
    const DnsRollbackStore& store) {
    std::lock_guard<std::mutex> lock(rollback_bindings_mutex);
    const auto found = rollback_bindings.find(&store);
    if (found == rollback_bindings.end()) return std::nullopt;
    if (!rollback_binding_matches(store, found->second)) {
        rollback_bindings.erase(found);
        return std::nullopt;
    }
    return found->second.path;
}

void remember_rollback_binding(const DnsRollbackStore& store,
                               const std::filesystem::path& path) {
    std::lock_guard<std::mutex> lock(rollback_bindings_mutex);
    rollback_bindings[&store] = {path, store.records(), store.records().data()};
}

void forget_rollback_binding(const DnsRollbackStore& store) {
    std::lock_guard<std::mutex> lock(rollback_bindings_mutex);
    rollback_bindings.erase(&store);
}

std::optional<std::filesystem::path> begin_rollback_mutation(const DnsRollbackStore& store) {
    return matching_bound_rollback_path(store);
}

void finish_rollback_mutation(const DnsRollbackStore& store,
                              const std::optional<std::filesystem::path>& path) {
    if (path) {
        remember_rollback_binding(store, *path);
    } else {
        forget_rollback_binding(store);
    }
}

bool same_record_key(const std::string& left_guid, DnsProtocol left_protocol,
                     const std::string& right_guid, DnsProtocol right_protocol) {
    return left_protocol == right_protocol && same_adapter_guid(left_guid, right_guid);
}

std::string api_error_text(const DnsApiResult& result, std::string fallback) {
    if (!result.error.empty()) return result.error;
    if (result.error_code != 0) {
        return std::move(fallback) + " (Windows error " + std::to_string(result.error_code) + ").";
    }
    return fallback;
}

std::string read_error_detail(const DnsProtocolReadResult& result) {
    if (!result.error.empty()) return result.error;
    if (result.error_code != 0) return "Windows error " + std::to_string(result.error_code) + ".";
    return "The DNS provider returned an unspecified error.";
}

bool elevated_write_was_cancelled(const DnsApiResult& result) {
    if (result.error_code == 1223u) return true;  // ERROR_CANCELLED
    std::string lower;
    lower.reserve(result.error.size());
    for (const unsigned char value : result.error) {
        lower.push_back(value >= 'A' && value <= 'Z' ? static_cast<char>(value + ('a' - 'A'))
                                                   : static_cast<char>(value));
    }
    return lower.find("cancelled") != std::string::npos ||
           lower.find("canceled") != std::string::npos;
}

struct ConfirmedWriteResult {
    bool confirmed = false;
    bool write_succeeded = false;
    bool elevation_requested = false;
    bool elevation_cancelled = false;
    std::string error;
};

// Proves that `desired` is already active before a restore or rollback write.
// Only a successful, validated read that matches counts. A failed or invalid
// read returns false so the caller falls back to the normal write-and-confirm
// path instead of claiming a no-op or discarding recovery state.
bool dns_already_active(DnsSystemApi& system, const std::string& adapter_guid,
                        const DnsServerConfig& desired) {
    DnsProtocolReadResult current = system.read_dns(adapter_guid, desired.protocol);
    if (!current.ok) return false;
    std::string observed_error;
    if (current.config.protocol != desired.protocol ||
        !validate_observed_dns_config(current.config, observed_error)) {
        return false;
    }
    return dns_config_matches(current.config, desired);
}

// All apply, rollback, and restore writes use this one write-and-read-back path.
// Automatic configurations drop display-only DHCP addresses before the write;
// dns_config_matches then deliberately ignores the newly reported DHCP list.
ConfirmedWriteResult write_and_confirm_one(DnsSystemApi& system, DnsElevationRunner* elevation,
                                           const std::string& adapter_guid,
                                           const DnsServerConfig& requested,
                                           bool allow_elevation) {
    ConfirmedWriteResult result;
    const std::string guid = canonicalize_adapter_guid(adapter_guid);
    if (guid.empty()) {
        result.error = "The network adapter GUID is invalid.";
        return result;
    }
    DnsServerConfig desired = requested;
    if (desired.mode == DnsConfigMode::Automatic) desired.servers.clear();
    std::string validation_error;
    if (!validate_dns_server_config(desired, &validation_error)) {
        result.error = std::move(validation_error);
        return result;
    }

    DnsApiResult write = system.write_dns(guid, desired);
    if (!write.ok && write.elevation_required) {
        if (!allow_elevation || elevation == nullptr) {
            result.error = api_error_text(
                write, "Administrator rights are required to change DNS settings.");
            return result;
        }
        result.elevation_requested = true;
        write = elevation->write_dns_elevated(guid, desired);
        if (!write.ok && elevated_write_was_cancelled(write)) {
            result.elevation_cancelled = true;
            result.error = "Elevation was cancelled; DNS settings were not changed.";
            return result;
        }
    }
    if (!write.ok) {
        result.error = api_error_text(write, "Windows could not change the DNS settings.");
        return result;
    }

    result.write_succeeded = true;
    const DnsProtocolReadResult readback = system.read_dns(guid, desired.protocol);
    if (!readback.ok) {
        result.error = "Windows did not confirm the requested DNS configuration. Could not read the " +
                       protocol_text(desired.protocol) + " configuration back: " +
                       read_error_detail(readback);
        return result;
    }
    std::string observed_error;
    if (readback.config.protocol != desired.protocol ||
        !validate_observed_dns_config(readback.config, observed_error)) {
        result.error = "Windows did not confirm the requested DNS configuration. " +
                       (observed_error.empty() ? std::string("Windows reported a mismatched protocol.")
                                               : "Windows reported an invalid configuration: " +
                                                     observed_error);
        return result;
    }
    if (!dns_config_matches(readback.config, desired)) {
        result.error = "Windows did not confirm the requested DNS configuration.";
        return result;
    }
    result.confirmed = true;
    result.error.clear();
    return result;
}

const char* outcome_status_text(DnsApplyOutcomeStatus status) noexcept {
    switch (status) {
    case DnsApplyOutcomeStatus::NotAttempted:
        return "NotAttempted";
    case DnsApplyOutcomeStatus::Applied:
        return "Applied";
    case DnsApplyOutcomeStatus::Failed:
        return "Failed";
    case DnsApplyOutcomeStatus::RolledBack:
        return "RolledBack";
    case DnsApplyOutcomeStatus::RollbackFailed:
        return "RollbackFailed";
    case DnsApplyOutcomeStatus::Cancelled:
        return "Cancelled";
    }
    return "NotAttempted";
}

std::string outcome_summary(const DnsApplyReport& report) {
    std::string summary;
    for (std::size_t i = 0; i < report.outcomes.size(); ++i) {
        const DnsProtocolApplyOutcome& outcome = report.outcomes[i];
        if (i != 0) summary += " ";
        summary += protocol_text(outcome.protocol) + ": " + outcome_status_text(outcome.status);
        if (!outcome.message.empty()) summary += " (" + outcome.message + ")";
        summary += ".";
    }
    return summary;
}

bool flush_output_requires_elevation(std::string_view output) {
    std::string lower;
    lower.reserve(output.size());
    for (const unsigned char value : output) {
        lower.push_back(value >= 'A' && value <= 'Z' ? static_cast<char>(value + ('a' - 'A'))
                                                   : static_cast<char>(value));
    }
    return lower.find("requires elevation") != std::string::npos ||
           lower.find("access is denied") != std::string::npos;
}

std::string truncate_utf8(std::string_view text, std::size_t maximum_bytes) {
    if (text.size() <= maximum_bytes) return std::string(text);
    std::size_t end = maximum_bytes;
    while (end > 0 && end < text.size() &&
           (static_cast<unsigned char>(text[end]) & 0xc0u) == 0x80u) {
        --end;
    }
    if (end > 0) {
        std::size_t lead = end - 1;
        while (lead > 0 && end - lead <= 3 &&
               (static_cast<unsigned char>(text[lead]) & 0xc0u) == 0x80u) {
            --lead;
        }
        const unsigned char first = static_cast<unsigned char>(text[lead]);
        std::size_t sequence_size = 1;
        if (first >= 0xc2 && first <= 0xdf) sequence_size = 2;
        if (first >= 0xe0 && first <= 0xef) sequence_size = 3;
        if (first >= 0xf0 && first <= 0xf4) sequence_size = 4;
        if (sequence_size > end - lead) end = lead;
    }
    return std::string(text.substr(0, end));
}

std::string sanitized_flush_output(std::string_view output) {
    std::string sanitized;
    sanitized.reserve(std::min<std::size_t>(output.size(), 301));
    bool previous_space = true;
    for (const unsigned char value : output) {
        if (value <= 0x20 || value == 0x7f) {
            if (!previous_space) sanitized.push_back(' ');
            previous_space = true;
        } else {
            sanitized.push_back(static_cast<char>(value));
            previous_space = false;
        }
    }
    while (!sanitized.empty() && sanitized.back() == ' ') sanitized.pop_back();
    return truncate_utf8(sanitized, 300);
}
}  // namespace

bool is_valid_adapter_guid(std::string_view guid) {
    return valid_adapter_guid_shape(trim_ascii(guid));
}

std::string canonicalize_adapter_guid(std::string_view guid) {
    std::string_view text = trim_ascii(guid);
    if (!valid_adapter_guid_shape(text)) return {};
    const std::string_view body = text.size() == 38 ? text.substr(1, 36) : text;
    std::string result;
    result.reserve(38);
    result.push_back('{');
    for (const unsigned char value : body) {
        result.push_back(value >= 'a' && value <= 'f' ? static_cast<char>(value + ('A' - 'a'))
                                                     : static_cast<char>(value));
    }
    result.push_back('}');
    return result;
}

bool validate_dns_server_config(const DnsServerConfig& config, std::string* error) {
    if (!valid_protocol(config.protocol)) {
        set_error(error, "DNS protocol must be IPv4 or IPv6.");
        return false;
    }
    if (!valid_mode(config.mode)) {
        set_error(error, "DNS mode must be automatic or static.");
        return false;
    }
    if (config.mode == DnsConfigMode::Automatic) {
        if (!config.servers.empty()) {
            set_error(error, "Automatic DNS must not contain static server addresses.");
            return false;
        }
        set_error(error, {});
        return true;
    }
    if (config.servers.empty()) {
        set_error(error, "Static DNS requires at least one DNS server address.");
        return false;
    }
    if (config.servers.size() > 2) {
        set_error(error, "Static DNS accepts one or two DNS server addresses.");
        return false;
    }
    std::vector<std::string> canonical_addresses;
    canonical_addresses.reserve(config.servers.size());
    for (const std::string& address : config.servers) {
        if (address.empty() || address.size() > 64) {
            set_error(error, "DNS server addresses must be between 1 and 64 characters.");
            return false;
        }
        if (has_server_whitespace(address)) {
            set_error(error, "DNS server addresses must not contain whitespace.");
            return false;
        }
        const std::string canonical = canonical_dns_address(config.protocol, address);
        if (canonical.empty() || !is_valid_dns_address(config.protocol, address)) {
            set_error(error, "DNS server address '" + address + "' is not a valid " +
                                 protocol_text(config.protocol) + " address.");
            return false;
        }
        if (std::find(canonical_addresses.begin(), canonical_addresses.end(), canonical) !=
            canonical_addresses.end()) {
            set_error(error, "Static DNS server addresses must be distinct.");
            return false;
        }
        canonical_addresses.push_back(canonical);
    }
    set_error(error, {});
    return true;
}

bool validate_dns_apply_plan(const DnsApplyPlan& plan, std::string* error) {
    if (canonicalize_adapter_guid(plan.adapter_guid).empty()) {
        set_error(error, "The network adapter GUID is invalid.");
        return false;
    }
    if (plan.changes.empty() || plan.changes.size() > 2) {
        set_error(error, "DNS changes must contain one or two protocols.");
        return false;
    }
    bool seen_v4 = false;
    bool seen_v6 = false;
    for (const DnsProtocolChange& change : plan.changes) {
        if (!valid_protocol(change.protocol)) {
            set_error(error, "DNS apply plan contains an invalid protocol.");
            return false;
        }
        bool& seen = change.protocol == DnsProtocol::Ipv6 ? seen_v6 : seen_v4;
        if (seen) {
            set_error(error, "DNS apply plan must request each protocol only once.");
            return false;
        }
        seen = true;
        if (change.desired.protocol != change.protocol) {
            set_error(error, "The desired DNS configuration protocol does not match the requested " +
                                  protocol_text(change.protocol) + " protocol.");
            return false;
        }
        std::string config_error;
        if (!validate_dns_server_config(change.desired, &config_error)) {
            set_error(error, "Invalid " + protocol_text(change.protocol) +
                                 " DNS configuration: " + config_error);
            return false;
        }
    }
    set_error(error, {});
    return true;
}

void DnsRollbackStore::put(DnsRollbackRecord record) {
    const std::optional<std::filesystem::path> bound = begin_rollback_mutation(*this);
    const std::string canonical = canonicalize_adapter_guid(record.adapter_guid);
    if (!canonical.empty()) record.adapter_guid = canonical;
    const auto existing = std::find_if(records_.begin(), records_.end(), [&](const auto& item) {
        return same_record_key(item.adapter_guid, item.protocol, record.adapter_guid,
                               record.protocol);
    });
    if (existing == records_.end()) {
        records_.push_back(std::move(record));
    } else {
        *existing = std::move(record);
    }
    finish_rollback_mutation(*this, bound);
}

std::optional<DnsRollbackRecord> DnsRollbackStore::find(const std::string& adapter_guid,
                                                        DnsProtocol protocol) const {
    const std::string canonical = canonicalize_adapter_guid(adapter_guid);
    if (canonical.empty()) return std::nullopt;
    const auto found = std::find_if(records_.begin(), records_.end(), [&](const auto& record) {
        return record.protocol == protocol && canonicalize_adapter_guid(record.adapter_guid) == canonical;
    });
    if (found == records_.end()) return std::nullopt;
    return *found;
}

std::vector<DnsRollbackRecord> DnsRollbackStore::for_adapter(const std::string& adapter_guid) const {
    const std::string canonical = canonicalize_adapter_guid(adapter_guid);
    std::vector<DnsRollbackRecord> result;
    if (canonical.empty()) return result;
    for (const DnsRollbackRecord& record : records_) {
        if (canonicalize_adapter_guid(record.adapter_guid) == canonical) result.push_back(record);
    }
    return result;
}

void DnsRollbackStore::erase(const std::string& adapter_guid, DnsProtocol protocol) {
    const std::string canonical = canonicalize_adapter_guid(adapter_guid);
    if (canonical.empty()) return;
    const std::optional<std::filesystem::path> bound = begin_rollback_mutation(*this);
    records_.erase(std::remove_if(records_.begin(), records_.end(), [&](const auto& record) {
                       return record.protocol == protocol &&
                              canonicalize_adapter_guid(record.adapter_guid) == canonical;
                   }),
                   records_.end());
    finish_rollback_mutation(*this, bound);
}

bool DnsRollbackStore::load(const std::filesystem::path& path, std::string* error) {
    set_error(error, {});
    if (path.empty() || path.filename().empty()) {
        set_error(error, "DNS rollback path must name a file.");
        return false;
    }
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec) {
        set_error(error, "Could not inspect the DNS rollback file: " + ec.message());
        return false;
    }
    if (!exists) {
        records_.clear();
        remember_rollback_binding(*this, path);
        return true;
    }
    const bool directory = std::filesystem::is_directory(path, ec);
    if (ec) {
        set_error(error, "Could not inspect the DNS rollback file: " + ec.message());
        return false;
    }
    if (directory) {
        set_error(error, "The DNS rollback path is a directory.");
        return false;
    }
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        set_error(error, "Could not open the DNS rollback file for reading.");
        return false;
    }
    const std::streamoff size = in.tellg();
    if (size < 0 || static_cast<std::uint64_t>(size) > max_rollback_file_bytes) {
        set_error(error, "The DNS rollback file is too large or unreadable.");
        return false;
    }
    in.seekg(0, std::ios::beg);
    std::string contents(static_cast<std::size_t>(size), '\0');
    if (!contents.empty() &&
        !in.read(contents.data(), static_cast<std::streamsize>(contents.size()))) {
        set_error(error, "Could not read the DNS rollback file.");
        return false;
    }
    std::string parse_error;
    const std::optional<json::Value> root = json::parse(contents, &parse_error);
    if (!root) {
        set_error(error, "Malformed DNS rollback JSON: " + parse_error);
        return false;
    }
    std::string shape_error;
    if (!strict_object_shape(*root, {"schemaVersion", "records"},
                             {"schemaVersion", "records"}, shape_error)) {
        set_error(error, "Invalid DNS rollback file: " + shape_error);
        return false;
    }
    std::int64_t schema_version = 0;
    if (!read_json_integer(*root->find("schemaVersion"), schema_version) || schema_version != 1) {
        set_error(error, "The DNS rollback file schemaVersion must be 1.");
        return false;
    }
    const json::Value* records_value = root->find("records");
    if (!records_value || records_value->type != json::Value::Type::Array) {
        set_error(error, "The DNS rollback records field must be an array.");
        return false;
    }

    std::vector<DnsRollbackRecord> parsed;
    parsed.reserve(records_value->array.size());
    for (std::size_t index = 0; index < records_value->array.size(); ++index) {
        const json::Value& item = records_value->array[index];
        if (!strict_object_shape(item,
                                 {"adapterGuid", "adapterName", "protocol", "previousMode",
                                  "previousServers", "savedAtUtcMs"},
                                 {"adapterGuid", "adapterName", "protocol", "previousMode",
                                  "previousServers", "savedAtUtcMs"},
                                 shape_error)) {
            set_error(error, "Invalid DNS rollback record " + std::to_string(index + 1) + ": " +
                                 shape_error);
            return false;
        }
        const json::Value* guid_value = item.find("adapterGuid");
        const json::Value* name_value = item.find("adapterName");
        const json::Value* protocol_value = item.find("protocol");
        const json::Value* mode_value = item.find("previousMode");
        const json::Value* servers_value = item.find("previousServers");
        const json::Value* saved_value = item.find("savedAtUtcMs");
        if (!guid_value || guid_value->type != json::Value::Type::String || !name_value ||
            name_value->type != json::Value::Type::String || !protocol_value || !mode_value ||
            mode_value->type != json::Value::Type::String || !servers_value ||
            servers_value->type != json::Value::Type::Array || !saved_value) {
            set_error(error, "Invalid field type in DNS rollback record " +
                                 std::to_string(index + 1) + ".");
            return false;
        }
        const std::string guid = canonicalize_adapter_guid(guid_value->string);
        if (guid.empty()) {
            set_error(error, "Invalid adapterGuid in DNS rollback record " +
                                 std::to_string(index + 1) + ".");
            return false;
        }
        std::int64_t protocol_number = 0;
        if (!read_json_integer(*protocol_value, protocol_number) ||
            (protocol_number != 4 && protocol_number != 6)) {
            set_error(error, "Invalid protocol in DNS rollback record " +
                                 std::to_string(index + 1) + ".");
            return false;
        }
        if (mode_value->string != "automatic" && mode_value->string != "static") {
            set_error(error, "Invalid previousMode in DNS rollback record " +
                                 std::to_string(index + 1) + ".");
            return false;
        }
        DnsRollbackRecord record;
        record.adapter_guid = guid;
        if (!utf8_to_wstring(name_value->string, record.adapter_name)) {
            set_error(error, "Invalid UTF-8 adapterName in DNS rollback record " +
                                 std::to_string(index + 1) + ".");
            return false;
        }
        record.protocol = static_cast<DnsProtocol>(protocol_number);
        record.previous.protocol = record.protocol;
        record.previous.mode = mode_value->string == "static" ? DnsConfigMode::Static
                                                              : DnsConfigMode::Automatic;
        for (const json::Value& server : servers_value->array) {
            if (server.type != json::Value::Type::String) {
                set_error(error, "previousServers must contain only strings.");
                return false;
            }
            record.previous.servers.push_back(server.string);
        }
        std::string config_error;
        if (!validate_observed_dns_config(record.previous, config_error)) {
            set_error(error, "Invalid previous DNS configuration in rollback record " +
                                 std::to_string(index + 1) + ": " + config_error);
            return false;
        }
        if (!read_json_integer(*saved_value, record.saved_at_utc_ms)) {
            set_error(error, "savedAtUtcMs must be a 64-bit integer.");
            return false;
        }
        const bool duplicate = std::any_of(parsed.begin(), parsed.end(), [&](const auto& existing) {
            return same_record_key(existing.adapter_guid, existing.protocol, record.adapter_guid,
                                   record.protocol);
        });
        if (duplicate) {
            set_error(error, "The DNS rollback file contains duplicate adapter/protocol records.");
            return false;
        }
        parsed.push_back(std::move(record));
    }
    records_ = std::move(parsed);
    remember_rollback_binding(*this, path);
    return true;
}

bool DnsRollbackStore::save(const std::filesystem::path& path, std::string* error) const {
    std::string local_error;
    const bool saved = write_rollback_file(records_, path, local_error);
    if (saved) {
        remember_rollback_binding(*this, path);
        set_error(error, {});
    } else {
        set_error(error, std::move(local_error));
    }
    return saved;
}

DnsApplyReport apply_dns_plan(DnsSystemApi& system, DnsElevationRunner* elevation,
                              DnsRollbackStore* rollback, const DnsApplyPlan& plan,
                              bool allow_elevation,
                              const std::function<std::int64_t()>& now_ms) {
    DnsApplyReport report;
    report.outcomes.reserve(plan.changes.size());
    for (const DnsProtocolChange& change : plan.changes) {
        DnsProtocolApplyOutcome outcome;
        outcome.protocol = change.protocol;
        outcome.status = DnsApplyOutcomeStatus::NotAttempted;
        report.outcomes.push_back(std::move(outcome));
    }
    std::string validation_error;
    if (!validate_dns_apply_plan(plan, &validation_error)) {
        report.error = validation_error;
        for (DnsProtocolApplyOutcome& outcome : report.outcomes) outcome.message = validation_error;
        return report;
    }

    const std::string guid = canonicalize_adapter_guid(plan.adapter_guid);
    std::vector<DnsServerConfig> previous_configs;
    std::vector<bool> unchanged_changes(plan.changes.size(), false);
    previous_configs.reserve(plan.changes.size());
    for (std::size_t i = 0; i < plan.changes.size(); ++i) {
        const DnsProtocolChange& change = plan.changes[i];
        DnsProtocolReadResult current = system.read_dns(guid, change.protocol);
        if (!current.ok) {
            report.error = "Could not read the current " + protocol_text(change.protocol) +
                           " DNS configuration for this adapter: " + read_error_detail(current);
            for (DnsProtocolApplyOutcome& outcome : report.outcomes) {
                outcome.status = DnsApplyOutcomeStatus::NotAttempted;
                outcome.confirmed = false;
                outcome.message = report.error;
            }
            return report;
        }
        std::string observed_error;
        if (!validate_observed_dns_config(current.config, observed_error) ||
            current.config.protocol != change.protocol) {
            report.error = "Could not read the current " + protocol_text(change.protocol) +
                           " DNS configuration for this adapter: Windows reported an invalid DNS configuration.";
            for (DnsProtocolApplyOutcome& outcome : report.outcomes) {
                outcome.status = DnsApplyOutcomeStatus::NotAttempted;
                outcome.confirmed = false;
                outcome.message = report.error;
            }
            return report;
        }
        previous_configs.push_back(current.config);
        report.outcomes[i].previous = current.config;
        if (dns_config_matches(current.config, change.desired)) {
            unchanged_changes[i] = true;
            report.outcomes[i].status = DnsApplyOutcomeStatus::Applied;
            report.outcomes[i].confirmed = true;
            report.outcomes[i].message =
                "The requested " + protocol_text(change.protocol) +
                " DNS configuration is already active. No change or elevation was required.";
        }
    }

    bool any_dns_change = false;
    for (bool unchanged : unchanged_changes) {
        if (!unchanged) {
            any_dns_change = true;
            break;
        }
    }
    if (rollback != nullptr && any_dns_change) {
        DnsRollbackStore prepared = *rollback;
        std::int64_t saved_at = 0;
        try {
            saved_at = now_ms
                           ? now_ms()
                           : std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
        } catch (...) {
            report.error =
                "Could not determine the rollback timestamp before changing Windows DNS settings.";
            for (DnsProtocolApplyOutcome& outcome : report.outcomes) outcome.message = report.error;
            return report;
        }
        for (std::size_t i = 0; i < plan.changes.size(); ++i) {
            if (unchanged_changes[i]) continue;
            DnsRollbackRecord record;
            record.adapter_guid = guid;
            record.adapter_name = plan.adapter_name;
            record.protocol = plan.changes[i].protocol;
            record.previous = previous_configs[i];
            record.saved_at_utc_ms = saved_at;
            prepared.put(std::move(record));
        }
        const std::optional<std::filesystem::path> bound_path =
            matching_bound_rollback_path(*rollback);
        if (bound_path) {
            std::string save_error;
            if (!write_rollback_file(prepared.records(), *bound_path, save_error)) {
                report.error = "Could not save the previous DNS configuration before changing Windows settings: " +
                               save_error;
                for (DnsProtocolApplyOutcome& outcome : report.outcomes) {
                    outcome.status = DnsApplyOutcomeStatus::NotAttempted;
                    outcome.confirmed = false;
                    outcome.message = report.error;
                }
                return report;
            }
        }
        *rollback = std::move(prepared);
        if (bound_path) {
            remember_rollback_binding(*rollback, *bound_path);
        } else {
            forget_rollback_binding(*rollback);
        }
    }

    std::vector<std::size_t> rollback_indices;
    bool failed = false;
    std::size_t failed_index = 0;
    bool failed_cancelled = false;
    for (std::size_t i = 0; i < plan.changes.size(); ++i) {
        if (unchanged_changes[i]) continue;
        const DnsProtocolChange& change = plan.changes[i];
        ConfirmedWriteResult write =
            write_and_confirm_one(system, elevation, guid, change.desired, allow_elevation);
        report.elevation_requested = report.elevation_requested || write.elevation_requested;
        report.elevation_cancelled = report.elevation_cancelled || write.elevation_cancelled;
        DnsProtocolApplyOutcome& outcome = report.outcomes[i];
        if (write.confirmed) {
            outcome.status = DnsApplyOutcomeStatus::Applied;
            outcome.confirmed = true;
            outcome.message =
                change.desired.mode == DnsConfigMode::Automatic
                    ? "Automatic " + protocol_text(change.protocol) +
                          " DNS configuration restored and confirmed."
                    : "Static " + protocol_text(change.protocol) +
                          " DNS configuration applied and confirmed.";
            rollback_indices.push_back(i);
            continue;
        }

        outcome.status =
            write.elevation_cancelled ? DnsApplyOutcomeStatus::Cancelled
                                      : DnsApplyOutcomeStatus::Failed;
        outcome.confirmed = false;
        outcome.message = write.error;
        // A write which returned success but could not be confirmed may still
        // have changed Windows. Restore it too, rather than pretending its
        // previous configuration is untouched.
        if (write.write_succeeded) rollback_indices.push_back(i);
        failed = true;
        failed_index = i;
        failed_cancelled = write.elevation_cancelled;
        break;
    }

    if (!failed) {
        report.ok = true;
        report.error.clear();
        return report;
    }
    for (std::size_t i = failed_index + 1; i < report.outcomes.size(); ++i) {
        report.outcomes[i].status = DnsApplyOutcomeStatus::NotAttempted;
        report.outcomes[i].confirmed = false;
        report.outcomes[i].message =
            failed_cancelled
                ? "Not attempted because the earlier elevated DNS change was cancelled."
                : "Not attempted because an earlier DNS change failed.";
    }
    // Keep rollback records even after a successful rollback. The original
    // Restore Previous DNS point remains available, and a failed rollback must
    // never have its only recovery point discarded.
    for (auto it = rollback_indices.rbegin(); it != rollback_indices.rend(); ++it) {
        DnsProtocolApplyOutcome& outcome = report.outcomes[*it];
        const bool original_was_confirmed = outcome.confirmed;
        const DnsServerConfig previous = outcome.previous;
        if (dns_already_active(system, guid, previous)) {
            outcome.status = DnsApplyOutcomeStatus::RolledBack;
            outcome.confirmed = original_was_confirmed;
            outcome.message += " The previous " + protocol_text(outcome.protocol) +
                               " DNS configuration was already active; no rollback write or "
                               "elevation was required.";
            continue;
        }
        ConfirmedWriteResult restored =
            write_and_confirm_one(system, elevation, guid, previous, allow_elevation);
        report.elevation_requested = report.elevation_requested || restored.elevation_requested;
        report.elevation_cancelled = report.elevation_cancelled || restored.elevation_cancelled;
        if (restored.confirmed) {
            outcome.status = DnsApplyOutcomeStatus::RolledBack;
            // `confirmed` describes the requested change, not the rollback. An
            // originally confirmed IPv4 apply that was later rolled back stays
            // confirmed; an unconfirmed write that was rolled back must never
            // be presented as confirmed success.
            outcome.confirmed = original_was_confirmed;
            outcome.message += " The previous " + protocol_text(outcome.protocol) +
                               " DNS configuration was restored and confirmed.";
        } else {
            outcome.status = DnsApplyOutcomeStatus::RollbackFailed;
            outcome.confirmed = false;
            outcome.message += " Rollback failed: " + restored.error;
        }
    }
    report.ok = false;
    report.error = "DNS changes failed. " + outcome_summary(report);
    return report;
}

DnsApplyReport restore_previous_dns(DnsSystemApi& system, DnsElevationRunner* elevation,
                                    DnsRollbackStore& rollback, const std::string& adapter_guid,
                                    bool allow_elevation,
                                    const std::function<std::int64_t()>& now_ms) {
    (void)now_ms;  // Restoring existing records must not create timestamped ones.
    DnsApplyReport report;
    const std::string guid = canonicalize_adapter_guid(adapter_guid);
    if (guid.empty()) {
        report.error = "The network adapter GUID is invalid.";
        return report;
    }
    std::vector<DnsRollbackRecord> records = rollback.for_adapter(guid);
    if (records.empty()) {
        report.error = "No previous DNS configuration is saved for this adapter.";
        return report;
    }
    std::stable_sort(records.begin(), records.end(),
                     [](const auto& left, const auto& right) {
                         return static_cast<int>(left.protocol) < static_cast<int>(right.protocol);
                     });
    report.outcomes.reserve(records.size());
    bool persistence_failed = false;
    bool restore_cancelled = false;
    for (const DnsRollbackRecord& record : records) {
        DnsProtocolApplyOutcome outcome;
        outcome.protocol = record.protocol;
        outcome.previous = record.previous;
        if (restore_cancelled) {
            outcome.status = DnsApplyOutcomeStatus::NotAttempted;
            outcome.confirmed = false;
            outcome.message =
                "Not attempted because the earlier elevated DNS restore was cancelled.";
            report.outcomes.push_back(std::move(outcome));
            continue;
        }
        ConfirmedWriteResult restored;
        bool already_active = false;
        std::string config_error;
        if (record.previous.protocol != record.protocol ||
            !validate_observed_dns_config(record.previous, config_error)) {
            restored.error = config_error.empty()
                                 ? "The saved DNS record has a mismatched configuration protocol."
                                 : "The saved DNS configuration is invalid: " + config_error;
        } else if (dns_already_active(system, guid, record.previous)) {
            // A successful validated read proved the saved configuration is
            // already active: no write, no UAC, and the record can be retired.
            restored.confirmed = true;
            already_active = true;
        } else {
            restored = write_and_confirm_one(system, elevation, guid, record.previous,
                                             allow_elevation);
        }
        report.elevation_requested = report.elevation_requested || restored.elevation_requested;
        report.elevation_cancelled = report.elevation_cancelled || restored.elevation_cancelled;
        if (restored.confirmed) {
            // Applied describes a confirmed restoration here; Cancelled,
            // Failed, and NotAttempted remain reserved for their exact meanings.
            outcome.status = DnsApplyOutcomeStatus::Applied;
            outcome.confirmed = true;
            outcome.message = already_active
                                  ? "Previous " + protocol_text(record.protocol) +
                                        " DNS configuration is already active; no write or "
                                        "elevation was required."
                                  : "Previous " + protocol_text(record.protocol) +
                                        " DNS configuration restored and confirmed.";
            const std::optional<std::filesystem::path> bound_path =
                matching_bound_rollback_path(rollback);
            if (bound_path) {
                DnsRollbackStore next = rollback;
                next.erase(guid, record.protocol);
                std::string save_error;
                if (!write_rollback_file(next.records(), *bound_path, save_error)) {
                    persistence_failed = true;
                    outcome.message +=
                        " The DNS restore was confirmed, but its saved rollback record could not be removed: " +
                        save_error;
                } else {
                    rollback = std::move(next);
                    remember_rollback_binding(rollback, *bound_path);
                }
            } else {
                rollback.erase(guid, record.protocol);
            }
        } else if (restored.elevation_cancelled) {
            outcome.status = DnsApplyOutcomeStatus::Cancelled;
            outcome.message = "Restoring the previous " + protocol_text(record.protocol) +
                              " DNS configuration was cancelled: " + restored.error;
            // A refused consent prompt must not immediately trigger another
            // prompt (or any direct write) for the remaining protocols.
            restore_cancelled = true;
        } else {
            outcome.status = DnsApplyOutcomeStatus::Failed;
            outcome.message = "Failed to restore previous " + protocol_text(record.protocol) +
                              " DNS configuration: " + restored.error;
        }
        report.outcomes.push_back(std::move(outcome));
    }
    const bool all_confirmed = std::all_of(report.outcomes.begin(), report.outcomes.end(),
                                            [](const auto& outcome) { return outcome.confirmed; });
    report.ok = all_confirmed && !persistence_failed;
    if (!report.ok) {
        report.error = persistence_failed ? "DNS restoration could not be completely recorded. "
                                          : "Previous DNS settings were not fully restored. ";
        report.error += outcome_summary(report);
    } else {
        report.error.clear();
    }
    return report;
}

DnsFlushResult execute_flush_dns(DnsFlushRunner& runner, DnsElevationRunner* elevation,
                                 bool allow_elevation) {
    DnsFlushResult direct = runner.run_flush();
    if (direct.ok) return direct;
    if (!direct.elevation_required || !allow_elevation || elevation == nullptr) return direct;
    DnsFlushResult elevated = elevation->flush_dns_elevated();
    elevated.elevation_used = true;
    if (elevated.cancelled) {
        elevated.ok = false;
        if (elevated.error.empty()) {
            elevated.error = "Elevation was cancelled; the DNS cache was not flushed.";
        }
    } else if (!elevated.ok && elevated.error.empty()) {
        elevated.error = "The elevated DNS cache flush did not succeed.";
    }
    return elevated;
}

DnsFlushResult parse_flush_process_result(int exit_code, bool timed_out, std::string output) {
    DnsFlushResult result;
    result.exit_code = exit_code;
    result.output = std::move(output);
    if (timed_out) {
        result.timed_out = true;
        result.elevation_required =
            flush_output_requires_elevation(result.output) || exit_code == 5;
        result.error = "ipconfig /flushdns timed out.";
        return result;
    }
    if (exit_code == 0) {
        result.ok = true;
        result.error.clear();
        return result;
    }
    result.elevation_required =
        flush_output_requires_elevation(result.output) || exit_code == 5;
    result.error = "ipconfig /flushdns failed with exit code " + std::to_string(exit_code) + ".";
    const std::string sanitized = sanitized_flush_output(result.output);
    if (!sanitized.empty()) result.error += " " + sanitized;
    return result;
}
}  // namespace mnm
