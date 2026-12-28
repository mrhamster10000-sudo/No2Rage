#include "mnm/infrastructure/windows_icmp_probe.hpp"
#include "icmp_api.hpp"

#include "mnm/core/target.hpp"

#include <cwchar>
#include <utility>

namespace mnm {
namespace {
struct EchoHandle {
    const detail::IcmpApi& api;
    HANDLE value;
    explicit EchoHandle(const detail::IcmpApi& calls) : api(calls), value(api.open()) {}
    EchoHandle(const EchoHandle&) = delete;
    EchoHandle& operator=(const EchoHandle&) = delete;
    ~EchoHandle() { if (value != INVALID_HANDLE_VALUE) api.close(value); }
};

class IcmpCategory final : public std::error_category {
public:
    const char* name() const noexcept override { return "icmp"; }
    std::string message(int code) const override {
        switch (code) {
        case IP_DEST_NET_UNREACHABLE: return "Destination network unreachable";
        case IP_DEST_HOST_UNREACHABLE: return "Destination host unreachable";
        case IP_DEST_PROT_UNREACHABLE: return "Destination protocol unreachable";
        case IP_DEST_PORT_UNREACHABLE: return "Destination port unreachable";
        case IP_PACKET_TOO_BIG: return "Packet too big";
        case IP_TTL_EXPIRED_TRANSIT: return "TTL expired in transit";
        default: return "ICMP status " + std::to_string(code);
        }
    }
};

ProbeResult system_failure(const ProbeRequest& request, DWORD code) {
    return {request.target, ProbeStatus::Error, {},
            {static_cast<int>(code ? code : ERROR_GEN_FAILURE), std::system_category()}};
}
ProbeResult icmp_failure(const ProbeRequest& request, DWORD code) {
    if (code == IP_REQ_TIMED_OUT) return {request.target, ProbeStatus::Timeout};
    static const IcmpCategory category;
    return {request.target, ProbeStatus::Error, {}, {static_cast<int>(code), category}};
}

bool ensure_winsock() noexcept {
    static const bool ready = [] {
        WSADATA data{};
        return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    return ready;
}

// Resolves a canonical IPv4 literal directly or a validated hostname through
// the system resolver. Returns 0 on success or a Win32/Winsock error code.
DWORD resolve_ipv4(const std::string& text, in_addr& destination) noexcept {
    if (InetPtonA(AF_INET, text.c_str(), &destination) == 1) return 0;
    if (!is_valid_hostname(text)) return ERROR_INVALID_PARAMETER;
    if (!ensure_winsock()) return ERROR_GEN_FAILURE;
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_IP;
    addrinfo* results = nullptr;
    const int rc = getaddrinfo(text.c_str(), nullptr, &hints, &results);
    if (rc != 0) {
        if (rc == EAI_MEMORY) return ERROR_OUTOFMEMORY;
        if (rc == EAI_AGAIN) return ERROR_RETRY;
        return WSAHOST_NOT_FOUND;
    }
    DWORD error = WSAHOST_NOT_FOUND;
    for (const addrinfo* entry = results; entry; entry = entry->ai_next) {
        if (entry->ai_family == AF_INET && entry->ai_addr &&
            entry->ai_addrlen >= static_cast<socklen_t>(sizeof(sockaddr_in))) {
            destination = reinterpret_cast<const sockaddr_in*>(entry->ai_addr)->sin_addr;
            error = 0;
            break;
        }
    }
    freeaddrinfo(results);
    return error;
}
}

ProbeResult detail::probe_ipv4(const ProbeRequest& request, std::stop_token stop, const IcmpApi& api) {
    if (stop.stop_requested()) return {request.target, ProbeStatus::Cancelled};
    IN_ADDR destination{};
    if (request.target.find('\0') != std::string::npos ||
        request.timeout.count() <= 0 || !std::in_range<DWORD>(request.timeout.count())) {
        return system_failure(request, ERROR_INVALID_PARAMETER);
    }
    const DWORD resolve_error = resolve_ipv4(request.target, destination);
    if (resolve_error != 0) return system_failure(request, resolve_error);
    if (stop.stop_requested()) return {request.target, ProbeStatus::Cancelled};

    EchoHandle handle(api);
    if (handle.value == INVALID_HANDLE_VALUE) return system_failure(request, GetLastError());
    char payload[] = "mnm";
    // IP Helper also requires eight extra bytes for ICMP error messages.
    struct {
        ICMP_ECHO_REPLY header;
        unsigned char data[sizeof(payload) + 8];
    } reply{};
    if (stop.stop_requested()) return {request.target, ProbeStatus::Cancelled};
    const auto start = std::chrono::steady_clock::now();
    const DWORD count = api.send(handle.value, destination.S_un.S_addr, payload, sizeof(payload),
                                 nullptr, &reply, sizeof(reply), static_cast<DWORD>(request.timeout.count()));
    if (count == 0) {
        const DWORD code = GetLastError(); // No reply header is valid in this case.
        if (code > IP_STATUS_BASE && code <= IP_GENERAL_FAILURE) return icmp_failure(request, code);
        return system_failure(request, code);
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    if (reply.header.Status != IP_SUCCESS) return icmp_failure(request, reply.header.Status);
    return {request.target, ProbeStatus::Success, elapsed};
}

ProbeResult WindowsIcmpProbeSource::probe(const ProbeRequest& request, std::stop_token stop) const {
    return detail::probe_ipv4(request, stop, {IcmpCreateFile, IcmpSendEcho, IcmpCloseHandle});
}
}