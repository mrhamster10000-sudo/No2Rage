#include "mnm/infrastructure/windows_dns.hpp"

#include "mnm/app/json_lite.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WINVER
#define WINVER 0x0A00
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <aclapi.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <sddl.h>

// GUID conversion and numeric IP formatting require these import libraries in
// addition to the application-supplied iphlpapi, shell32 and advapi32 links.
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "ws2_32.lib")

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cwctype>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace mnm {
namespace {
constexpr std::size_t max_operation_file_bytes = 64u * 1024u;
constexpr std::size_t max_flush_output_bytes = 64u * 1024u;
constexpr DWORD flush_timeout_ms = 15000;
constexpr DWORD elevation_wait_ms = 60000;

void set_error(std::string* error, std::string message) {
    if (error) *error = std::move(message);
}

std::string ascii_lower(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (const unsigned char value : text) {
        result.push_back(value >= 'A' && value <= 'Z' ? static_cast<char>(value + ('a' - 'A'))
                                                   : static_cast<char>(value));
    }
    return result;
}

std::string ascii_lower(std::wstring_view text) {
    std::string result;
    result.reserve(text.size());
    for (const wchar_t value : text) {
        result.push_back(value >= L'A' && value <= L'Z'
                             ? static_cast<char>(value + (L'a' - L'A'))
                             : value <= 0x7f ? static_cast<char>(value) : '?');
    }
    return result;
}

bool has_embedded_null(std::wstring_view text) noexcept {
    return text.find(L'\0') != std::wstring_view::npos;
}

void append_fixed_hex(std::uint64_t value, int digits, std::string& out) {
    constexpr char kDigits[] = "0123456789abcdef";
    for (int shift = (digits - 1) * 4; shift >= 0; shift -= 4) {
        out.push_back(kDigits[(value >> shift) & 0x0fu]);
    }
}

bool parse_fixed_hex(std::string_view text, std::size_t offset, std::size_t length,
                     std::uint64_t& value) noexcept {
    if (offset > text.size() || text.size() - offset < length) return false;
    value = 0;
    for (std::size_t i = 0; i < length; ++i) {
        const char c = text[offset + i];
        std::uint64_t nibble = 0;
        if (c >= '0' && c <= '9') {
            nibble = static_cast<std::uint64_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            nibble = static_cast<std::uint64_t>(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            nibble = static_cast<std::uint64_t>(c - 'A' + 10);
        } else {
            return false;
        }
        value = (value << 4) | nibble;
    }
    return true;
}

bool file_identity_from_handle(HANDLE handle, DnsOperationFileIdentity& identity) noexcept {
    BY_HANDLE_FILE_INFORMATION information{};
    if (!GetFileInformationByHandle(handle, &information)) return false;
    identity.volume_serial = information.dwVolumeSerialNumber;
    identity.file_index = (static_cast<std::uint64_t>(information.nFileIndexHigh) << 32) |
                          static_cast<std::uint64_t>(information.nFileIndexLow);
    return true;
}

bool same_windows_text_case_insensitive(std::wstring_view left, std::wstring_view right) {
    if (left.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        right.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return false;
    }
    return CompareStringOrdinal(left.data(), static_cast<int>(left.size()), right.data(),
                                static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

bool wide_to_utf8(std::wstring_view text, std::string& output) {
    output.clear();
    if (text.empty()) return true;
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) return false;
    const int required = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
                                             static_cast<int>(text.size()), nullptr, 0, nullptr,
                                             nullptr);
    if (required <= 0) return false;
    output.resize(static_cast<std::size_t>(required));
    return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
                               static_cast<int>(text.size()), output.data(), required, nullptr,
                               nullptr) == required;
}

bool utf8_to_wide(std::string_view text, std::wstring& output) {
    output.clear();
    if (text.empty()) return true;
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) return false;
    const int required = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                             static_cast<int>(text.size()), nullptr, 0);
    if (required <= 0) return false;
    output.resize(static_cast<std::size_t>(required));
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                               static_cast<int>(text.size()), output.data(), required) == required;
}

std::string win32_error_text(DWORD code) {
    std::vector<wchar_t> buffer(2048);
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code,
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), buffer.data(),
        static_cast<DWORD>(buffer.size()), nullptr);
    if (length == 0) return "Windows error " + std::to_string(code);
    std::wstring text(buffer.data(), length);
    while (!text.empty() &&
           (text.back() == L'\r' || text.back() == L'\n' || text.back() == L' ' ||
            text.back() == L'\t')) {
        text.pop_back();
    }
    std::string utf8;
    if (!wide_to_utf8(text, utf8)) return "Windows error " + std::to_string(code);
    return utf8;
}

std::string windows_api_error(std::string prefix, DWORD code) {
    return std::move(prefix) + ": " + win32_error_text(code) + " (Windows error " +
           std::to_string(code) + ").";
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

bool valid_utf8(std::string_view text) {
    if (text.empty()) return true;
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) return false;
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                               static_cast<int>(text.size()), nullptr, 0) > 0;
}

std::string process_output_as_utf8(std::string_view raw) {
    if (valid_utf8(raw)) return std::string(raw);
    if (!raw.empty() && raw.size() <= static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        const int required = MultiByteToWideChar(CP_OEMCP, 0, raw.data(),
                                                 static_cast<int>(raw.size()), nullptr, 0);
        if (required > 0) {
            std::wstring wide(static_cast<std::size_t>(required), L'\0');
            if (MultiByteToWideChar(CP_OEMCP, 0, raw.data(), static_cast<int>(raw.size()),
                                    wide.data(), required) == required) {
                std::string utf8;
                if (wide_to_utf8(wide, utf8)) return utf8;
            }
        }
    }
    std::string replacement;
    replacement.reserve(raw.size());
    for (const unsigned char value : raw) {
        replacement.push_back(value < 0x80 ? static_cast<char>(value) : '?');
    }
    return replacement;
}

class ScopedHandle {
public:
    explicit ScopedHandle(HANDLE handle = nullptr) noexcept : handle_(handle) {}
    ~ScopedHandle() { reset(); }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;

    [[nodiscard]] bool valid() const noexcept {
        return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE;
    }
    [[nodiscard]] HANDLE get() const noexcept { return handle_; }
    HANDLE release() noexcept {
        const HANDLE result = handle_;
        handle_ = nullptr;
        return result;
    }
    void reset(HANDLE handle = nullptr) noexcept {
        if (valid()) CloseHandle(handle_);
        handle_ = handle;
    }

private:
    HANDLE handle_ = nullptr;
};

bool parse_windows_guid(std::string_view text, GUID& guid, DWORD& error_code,
                        std::string& error) {
    const std::string canonical = canonicalize_adapter_guid(text);
    if (canonical.empty()) {
        error_code = ERROR_INVALID_PARAMETER;
        error = "The network adapter GUID is invalid.";
        return false;
    }
    std::wstring wide;
    if (!utf8_to_wide(canonical, wide)) {
        error_code = ERROR_INVALID_PARAMETER;
        error = "The network adapter GUID is invalid.";
        return false;
    }
    const HRESULT result = CLSIDFromString(wide.c_str(), &guid);
    if (FAILED(result)) {
        error_code = HRESULT_FACILITY(result) == FACILITY_WIN32
                         ? static_cast<DWORD>(HRESULT_CODE(result))
                         : ERROR_INVALID_PARAMETER;
        error = "Windows could not parse the network adapter GUID.";
        return false;
    }
    error.clear();
    error_code = ERROR_SUCCESS;
    return true;
}

struct AdapterAddressBuffer {
    std::vector<unsigned char> storage;
    IP_ADAPTER_ADDRESSES* addresses = nullptr;
    DWORD error_code = ERROR_SUCCESS;
};

AdapterAddressBuffer query_adapter_addresses() {
    constexpr ULONG flags = GAA_FLAG_SKIP_UNICAST | GAA_FLAG_SKIP_ANYCAST |
                            GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_INCLUDE_ALL_INTERFACES;
    AdapterAddressBuffer result;
    ULONG buffer_size = 15u * 1024u;
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        try {
            result.storage.resize(buffer_size);
        } catch (...) {
            result.error_code = ERROR_NOT_ENOUGH_MEMORY;
            result.addresses = nullptr;
            return result;
        }
        ULONG required = buffer_size;
        const DWORD code =
            GetAdaptersAddresses(AF_UNSPEC, flags, nullptr,
                                 reinterpret_cast<IP_ADAPTER_ADDRESSES*>(result.storage.data()),
                                 &required);
        if (code == NO_ERROR || code == ERROR_NO_DATA) {
            result.error_code = ERROR_SUCCESS;
            result.addresses = code == NO_ERROR
                                   ? reinterpret_cast<IP_ADAPTER_ADDRESSES*>(result.storage.data())
                                   : nullptr;
            return result;
        }
        if (code != ERROR_BUFFER_OVERFLOW || attempt == 3) {
            result.error_code = code;
            result.addresses = nullptr;
            return result;
        }
        const std::uint64_t doubled = static_cast<std::uint64_t>(buffer_size) * 2u;
        const std::uint64_t next = std::max<std::uint64_t>(required, doubled);
        if (next > 16u * 1024u * 1024u) {
            result.error_code = ERROR_BUFFER_OVERFLOW;
            result.addresses = nullptr;
            return result;
        }
        buffer_size = static_cast<ULONG>(next);
    }
    result.error_code = ERROR_BUFFER_OVERFLOW;
    return result;
}

bool is_ascii_wide_space(wchar_t value) noexcept {
    return value == L' ' || value == L'\t' || value == L'\r' || value == L'\n' ||
           value == L'\f' || value == L'\v';
}

bool windows_dns_separator(wchar_t value) noexcept {
    return value == L',' || is_ascii_wide_space(value);
}

bool parse_windows_nameservers(std::wstring_view text, DnsProtocol protocol,
                               std::vector<std::string>& servers) {
    servers.clear();
    std::vector<std::string> parsed;
    for (std::size_t i = 0; i < text.size();) {
        while (i < text.size() && windows_dns_separator(text[i])) ++i;
        if (i == text.size()) break;
        const std::size_t begin = i;
        while (i < text.size() && !windows_dns_separator(text[i])) ++i;
        std::string address;
        if (!wide_to_utf8(text.substr(begin, i - begin), address)) return false;
        parsed.push_back(std::move(address));
    }
    DnsServerConfig config;
    config.protocol = protocol;
    config.mode = DnsConfigMode::Static;
    config.servers = parsed;
    if (!validate_dns_server_config(config)) return false;
    servers = std::move(parsed);
    return true;
}

