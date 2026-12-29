#include "mnm/infrastructure/winhttp_client.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>

namespace mnm {
namespace {
constexpr std::size_t kMaxResponseBytes = 128u * 1024u;

struct InternetHandle {
    HINTERNET value = nullptr;
    InternetHandle() = default;
    explicit InternetHandle(HINTERNET handle) : value(handle) {}
    InternetHandle(const InternetHandle&) = delete;
    InternetHandle& operator=(const InternetHandle&) = delete;
    ~InternetHandle() {
        if (value) WinHttpCloseHandle(value);
    }
    [[nodiscard]] explicit operator bool() const noexcept { return value != nullptr; }
};

std::wstring widen_utf8(std::string_view text) {
    if (text.empty()) return {};
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(),
                                           static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) return {};
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(),
                        length);
    return result;
}

HttpGetResponse network_failure(DWORD code, bool timed_out_override = false,
                                const char* message = nullptr) {
    HttpGetResponse response;
    response.network_error = true;
    response.timed_out = timed_out_override || code == ERROR_WINHTTP_TIMEOUT;
    if (message) {
        response.error = message;
    } else {
        response.error = "WinHTTP error " + std::to_string(static_cast<unsigned long>(code));
    }
    return response;
}

std::chrono::seconds parse_retry_after(const wchar_t* text, DWORD length) noexcept {
    if (!text || length == 0) return std::chrono::seconds{0};
    std::uint64_t value = 0;
    bool any = false;
    for (DWORD i = 0; i < length; ++i) {
        const wchar_t c = text[i];
        if (c == L'\0') break;
        if (c == L' ' || c == L'\t') continue;
        if (c < L'0' || c > L'9') return std::chrono::seconds{0};
        any = true;
        if (value <= 86400) {
            value = value * 10 + static_cast<std::uint64_t>(c - L'0');
        }
    }
    if (!any) return std::chrono::seconds{0};
    return std::chrono::seconds{static_cast<long long>(std::min<std::uint64_t>(value, 86400))};
}
}  // namespace

HttpGetResponse WinHttpClient::get(const std::string& url, std::chrono::milliseconds timeout) {
    const std::wstring wide_url = widen_utf8(url);
    if (wide_url.empty()) return network_failure(0, false, "Invalid lookup URL.");

    std::array<wchar_t, 256> host{};
    std::array<wchar_t, 2048> path{};
    std::array<wchar_t, 1024> extra{};
    URL_COMPONENTS components{};
    components.dwStructSize = sizeof(components);
    components.lpszHostName = host.data();
    components.dwHostNameLength = static_cast<DWORD>(host.size());
    components.lpszUrlPath = path.data();
    components.dwUrlPathLength = static_cast<DWORD>(path.size());
    components.lpszExtraInfo = extra.data();
    components.dwExtraInfoLength = static_cast<DWORD>(extra.size());
    if (!WinHttpCrackUrl(wide_url.c_str(), static_cast<DWORD>(wide_url.size()), 0, &components)) {
        return network_failure(GetLastError());
    }
    if (components.nScheme != INTERNET_SCHEME_HTTPS || components.dwHostNameLength == 0) {
        return network_failure(0, false, "Only HTTPS lookup URLs are supported.");
    }

    std::wstring target(path.data(), components.dwUrlPathLength);
    target.append(extra.data(), components.dwExtraInfoLength);
    if (target.empty()) target = L"/";

    InternetHandle session(WinHttpOpen(L"MOBIN Network Monitor/1.0",
                                       WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                       WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session) return network_failure(GetLastError());

    const long long requested = timeout.count() > 0 ? timeout.count() : 4000;
    const int budget = static_cast<int>(std::clamp<long long>(requested, 500, 30000));
    const int resolve_ms = std::min(budget, 1000);
    const int connect_ms = std::min(budget, 1500);
    const int send_ms = std::min(budget, 1500);
    const int receive_ms = std::min(budget, 2500);
    WinHttpSetTimeouts(session.value, resolve_ms, connect_ms, send_ms, receive_ms);
    DWORD connect_retries = 0;
    WinHttpSetOption(session.value, WINHTTP_OPTION_CONNECT_RETRIES, &connect_retries,
                     sizeof(connect_retries));
    DWORD disabled_features = WINHTTP_DISABLE_COOKIES;
    WinHttpSetOption(session.value, WINHTTP_OPTION_DISABLE_FEATURE, &disabled_features,
                     sizeof(disabled_features));

    InternetHandle connection(
        WinHttpConnect(session.value, host.data(), components.nPort, 0));
    if (!connection) return network_failure(GetLastError());

    InternetHandle request(WinHttpOpenRequest(connection.value, L"GET", target.c_str(), nullptr,
                                              WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                              WINHTTP_FLAG_SECURE));
    if (!request) return network_failure(GetLastError());

    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    WinHttpSetOption(request.value, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy,
                     sizeof(redirect_policy));

    if (!WinHttpSendRequest(request.value, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
        return network_failure(GetLastError());
    }
    if (!WinHttpReceiveResponse(request.value, nullptr)) {
        return network_failure(GetLastError());
    }

    HttpGetResponse response;
    DWORD status = 0;
    DWORD status_size = sizeof(status);
    if (!WinHttpQueryHeaders(request.value,
                             WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                             WINHTTP_NO_HEADER_INDEX)) {
        return network_failure(GetLastError());
    }
    response.status_code = static_cast<int>(status);

    std::array<wchar_t, 64> retry_buffer{};
    DWORD retry_size = static_cast<DWORD>(retry_buffer.size() * sizeof(wchar_t));
    if (WinHttpQueryHeaders(request.value, WINHTTP_QUERY_RETRY_AFTER,
                            WINHTTP_HEADER_NAME_BY_INDEX, retry_buffer.data(), &retry_size,
                            WINHTTP_NO_HEADER_INDEX)) {
        retry_buffer.back() = L'\0';
        response.retry_after = parse_retry_after(retry_buffer.data(),
                                                 static_cast<DWORD>(retry_buffer.size()));
    }

    std::array<char, 8192> buffer{};
    for (;;) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request.value, &available)) {
            return network_failure(GetLastError());
        }
        if (available == 0) break;
        if (response.body.size() + static_cast<std::size_t>(available) > kMaxResponseBytes) {
            HttpGetResponse failure = network_failure(0, false, "Lookup response is too large.");
            failure.status_code = response.status_code;
            failure.retry_after = response.retry_after;
            return failure;
        }
        const DWORD to_read = static_cast<DWORD>(
            std::min<std::size_t>(available, buffer.size()));
        DWORD read = 0;
        if (!WinHttpReadData(request.value, buffer.data(), to_read, &read)) {
            return network_failure(GetLastError());
        }
        if (read == 0) break;
        response.body.append(buffer.data(), read);
    }
    return response;
}
}  // namespace mnm
