#include "mnm/infrastructure/windows_icmp_probe.hpp"
#include "icmp_api.hpp"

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
}

ProbeResult detail::probe_ipv4(const ProbeRequest& request, std::stop_token stop, const IcmpApi& api) {
    if (stop.stop_requested()) return {request.target, ProbeStatus::Cancelled};
    IN_ADDR destination{};
    if (request.target.find('\0') != std::string::npos ||
        InetPtonA(AF_INET, request.target.c_str(), &destination) != 1 ||
        request.timeout.count() <= 0 || !std::in_range<DWORD>(request.timeout.count())) {
        return system_failure(request, ERROR_INVALID_PARAMETER);
    }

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