void append_socket_dns_server(const SOCKET_ADDRESS& socket_address, DnsProtocol protocol,
                              std::vector<std::string>& servers) {
    if (!socket_address.lpSockaddr || socket_address.iSockaddrLength <= 0) return;
    const int family = static_cast<int>(socket_address.lpSockaddr->sa_family);
    const int required_family = protocol == DnsProtocol::Ipv6 ? AF_INET6 : AF_INET;
    if (family != required_family) return;

    wchar_t text[INET6_ADDRSTRLEN]{};
    const void* address = nullptr;
    if (protocol == DnsProtocol::Ipv4) {
        if (socket_address.iSockaddrLength < static_cast<int>(sizeof(sockaddr_in))) return;
        address = &reinterpret_cast<const sockaddr_in*>(socket_address.lpSockaddr)->sin_addr;
    } else {
        if (socket_address.iSockaddrLength < static_cast<int>(sizeof(sockaddr_in6))) return;
        address = &reinterpret_cast<const sockaddr_in6*>(socket_address.lpSockaddr)->sin6_addr;
    }
    if (!InetNtopW(required_family, address, text, std::size(text))) return;
    std::string utf8;
    if (!wide_to_utf8(text, utf8) || !is_valid_dns_address(protocol, utf8)) return;
    const std::string canonical = canonical_dns_address(protocol, utf8);
    if (!canonical.empty() && std::find(servers.begin(), servers.end(), canonical) == servers.end()) {
        servers.push_back(canonical);
    }
}

std::vector<std::string> automatic_display_servers(const std::string& adapter_guid,
                                                   DnsProtocol protocol) {
    std::vector<std::string> servers;
    const AdapterAddressBuffer adapters = query_adapter_addresses();
    if (adapters.error_code != ERROR_SUCCESS || !adapters.addresses) return servers;
    const std::string canonical_guid = canonicalize_adapter_guid(adapter_guid);
    for (const IP_ADAPTER_ADDRESSES* adapter = adapters.addresses; adapter;
         adapter = adapter->Next) {
        if (!adapter->AdapterName ||
            canonicalize_adapter_guid(adapter->AdapterName) != canonical_guid) {
            continue;
        }
        for (const IP_ADAPTER_DNS_SERVER_ADDRESS* dns = adapter->FirstDnsServerAddress; dns;
             dns = dns->Next) {
            append_socket_dns_server(dns->Address, protocol, servers);
        }
        break;
    }
    return servers;
}

const wchar_t* adapter_status_text(IF_OPER_STATUS status) noexcept {
    switch (status) {
    case IfOperStatusUp:
        return L"Up";
    case IfOperStatusDown:
        return L"Down";
    case IfOperStatusTesting:
        return L"Testing";
    case IfOperStatusDormant:
        return L"Dormant";
    case IfOperStatusNotPresent:
        return L"Not present";
    case IfOperStatusLowerLayerDown:
        return L"Lower layer down";
    case IfOperStatusUnknown:
    default:
        return L"Unknown";
    }
}

bool case_insensitive_wide_less(std::wstring_view left, std::wstring_view right) {
    if (left.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        right.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return left < right;
    }
    const int comparison = CompareStringOrdinal(left.data(), static_cast<int>(left.size()),
                                                right.data(), static_cast<int>(right.size()), TRUE);
    if (comparison == CSTR_LESS_THAN) return true;
    if (comparison == CSTR_GREATER_THAN) return false;
    return false;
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

bool strict_json_object(const json::Value& value, std::initializer_list<std::string_view> allowed,
                        std::initializer_list<std::string_view> required, std::string& error) {
    if (value.type != json::Value::Type::Object) {
        error = "expected a JSON object.";
        return false;
    }
    std::vector<std::string> seen;
    for (const auto& [key, unused] : value.object) {
        (void)unused;
        if (std::find(allowed.begin(), allowed.end(), key) == allowed.end()) {
            error = "unknown field '" + key + "'.";
            return false;
        }
        if (std::find(seen.begin(), seen.end(), key) != seen.end()) {
            error = "duplicate field '" + key + "'.";
            return false;
        }
        seen.push_back(key);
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

bool valid_absolute_path_syntax(const std::filesystem::path& path, std::string& error) {
    if (path.empty() || !path.is_absolute() || has_embedded_null(path.native())) {
        error = "DNS operation paths must be absolute and valid.";
        return false;
    }
    for (const auto& component : path) {
        if (component == L"..") {
            error = "DNS operation paths must not contain '..'.";
            return false;
        }
    }
    error.clear();
    return true;
}

std::wstring without_extended_prefix(std::wstring text) {
    constexpr std::wstring_view drive_prefix = L"\\\\?\\";
    constexpr std::wstring_view unc_prefix = L"\\\\?\\UNC\\";
    if (text.size() >= unc_prefix.size() &&
        CompareStringOrdinal(text.data(), static_cast<int>(unc_prefix.size()), unc_prefix.data(),
                             static_cast<int>(unc_prefix.size()), TRUE) == CSTR_EQUAL) {
        return L"\\\\" + text.substr(unc_prefix.size());
    }
    if (text.size() >= drive_prefix.size() + 2 &&
        CompareStringOrdinal(text.data(), static_cast<int>(drive_prefix.size()), drive_prefix.data(),
                             static_cast<int>(drive_prefix.size()), TRUE) == CSTR_EQUAL &&
        ((text[4] >= L'A' && text[4] <= L'Z') || (text[4] >= L'a' && text[4] <= L'z')) &&
        text[5] == L':') {
        return text.substr(4);
    }
    return text;
}

bool windows_paths_equal(const std::filesystem::path& left, const std::filesystem::path& right) {
    const std::wstring left_text = without_extended_prefix(left.lexically_normal().native());
    const std::wstring right_text = without_extended_prefix(right.lexically_normal().native());
    return same_windows_text_case_insensitive(left_text, right_text);
}

bool canonical_directory(const std::filesystem::path& input, std::filesystem::path& output,
                         std::string& error) {
    if (!valid_absolute_path_syntax(input, error)) return false;
    std::error_code ec;
    output = std::filesystem::weakly_canonical(input.lexically_normal(), ec);
    if (ec || output.empty() || !output.is_absolute()) {
        error = "Could not canonicalize a DNS operation directory: " + ec.message();
        return false;
    }
    error.clear();
    return true;
}

bool path_components_safe(const std::filesystem::path& input, bool allow_missing_leaf,
                          std::string& error) {
    std::string syntax_error;
    if (!valid_absolute_path_syntax(input, syntax_error)) {
        error = syntax_error;
        return false;
    }
    const std::filesystem::path normalized = input.lexically_normal();
    std::filesystem::path current;
    for (auto it = normalized.begin(); it != normalized.end(); ++it) {
        current /= *it;
        const bool leaf = std::next(it) == normalized.end();
        const DWORD attributes = GetFileAttributesW(current.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            const DWORD code = GetLastError();
            if (leaf && allow_missing_leaf &&
                (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)) {
                continue;
            }
            error = windows_api_error("Could not inspect a DNS operation path component", code);
            return false;
        }
        if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            error = "DNS operation paths must not contain a reparse point.";
            return false;
        }
        if (!leaf && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            error = "A DNS operation path has a non-directory parent component.";
            return false;
        }
        if (leaf && !allow_missing_leaf && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            error = "The DNS operation file must be a regular file.";
            return false;
        }
    }
    error.clear();
    return true;
}

bool get_final_handle_path(HANDLE handle, std::filesystem::path& output, std::string& error) {
    const DWORD required = GetFinalPathNameByHandleW(handle, nullptr, 0,
                                                     FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (required == 0) {
        error = windows_api_error("Could not inspect the opened DNS operation file",
                                  GetLastError());
        return false;
    }
    std::vector<wchar_t> buffer(static_cast<std::size_t>(required) + 1);
    const DWORD length = GetFinalPathNameByHandleW(handle, buffer.data(),
                                                   static_cast<DWORD>(buffer.size()),
                                                   FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (length == 0 || length >= buffer.size()) {
        error = windows_api_error("Could not resolve the opened DNS operation file",
                                  GetLastError());
        return false;
    }
    output = std::filesystem::path(std::wstring(buffer.data(), length)).lexically_normal();
    error.clear();
    return true;
}

bool read_handle_bounded(HANDLE handle, std::size_t limit, std::string& contents,
                         std::string& error) {
    BY_HANDLE_FILE_INFORMATION information{};
    if (!GetFileInformationByHandle(handle, &information)) {
        error = windows_api_error("Could not inspect the DNS operation file", GetLastError());
        return false;
    }
    if ((information.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) !=
        0) {
        error = "The DNS operation file must be a regular, non-reparse file.";
        return false;
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(handle, &size) || size.QuadPart < 0 ||
        static_cast<unsigned long long>(size.QuadPart) > limit) {
        error = "The DNS operation file is too large or unreadable.";
        return false;
    }
    contents.clear();
    contents.resize(static_cast<std::size_t>(size.QuadPart));
    std::size_t offset = 0;
    while (offset < contents.size()) {
        const DWORD chunk = static_cast<DWORD>(
            std::min<std::size_t>(contents.size() - offset, 64u * 1024u));
        DWORD read = 0;
        if (!ReadFile(handle, contents.data() + offset, chunk, &read, nullptr) || read == 0) {
            error = windows_api_error("Could not read the DNS operation file", GetLastError());
            return false;
        }
        offset += read;
    }
    error.clear();
    return true;
}

bool get_current_user_sid_text(std::wstring& text) {
    ScopedHandle token;
    HANDLE raw_token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token)) return false;
    token.reset(raw_token);
    DWORD required = 0;
    GetTokenInformation(token.get(), TokenUser, nullptr, 0, &required);
    if (required == 0 || GetLastError() != ERROR_INSUFFICIENT_BUFFER) return false;
    std::vector<unsigned char> buffer(required);
    if (!GetTokenInformation(token.get(), TokenUser, buffer.data(), required, &required)) {
        return false;
    }
    const TOKEN_USER* user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
    LPWSTR sid_text = nullptr;
    if (!ConvertSidToStringSidW(user->User.Sid, &sid_text) || !sid_text) return false;
    text = sid_text;
    LocalFree(sid_text);
    return true;
}

class RestrictiveFileSecurity {
public:
    explicit RestrictiveFileSecurity(const std::wstring& additional_user_sid = {}) {
        std::wstring current_user_sid;
        (void)get_current_user_sid_text(current_user_sid);
        if (current_user_sid.empty() && additional_user_sid.empty()) return;
        std::wstring sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)";
        if (!additional_user_sid.empty()) {
            sddl += L"(A;;GRGW;;;" + additional_user_sid + L")";
        }
        if (!current_user_sid.empty() && current_user_sid != additional_user_sid) {
            sddl += L"(A;;GRGW;;;" + current_user_sid + L")";
        }
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) {
            return;
        }
        descriptor_ = descriptor;
        attributes_.nLength = sizeof(SECURITY_ATTRIBUTES);
        attributes_.lpSecurityDescriptor = descriptor_;
        attributes_.bInheritHandle = FALSE;
    }
    ~RestrictiveFileSecurity() {
        if (descriptor_) LocalFree(descriptor_);
    }
    RestrictiveFileSecurity(const RestrictiveFileSecurity&) = delete;
    RestrictiveFileSecurity& operator=(const RestrictiveFileSecurity&) = delete;

    [[nodiscard]] SECURITY_ATTRIBUTES* get() noexcept {
        return descriptor_ ? &attributes_ : nullptr;
    }

private:
    PSECURITY_DESCRIPTOR descriptor_ = nullptr;
    SECURITY_ATTRIBUTES attributes_{};
};

