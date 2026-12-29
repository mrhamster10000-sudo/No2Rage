#pragma once

#include "mnm/app/dns_types.hpp"

#include <string>
#include <string_view>

namespace mnm {
enum class DnsAddressClass {
    Global,
    Private,
    Loopback,
    LinkLocal,
    Multicast,
    Unspecified,
    Documentation,
    Reserved,
    Unknown
};

struct DnsAddressAssessment {
    DnsAddressClass classification = DnsAddressClass::Unknown;
    bool is_global = false;
    bool is_private = false;
    bool is_loopback = false;
    bool is_link_local = false;
    bool is_publicly_routable = false;
    // Empty only for a global unicast address; otherwise a short warning that
    // the address is private or non-global and must not be assumed reachable.
    std::string warning;
};

// Strict syntactic validation for the requested protocol. IPv4 accepts
// canonical dotted quads (no leading zeroes); IPv6 accepts compressed forms
// and embedded IPv4 but rejects zone identifiers and malformed compression.
[[nodiscard]] bool is_valid_dns_address(DnsProtocol protocol, std::string_view address);
// RFC 5952-style canonical lowercase IPv6 / canonical IPv4 text, or empty when
// invalid. Used for duplicate detection and Windows read-back confirmation.
[[nodiscard]] std::string canonical_dns_address(DnsProtocol protocol, std::string_view address);
[[nodiscard]] DnsAddressAssessment assess_dns_address(DnsProtocol protocol, std::string_view address);
[[nodiscard]] std::string dns_address_warning_text(DnsProtocol protocol, std::string_view address);

// Automatic configurations of the same protocol match regardless of the DHCP
// servers Windows report; static configurations match when they contain the
// same canonical addresses (order-insensitive, one or two entries).
[[nodiscard]] bool dns_config_matches(const DnsServerConfig& left, const DnsServerConfig& right);
}  // namespace mnm
