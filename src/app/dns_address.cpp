#include "mnm/app/dns_address.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mnm {
namespace {
// Fixed, user-facing warning texts. They are shared by assess_dns_address,
// dns_address_warning_text and the DNS catalog address warnings so the wording
// stays identical everywhere.
constexpr std::string_view kPrivateWarning = "Private address; may not be publicly reachable.";
constexpr std::string_view kLoopbackWarning = "Loopback address; not a public DNS server.";
constexpr std::string_view kLinkLocalWarning = "Link-local address; not publicly reachable.";
constexpr std::string_view kReservedWarning =
    "Documentation/reserved address; do not assume it is publicly reachable.";
constexpr std::string_view kMulticastWarning = "Multicast address; not a valid unicast DNS server.";
constexpr std::string_view kUnspecifiedWarning =
    "Unspecified/reserved address; do not assume it is publicly reachable.";
constexpr std::string_view kInvalidWarning = "Invalid DNS server address.";

bool is_hex_digit(char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

std::uint32_t hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') return static_cast<std::uint32_t>(c - '0');
    if (c >= 'a' && c <= 'f') return static_cast<std::uint32_t>(c - 'a' + 10);
    return static_cast<std::uint32_t>(c - 'A' + 10);
}

std::string lowercase_hex(std::uint16_t value) {
    char buffer[5];
    int length = 0;
    do {
        const std::uint32_t digit = value & 0x0Fu;
        buffer[length++] = static_cast<char>(digit < 10 ? '0' + digit : 'a' + (digit - 10));
        value = static_cast<std::uint16_t>(value >> 4);
    } while (value != 0 && length < 4);
    std::string result;
    result.reserve(static_cast<std::size_t>(length));
    for (int i = length - 1; i >= 0; --i) result.push_back(buffer[i]);
    return result;
}

// Strict dotted-quad IPv4: exactly four decimal octets 0-255 without leading
// zeroes, surrounding whitespace or any other character.
bool parse_ipv4_strict(std::string_view text, std::array<std::uint8_t, 4>& octets) noexcept {
    if (text.empty() || text.size() > 15) return false;
    std::size_t pos = 0;
    for (std::size_t index = 0; index < 4; ++index) {
        const std::size_t start = pos;
        std::uint32_t value = 0;
        while (pos < text.size() && text[pos] != '.') {
            const char c = text[pos];
            if (c < '0' || c > '9') return false;
            value = value * 10u + static_cast<std::uint32_t>(c - '0');
            ++pos;
            if (pos - start > 3) return false;
        }
        const std::size_t length = pos - start;
        if (length == 0 || value > 255u) return false;
        if (length > 1 && text[start] == '0') return false;
        octets[index] = static_cast<std::uint8_t>(value);
        if (index < 3) {
            if (pos >= text.size() || text[pos] != '.') return false;
            ++pos;
        }
    }
    return pos == text.size();
}

std::string format_ipv4(const std::array<std::uint8_t, 4>& octets) {
    std::string result;
    result.reserve(15);
    for (std::size_t i = 0; i < 4; ++i) {
        if (i != 0) result.push_back('.');
        result += std::to_string(static_cast<unsigned>(octets[i]));
    }
    return result;
}

bool parse_hex_group(std::string_view token, std::uint16_t& out) noexcept {
    if (token.empty() || token.size() > 4) return false;
    std::uint32_t value = 0;
    for (const char c : token) {
        if (!is_hex_digit(c)) return false;
        value = (value << 4) | hex_value(c);
    }
    out = static_cast<std::uint16_t>(value);
    return true;
}

// Parses colon separated groups. An embedded dotted-quad IPv4 tail is accepted
// only when it is the last token of the whole address.
bool parse_group_list(std::string_view part, bool allow_ipv4_tail, std::vector<std::uint16_t>& out) {
    std::size_t pos = 0;
    for (;;) {
        const std::size_t colon = part.find(':', pos);
        const bool last = colon == std::string_view::npos;
        const std::string_view token = last ? part.substr(pos) : part.substr(pos, colon - pos);
        if (token.empty()) return false;
        if (last && allow_ipv4_tail && token.find('.') != std::string_view::npos) {
            std::array<std::uint8_t, 4> octets{};
            if (!parse_ipv4_strict(token, octets)) return false;
            out.push_back(static_cast<std::uint16_t>((static_cast<std::uint16_t>(octets[0]) << 8) |
                                                     static_cast<std::uint16_t>(octets[1])));
            out.push_back(static_cast<std::uint16_t>((static_cast<std::uint16_t>(octets[2]) << 8) |
                                                     static_cast<std::uint16_t>(octets[3])));
        } else {
            std::uint16_t group = 0;
            if (!parse_hex_group(token, group)) return false;
            out.push_back(group);
        }
        if (last) break;
        pos = colon + 1;
        if (pos >= part.size()) return false;  // trailing single colon
    }
    return true;
}

// Robust IPv6 parser: full and compressed forms, optional embedded IPv4 in the
// last 32 bits, case-insensitive hex. Zone identifiers (%eth0), whitespace,
// leading/trailing single colons, ":::" and repeated "::" are rejected.
bool parse_ipv6_groups(std::string_view text, std::array<std::uint16_t, 8>& groups) {
    if (text.empty() || text.size() > 45) return false;
    for (const char c : text) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v') return false;
        if (c == '%') return false;  // zone identifiers are not accepted
    }
    if (text.find(":::") != std::string_view::npos) return false;

