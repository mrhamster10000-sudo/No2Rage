#pragma once

#include "mnm/app/dns_benchmark.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mnm {
// Direct, non-elevated UDP DNS client. It sends A (IPv4 server) or AAAA (IPv6
// server) requests to the selected literal address on port 53. It never calls
// getaddrinfo/DnsQuery_* and never changes adapter DNS settings.
class WindowsDnsQueryClient final : public DnsQueryClient {
public:
    WindowsDnsQueryClient();
    ~WindowsDnsQueryClient() override;
    WindowsDnsQueryClient(const WindowsDnsQueryClient&) = delete;
    WindowsDnsQueryClient& operator=(const WindowsDnsQueryClient&) = delete;

    [[nodiscard]] DnsQueryResult query(const DnsQueryRequest& request,
                                       std::stop_token stop) override;
    void cancel_pending() noexcept override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Direct, non-elevated TCP DNS client. It connects to the selected literal
// address on TCP port 53 (an explicit port override exists only for tests),
// frames the DNS query with its two-byte length prefix, validates the framed
// response, and never falls back to UDP. Latency is recorded only for a valid
// response, never for connection or timeout errors.
class WindowsTcpDnsQueryClient final : public DnsQueryClient {
public:
    explicit WindowsTcpDnsQueryClient(std::uint16_t port = 53);
    ~WindowsTcpDnsQueryClient() override;
    WindowsTcpDnsQueryClient(const WindowsTcpDnsQueryClient&) = delete;
    WindowsTcpDnsQueryClient& operator=(const WindowsTcpDnsQueryClient&) = delete;

    [[nodiscard]] DnsQueryResult query(const DnsQueryRequest& request,
                                       std::stop_token stop) override;
    void cancel_pending() noexcept override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Non-elevated supplementary IPv4/IPv6 echo client using Windows IP Helper
// RAII handles (IcmpCreateFile/IcmpSendEcho and Icmp6CreateFile/Icmp6SendEcho2).
// Unsupported, access-denied and pre-send failures are never counted as packet
// loss, and ICMP failures never affect direct DNS results. Cancellation closes
// active echo handles to release the bounded echo wait.
class WindowsIcmpEchoClient final : public IcmpEchoClient {
public:
    WindowsIcmpEchoClient();
    ~WindowsIcmpEchoClient() override;
    WindowsIcmpEchoClient(const WindowsIcmpEchoClient&) = delete;
    WindowsIcmpEchoClient& operator=(const WindowsIcmpEchoClient&) = delete;

    [[nodiscard]] IcmpEchoResult echo(const IcmpEchoRequest& request,
                                      std::stop_token stop) override;
    void cancel_pending() noexcept override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

namespace detail {
// Wire-format helpers for deterministic, network-free tests.
enum class DnsPacketStatus {
    Valid,
    NoData,
    IdMismatch,
    Invalid,
    ResponseError,
    Truncated
};

struct DnsResponseCheck {
    DnsPacketStatus status = DnsPacketStatus::Invalid;
    std::optional<std::uint8_t> rcode;
    DnsResponseClass response_class = DnsResponseClass::MalformedOrMismatch;
    std::optional<std::uint16_t> answer_count;
    bool truncated = false;
    std::string error;
};

[[nodiscard]] bool build_dns_query_packet(std::string_view query_name, DnsProtocol protocol,
                                          std::uint16_t id, std::vector<std::uint8_t>& packet,
                                          std::string* error = nullptr);
[[nodiscard]] DnsResponseCheck validate_dns_response_packet(
    const std::vector<std::uint8_t>& packet, std::uint16_t expected_id,
    std::string_view query_name, DnsProtocol protocol, bool tcp_transport = false);
}  // namespace detail
}  // namespace mnm