// Creates a new operation file without overwriting. When `retained_handle` is
// supplied the open write handle (share mode FILE_SHARE_READ only) is returned
// to the caller instead of being closed: no other writer or delete can then
// replace the request while UAC consent is pending, while the elevated helper
// can still open it for reading with FILE_SHARE_READ | FILE_SHARE_WRITE.
bool write_new_operation_file(const std::filesystem::path& path, std::string_view text,
                              const std::wstring& additional_user_sid, std::string& error,
                              bool inherit_security_when_owner_unknown = false,
                              ScopedHandle* retained_handle = nullptr,
                              DnsOperationFileIdentity* file_identity = nullptr) {
    if (text.size() > max_operation_file_bytes) {
        error = "The DNS operation file would exceed 64 KiB.";
        return false;
    }
    RestrictiveFileSecurity security(additional_user_sid);
    // If request validation failed before its owner could be read, inherited
    // directory permissions keep the response readable by the original caller.
    SECURITY_ATTRIBUTES* security_attributes =
        inherit_security_when_owner_unknown && additional_user_sid.empty() ? nullptr : security.get();
    ScopedHandle handle(CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, security_attributes,
                                    CREATE_NEW,
                                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH |
                                        FILE_FLAG_OPEN_REPARSE_POINT,
                                    nullptr));
    if (!handle.valid()) {
        const DWORD code = GetLastError();
        if (code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS) {
            error = "The DNS operation file already exists and was not overwritten.";
        } else {
            error = windows_api_error("Could not create the DNS operation file", code);
        }
        return false;
    }
    auto discard = [&]() {
        FILE_DISPOSITION_INFO disposition{};
        disposition.DeleteFile = TRUE;
        (void)SetFileInformationByHandle(handle.get(), FileDispositionInfo, &disposition,
                                         sizeof(disposition));
        handle.reset();
    };
    BY_HANDLE_FILE_INFORMATION information{};
    if (!GetFileInformationByHandle(handle.get(), &information) ||
        (information.dwFileAttributes &
         (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) {
        error = "The DNS operation file is not a regular, non-reparse file.";
        discard();
        return false;
    }
    std::filesystem::path final_path;
    if (!get_final_handle_path(handle.get(), final_path, error) ||
        !windows_paths_equal(final_path, path)) {
        if (error.empty()) error = "The DNS operation file changed while it was being opened.";
        discard();
        return false;
    }
    DnsOperationFileIdentity identity{};
    if ((retained_handle || file_identity) && !file_identity_from_handle(handle.get(), identity)) {
        error = windows_api_error("Could not identify the DNS operation file", GetLastError());
        discard();
        return false;
    }
    std::size_t offset = 0;
    while (offset < text.size()) {
        const DWORD chunk = static_cast<DWORD>(
            std::min<std::size_t>(text.size() - offset, max_operation_file_bytes));
        DWORD written = 0;
        if (!WriteFile(handle.get(), text.data() + offset, chunk, &written, nullptr) ||
            written == 0) {
            error = windows_api_error("Could not write the DNS operation file", GetLastError());
            discard();
            return false;
        }
        offset += written;
    }
    if (!FlushFileBuffers(handle.get())) {
        error = windows_api_error("Could not flush the DNS operation file", GetLastError());
        discard();
        return false;
    }
    if (file_identity) *file_identity = identity;
    if (retained_handle) {
        retained_handle->reset(handle.release());
    } else {
        handle.reset();
    }
    error.clear();
    return true;
}

bool get_handle_owner_sid_text(HANDLE handle, std::wstring& text) {
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    const DWORD code = GetSecurityInfo(handle, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner,
                                       nullptr, nullptr, nullptr, &descriptor);
    if (code != ERROR_SUCCESS || !owner) {
        if (descriptor) LocalFree(descriptor);
        return false;
    }
    LPWSTR sid_text = nullptr;
    const bool converted = ConvertSidToStringSidW(owner, &sid_text) && sid_text;
    if (converted) text = sid_text;
    if (sid_text) LocalFree(sid_text);
    LocalFree(descriptor);
    return converted;
}

// Opens an operation file for reading. FILE_SHARE_WRITE is required so the
// elevated helper can read a request while the non-elevated caller still holds
// its share-restricted (FILE_SHARE_READ) write handle across the UAC wait.
// FILE_SHARE_DELETE is deliberately omitted so the file cannot be replaced
// while it is being read. Optionally returns the opened file's identity.
bool read_safe_operation_file(const std::filesystem::path& path, std::string& contents,
                              std::wstring* owner_sid, std::string& error,
                              DnsOperationFileIdentity* identity = nullptr) {
    ScopedHandle handle(CreateFileW(path.c_str(), GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN,
                                    nullptr));
    if (!handle.valid()) {
        error = windows_api_error("Could not open the DNS operation file", GetLastError());
        return false;
    }
    FILE_ATTRIBUTE_TAG_INFO tag_info{};
    if (!GetFileInformationByHandleEx(handle.get(), FileAttributeTagInfo, &tag_info,
                                      sizeof(tag_info))) {
        error = windows_api_error("Could not inspect the DNS operation file attributes",
                                  GetLastError());
        return false;
    }
    if ((tag_info.FileAttributes &
         (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) {
        error = "The DNS operation file must be a regular, non-reparse file.";
        return false;
    }
    std::filesystem::path final_path;
    if (!get_final_handle_path(handle.get(), final_path, error) ||
        !windows_paths_equal(final_path, path)) {
        if (error.empty()) error = "The DNS operation file path changed while it was being opened.";
        return false;
    }
    if (!path_components_safe(path, false, error)) return false;
    if (!read_handle_bounded(handle.get(), max_operation_file_bytes, contents, error)) return false;
    if (owner_sid) {
        owner_sid->clear();
        (void)get_handle_owner_sid_text(handle.get(), *owner_sid);
    }
    if (identity) {
        if (!file_identity_from_handle(handle.get(), *identity)) {
            error = windows_api_error("Could not identify the DNS operation file", GetLastError());
            return false;
        }
    }
    error.clear();
    return true;
}

// Non-elevated caller side: opens the operation directory with sharing that
// allows the helper to read/list it but denies rename or delete of the
// directory while the UAC consent prompt and helper are pending.
bool open_operation_directory_guard(const std::filesystem::path& operation_directory,
                                    ScopedHandle& guard, DnsOperationFileIdentity& identity,
                                    std::string& error) {
    std::filesystem::path canonical_directory_path;
    if (!canonical_directory(operation_directory, canonical_directory_path, error)) return false;
    ScopedHandle handle(CreateFileW(
        operation_directory.c_str(),
        FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | READ_CONTROL,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!handle.valid()) {
        error = windows_api_error("Could not open the DNS operations directory",
                                  GetLastError());
        return false;
    }
    FILE_ATTRIBUTE_TAG_INFO tag_info{};
    if (!GetFileInformationByHandleEx(handle.get(), FileAttributeTagInfo, &tag_info,
                                      sizeof(tag_info))) {
        error = windows_api_error("Could not inspect the DNS operations directory",
                                  GetLastError());
        return false;
    }
    if ((tag_info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
        (tag_info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        error = "The DNS operations directory must be a regular, non-reparse directory.";
        return false;
    }
    std::filesystem::path final_path;
    if (!get_final_handle_path(handle.get(), final_path, error)) return false;
    if (!windows_paths_equal(final_path, canonical_directory_path)) {
        error = "The DNS operations directory changed while it was being opened.";
        return false;
    }
    if (!file_identity_from_handle(handle.get(), identity)) {
        error = windows_api_error("Could not identify the DNS operations directory",
                                  GetLastError());
        return false;
    }
    guard.reset(handle.release());
    error.clear();
    return true;
}

// Elevated helper side: opens the request's parent directory and proves it is
// the same directory whose handle the caller kept open during UAC consent.
bool verify_operation_directory_identity(const std::filesystem::path& canonical_parent,
                                         const DnsOperationFileIdentity& expected,
                                         std::string& error) {
    ScopedHandle directory(CreateFileW(
        canonical_parent.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | READ_CONTROL,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!directory.valid()) {
        error = windows_api_error("Could not open the DNS operation directory for verification",
                                  GetLastError());
        return false;
    }
    FILE_ATTRIBUTE_TAG_INFO tag_info{};
    if (!GetFileInformationByHandleEx(directory.get(), FileAttributeTagInfo, &tag_info,
                                      sizeof(tag_info))) {
        error = windows_api_error("Could not inspect the DNS operation directory", GetLastError());
        return false;
    }
    if ((tag_info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
        (tag_info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        error = "The DNS operation directory must be a regular, non-reparse directory.";
        return false;
    }
    std::filesystem::path final_path;
    if (!get_final_handle_path(directory.get(), final_path, error)) return false;
    if (!windows_paths_equal(final_path, canonical_parent)) {
        error = "The DNS operation directory path changed while the request was pending.";
        return false;
    }
    DnsOperationFileIdentity actual{};
    if (!file_identity_from_handle(directory.get(), actual)) {
        error = windows_api_error("Could not identify the DNS operation directory",
                                  GetLastError());
        return false;
    }
    if (!(actual == expected)) {
        error = "The DNS operation directory does not match the directory selected for this request.";
        return false;
    }
    error.clear();
    return true;
}

std::filesystem::path current_module_path(std::string& error) {
    std::vector<wchar_t> buffer(MAX_PATH);
    for (;;) {
        const DWORD length =
            GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0) {
            error = windows_api_error("Could not locate the DNS helper executable", GetLastError());
            return {};
        }
        if (length < buffer.size()) {
            std::filesystem::path path(std::wstring(buffer.data(), length));
            if (!path.is_absolute()) {
                error = "Windows returned a relative DNS helper path.";
                return {};
            }
            error.clear();
            return path;
        }
        if (buffer.size() >= 32768) {
            error = "The DNS helper executable path is too long.";
            return {};
        }
        buffer.resize(std::min<std::size_t>(buffer.size() * 2, 32769));
    }
}

bool operation_filename_matches(const std::filesystem::path& path, std::string_view kind);

// Different-account administrator elevation resolves the helper's own
// LocalAppData to the administrator's profile, so the request's canonical
// directory can legitimately be under the standard user's profile. Admit only
// that exact application suffix, not any directory that merely ends in
// data\dns-operations. The caller-held identity check still binds the request
// to the specific file and directory handles.
bool has_local_app_data_operation_suffix(const std::filesystem::path& canonical) {
    const std::array<std::filesystem::path, 2> suffixes{
        std::filesystem::path(L"AppData/Local/No2Rage/dns-operations"),
        // Legacy exact suffix retained so pre-migration operations remain valid
        // without admitting arbitrary directories.
        std::filesystem::path(L"AppData/Local/MOBIN Network Monitor/data/dns-operations")};
    for (const auto& suffix : suffixes) {
        auto path_it = canonical.end();
        auto suffix_it = suffix.end();
        bool matched = true;
        while (suffix_it != suffix.begin()) {
            --suffix_it;
            if (path_it == canonical.begin()) {
                matched = false;
                break;
            }
            --path_it;
            if (!same_windows_text_case_insensitive(path_it->native(), suffix_it->native())) {
                matched = false;
                break;
            }
        }
        if (!matched) continue;
        // There must be at least one real profile component before AppData (for
        // example ...\Users\<name> or a redirected profile location).
        for (auto it = canonical.begin(); it != path_it; ++it) {
            if (it->native().empty()) continue;
            if (it == canonical.begin() && canonical.has_root_name()) continue;
            if (it->native() == L"\\" || it->native() == L"/") continue;
            return true;
        }
    }
    return false;
}

bool try_add_request_operation_root(const std::filesystem::path& request_path,
                                   std::vector<std::filesystem::path>& roots) {
    std::string error;
    if (!valid_absolute_path_syntax(request_path, error) ||
        !operation_filename_matches(request_path, "request-")) {
        return false;
    }
    std::filesystem::path request_parent;
    if (!canonical_directory(request_path.parent_path(), request_parent, error) ||
        !path_components_safe(request_path, false, error)) {
        return false;
    }
    std::string request_text;
    std::wstring request_owner_sid;
    if (!read_safe_operation_file(request_path, request_text, &request_owner_sid, error) ||
        request_owner_sid.empty()) {
        return false;
    }
    const std::optional<json::Value> root = json::parse(request_text);
    if (!root || root->type != json::Value::Type::Object) return false;
    const json::Value* operation_directory = root->find("operationDirectory");
    if (!operation_directory || operation_directory->type != json::Value::Type::String) return false;
    std::wstring wide_directory;
    if (!utf8_to_wide(operation_directory->string, wide_directory)) return false;
    const std::filesystem::path supplied(wide_directory);
    if (!valid_absolute_path_syntax(supplied, error)) return false;
    std::filesystem::path canonical_supplied;
    if (!canonical_directory(supplied, canonical_supplied, error) ||
        !windows_paths_equal(canonical_supplied, request_parent) ||
        !path_components_safe(supplied, true, error)) {  // leaf is a directory
        return false;
    }
    if (!has_local_app_data_operation_suffix(canonical_supplied)) return false;
    ScopedHandle directory(CreateFileW(supplied.c_str(), READ_CONTROL,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                       OPEN_EXISTING,
                                       FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                       nullptr));
    if (!directory.valid()) return false;
    std::wstring directory_owner_sid;
    if (!get_handle_owner_sid_text(directory.get(), directory_owner_sid) ||
        directory_owner_sid.empty() || directory_owner_sid != request_owner_sid) {
        return false;
    }
    for (const std::filesystem::path& existing : roots) {
        std::error_code ec;
        const std::filesystem::path canonical_existing =
            std::filesystem::weakly_canonical(existing.lexically_normal(), ec);
        if (!ec && windows_paths_equal(canonical_existing, canonical_supplied)) return true;
    }
    roots.push_back(canonical_supplied);
    return true;
}

bool expected_operation_roots(std::vector<std::filesystem::path>& roots, std::string& error,
                              const std::filesystem::path* request_path = nullptr) {
    const std::filesystem::path executable = current_module_path(error);
    if (executable.empty()) return false;
    PWSTR raw_local_app_data = nullptr;
    const HRESULT known_folder_result =
        SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &raw_local_app_data);
    if (FAILED(known_folder_result) || !raw_local_app_data) {
        if (raw_local_app_data) CoTaskMemFree(raw_local_app_data);
        error = "Windows could not locate the local application data folder.";
        return false;
    }
    const std::filesystem::path local_app_data(raw_local_app_data);
    CoTaskMemFree(raw_local_app_data);
    if (!local_app_data.is_absolute()) {
        error = "Windows returned an invalid local application data folder.";
        return false;
    }
    roots.clear();
    roots.push_back(executable.parent_path() / L"data" / L"dns-operations");
    roots.push_back(local_app_data / L"No2Rage" / L"dns-operations");
    roots.push_back(local_app_data / L"MOBIN Network Monitor" / L"data" / L"dns-operations");
    if (request_path) (void)try_add_request_operation_root(*request_path, roots);
    error.clear();
    return true;
}

bool operation_filename_matches(const std::filesystem::path& path, std::string_view kind) {
    const std::string name = ascii_lower(path.filename().native());
    const std::string prefix = ascii_lower(kind);
    if (name.size() != prefix.size() + 32 + 5 || name.compare(0, prefix.size(), prefix) != 0) {
        return false;
    }
    if (name.substr(name.size() - 5) != ".json") return false;
    for (std::size_t i = prefix.size(); i < prefix.size() + 32; ++i) {
        const char value = name[i];
        if (!((value >= '0' && value <= '9') || (value >= 'a' && value <= 'f'))) return false;
    }
    return true;
}

bool allowed_operation_parent(const std::filesystem::path& canonical_parent,
                              const std::vector<std::filesystem::path>& roots,
                              std::string& error) {
    // The GUI legitimately chooses either standalone layout. An elevated token
    // can have different write access, so recognize both exact allowlisted
    // roots rather than probing or creating a directory while elevated.
    for (const std::filesystem::path& root : roots) {
        std::error_code ec;
        const std::filesystem::path canonical_root =
            std::filesystem::weakly_canonical(root.lexically_normal(), ec);
        if (!ec && windows_paths_equal(canonical_parent, canonical_root)) {
            error.clear();
            return true;
        }
    }
    error = "The DNS operation path is outside the expected DNS operations directory.";
    return false;
}

bool validate_response_file_path(const std::filesystem::path& input,
                                 const std::vector<std::filesystem::path>& roots,
                                 std::filesystem::path& output,
                                 std::filesystem::path& canonical_parent,
                                 std::string& error) {
    if (!valid_absolute_path_syntax(input, error)) return false;
    if (!operation_filename_matches(input, "response-")) {
        error = "The DNS response file name is invalid.";
        return false;
    }
    if (!canonical_directory(input.parent_path(), canonical_parent, error)) return false;
    if (!allowed_operation_parent(canonical_parent, roots, error)) return false;
    if (!path_components_safe(input, true, error)) return false;
    const DWORD attributes = GetFileAttributesW(input.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES) {
        error = "The DNS response file already exists and will not be overwritten.";
        return false;
    }
    const DWORD code = GetLastError();
    if (code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND) {
        error = windows_api_error("Could not inspect the DNS response path", code);
        return false;
    }
    output = canonical_parent / input.filename();
    error.clear();
    return true;
}

bool validate_request_file_path(const std::filesystem::path& input,
                                const std::filesystem::path& response_parent,
                                std::filesystem::path& output, std::string& error) {
    if (!valid_absolute_path_syntax(input, error)) return false;
    if (!operation_filename_matches(input, "request-")) {
        error = "The DNS request file name is invalid.";
        return false;
    }
    std::filesystem::path request_parent;
    if (!canonical_directory(input.parent_path(), request_parent, error)) return false;
    if (!windows_paths_equal(request_parent, response_parent)) {
        error = "The DNS request and response files must have the same parent directory.";
        return false;
    }
    if (!path_components_safe(input, false, error)) return false;
    output = request_parent / input.filename();
    error.clear();
    return true;
}

struct ElevatedRequest {
    enum class Kind { ApplyDns, FlushDns };
    Kind kind = Kind::ApplyDns;
    std::string adapter_guid;
    DnsServerConfig config;
    std::filesystem::path operation_directory;
    bool has_operation_directory = false;
};

bool parse_elevated_request(std::string_view text, ElevatedRequest& request, DWORD& error_code,
                            std::string& error) {
    const std::optional<json::Value> root = json::parse(text);
    if (!root) {
        error_code = ERROR_INVALID_DATA;
        error = "Invalid elevated DNS request: malformed JSON.";
        return false;
    }
    if (root->type != json::Value::Type::Object) {
        error_code = ERROR_INVALID_PARAMETER;
        error = "Invalid elevated DNS request: expected a JSON object.";
        return false;
    }
    std::int64_t schema_version = 0;
    const json::Value* schema = root->find("schemaVersion");
    const json::Value* operation = root->find("operation");
    if (!schema || !read_json_integer(*schema, schema_version) || schema_version != 1) {
        error_code = ERROR_INVALID_PARAMETER;
        error = "Invalid elevated DNS request: schemaVersion must be 1.";
        return false;
    }
    if (!operation || operation->type != json::Value::Type::String) {
        error_code = ERROR_INVALID_PARAMETER;
        error = "Invalid elevated DNS request: operation must be a string.";
        return false;
    }
    auto invalid = [&](std::string message) {
        error_code = ERROR_INVALID_PARAMETER;
        error = "Invalid elevated DNS request: " + std::move(message);
        return false;
    };
    if (const json::Value* operation_directory = root->find("operationDirectory")) {
        if (operation_directory->type != json::Value::Type::String) {
            return invalid("operationDirectory must be a string.");
        }
        std::wstring wide_directory;
        std::string path_error;
        if (!utf8_to_wide(operation_directory->string, wide_directory)) {
            return invalid("operationDirectory is not valid UTF-8.");
        }
        const std::filesystem::path candidate(wide_directory);
        if (!valid_absolute_path_syntax(candidate, path_error)) {
            return invalid("operationDirectory is invalid: " + path_error);
        }
        request.operation_directory = candidate.lexically_normal();
        request.has_operation_directory = true;
    }
    if (operation->string == "flush_dns") {
        std::string shape_error;
        if (!strict_json_object(*root, {"schemaVersion", "operation", "operationDirectory"},
                                {"schemaVersion", "operation"}, shape_error)) {
            return invalid(shape_error);
        }
        const std::filesystem::path parsed_directory = std::move(request.operation_directory);
        const bool had_directory = request.has_operation_directory;
        request = ElevatedRequest{};
        request.kind = ElevatedRequest::Kind::FlushDns;
        request.operation_directory = parsed_directory;
        request.has_operation_directory = had_directory;
        error.clear();
        error_code = ERROR_SUCCESS;
        return true;
    }
    if (operation->string != "apply_dns") {
        return invalid("operation must be apply_dns or flush_dns.");
    }
    std::string shape_error;
    if (!strict_json_object(*root,
                            {"schemaVersion", "operation", "adapterGuid", "protocol", "mode",
                             "servers"},
                            {"schemaVersion", "operation", "adapterGuid", "protocol", "mode", "servers",
                             "operationDirectory"},
                            shape_error)) {
        return invalid(shape_error);
    }
    const json::Value* guid = root->find("adapterGuid");
    const json::Value* protocol = root->find("protocol");
    const json::Value* mode = root->find("mode");
    const json::Value* servers = root->find("servers");
    if (!guid || guid->type != json::Value::Type::String || !protocol || !mode ||
        mode->type != json::Value::Type::String) {
        return invalid("adapterGuid, protocol, and mode have invalid types.");
    }
    std::int64_t protocol_number = 0;
    if (!read_json_integer(*protocol, protocol_number) ||
        (protocol_number != 4 && protocol_number != 6)) {
        return invalid("protocol must be 4 or 6.");
    }
    DnsServerConfig config;
    config.protocol = static_cast<DnsProtocol>(protocol_number);
    if (mode->string == "automatic") {
        config.mode = DnsConfigMode::Automatic;
    } else if (mode->string == "static") {
        config.mode = DnsConfigMode::Static;
    } else {
        return invalid("mode must be automatic or static.");
    }
    if (servers) {
        if (servers->type != json::Value::Type::Array) return invalid("servers must be an array.");
        if (config.mode == DnsConfigMode::Automatic && !servers->array.empty()) {
            return invalid("automatic DNS requires absent or empty servers.");
        }
        for (const json::Value& server : servers->array) {
            if (server.type != json::Value::Type::String) {
                return invalid("servers must contain only strings.");
            }
            config.servers.push_back(server.string);
        }
    } else if (config.mode == DnsConfigMode::Static) {
        return invalid("static DNS requires one or two servers.");
    }
    std::string validation_error;
    if (!validate_dns_server_config(config, &validation_error)) return invalid(validation_error);
    const std::string canonical_guid = canonicalize_adapter_guid(guid->string);
    if (canonical_guid.empty()) return invalid("adapterGuid is invalid.");
    const std::filesystem::path parsed_directory = std::move(request.operation_directory);
    const bool had_directory = request.has_operation_directory;
    request = ElevatedRequest{};
    request.kind = ElevatedRequest::Kind::ApplyDns;
    request.adapter_guid = canonical_guid;
    request.config = std::move(config);
    request.operation_directory = parsed_directory;
    request.has_operation_directory = had_directory;
    error.clear();
    error_code = ERROR_SUCCESS;
    return true;
}

struct ElevatedResponse {
    bool ok = false;
    std::uint32_t error_code = 0;
    std::string error;
    bool confirmed = false;
    int exit_code = -1;
    std::string output;
};

bool parse_elevated_response(std::string_view text, ElevatedResponse& response,
                             std::string& error) {
    const std::optional<json::Value> root = json::parse(text);
    if (!root) {
        error = "The elevated DNS helper returned malformed JSON.";
        return false;
    }
    std::string shape_error;
    if (!strict_json_object(*root,
                            {"schemaVersion", "ok", "errorCode", "error", "confirmed", "exitCode",
                             "output"},
                            {"schemaVersion", "ok", "errorCode", "error", "confirmed", "exitCode",
                             "output"},
                            shape_error)) {
        error = "Invalid elevated DNS helper response: " + shape_error;
        return false;
    }
    std::int64_t schema_version = 0;
    std::int64_t error_code = 0;
    std::int64_t exit_code = 0;
    const json::Value* schema = root->find("schemaVersion");
    const json::Value* ok = root->find("ok");
    const json::Value* code = root->find("errorCode");
    const json::Value* message = root->find("error");
    const json::Value* confirmed = root->find("confirmed");
    const json::Value* exit = root->find("exitCode");
    const json::Value* output = root->find("output");
    if (!schema || !read_json_integer(*schema, schema_version) || schema_version != 1 || !ok ||
        ok->type != json::Value::Type::Bool || !code || !message ||
        message->type != json::Value::Type::String || !confirmed ||
        confirmed->type != json::Value::Type::Bool || !exit ||
        !output || output->type != json::Value::Type::String ||
        !read_json_integer(*code, error_code) || error_code < 0 ||
        error_code > std::numeric_limits<std::uint32_t>::max() ||
        !read_json_integer(*exit, exit_code) ||
        exit_code < std::numeric_limits<int>::min() ||
        exit_code > std::numeric_limits<int>::max()) {
        error = "The elevated DNS helper returned an invalid response schema.";
        return false;
    }
    response = ElevatedResponse{};
    response.ok = ok->boolean;
    response.error_code = static_cast<std::uint32_t>(error_code);
    response.error = message->string;
    response.confirmed = confirmed->boolean;
    response.exit_code = static_cast<int>(exit_code);
    response.output = output->string;
    error.clear();
    return true;
}

std::string serialize_elevated_response(ElevatedResponse response) {
    if (response.error.size() > 8192) {
        response.error = truncate_utf8(response.error, 8192 - 17) + "[error truncated]";
    }
    auto build_json = [&response]() {
        json::Value root = json::make_object();
        json::set(root, "schemaVersion", json::make_number(1));
        json::set(root, "ok", json::make_bool(response.ok));
        json::set(root, "errorCode", json::make_number(response.error_code));
        json::set(root, "error", json::make_string(response.error));
        json::set(root, "confirmed", json::make_bool(response.confirmed));
        json::set(root, "exitCode", json::make_number(response.exit_code));
        json::set(root, "output", json::make_string(response.output));
        return json::stringify(root);
    };
    std::string text = build_json();
    if (text.size() <= max_operation_file_bytes) return text;

    // Preserve captured output exactly whenever the whole response fits. Only
    // an unusually large or heavily escaped payload needs a shortened prefix.
    const std::string original_output = response.output;
    const std::string marker = "\n[output truncated]";
    std::size_t low = 0;
    std::size_t high = original_output.size();
    std::string best;
    bool found = false;
    while (low <= high) {
        const std::size_t middle = low + (high - low) / 2;
        response.output = truncate_utf8(original_output, middle) + marker;
        std::string candidate = build_json();
        if (candidate.size() <= max_operation_file_bytes) {
            best = std::move(candidate);
            found = true;
            if (middle == original_output.size()) break;
            low = middle + 1;
        } else {
            if (middle == 0) break;
            high = middle - 1;
        }
    }
    if (found) return best;
    response.output = "[output truncated]";
    return build_json();
}

bool write_elevated_response_file(const std::filesystem::path& path,
                                  const std::wstring& request_owner_sid,
                                  const ElevatedResponse& response, std::string& error) {
    const std::string text = serialize_elevated_response(response);
    return write_new_operation_file(path, text, request_owner_sid, error,
                                    request_owner_sid.empty());
}

bool prepare_runner_operation_directory(const std::filesystem::path& data_directory,
                                        std::filesystem::path& operation_directory,
                                        std::string& error) {
    if (data_directory.empty() || has_embedded_null(data_directory.native())) {
        error = "The DNS operations data directory is invalid.";
        return false;
    }
    std::error_code ec;
    const std::filesystem::path absolute = std::filesystem::absolute(data_directory, ec);
    if (ec) {
        error = "Could not resolve the DNS data directory: " + ec.message();
        return false;
    }
    operation_directory = (absolute / L"dns-operations").lexically_normal();
    std::filesystem::create_directories(operation_directory, ec);
    if (!ec) {
        const bool directory = std::filesystem::is_directory(operation_directory, ec);
        if (!directory && !ec) {
            error = "The DNS operations path is not a directory.";
            return false;
        }
    }
    if (ec) {
        error = "Could not create the DNS operations directory: " + ec.message();
        return false;
    }
    // The operation directory is itself a directory, so the leaf is allowed
    // to be missing here (it was just created) and must not be rejected as a
    // non-file leaf. File-level checks are performed on the request/response
    // paths separately.
    return path_components_safe(operation_directory, true, error);
}

std::atomic<std::uint64_t> operation_id_counter{0};

std::string random_operation_id() {
    std::array<unsigned char, 16> bytes{};
    std::random_device random;
    for (unsigned char& byte : bytes) byte = static_cast<unsigned char>(random());
    std::uint64_t salt = static_cast<std::uint64_t>(GetCurrentProcessId()) ^
                         static_cast<std::uint64_t>(GetTickCount64()) ^ ++operation_id_counter;
    for (std::size_t i = 0; i < 8; ++i) {
        bytes[i] ^= static_cast<unsigned char>((salt >> (i * 8)) & 0xffu);
    }
    constexpr char hex[] = "0123456789abcdef";
    std::string id;
    id.reserve(32);
    for (const unsigned char byte : bytes) {
        id.push_back(hex[byte >> 4]);
        id.push_back(hex[byte & 0x0f]);
    }
    return id;
}

bool new_operation_paths(const std::filesystem::path& operation_directory,
                         std::filesystem::path& request_path,
                         std::filesystem::path& response_path, std::string& error) {
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        const std::string id = random_operation_id();
        request_path = operation_directory / ("request-" + id + ".json");
        response_path = operation_directory / ("response-" + id + ".json");
        const bool request_exists = GetFileAttributesW(request_path.c_str()) !=
                                    INVALID_FILE_ATTRIBUTES;
        const bool response_exists = GetFileAttributesW(response_path.c_str()) !=
                                     INVALID_FILE_ATTRIBUTES;
        if (!request_exists && !response_exists) {
            error.clear();
            return true;
        }
    }
    error = "Could not choose unused DNS operation file names.";
    return false;
}

void cleanup_operation_files(const std::filesystem::path& request_path,
                             const std::filesystem::path& response_path) noexcept {
    std::error_code ignored;
    if (!request_path.empty()) std::filesystem::remove(request_path, ignored);
    ignored.clear();
    if (!response_path.empty()) std::filesystem::remove(response_path, ignored);
}

struct ElevatedLaunchResult {
    bool cancelled = false;
    bool timed_out = false;
    bool wait_failed = false;
    bool exit_code_valid = false;
    DWORD exit_code = 0;
    DWORD error_code = ERROR_SUCCESS;
    std::string error;
};

ElevatedLaunchResult launch_elevated_helper(const std::wstring& executable_path,
                                            const std::filesystem::path& request_path,
                                            const std::filesystem::path& response_path,
                                            const std::string& identity_token) {
    ElevatedLaunchResult result;
    if (executable_path.empty() || has_embedded_null(executable_path)) {
        result.error_code = ERROR_INVALID_PARAMETER;
        result.error = "The DNS helper executable path is invalid.";
        return result;
    }
    const std::filesystem::path executable(executable_path);
    if (!executable.is_absolute() ||
        !path_components_safe(executable, false, result.error)) {
        result.error_code = ERROR_INVALID_PARAMETER;
        if (result.error.empty()) result.error = "The DNS helper executable path is invalid.";
        return result;
    }
    const DWORD attributes = GetFileAttributesW(executable.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        result.error_code = ERROR_FILE_NOT_FOUND;
        result.error = "The DNS helper executable was not found.";
        return result;
    }

    // The identity token is fixed ASCII hex, so widening it is safe and it
    // contains no characters that need command-line quoting.
    std::wstring parameters = L"--dns-operation \"" + request_path.wstring() + L"\" \"" +
                              response_path.wstring() + L"\" \"" +
                              std::wstring(identity_token.begin(), identity_token.end()) + L"\"";
    const std::filesystem::path operation_directory = request_path.parent_path();
    SHELLEXECUTEINFOW shell{};
    shell.cbSize = sizeof(shell);
    shell.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    shell.lpVerb = L"runas";
    shell.lpFile = executable_path.c_str();
    shell.lpParameters = parameters.c_str();
    shell.lpDirectory = operation_directory.c_str();
    shell.nShow = SW_HIDE;
    if (!ShellExecuteExW(&shell)) {
        result.error_code = GetLastError();
        if (result.error_code == ERROR_CANCELLED) {
            result.cancelled = true;
            result.error = "Elevation was cancelled; DNS settings were not changed.";
        } else {
            result.error = windows_api_error("Could not start the elevated DNS helper",
                                             result.error_code);
        }
        return result;
    }
    ScopedHandle process(shell.hProcess);
    if (!process.valid()) {
        result.error_code = ERROR_INVALID_HANDLE;
        result.error = "Windows did not return a process handle for the elevated DNS helper.";
        return result;
    }
    const DWORD wait_result = WaitForSingleObject(process.get(), elevation_wait_ms);
    if (wait_result == WAIT_TIMEOUT) {
        result.timed_out = true;
        result.error_code = ERROR_TIMEOUT;
        result.error = "The elevated DNS helper timed out.";
        (void)TerminateProcess(process.get(), ERROR_TIMEOUT);
        (void)WaitForSingleObject(process.get(), 2000);
    } else if (wait_result != WAIT_OBJECT_0) {
        result.wait_failed = true;
        result.error_code = GetLastError();
        result.error = windows_api_error("Could not wait for the elevated DNS helper",
                                         result.error_code);
        (void)TerminateProcess(process.get(), ERROR_GEN_FAILURE);
        (void)WaitForSingleObject(process.get(), 2000);
    }
    DWORD exit_code = 0;
    if (GetExitCodeProcess(process.get(), &exit_code)) {
        result.exit_code = exit_code;
        result.exit_code_valid = true;
    } else if (!result.timed_out && !result.wait_failed) {
        result.error_code = GetLastError();
        result.error = windows_api_error("Could not get the elevated DNS helper exit code",
                                         result.error_code);
    }
    return result;
}

bool output_mentions(std::string_view output, std::string_view needle) {
    return ascii_lower(output).find(ascii_lower(needle)) != std::string::npos;
}
}  // namespace

std::string encode_dns_operation_identity(const DnsOperationIdentity& identity) {
    // v1-<request volume serial:8><request file index:16>-<directory volume serial:8><directory file index:16>
    std::string token;
    token.reserve(52);
    token += "v1-";
    append_fixed_hex(identity.request.volume_serial, 8, token);
    append_fixed_hex(identity.request.file_index, 16, token);
    token.push_back('-');
    append_fixed_hex(identity.directory.volume_serial, 8, token);
    append_fixed_hex(identity.directory.file_index, 16, token);
    return token;
}

bool parse_dns_operation_identity(std::string_view token, DnsOperationIdentity& identity) {
    if (token.size() != 52 || token.substr(0, 3) != "v1-" || token[3 + 8 + 16] != '-') {
        return false;
    }
    std::uint64_t request_volume = 0;
    std::uint64_t request_index = 0;
    std::uint64_t directory_volume = 0;
    std::uint64_t directory_index = 0;
    if (!parse_fixed_hex(token, 3, 8, request_volume) ||
        !parse_fixed_hex(token, 3 + 8, 16, request_index) ||
        !parse_fixed_hex(token, 3 + 8 + 16 + 1, 8, directory_volume) ||
        !parse_fixed_hex(token, 3 + 8 + 16 + 1 + 8, 16, directory_index)) {
        return false;
    }
    if (request_volume > 0xffffffffull || directory_volume > 0xffffffffull) return false;
    DnsOperationIdentity parsed;
    parsed.request.volume_serial = static_cast<std::uint32_t>(request_volume);
    parsed.request.file_index = request_index;
    parsed.directory.volume_serial = static_cast<std::uint32_t>(directory_volume);
    parsed.directory.file_index = directory_index;
    identity = parsed;
    return true;
}

bool is_process_elevated() noexcept {
    ScopedHandle token;
    HANDLE raw_token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token)) return false;
    token.reset(raw_token);
    TOKEN_ELEVATION elevation{};
    DWORD returned = 0;
    if (!GetTokenInformation(token.get(), TokenElevation, &elevation, sizeof(elevation), &returned)) {
        return false;
    }
    return elevation.TokenIsElevated != 0;
}

std::filesystem::path windows_dns_ipconfig_path() {
    std::vector<wchar_t> buffer(MAX_PATH);
    for (;;) {
        const UINT length = GetSystemDirectoryW(buffer.data(), static_cast<UINT>(buffer.size()));
        if (length == 0 || length >= buffer.size()) {
            if (length == 0 || buffer.size() >= 32768) return {};
            buffer.resize(std::min<std::size_t>(buffer.size() * 2, 32769));
            continue;
        }
        return std::filesystem::path(std::wstring(buffer.data(), length)) / L"ipconfig.exe";
    }
}

AdapterListResult WindowsDnsSystemApi::list_adapters() {
    AdapterListResult result;
    const AdapterAddressBuffer buffer = query_adapter_addresses();
    if (buffer.error_code != ERROR_SUCCESS) {
        result.error_code = buffer.error_code;
        result.error = windows_api_error("Could not list network adapters", buffer.error_code);
        return result;
    }
    if (buffer.addresses) {
        for (const IP_ADAPTER_ADDRESSES* adapter = buffer.addresses; adapter;
             adapter = adapter->Next) {
            if (!adapter->AdapterName || adapter->AdapterName[0] == '\0') continue;
            const std::string guid = canonicalize_adapter_guid(adapter->AdapterName);
            if (guid.empty()) continue;
            NetworkAdapter model;
            model.guid = guid;
            model.name = adapter->FriendlyName ? adapter->FriendlyName : L"";
            model.description = adapter->Description ? adapter->Description : L"";
            model.status = adapter_status_text(adapter->OperStatus);
            model.is_up = adapter->OperStatus == IfOperStatusUp;
            model.if_index = adapter->IfIndex != 0 ? adapter->IfIndex : adapter->Ipv6IfIndex;
            model.if_type = static_cast<std::uint32_t>(adapter->IfType);
            model.ipv4_enabled = (adapter->Flags & IP_ADAPTER_IPV4_ENABLED) != 0;
            model.ipv6_enabled = (adapter->Flags & IP_ADAPTER_IPV6_ENABLED) != 0;
            result.adapters.push_back(std::move(model));
        }
    }
    std::stable_sort(result.adapters.begin(), result.adapters.end(),
                     [](const NetworkAdapter& left, const NetworkAdapter& right) {
                         if (left.is_up != right.is_up) return left.is_up > right.is_up;
                         return case_insensitive_wide_less(left.name, right.name);
                     });
    result.ok = true;
    result.error_code = ERROR_SUCCESS;
    result.error.clear();
    return result;
}

DnsProtocolReadResult WindowsDnsSystemApi::read_dns(const std::string& adapter_guid,
                                                    DnsProtocol protocol) {
    DnsProtocolReadResult result;
    result.config.protocol = protocol;
    GUID guid{};
    DWORD error_code = ERROR_SUCCESS;
    if (!parse_windows_guid(adapter_guid, guid, error_code, result.error)) {
        result.error_code = error_code;
        return result;
    }
    DNS_INTERFACE_SETTINGS settings{};
    settings.Version = DNS_INTERFACE_SETTINGS_VERSION1;
    settings.Flags = protocol == DnsProtocol::Ipv6 ? DNS_SETTING_IPV6 : 0;
    const DWORD code = GetInterfaceDnsSettings(guid, &settings);
    if (code != NO_ERROR) {
        result.error_code = code;
        result.error = windows_api_error("Could not read the " +
                                             std::string(dns_protocol_name(protocol)) +
                                             " DNS configuration",
                                         code);
        return result;
    }
    struct SettingsGuard {
        DNS_INTERFACE_SETTINGS* value;
        ~SettingsGuard() { FreeInterfaceDnsSettings(value); }
    } guard{&settings};

    if (settings.NameServer && settings.NameServer[0] != L'\0') {
        result.config.mode = DnsConfigMode::Static;
        if (!parse_windows_nameservers(settings.NameServer, protocol, result.config.servers)) {
            result.ok = false;
            result.error_code = ERROR_INVALID_PARAMETER;
            result.error = "Windows reported an invalid DNS server address.";
            return result;
        }
    } else {
        result.config.mode = DnsConfigMode::Automatic;
        // Enumeration supplies display-only DHCP addresses. A disconnected or
        // unlisted adapter still has a valid automatic configuration.
        result.config.servers = automatic_display_servers(adapter_guid, protocol);
    }
    result.ok = true;
    result.error_code = ERROR_SUCCESS;
    result.error.clear();
    return result;
}

DnsApiResult WindowsDnsSystemApi::write_dns(const std::string& adapter_guid,
                                            const DnsServerConfig& config) {
    DnsApiResult result;
    std::string validation_error;
    if (!validate_dns_server_config(config, &validation_error)) {
        result.error_code = ERROR_INVALID_PARAMETER;
        result.error = std::move(validation_error);
        return result;
    }
    GUID guid{};
    DWORD error_code = ERROR_SUCCESS;
    if (!parse_windows_guid(adapter_guid, guid, error_code, result.error)) {
        result.error_code = error_code;
        return result;
    }
    DnsServerConfig normalized = config;
    if (normalized.mode == DnsConfigMode::Automatic) normalized.servers.clear();
    std::wstring nameservers;
    if (normalized.mode == DnsConfigMode::Static) {
        for (std::size_t i = 0; i < normalized.servers.size(); ++i) {
            if (i != 0) nameservers.push_back(L',');
            std::wstring address;
            const std::string canonical =
                canonical_dns_address(normalized.protocol, normalized.servers[i]);
            if (!utf8_to_wide(canonical, address)) {
                result.error_code = ERROR_INVALID_PARAMETER;
                result.error = "DNS server address contains invalid Unicode.";
                return result;
            }
            nameservers += address;
        }
    }
    DNS_INTERFACE_SETTINGS settings{};
    settings.Version = DNS_INTERFACE_SETTINGS_VERSION1;
    settings.Flags = DNS_SETTING_NAMESERVER |
                     (normalized.protocol == DnsProtocol::Ipv6 ? DNS_SETTING_IPV6 : 0);
    settings.NameServer = normalized.mode == DnsConfigMode::Static ? nameservers.data() : nullptr;
    const DWORD code = SetInterfaceDnsSettings(guid, &settings);
    if (code == NO_ERROR) {
        result.ok = true;
        result.error_code = ERROR_SUCCESS;
        result.error.clear();
        return result;
    }
    result.error_code = code;
    if (code == ERROR_ACCESS_DENIED) {
        result.elevation_required = true;
        result.error = "Administrator rights are required to change DNS settings.";
    } else {
        result.error = windows_api_error("Could not change the " +
                                             std::string(dns_protocol_name(normalized.protocol)) +
                                             " DNS configuration",
                                         code);
    }
    return result;
}

class FlushPipeReader {
public:
    explicit FlushPipeReader(HANDLE pipe) : pipe_(pipe) {}

    void run() {
        try {
            std::array<char, 4096> buffer{};
            for (;;) {
                DWORD read = 0;
                if (!ReadFile(pipe_, buffer.data(), static_cast<DWORD>(buffer.size()), &read,
                              nullptr)) {
                    const DWORD code = GetLastError();
                    if (code != ERROR_BROKEN_PIPE && code != ERROR_HANDLE_EOF) error_code = code;
                    break;
                }
                if (read == 0) break;
                const std::size_t room = max_flush_output_bytes - output.size();
                const std::size_t captured = std::min<std::size_t>(room, read);
                output.append(buffer.data(), captured);
                if (captured < read) truncated = true;
            }
        } catch (...) {
            error_code = ERROR_NOT_ENOUGH_MEMORY;
        }
    }

    std::string output;
    DWORD error_code = ERROR_SUCCESS;
    bool truncated = false;

private:
    HANDLE pipe_;
};

DnsFlushResult WindowsDnsFlushRunner::run_flush() {
    DnsFlushResult failure;
    const std::filesystem::path ipconfig = windows_dns_ipconfig_path();
    if (ipconfig.empty()) {
        failure.error = "Windows could not locate the system ipconfig.exe.";
        return failure;
    }
    const DWORD attributes = GetFileAttributesW(ipconfig.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        failure.error = "The system ipconfig.exe was not found.";
        return failure;
    }

    SECURITY_ATTRIBUTES inherit{};
    inherit.nLength = sizeof(inherit);
    inherit.lpSecurityDescriptor = nullptr;
    inherit.bInheritHandle = TRUE;
    HANDLE raw_read = nullptr;
    HANDLE raw_write = nullptr;
    if (!CreatePipe(&raw_read, &raw_write, &inherit, 0)) {
        failure.error = windows_api_error("Could not create the DNS cache flush output pipe",
                                          GetLastError());
        return failure;
    }
    ScopedHandle pipe_read(raw_read);
    ScopedHandle pipe_write(raw_write);
    if (!SetHandleInformation(pipe_read.get(), HANDLE_FLAG_INHERIT, 0)) {
        failure.error = windows_api_error("Could not configure the DNS cache flush output pipe",
                                          GetLastError());
        return failure;
    }
    ScopedHandle input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   &inherit, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!input.valid()) {
        failure.error = windows_api_error("Could not open NUL for the DNS cache flush",
                                          GetLastError());
        return failure;
    }

    SIZE_T attribute_bytes = 0;
    (void)InitializeProcThreadAttributeList(nullptr, 1, 0, &attribute_bytes);
    if (attribute_bytes == 0) {
        failure.error = windows_api_error("Could not prepare DNS cache flush handle inheritance",
                                          GetLastError());
        return failure;
    }
    std::vector<unsigned char> attribute_storage(attribute_bytes);
    LPPROC_THREAD_ATTRIBUTE_LIST attribute_list =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attribute_storage.data());
    if (!InitializeProcThreadAttributeList(attribute_list, 1, 0, &attribute_bytes)) {
        failure.error = windows_api_error("Could not initialize DNS cache flush handle inheritance",
                                          GetLastError());
        return failure;
    }
    struct AttributeListGuard {
        LPPROC_THREAD_ATTRIBUTE_LIST list;
        ~AttributeListGuard() { DeleteProcThreadAttributeList(list); }
    } attribute_guard{attribute_list};
    HANDLE inherited_handles[2] = {pipe_write.get(), input.get()};
    if (!UpdateProcThreadAttribute(attribute_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   inherited_handles, sizeof(inherited_handles), nullptr, nullptr)) {
        failure.error = windows_api_error("Could not restrict DNS cache flush handle inheritance",
                                          GetLastError());
        return failure;
    }

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    startup.StartupInfo.wShowWindow = SW_HIDE;
    startup.StartupInfo.hStdInput = input.get();
    startup.StartupInfo.hStdOutput = pipe_write.get();
    startup.StartupInfo.hStdError = pipe_write.get();
    startup.lpAttributeList = attribute_list;
    std::wstring command_line = L"\"" + ipconfig.wstring() + L"\" /flushdns";
    std::vector<wchar_t> mutable_command(command_line.begin(), command_line.end());
    mutable_command.push_back(L'\0');
    PROCESS_INFORMATION process_info{};
    const DWORD creation_flags =
        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT;
    if (!CreateProcessW(ipconfig.c_str(), mutable_command.data(), nullptr, nullptr, TRUE,
                        creation_flags, nullptr, nullptr, &startup.StartupInfo, &process_info)) {
        failure.error = windows_api_error("Could not start ipconfig /flushdns", GetLastError());
        return failure;
    }
    ScopedHandle process(process_info.hProcess);
    ScopedHandle thread_handle(process_info.hThread);
    pipe_write.reset();
    input.reset();

    FlushPipeReader reader(pipe_read.get());
    std::thread output_thread;
    try {
        output_thread = std::thread(&FlushPipeReader::run, &reader);
    } catch (...) {
        (void)TerminateProcess(process.get(), ERROR_NOT_ENOUGH_MEMORY);
        (void)WaitForSingleObject(process.get(), 2000);
        failure.error = "Could not start the ipconfig /flushdns output reader.";
        return failure;
    }
    const DWORD wait_result = WaitForSingleObject(process.get(), flush_timeout_ms);
    const bool timed_out = wait_result == WAIT_TIMEOUT;
    const bool wait_failed = wait_result != WAIT_OBJECT_0 && wait_result != WAIT_TIMEOUT;
    DWORD wait_error = ERROR_SUCCESS;
    if (timed_out) {
        (void)TerminateProcess(process.get(), ERROR_TIMEOUT);
        (void)WaitForSingleObject(process.get(), 2000);
    } else if (wait_failed) {
        wait_error = GetLastError();
        (void)TerminateProcess(process.get(), ERROR_GEN_FAILURE);
        (void)WaitForSingleObject(process.get(), 2000);
    }
    DWORD exit_code = static_cast<DWORD>(-1);
    DWORD exit_error = ERROR_SUCCESS;
    if (!GetExitCodeProcess(process.get(), &exit_code)) exit_error = GetLastError();
    output_thread.join();
    process.reset();
    pipe_read.reset();

    std::string output = process_output_as_utf8(reader.output);
    if (reader.truncated && output.size() < max_flush_output_bytes) {
        const std::string marker = "\n[output truncated]";
        if (marker.size() <= max_flush_output_bytes - output.size()) output += marker;
    }
    DnsFlushResult result =
        parse_flush_process_result(static_cast<int>(exit_code), timed_out, std::move(output));
    if (wait_failed) {
        result.ok = false;
        result.error = windows_api_error("Could not wait for ipconfig /flushdns", wait_error);
    } else if (!timed_out && exit_error != ERROR_SUCCESS) {
        result.ok = false;
        result.error = windows_api_error("Could not get the ipconfig /flushdns exit code",
                                         exit_error);
    } else if (!timed_out && reader.error_code != ERROR_SUCCESS) {
        result.ok = false;
        result.error = windows_api_error("Could not read output from ipconfig /flushdns",
                                         reader.error_code);
    }
    if (output_mentions(result.output, "requires elevation") ||
        output_mentions(result.output, "access is denied")) {
        result.elevation_required = true;
    }
    return result;
}

WindowsDnsElevationRunner::WindowsDnsElevationRunner(std::filesystem::path data_directory,
                                                     std::wstring executable_path)
    : data_directory_(std::move(data_directory)), executable_path_(std::move(executable_path)) {}

DnsApiResult WindowsDnsElevationRunner::write_dns_elevated(
    const std::string& adapter_guid, const DnsServerConfig& config) {
    DnsApiResult result;
    const std::string guid = canonicalize_adapter_guid(adapter_guid);
    std::string validation_error;
    if (guid.empty() || !validate_dns_server_config(config, &validation_error)) {
        result.error_code = ERROR_INVALID_PARAMETER;
        result.error = guid.empty() ? "The network adapter GUID is invalid." : validation_error;
        return result;
    }
    std::filesystem::path operation_directory;
    std::string operation_error;
    if (!prepare_runner_operation_directory(data_directory_, operation_directory, operation_error)) {
        result.error = std::move(operation_error);
        return result;
    }
    ScopedHandle directory_guard;
    DnsOperationFileIdentity directory_identity;
    if (!open_operation_directory_guard(operation_directory, directory_guard, directory_identity,
                                        operation_error)) {
        result.error = "Could not secure the DNS operations directory: " + operation_error;
        return result;
    }
    std::filesystem::path request_path;
    std::filesystem::path response_path;
    if (!new_operation_paths(operation_directory, request_path, response_path, operation_error)) {
        result.error = std::move(operation_error);
        return result;
    }
    json::Value request = json::make_object();
    json::set(request, "schemaVersion", json::make_number(1));
    json::set(request, "operation", json::make_string("apply_dns"));
    std::string operation_directory_utf8;
    if (wide_to_utf8(operation_directory.wstring(), operation_directory_utf8)) {
        json::set(request, "operationDirectory", json::make_string(operation_directory_utf8));
    }
    json::set(request, "adapterGuid", json::make_string(guid));
    json::set(request, "protocol", json::make_number(static_cast<int>(config.protocol)));
    json::set(request, "mode",
              json::make_string(config.mode == DnsConfigMode::Static ? "static" : "automatic"));
    json::Value servers = json::make_array();
    for (const std::string& address : config.servers) servers.array.push_back(json::make_string(address));
    json::set(request, "servers", std::move(servers));
    const std::string request_text = json::stringify(request, 2) + "\n";
    ScopedHandle request_handle;
    DnsOperationFileIdentity request_identity;
    if (!write_new_operation_file(request_path, request_text, {}, operation_error, false,
                                  &request_handle, &request_identity)) {
        result.error = "Could not create the elevated DNS request: " + operation_error;
        return result;
    }
    // Keep both guards open across the UAC wait so same-user code cannot swap
    // the request or rename the operation directory while consent is pending.
    const DnsOperationIdentity operation_identity{request_identity, directory_identity};
    const std::string identity_token = encode_dns_operation_identity(operation_identity);
    const ElevatedLaunchResult launched =
        launch_elevated_helper(executable_path_, request_path, response_path, identity_token);
    if (launched.cancelled) {
        request_handle.reset();
        cleanup_operation_files(request_path, response_path);
        result.error_code = ERROR_CANCELLED;
        result.elevation_required = true;
        result.error = "Elevation was cancelled; DNS settings were not changed.";
        return result;
    }
    if (launched.timed_out || launched.wait_failed) {
        request_handle.reset();
        cleanup_operation_files(request_path, response_path);
        result.error_code = launched.error_code ? launched.error_code : ERROR_GEN_FAILURE;
        result.error = launched.error.empty()
                            ? "The elevated DNS helper did not complete successfully."
                            : launched.error;
        return result;
    }
    request_handle.reset();
    std::string response_text;
    std::wstring unused_owner_sid;
    if (!read_safe_operation_file(response_path, response_text, &unused_owner_sid,
                                  operation_error)) {
        cleanup_operation_files(request_path, response_path);
        result.error_code = ERROR_GEN_FAILURE;
        result.error = "The elevated DNS helper did not return a readable response: " +
                       operation_error;
        return result;
    }
    ElevatedResponse response;
    const bool response_valid = parse_elevated_response(response_text, response, operation_error);
    cleanup_operation_files(request_path, response_path);
    if (!response_valid) {
        result.error_code = ERROR_INVALID_DATA;
        result.error = std::move(operation_error);
        return result;
    }
    result.error_code = response.error_code;
    result.error = response.error;
    result.ok = response.ok && response.confirmed;
    result.elevation_required = !result.ok && result.error_code == ERROR_ACCESS_DENIED;
    if (result.ok) {
        result.error_code = ERROR_SUCCESS;
        result.error.clear();
    } else if (result.error.empty()) {
        result.error = "The elevated DNS helper did not confirm the requested DNS configuration.";
    }
    return result;
}

DnsFlushResult WindowsDnsElevationRunner::flush_dns_elevated() {
    DnsFlushResult result;
    result.elevation_used = true;
    std::filesystem::path operation_directory;
    std::string operation_error;
    if (!prepare_runner_operation_directory(data_directory_, operation_directory, operation_error)) {
        result.error = std::move(operation_error);
        return result;
    }
    ScopedHandle directory_guard;
    DnsOperationFileIdentity directory_identity;
    if (!open_operation_directory_guard(operation_directory, directory_guard, directory_identity,
                                        operation_error)) {
        result.error = "Could not secure the DNS operations directory: " + operation_error;
        return result;
    }
    std::filesystem::path request_path;
    std::filesystem::path response_path;
    if (!new_operation_paths(operation_directory, request_path, response_path, operation_error)) {
        result.error = std::move(operation_error);
        return result;
    }
    json::Value request = json::make_object();
    json::set(request, "schemaVersion", json::make_number(1));
    json::set(request, "operation", json::make_string("flush_dns"));
    std::string operation_directory_utf8;
    if (wide_to_utf8(operation_directory.wstring(), operation_directory_utf8)) {
        json::set(request, "operationDirectory", json::make_string(operation_directory_utf8));
    }
    const std::string request_text = json::stringify(request, 2) + "\n";
    ScopedHandle request_handle;
    DnsOperationFileIdentity request_identity;
    if (!write_new_operation_file(request_path, request_text, {}, operation_error, false,
                                  &request_handle, &request_identity)) {
        result.error = "Could not create the elevated DNS cache flush request: " + operation_error;
        return result;
    }
    const DnsOperationIdentity operation_identity{request_identity, directory_identity};
    const std::string identity_token = encode_dns_operation_identity(operation_identity);
    const ElevatedLaunchResult launched =
        launch_elevated_helper(executable_path_, request_path, response_path, identity_token);
    if (launched.cancelled) {
        request_handle.reset();
        cleanup_operation_files(request_path, response_path);
        result.cancelled = true;
        result.elevation_required = true;
        result.exit_code = -1;
        result.error = "Elevation was cancelled; the DNS cache was not flushed.";
        return result;
    }
    if (launched.timed_out || launched.wait_failed) {
        request_handle.reset();
        cleanup_operation_files(request_path, response_path);
        result.timed_out = launched.timed_out;
        result.exit_code = launched.exit_code_valid ? static_cast<int>(launched.exit_code) : -1;
        result.error = launched.error.empty()
                            ? "The elevated DNS cache flush helper did not complete successfully."
                            : launched.error;
        return result;
    }
    request_handle.reset();
    std::string response_text;
    std::wstring unused_owner_sid;
    if (!read_safe_operation_file(response_path, response_text, &unused_owner_sid,
                                  operation_error)) {
        cleanup_operation_files(request_path, response_path);
        result.error = "The elevated DNS cache flush helper did not return a readable response: " +
                       operation_error;
        return result;
    }
    ElevatedResponse response;
    const bool response_valid = parse_elevated_response(response_text, response, operation_error);
    cleanup_operation_files(request_path, response_path);
    if (!response_valid) {
        result.error = std::move(operation_error);
        return result;
    }
    result.exit_code = response.exit_code;
    result.output = response.output;
    result.error = response.error;
    result.timed_out = output_mentions(response.error, "timed out");
    result.cancelled = response.error_code == ERROR_CANCELLED ||
                       output_mentions(response.error, "cancelled") ||
                       output_mentions(response.error, "canceled");
    result.ok = response.ok && response.exit_code == 0 && !result.timed_out && !result.cancelled;
    result.elevation_required = !result.ok && response.error_code == ERROR_ACCESS_DENIED;
    if (!result.ok && result.error.empty()) {
        result.error = "The elevated DNS cache flush did not succeed.";
    }
    return result;
}

bool run_elevated_dns_operation(const std::filesystem::path& request_path,
                                const std::filesystem::path& response_path, std::string* error,
                                const DnsOperationIdentity* identity) {
    set_error(error, {});
    std::vector<std::filesystem::path> roots;
    std::string validation_error;
    if (!expected_operation_roots(roots, validation_error, &request_path)) {
        set_error(error, std::move(validation_error));
        return false;
    }
    std::filesystem::path validated_response;
    std::filesystem::path canonical_parent;
    if (!validate_response_file_path(response_path, roots, validated_response, canonical_parent,
                                     validation_error)) {
        set_error(error, "Invalid elevated DNS response path: " + validation_error);
        return false;
    }
    std::wstring request_owner_sid;
    auto send_failure = [&](std::string message, DWORD code) {
        ElevatedResponse response;
        response.ok = false;
        response.error_code = code;
        response.error = std::move(message);
        response.confirmed = false;
        std::string write_error;
        const bool written = write_elevated_response_file(validated_response, request_owner_sid,
                                                           response, write_error);
        if (!written) {
            set_error(error, response.error +
                                 " Could not write the DNS operation response: " + write_error);
            return false;
        }
        // True reports transport success, not operation success. The response
        // itself carries the honest ok/errorCode/error/exitCode outcome.
        set_error(error, {});
        return true;
    };

    std::filesystem::path validated_request;
    if (!validate_request_file_path(request_path, canonical_parent, validated_request,
                                    validation_error)) {
        return send_failure("Invalid elevated DNS request path: " + validation_error,
                            ERROR_INVALID_PARAMETER);
    }
    std::string request_text;
    DnsOperationFileIdentity observed_request_identity;
    if (!read_safe_operation_file(validated_request, request_text, &request_owner_sid,
                                  validation_error, &observed_request_identity)) {
        return send_failure("Could not read the elevated DNS request: " + validation_error,
                            ERROR_INVALID_PARAMETER);
    }
    if (!identity) {
        return send_failure("The elevated DNS operation is missing a valid request identity.",
                            ERROR_INVALID_PARAMETER);
    }
    // Bind this elevated action to the exact file and directory the non-elevated
    // caller created and kept locked during the UAC consent prompt. A file or
    // directory swapped while consent was pending has a different identity.
    if (!(observed_request_identity == identity->request)) {
        return send_failure(
            "The elevated DNS request file does not match the request that was approved.",
            ERROR_ACCESS_DENIED);
    }
    if (!verify_operation_directory_identity(canonical_parent, identity->directory,
                                             validation_error)) {
        return send_failure("The elevated DNS operation directory could not be verified: " +
                                validation_error,
                            ERROR_ACCESS_DENIED);
    }
    ElevatedRequest request;
    DWORD request_error_code = ERROR_SUCCESS;
    if (!parse_elevated_request(request_text, request, request_error_code, validation_error)) {
        return send_failure(validation_error, request_error_code);
    }
    if (request.has_operation_directory) {
        std::filesystem::path canonical_request_directory;
        std::string directory_error;
        if (!canonical_directory(request.operation_directory, canonical_request_directory,
                                 directory_error) ||
            !windows_paths_equal(canonical_request_directory, canonical_parent)) {
            return send_failure("The elevated DNS operation directory does not match the request path.",
                                ERROR_INVALID_PARAMETER);
        }
    }
    if (!is_process_elevated()) {
        return send_failure("The DNS operation helper must be elevated.", ERROR_ACCESS_DENIED);
    }

    ElevatedResponse response;
    if (request.kind == ElevatedRequest::Kind::ApplyDns) {
        WindowsDnsSystemApi system;
        DnsApiResult written = system.write_dns(request.adapter_guid, request.config);
        response.confirmed = false;
        if (!written.ok) {
            response.error_code = written.error_code != 0 ? written.error_code : ERROR_GEN_FAILURE;
            response.error = written.error.empty() ? "Windows could not change the DNS settings."
                                                   : written.error;
        } else {
            const DnsProtocolReadResult readback =
                system.read_dns(request.adapter_guid, request.config.protocol);
            std::string observed_error;
            const bool observed_valid =
                readback.ok && readback.config.protocol == request.config.protocol &&
                (readback.config.mode == DnsConfigMode::Automatic ||
                 validate_dns_server_config(readback.config, &observed_error)) &&
                dns_config_matches(readback.config, request.config);
            if (!observed_valid) {
                response.error_code =
                    !readback.ok && readback.error_code != 0 ? readback.error_code : ERROR_GEN_FAILURE;
                if (!readback.ok) {
                    response.error = "Windows could not confirm the requested DNS configuration: " +
                                     readback.error;
                } else {
                    response.error = "Windows did not confirm the requested DNS configuration.";
                }
            } else {
                response.ok = true;
                response.confirmed = true;
                response.error_code = ERROR_SUCCESS;
                response.error.clear();
            }
        }
    } else {
        WindowsDnsFlushRunner runner;
        const DnsFlushResult flushed = runner.run_flush();
        response.ok = flushed.ok;
        response.confirmed = false;  // This flag confirms DNS configuration writes only.
        response.exit_code = flushed.exit_code;
        response.output = flushed.output;
        response.error = flushed.error;
        if (flushed.ok) {
            response.error_code = ERROR_SUCCESS;
            response.error.clear();
        } else if (flushed.cancelled) {
            response.error_code = ERROR_CANCELLED;
        } else if (flushed.timed_out) {
            response.error_code = ERROR_TIMEOUT;
        } else if (flushed.exit_code > 0) {
            response.error_code = static_cast<std::uint32_t>(flushed.exit_code);
        } else if (flushed.elevation_required) {
            response.error_code = ERROR_ACCESS_DENIED;
        } else {
            response.error_code = ERROR_GEN_FAILURE;
        }
    }
    std::string write_error;
    if (!write_elevated_response_file(validated_response, request_owner_sid, response,
                                      write_error)) {
        set_error(error, "Could not write the elevated DNS operation response: " + write_error);
        return false;
    }
    set_error(error, {});
    return true;
}
}  // namespace mnm