    std::string_view left;
    std::string_view right;
    bool compressed = false;
    const std::size_t compression = text.find("::");
    if (compression != std::string_view::npos) {
        compressed = true;
        left = text.substr(0, compression);
        right = text.substr(compression + 2);
        if (right.find("::") != std::string_view::npos) return false;  // second "::"
    } else {
        left = text;
    }

    std::vector<std::uint16_t> left_groups;
    std::vector<std::uint16_t> right_groups;
    if (!left.empty() && !parse_group_list(left, !compressed, left_groups)) return false;
    if (!right.empty() && !parse_group_list(right, true, right_groups)) return false;

    if (!compressed) {
        if (!right_groups.empty() || left_groups.size() != 8) return false;
        std::copy(left_groups.begin(), left_groups.end(), groups.begin());
        return true;
    }
    // "::" must stand for at least one elided group.
    if (left_groups.size() + right_groups.size() >= 8) return false;
    groups.fill(0);
    std::copy(left_groups.begin(), left_groups.end(), groups.begin());
    std::copy(right_groups.begin(), right_groups.end(),
              groups.begin() + static_cast<std::ptrdiff_t>(8 - right_groups.size()));
    return true;
}

// RFC 5952 canonical text: lowercase hex without leading zeroes, longest run of
// at least two zero groups compressed (leftmost run wins a tie) and no embedded
// dotted-quad output.
std::string format_ipv6(const std::array<std::uint16_t, 8>& groups) {
    std::size_t best_start = 0;
    std::size_t best_length = 0;
    for (std::size_t i = 0; i < 8;) {
        if (groups[i] != 0) {
            ++i;
            continue;
        }
        std::size_t end = i;
        while (end < 8 && groups[end] == 0) ++end;
        const std::size_t length = end - i;
        if (length >= 2 && length > best_length) {
            best_length = length;
            best_start = i;
        }
        i = end;
    }

    std::string result;
    for (std::size_t i = 0; i < 8;) {
        if (best_length != 0 && i == best_start) {
            result += "::";
            i += best_length;
            continue;
        }
        if (!result.empty() && result.back() != ':') result.push_back(':');
        result += lowercase_hex(groups[i]);
        ++i;
    }
    return result;
}

DnsAddressAssessment make_assessment(DnsAddressClass classification, std::string_view warning) {
    DnsAddressAssessment assessment;
    assessment.classification = classification;
    assessment.is_global = classification == DnsAddressClass::Global;
    assessment.is_publicly_routable = assessment.is_global;
    assessment.is_private = classification == DnsAddressClass::Private;
    assessment.is_loopback = classification == DnsAddressClass::Loopback;
    assessment.is_link_local = classification == DnsAddressClass::LinkLocal;
    assessment.warning = std::string(warning);
    return assessment;
}

