#pragma once

#include <string>
#include <vector>

namespace mnm {
enum class DnsProtocol { Ipv4 = 4, Ipv6 = 6 };
enum class DnsConfigMode { Automatic, Static };

// One protocol's DNS configuration on one adapter. Automatic means Windows
// DHCP-provided DNS (no static NameServer). Static carries one or two server
// addresses in display order; each must match `protocol`.
struct DnsServerConfig {
    DnsProtocol protocol = DnsProtocol::Ipv4;
    DnsConfigMode mode = DnsConfigMode::Automatic;
    std::vector<std::string> servers;
};

[[nodiscard]] inline const char* dns_protocol_name(DnsProtocol protocol) noexcept {
    return protocol == DnsProtocol::Ipv6 ? "IPv6" : "IPv4";
}

[[nodiscard]] inline const char* dns_config_mode_name(DnsConfigMode mode) noexcept {
    return mode == DnsConfigMode::Static ? "Manual" : "Automatic (DHCP)";
}
}  // namespace mnm