DnsAddressAssessment assess_ipv4(const std::array<std::uint8_t, 4>& octets) {
    const std::uint8_t first = octets[0];
    const std::uint8_t second = octets[1];
    const std::uint8_t third = octets[2];

    if (first == 0) {
        if (octets[1] == 0 && octets[2] == 0 && octets[3] == 0) {
            return make_assessment(DnsAddressClass::Unspecified, kUnspecifiedWarning);
        }
        return make_assessment(DnsAddressClass::Reserved, kUnspecifiedWarning);  // 0.0.0.0/8
    }
    if (first == 127) return make_assessment(DnsAddressClass::Loopback, kLoopbackWarning);
    if (first == 10) return make_assessment(DnsAddressClass::Private, kPrivateWarning);
    if (first == 172 && (second & 0xF0u) == 16u) {
        return make_assessment(DnsAddressClass::Private, kPrivateWarning);  // 172.16.0.0/12
    }
    if (first == 192 && second == 168) {
        return make_assessment(DnsAddressClass::Private, kPrivateWarning);  // 192.168.0.0/16
    }
    if (first == 100 && (second & 0xC0u) == 64u) {
        return make_assessment(DnsAddressClass::Private, kPrivateWarning);  // 100.64.0.0/10 (CGN)
    }
    if (first == 169 && second == 254) {
        return make_assessment(DnsAddressClass::LinkLocal, kLinkLocalWarning);  // 169.254.0.0/16
    }
    if (first == 192 && second == 0 && third == 2) {
        return make_assessment(DnsAddressClass::Documentation, kReservedWarning);  // 192.0.2.0/24
    }
    if (first == 192 && second == 0 && third == 0) {
        return make_assessment(DnsAddressClass::Reserved, kReservedWarning);  // 192.0.0.0/24
    }
    if (first == 198 && (second & 0xFEu) == 18u) {
        return make_assessment(DnsAddressClass::Reserved, kReservedWarning);  // 198.18.0.0/15
    }
    if (first == 198 && second == 51 && third == 100) {
        return make_assessment(DnsAddressClass::Documentation, kReservedWarning);  // 198.51.100.0/24
    }
    if (first == 203 && second == 0 && third == 113) {
        return make_assessment(DnsAddressClass::Documentation, kReservedWarning);  // 203.0.113.0/24
    }
    if ((first & 0xF0u) == 224u) {
        return make_assessment(DnsAddressClass::Multicast, kMulticastWarning);  // 224.0.0.0/4
    }
    if ((first & 0xF0u) == 240u) {
        return make_assessment(DnsAddressClass::Reserved, kReservedWarning);  // 240.0.0.0/4
    }
    return make_assessment(DnsAddressClass::Global, std::string_view{});
}

DnsAddressAssessment assess_ipv6(const std::array<std::uint16_t, 8>& groups) {
    const std::uint16_t first = groups[0];
    const std::uint16_t second = groups[1];

    const bool all_zero = std::all_of(groups.begin(), groups.end(),
                                      [](std::uint16_t group) { return group == 0; });
    if (all_zero) return make_assessment(DnsAddressClass::Unspecified, kUnspecifiedWarning);  // ::
    const bool loopback = groups[7] == 1 && std::all_of(groups.begin(), groups.begin() + 7,
                                                       [](std::uint16_t group) { return group == 0; });
    if (loopback) return make_assessment(DnsAddressClass::Loopback, kLoopbackWarning);  // ::1
    if ((first & 0xFFC0u) == 0xFE80u) {
        return make_assessment(DnsAddressClass::LinkLocal, kLinkLocalWarning);  // fe80::/10
    }
    if ((first & 0xFE00u) == 0xFC00u) {
        return make_assessment(DnsAddressClass::Private, kPrivateWarning);  // fc00::/7 (ULA)
    }
    if ((first & 0xFF00u) == 0xFF00u) {
        return make_assessment(DnsAddressClass::Multicast, kMulticastWarning);  // ff00::/8
    }
    if (first == 0x2001u && second == 0x0DB8u) {
        return make_assessment(DnsAddressClass::Documentation, kReservedWarning);  // 2001:db8::/32
    }
    if (first == 0x0100u && second == 0 && groups[2] == 0 && groups[3] == 0) {
        return make_assessment(DnsAddressClass::Reserved, kReservedWarning);  // 100::/64 (discard)
    }
    if (first == 0x0064u && second == 0xFF9Bu && groups[2] == 0 && groups[3] == 0 && groups[4] == 0 &&
        groups[5] == 0) {
        return make_assessment(DnsAddressClass::Reserved, kReservedWarning);  // 64:ff9b::/96 (NAT64)
    }
    if (first == 0x2002u) {
        return make_assessment(DnsAddressClass::Reserved, kReservedWarning);  // 2002::/16 (6to4)
    }
    if (first == 0x2001u && second == 0) {
        return make_assessment(DnsAddressClass::Reserved, kReservedWarning);  // 2001::/32 (Teredo)
    }
    return make_assessment(DnsAddressClass::Global, std::string_view{});
}

// Canonical server list used by dns_config_matches. Returns false for an
// unusable static configuration (empty, more than two servers, invalid address).
bool canonical_servers(const DnsServerConfig& config, std::vector<std::string>& out) {
    out.clear();
    if (config.servers.empty() || config.servers.size() > 2) return false;
    out.reserve(config.servers.size());
    for (const std::string& server : config.servers) {
        std::string canonical = canonical_dns_address(config.protocol, server);
        if (canonical.empty()) return false;
        out.push_back(std::move(canonical));
    }
    std::sort(out.begin(), out.end());
    return true;
}
}  // namespace

bool is_valid_dns_address(DnsProtocol protocol, std::string_view address) {
    if (protocol == DnsProtocol::Ipv6) {
        std::array<std::uint16_t, 8> groups{};
        return parse_ipv6_groups(address, groups);
    }
    std::array<std::uint8_t, 4> octets{};
    return parse_ipv4_strict(address, octets);
}

std::string canonical_dns_address(DnsProtocol protocol, std::string_view address) {
    if (protocol == DnsProtocol::Ipv6) {
        std::array<std::uint16_t, 8> groups{};
        if (!parse_ipv6_groups(address, groups)) return {};
        return format_ipv6(groups);
    }
    std::array<std::uint8_t, 4> octets{};
    if (!parse_ipv4_strict(address, octets)) return {};
    return format_ipv4(octets);
}

DnsAddressAssessment assess_dns_address(DnsProtocol protocol, std::string_view address) {
    if (protocol == DnsProtocol::Ipv6) {
        std::array<std::uint16_t, 8> groups{};
        if (!parse_ipv6_groups(address, groups)) {
            return make_assessment(DnsAddressClass::Unknown, kInvalidWarning);
        }
        return assess_ipv6(groups);
    }
    std::array<std::uint8_t, 4> octets{};
    if (!parse_ipv4_strict(address, octets)) {
        return make_assessment(DnsAddressClass::Unknown, kInvalidWarning);
    }
    return assess_ipv4(octets);
}

std::string dns_address_warning_text(DnsProtocol protocol, std::string_view address) {
    return assess_dns_address(protocol, address).warning;
}

bool dns_config_matches(const DnsServerConfig& left, const DnsServerConfig& right) {
    if (left.protocol != right.protocol) return false;
    if (left.mode == DnsConfigMode::Automatic && right.mode == DnsConfigMode::Automatic) {
        return true;
    }
    if (left.mode != DnsConfigMode::Static || right.mode != DnsConfigMode::Static) return false;

    std::vector<std::string> left_servers;
    std::vector<std::string> right_servers;
    if (!canonical_servers(left, left_servers)) return false;
    if (!canonical_servers(right, right_servers)) return false;
    if (left_servers.size() != right_servers.size()) return false;
    return left_servers == right_servers;
}
}  // namespace mnm
