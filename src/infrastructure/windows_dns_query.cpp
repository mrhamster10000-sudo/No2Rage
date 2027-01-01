#include "mnm/infrastructure/windows_dns_query.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <icmpapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <random>
#include <system_error>
#include <utility>

namespace mnm {
namespace {
constexpr std::uint16_t dns_type_a = 1;
constexpr std::uint16_t dns_type_aaaa = 28;
constexpr std::uint16_t dns_class_in = 1;
constexpr std::uint16_t dns_flags_response_truncated = 0x0200;
constexpr std::int64_t socket_poll_limit_ms = 20;

void set_error(std::string* error, std::string message) {
    if (error) *error = std::move(message);
}

std::string winsock_error(std::string_view action, int code) {
    std::string message(action);
    message += ": ";
    message += std::error_code(code, std::system_category()).message();
    message += " (Winsock ";
    message += std::to_string(code);
    message += ").";
    return message;
}

std::uint16_t read_u16(const std::vector<std::uint8_t>& packet, std::size_t offset) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(packet[offset]) << 8) |
                                      static_cast<std::uint16_t>(packet[offset + 1]));
}

void append_u16(std::vector<std::uint8_t>& packet, std::uint16_t value) {
    packet.push_back(static_cast<std::uint8_t>(value >> 8));
    packet.push_back(static_cast<std::uint8_t>(value & 0xffu));
}

char lower_ascii(char value) {
    if (value >= 'A' && value <= 'Z') return static_cast<char>(value + ('a' - 'A'));
    return value;
}

bool decode_dns_name(const std::vector<std::uint8_t>& packet, std::size_t& offset,
                     std::string& output) {
    output.clear();
    std::size_t cursor = offset;
    std::size_t original_end = offset;
    bool jumped = false;
    std::size_t jumps = 0;
    for (;;) {
        if (cursor >= packet.size()) return false;
        const std::uint8_t length = packet[cursor];
        if (length == 0) {
            if (!jumped) original_end = cursor + 1;
            offset = original_end;
            return true;
        }
        if ((length & 0xc0u) == 0xc0u) {
            if (cursor + 1 >= packet.size()) return false;
            const std::uint16_t pointer =
                static_cast<std::uint16_t>(((length & 0x3fu) << 8) | packet[cursor + 1]);
            if (pointer >= packet.size() || ++jumps > 128) return false;
            if (!jumped) {
                original_end = cursor + 2;
                jumped = true;
            }
            cursor = pointer;
            continue;
        }
        if ((length & 0xc0u) != 0 || length > 63 || cursor + 1 + length > packet.size()) {
            return false;
        }
        if (!output.empty()) output.push_back('.');
        if (output.size() + length > 253) return false;
        for (std::size_t index = 0; index < length; ++index) {
            output.push_back(lower_ascii(static_cast<char>(packet[cursor + 1 + index])));
        }
        cursor += 1 + length;
    }
}

std::string response_code_error(std::uint8_t rcode) {
    switch (rcode) {
    case 1:
        return "DNS server reported a format error (rcode 1).";
    case 2:
        return "DNS server reported server failure (rcode 2, SERVFAIL).";
    case 3:
        return "DNS server reported that the name does not exist (rcode 3, NXDOMAIN).";
    case 4:
        return "DNS server does not implement this query (rcode 4, NOTIMP).";
    case 5:
        return "DNS server refused the query (rcode 5, REFUSED).";
    default:
        return "DNS server returned response code " + std::to_string(rcode) + ".";
    }
}

std::chrono::milliseconds rounded_remaining(std::chrono::steady_clock::time_point deadline,
                                             std::chrono::steady_clock::time_point now) {
    if (now >= deadline) return std::chrono::milliseconds{0};
    const auto remaining = deadline - now;
    auto rounded = std::chrono::duration_cast<std::chrono::milliseconds>(remaining);
    if (rounded < remaining) ++rounded;
    return rounded;
}

bool same_source(const sockaddr_storage& source, const sockaddr_storage& destination,
                 int source_length) {
    if (source.ss_family != destination.ss_family) return false;
    if (source.ss_family == AF_INET) {
        if (source_length < static_cast<int>(sizeof(sockaddr_in))) return false;
        const auto& left = reinterpret_cast<const sockaddr_in&>(source);
        const auto& right = reinterpret_cast<const sockaddr_in&>(destination);
        return left.sin_port == right.sin_port && left.sin_addr.s_addr == right.sin_addr.s_addr;
    }
    if (source.ss_family == AF_INET6) {
        if (source_length < static_cast<int>(sizeof(sockaddr_in6))) return false;
        const auto& left = reinterpret_cast<const sockaddr_in6&>(source);
        const auto& right = reinterpret_cast<const sockaddr_in6&>(destination);
        return left.sin6_port == right.sin6_port &&
               std::memcmp(&left.sin6_addr, &right.sin6_addr, sizeof(in6_addr)) == 0;
    }
    return false;
}

template <typename Impl, typename State>
class PendingRegistration {
public:
    PendingRegistration(Impl& impl, std::shared_ptr<State> state)
        : impl_(impl), state_(std::move(state)), registered_(false) {
        impl_.add(state_);
        registered_ = true;
    }
    ~PendingRegistration() {
        if (registered_) impl_.remove(state_);
    }
    PendingRegistration(const PendingRegistration&) = delete;
    PendingRegistration& operator=(const PendingRegistration&) = delete;

private:
    Impl& impl_;
    std::shared_ptr<State> state_;
    bool registered_;
};

template <typename State>
class ActiveHandle {
public:
    explicit ActiveHandle(std::shared_ptr<State> state) : state_(std::move(state)) {}
    ~ActiveHandle() { state_->close(); }
    ActiveHandle(const ActiveHandle&) = delete;
    ActiveHandle& operator=(const ActiveHandle&) = delete;

private:
    std::shared_ptr<State> state_;
};

std::string icmp_status_error(DWORD status) {
    switch (status) {
    case IP_DEST_NET_UNREACHABLE:
        return "ICMP destination network unreachable.";
    case IP_DEST_HOST_UNREACHABLE:
        return "ICMP destination host unreachable.";
    case IP_DEST_PROT_UNREACHABLE:
        return "ICMP destination protocol unreachable.";
    case IP_DEST_PORT_UNREACHABLE:
        return "ICMP destination port unreachable.";
    case IP_PACKET_TOO_BIG:
        return "ICMP packet too big.";
    case IP_TTL_EXPIRED_TRANSIT:
        return "ICMP TTL expired in transit.";
    case IP_TTL_EXPIRED_REASSEM:
        return "ICMP TTL expired during reassembly.";
    case IP_BAD_ROUTE:
        return "ICMP bad route.";
    case IP_BAD_DESTINATION:
        return "ICMP destination unreachable.";
    case IP_NO_RESOURCES:
        return "ICMP insufficient network resources.";
    case IP_BAD_REQ:
        return "ICMP malformed echo request.";
    case IP_PARAM_PROBLEM:
        return "ICMP parameter problem.";
    case IP_BAD_OPTION:
        return "ICMP bad option.";
    case IP_HW_ERROR:
        return "ICMP hardware error.";
    case IP_SOURCE_QUENCH:
        return "ICMP source quench.";
    case IP_OPTION_TOO_BIG:
        return "ICMP option too big.";
    default:
        return "ICMP echo failed with status " + std::to_string(status) + ".";
    }
}

bool icmp_status_is_unreachable(DWORD status) {
    return status == IP_DEST_NET_UNREACHABLE || status == IP_DEST_HOST_UNREACHABLE ||
           status == IP_DEST_PROT_UNREACHABLE || status == IP_DEST_PORT_UNREACHABLE ||
           status == IP_BAD_ROUTE || status == IP_BAD_DESTINATION;
}

bool icmp_error_is_unsupported(DWORD code) {
    return code == ERROR_NOT_SUPPORTED || code == ERROR_INVALID_FUNCTION ||
           code == ERROR_CALL_NOT_IMPLEMENTED || code == ERROR_PROC_NOT_FOUND;
}

// Opening a non-elevated ICMP handle failed: nothing was transmitted, so this
// must never be reported as packet loss.
void assign_icmp_open_failure(IcmpEchoResult& result, DWORD code, const char* api_name) {
    result.transmitted = false;
    const std::string detail = "Windows error " + std::to_string(code);
    if (code == ERROR_ACCESS_DENIED) {
        result.status = IcmpEchoStatus::AccessDenied;
        result.error = "ICMP echo is blocked by policy (" + detail +
                       "); direct DNS is unaffected.";
    } else if (icmp_error_is_unsupported(code)) {
        result.status = IcmpEchoStatus::Unsupported;
        result.error = std::string(api_name) + " is unavailable on this system (" + detail +
                       "); direct DNS is unaffected.";
    } else {
        result.status = IcmpEchoStatus::Error;
        result.error = std::string("Could not open a non-elevated ICMP handle (") + detail +
                       "); direct DNS is unaffected.";
    }
}

// IcmpSendEcho/Icmp6SendEcho2 returned zero. GetLastError() then describes a
// timeout (the probe was sent), a local routing/access failure (nothing left
// the host), or an IP_STATUS returned without a reply body.
void assign_icmp_send_failure(IcmpEchoResult& result, DWORD code) {
    if (code == IP_REQ_TIMED_OUT) {
        result.status = IcmpEchoStatus::Timeout;
        result.transmitted = true;
        result.error = "ICMP echo timed out.";
    } else if (code == ERROR_ACCESS_DENIED) {
        result.status = IcmpEchoStatus::AccessDenied;
        result.transmitted = false;
        result.error = "ICMP echo is blocked by policy (Windows error 5); direct DNS is unaffected.";
    } else if (code == ERROR_NETWORK_UNREACHABLE) {
        result.status = IcmpEchoStatus::NetworkUnreachable;
        result.transmitted = false;
        result.error =
            "ICMP echo was not sent: the destination network is unreachable (Windows error 10051).";
    } else if (code == ERROR_HOST_UNREACHABLE) {
        result.status = IcmpEchoStatus::NetworkUnreachable;
        result.transmitted = false;
        result.error =
            "ICMP echo was not sent: the destination host is unreachable (Windows error 10065).";
    } else if (icmp_error_is_unsupported(code)) {
        result.status = IcmpEchoStatus::Unsupported;
        result.transmitted = false;
        result.error = "ICMP echo is unavailable on this system (Windows error " +
                       std::to_string(code) + "); direct DNS is unaffected.";
    } else if (code > IP_STATUS_BASE && code <= IP_GENERAL_FAILURE) {
        // An ICMP error status surfaced by the API after the probe was sent.
        result.status = icmp_status_is_unreachable(code) ? IcmpEchoStatus::NetworkUnreachable
                                                         : IcmpEchoStatus::Error;
        result.transmitted = true;
        result.error = icmp_status_error(code);
    } else {
        result.status = IcmpEchoStatus::Error;
        result.transmitted = false;
        result.error = "ICMP echo was not sent (Windows error " + std::to_string(code) +
                       "); direct DNS is unaffected.";
    }
}

// A reply record was returned. Any status other than IP_SUCCESS (timeout,
// unreachable, TTL expired, ...) means the probe was sent and is lost.
void assign_icmp_reply_failure(IcmpEchoResult& result, DWORD status) {
    result.transmitted = true;
    if (status == IP_REQ_TIMED_OUT) {
        result.status = IcmpEchoStatus::Timeout;
        result.error = "ICMP echo timed out.";
    } else if (icmp_status_is_unreachable(status)) {
        result.status = IcmpEchoStatus::NetworkUnreachable;
        result.error = icmp_status_error(status);
    } else {
        result.status = IcmpEchoStatus::Error;
        result.error = icmp_status_error(status);
    }
}
}  // namespace

namespace detail {
bool build_dns_query_packet(std::string_view query_name, DnsProtocol protocol, std::uint16_t id,
                            std::vector<std::uint8_t>& packet, std::string* error) {
    set_error(error, {});
    if (protocol != DnsProtocol::Ipv4 && protocol != DnsProtocol::Ipv6) {
        set_error(error, "DNS query protocol must be IPv4 or IPv6.");
        return false;
    }
    if (!is_valid_dns_query_name(query_name)) {
        set_error(error, "The DNS query name must be a valid ASCII DNS hostname.");
        return false;
    }
    std::string_view name = query_name;
    if (!name.empty() && name.back() == '.') name.remove_suffix(1);
    std::vector<std::uint8_t> result;
    result.reserve(12 + name.size() + 8);
    append_u16(result, id);
    append_u16(result, 0x0100);  // Standard recursive query, one question.
    append_u16(result, 1);
    append_u16(result, 0);
    append_u16(result, 0);
    append_u16(result, 0);
    if (name.empty()) {
        result.push_back(0);
    } else {
        std::size_t start = 0;
        for (std::size_t index = 0; index <= name.size(); ++index) {
            if (index != name.size() && name[index] != '.') continue;
            const std::size_t length = index - start;
            result.push_back(static_cast<std::uint8_t>(length));
            for (std::size_t offset = start; offset < index; ++offset) {
                result.push_back(static_cast<std::uint8_t>(name[offset]));
            }
            start = index + 1;
        }
        result.push_back(0);
    }
    append_u16(result, protocol == DnsProtocol::Ipv6 ? dns_type_aaaa : dns_type_a);
    append_u16(result, dns_class_in);
    packet = std::move(result);
    return true;
}

DnsResponseCheck validate_dns_response_packet(const std::vector<std::uint8_t>& packet,
                                              std::uint16_t expected_id,
                                              std::string_view query_name, DnsProtocol protocol,
                                              bool tcp_transport) {
    DnsResponseCheck result;
    if (packet.size() < 12) {
        result.error = "DNS response is shorter than the 12-byte header.";
        return result;
    }
    if (read_u16(packet, 0) != expected_id) {
        result.status = DnsPacketStatus::IdMismatch;
        return result;
    }
    const std::uint16_t flags = read_u16(packet, 2);
    if ((flags & 0x8000u) == 0) {
        result.error = "DNS packet is not a response (QR is clear).";
        return result;
    }
    if ((flags & 0x7800u) != 0) {
        result.error = "DNS response has an unexpected opcode.";
        return result;
    }
    const std::uint8_t rcode = static_cast<std::uint8_t>(flags & 0x000fu);
    result.rcode = rcode;
    if (rcode != 0) {
        result.status = DnsPacketStatus::ResponseError;
        switch (rcode) {
        case 2: result.response_class = DnsResponseClass::ServFail; break;
        case 3: result.response_class = DnsResponseClass::NxDomain; break;
        case 5: result.response_class = DnsResponseClass::Refused; break;
        default: result.response_class = DnsResponseClass::OtherRcode; break;
        }
        result.error = response_code_error(rcode);
        return result;
    }
    if ((flags & dns_flags_response_truncated) != 0) {
        result.truncated = true;
        if (!tcp_transport) {
            result.status = DnsPacketStatus::Truncated;
            result.response_class = DnsResponseClass::Truncated;
            result.error = "DNS response is truncated; TCP fallback is not available.";
            return result;
        }
        result.error = "DNS TCP response is unexpectedly truncated.";
        return result;
    }
    if (read_u16(packet, 4) != 1) {
        result.error = "DNS response does not contain exactly one question.";
        return result;
    }

    std::size_t offset = 12;
    std::string decoded_name;
    if (!decode_dns_name(packet, offset, decoded_name) || offset + 4 > packet.size()) {
        result.error = "DNS response contains a malformed question.";
        return result;
    }
    const std::uint16_t expected_type = protocol == DnsProtocol::Ipv6 ? dns_type_aaaa : dns_type_a;
    if (read_u16(packet, offset) != expected_type ||
        read_u16(packet, offset + 2) != dns_class_in) {
        result.error = "DNS response question type or class does not match the query.";
        return result;
    }
    std::string expected(query_name);
    if (!expected.empty() && expected.back() == '.') expected.pop_back();
    for (char& value : expected) value = lower_ascii(value);
    if (expected == ".") expected.clear();
    if (decoded_name != expected) {
        result.error = "DNS response question name does not match the query.";
        return result;
    }

    const std::uint16_t answer_count = read_u16(packet, 6);
    result.answer_count = answer_count;
    offset += 4;
    bool matching_answer = false;
    for (std::uint16_t index = 0; index < answer_count; ++index) {
        std::string owner;
        if (!decode_dns_name(packet, offset, owner) || offset + 10 > packet.size()) {
            result.error = "DNS response contains a malformed answer record.";
            return result;
        }
        const std::uint16_t type = read_u16(packet, offset);
        const std::uint16_t record_class = read_u16(packet, offset + 2);
        const std::uint16_t rdlength = read_u16(packet, offset + 8);
        offset += 10;
        if (offset + rdlength > packet.size()) {
            result.error = "DNS response answer data is truncated.";
            return result;
        }
        if (type == expected_type && record_class == dns_class_in) {
            const std::size_t required = expected_type == dns_type_aaaa ? 16 : 4;
            if (rdlength != required) {
                result.error = "DNS response contains a malformed address answer.";
                return result;
            }
            matching_answer = true;
        }
        offset += rdlength;
    }
    if (matching_answer) {
        result.status = DnsPacketStatus::Valid;
        result.response_class = DnsResponseClass::Answer;
        return result;
    }
    result.status = DnsPacketStatus::NoData;
    result.response_class = DnsResponseClass::NoData;
    result.error = "DNS server returned NOERROR without the requested answer (NODATA).";
    return result;
}
}  // namespace detail

struct WindowsDnsQueryClient::Impl {
    struct SocketState {
        std::mutex mutex;
        SOCKET socket = INVALID_SOCKET;
        bool cancelled = false;

        void cancel() noexcept {
            std::lock_guard lock(mutex);
            cancelled = true;
            if (socket != INVALID_SOCKET) {
                const SOCKET current = socket;
                socket = INVALID_SOCKET;
                shutdown(current, SD_BOTH);
                closesocket(current);
            }
        }

        void close() noexcept {
            std::lock_guard lock(mutex);
            if (socket != INVALID_SOCKET) {
                const SOCKET current = socket;
                socket = INVALID_SOCKET;
                closesocket(current);
            }
        }
    };

    struct WinsockRuntime {
        WSADATA data{};
        bool available = false;
        WinsockRuntime() { available = WSAStartup(MAKEWORD(2, 2), &data) == 0; }
        ~WinsockRuntime() {
            if (available) WSACleanup();
        }
    } winsock;

    std::mutex registry_mutex;
    std::vector<std::shared_ptr<SocketState>> pending;

    void add(std::shared_ptr<SocketState> state) {
        std::lock_guard lock(registry_mutex);
        pending.push_back(std::move(state));
    }

    void remove(const std::shared_ptr<SocketState>& state) noexcept {
        std::lock_guard lock(registry_mutex);
        pending.erase(std::remove(pending.begin(), pending.end(), state), pending.end());
    }

    void cancel_all() noexcept {
        // No allocation here: cancellation is explicitly noexcept and may run
        // from a stop callback. SocketState never takes registry_mutex.
        std::lock_guard lock(registry_mutex);
        for (const std::shared_ptr<SocketState>& state : pending) state->cancel();
    }
};

WindowsDnsQueryClient::WindowsDnsQueryClient() : impl_(std::make_unique<Impl>()) {}

WindowsDnsQueryClient::~WindowsDnsQueryClient() {
    cancel_pending();
}

void WindowsDnsQueryClient::cancel_pending() noexcept {
    if (impl_) impl_->cancel_all();
}

DnsQueryResult WindowsDnsQueryClient::query(const DnsQueryRequest& request, std::stop_token stop) {
    DnsQueryResult result;
    if (stop.stop_requested()) {
        result.status = DnsQueryStatus::Cancelled;
        return result;
    }
    if (!impl_->winsock.available) {
        result.status = DnsQueryStatus::Error;
        result.error = "Winsock 2.2 is unavailable.";
        return result;
    }
    if (request.timeout <= std::chrono::milliseconds{0}) {
        result.status = DnsQueryStatus::Error;
        result.error = "DNS query timeout must be positive.";
        return result;
    }
    const auto timeout = std::min(request.timeout, dns_benchmark_max_query_timeout);
    if (request.target.protocol != DnsProtocol::Ipv4 &&
        request.target.protocol != DnsProtocol::Ipv6) {
        result.status = DnsQueryStatus::Error;
        result.error = "DNS server protocol must be IPv4 or IPv6.";
        return result;
    }

    std::vector<std::uint8_t> packet;
    std::string packet_error;
    std::uint16_t id = 0;
    try {
        std::random_device random;
        id = static_cast<std::uint16_t>(random());
    } catch (const std::exception& error) {
        result.status = DnsQueryStatus::Error;
        result.error = std::string("Could not generate a DNS query ID: ") + error.what();
        return result;
    }
    if (!detail::build_dns_query_packet(request.query_name, request.target.protocol, id,
                                        packet, &packet_error)) {
        result.status = DnsQueryStatus::Error;
        result.error = std::move(packet_error);
        return result;
    }

    sockaddr_storage destination{};
    int destination_length = 0;
    const int family = request.target.protocol == DnsProtocol::Ipv6 ? AF_INET6 : AF_INET;
    if (family == AF_INET) {
        auto& address = reinterpret_cast<sockaddr_in&>(destination);
        address.sin_family = AF_INET;
        address.sin_port = htons(53);
        if (InetPtonA(AF_INET, request.target.server_address.c_str(), &address.sin_addr) != 1) {
            result.status = DnsQueryStatus::Error;
            result.error = "DNS server must be a valid IPv4 literal; system resolution was not used.";
            return result;
        }
        destination_length = sizeof(sockaddr_in);
    } else {
        auto& address = reinterpret_cast<sockaddr_in6&>(destination);
        address.sin6_family = AF_INET6;
        address.sin6_port = htons(53);
        if (InetPtonA(AF_INET6, request.target.server_address.c_str(), &address.sin6_addr) != 1) {
            result.status = DnsQueryStatus::Error;
            result.error = "DNS server must be a valid IPv6 literal; system resolution was not used.";
            return result;
        }
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(&address.sin6_addr);
        if (bytes[0] == 0xfe && (bytes[1] & 0xc0u) == 0x80u) {
            result.status = DnsQueryStatus::Error;
            result.error = "IPv6 link-local DNS servers require a zone identifier, which is unsupported.";
            return result;
        }
        destination_length = sizeof(sockaddr_in6);
    }

    auto state = std::make_shared<Impl::SocketState>();
    try {
        PendingRegistration registration(*impl_, state);
        std::stop_callback cancellation(stop, [state] { state->cancel(); });

        const SOCKET created = socket(family, SOCK_DGRAM, IPPROTO_UDP);
        if (created == INVALID_SOCKET) {
            result.status = DnsQueryStatus::Error;
            result.error = winsock_error("Could not create the direct DNS UDP socket", WSAGetLastError());
            return result;
        }
        SOCKET socket_value = INVALID_SOCKET;
        {
            std::lock_guard lock(state->mutex);
            if (state->cancelled) {
                closesocket(created);
                result.status = DnsQueryStatus::Cancelled;
                return result;
            }
            state->socket = created;
            socket_value = created;
        }
        ActiveHandle close_socket(state);
        u_long nonblocking = 1;
        if (ioctlsocket(socket_value, FIONBIO, &nonblocking) == SOCKET_ERROR) {
            const int code = WSAGetLastError();
            if (stop.stop_requested() || state->cancelled) {
                result.status = DnsQueryStatus::Cancelled;
            } else {
                result.status = DnsQueryStatus::Error;
                result.error = winsock_error("Could not bound the direct DNS socket wait", code);
            }
            return result;
        }

        const auto start = std::chrono::steady_clock::now();
        const auto deadline = start + timeout;
        const int sent = sendto(socket_value, reinterpret_cast<const char*>(packet.data()),
                                static_cast<int>(packet.size()), 0,
                                reinterpret_cast<const sockaddr*>(&destination), destination_length);
        if (sent == SOCKET_ERROR || sent != static_cast<int>(packet.size())) {
            const int code = WSAGetLastError();
            if (stop.stop_requested() || state->cancelled) {
                result.status = DnsQueryStatus::Cancelled;
            } else {
                result.status = DnsQueryStatus::Error;
                result.error = winsock_error("Could not send directly to the DNS server on UDP port 53",
                                             code);
            }
            return result;
        }

        std::array<std::uint8_t, 4096> response{};
        for (;;) {
            if (stop.stop_requested() || state->cancelled) {
                result.status = DnsQueryStatus::Cancelled;
                return result;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                result.status = DnsQueryStatus::Timeout;
                result.error = "Direct DNS query timed out.";
                return result;
            }
            const auto remaining = rounded_remaining(deadline, now);
            const int wait_ms = static_cast<int>(
                std::min<std::int64_t>(socket_poll_limit_ms, std::max<std::int64_t>(1, remaining.count())));
            WSAPOLLFD descriptor{};
            descriptor.fd = socket_value;
            descriptor.events = POLLRDNORM;
            const int polled = WSAPoll(&descriptor, 1, wait_ms);
            if (polled == SOCKET_ERROR) {
                const int code = WSAGetLastError();
                if (stop.stop_requested() || state->cancelled) {
                    result.status = DnsQueryStatus::Cancelled;
                } else {
                    result.status = DnsQueryStatus::Error;
                    result.error = winsock_error("Direct DNS socket wait failed", code);
                }
                return result;
            }
            if (polled == 0) continue;
            if ((descriptor.revents & POLLNVAL) != 0) {
                result.status = (stop.stop_requested() || state->cancelled)
                                    ? DnsQueryStatus::Cancelled
                                    : DnsQueryStatus::Error;
                if (result.status == DnsQueryStatus::Error) {
                    result.error = "Direct DNS socket became invalid.";
                }
                return result;
            }
            if ((descriptor.revents & (POLLRDNORM | POLLIN)) == 0) {
                if (stop.stop_requested() || state->cancelled) {
                    result.status = DnsQueryStatus::Cancelled;
                    return result;
                }
                if ((descriptor.revents & (POLLERR | POLLHUP)) != 0) {
                    result.status = DnsQueryStatus::Error;
                    result.error = "Direct DNS socket reported a receive error.";
                    return result;
                }
                continue;
            }

            sockaddr_storage source{};
            int source_length = sizeof(source);
            const int received =
                recvfrom(socket_value, reinterpret_cast<char*>(response.data()),
                         static_cast<int>(response.size()), 0,
                         reinterpret_cast<sockaddr*>(&source), &source_length);
            if (received == SOCKET_ERROR) {
                const int code = WSAGetLastError();
                if (code == WSAEWOULDBLOCK) continue;
                if (stop.stop_requested() || state->cancelled) {
                    result.status = DnsQueryStatus::Cancelled;
                } else {
                    result.status = DnsQueryStatus::Error;
                    result.error = winsock_error("Direct DNS receive failed", code);
                }
                return result;
            }
            if (!same_source(source, destination, source_length)) continue;
            const std::vector<std::uint8_t> bytes(response.begin(), response.begin() + received);
            detail::DnsResponseCheck check = detail::validate_dns_response_packet(
                bytes, id, request.query_name, request.target.protocol);
            if (check.status == detail::DnsPacketStatus::IdMismatch) continue;
            result.rcode = check.rcode;
            result.response_class = check.response_class;
            result.answer_count = check.answer_count;
            result.truncated = check.truncated;
            if (check.status == detail::DnsPacketStatus::Valid) {
                result.status = DnsQueryStatus::Success;
                result.response_time = std::chrono::steady_clock::now() - start;
                return result;
            }
            result.status = DnsQueryStatus::Error;
            result.error = std::move(check.error);
            return result;
        }
    } catch (const std::exception& error) {
        if (stop.stop_requested() || state->cancelled) {
            result.status = DnsQueryStatus::Cancelled;
        } else {
            result.status = DnsQueryStatus::Error;
            result.error = std::string("Direct DNS query failed: ") + error.what();
        }
    } catch (...) {
        result.status = DnsQueryStatus::Error;
        result.error = "Direct DNS query failed with an unknown exception.";
    }
    return result;
}

struct WindowsTcpDnsQueryClient::Impl {
    struct SocketState {
        std::mutex mutex;
        SOCKET socket = INVALID_SOCKET;
        std::atomic<bool> cancelled{false};

        void cancel() noexcept {
            cancelled.store(true);
            std::lock_guard lock(mutex);
            if (socket != INVALID_SOCKET) {
                const SOCKET current = socket;
                socket = INVALID_SOCKET;
                shutdown(current, SD_BOTH);
                closesocket(current);
            }
        }

        void close() noexcept {
            std::lock_guard lock(mutex);
            if (socket != INVALID_SOCKET) {
                const SOCKET current = socket;
                socket = INVALID_SOCKET;
                closesocket(current);
            }
        }
    };

    struct WinsockRuntime {
        WSADATA data{};
        bool available = false;
        WinsockRuntime() { available = WSAStartup(MAKEWORD(2, 2), &data) == 0; }
        ~WinsockRuntime() {
            if (available) WSACleanup();
        }
    } winsock;

    explicit Impl(std::uint16_t value) : port(value) {}

    std::uint16_t port = 53;
    std::mutex registry_mutex;
    std::vector<std::shared_ptr<SocketState>> pending;

    void add(std::shared_ptr<SocketState> state) {
        std::lock_guard lock(registry_mutex);
        pending.push_back(std::move(state));
    }

    void remove(const std::shared_ptr<SocketState>& state) noexcept {
        std::lock_guard lock(registry_mutex);
        pending.erase(std::remove(pending.begin(), pending.end(), state), pending.end());
    }

    void cancel_all() noexcept {
        // SocketState::cancel never takes registry_mutex, so cancellation can
        // run from a stop callback without allocation or lock inversion.
        std::lock_guard lock(registry_mutex);
        for (const std::shared_ptr<SocketState>& state : pending) state->cancel();
    }
};

WindowsTcpDnsQueryClient::WindowsTcpDnsQueryClient(std::uint16_t port)
    : impl_(std::make_unique<Impl>(port)) {}

WindowsTcpDnsQueryClient::~WindowsTcpDnsQueryClient() {
    cancel_pending();
}

void WindowsTcpDnsQueryClient::cancel_pending() noexcept {
    if (impl_) impl_->cancel_all();
}

DnsQueryResult WindowsTcpDnsQueryClient::query(const DnsQueryRequest& request,
                                               std::stop_token stop) {
    DnsQueryResult result;
    if (stop.stop_requested()) {
        result.status = DnsQueryStatus::Cancelled;
        return result;
    }
    if (!impl_->winsock.available) {
        result.status = DnsQueryStatus::Error;
        result.error = "Winsock 2.2 is unavailable.";
        return result;
    }
    if (request.timeout <= std::chrono::milliseconds{0}) {
        result.status = DnsQueryStatus::Error;
        result.error = "DNS query timeout must be positive.";
        return result;
    }
    const auto timeout = std::min(request.timeout, dns_benchmark_max_query_timeout);
    if (request.target.protocol != DnsProtocol::Ipv4 &&
        request.target.protocol != DnsProtocol::Ipv6) {
        result.status = DnsQueryStatus::Error;
        result.error = "DNS server protocol must be IPv4 or IPv6.";
        return result;
    }

    std::vector<std::uint8_t> packet;
    std::string packet_error;
    std::uint16_t id = 0;
    try {
        std::random_device random;
        id = static_cast<std::uint16_t>(random());
    } catch (const std::exception& error) {
        result.status = DnsQueryStatus::Error;
        result.error = std::string("Could not generate a DNS query ID: ") + error.what();
        return result;
    }
    if (!detail::build_dns_query_packet(request.query_name, request.target.protocol, id,
                                        packet, &packet_error)) {
        result.status = DnsQueryStatus::Error;
        result.error = std::move(packet_error);
        return result;
    }

    sockaddr_storage destination{};
    int destination_length = 0;
    const int family = request.target.protocol == DnsProtocol::Ipv6 ? AF_INET6 : AF_INET;
    if (family == AF_INET) {
        auto& address = reinterpret_cast<sockaddr_in&>(destination);
        address.sin_family = AF_INET;
        address.sin_port = htons(impl_->port);
        if (InetPtonA(AF_INET, request.target.server_address.c_str(), &address.sin_addr) != 1) {
            result.status = DnsQueryStatus::Error;
            result.error = "DNS server must be a valid IPv4 literal; system resolution was not used.";
            return result;
        }
        destination_length = sizeof(sockaddr_in);
    } else {
        auto& address = reinterpret_cast<sockaddr_in6&>(destination);
        address.sin6_family = AF_INET6;
        address.sin6_port = htons(impl_->port);
        if (InetPtonA(AF_INET6, request.target.server_address.c_str(), &address.sin6_addr) != 1) {
            result.status = DnsQueryStatus::Error;
            result.error = "DNS server must be a valid IPv6 literal; system resolution was not used.";
            return result;
        }
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(&address.sin6_addr);
        if (bytes[0] == 0xfe && (bytes[1] & 0xc0u) == 0x80u) {
            result.status = DnsQueryStatus::Error;
            result.error = "IPv6 link-local DNS servers require a zone identifier, which is unsupported.";
            return result;
        }
        destination_length = sizeof(sockaddr_in6);
    }

    auto state = std::make_shared<Impl::SocketState>();
    try {
        PendingRegistration registration(*impl_, state);
        std::stop_callback cancellation(stop, [state] { state->cancel(); });

        const SOCKET created = socket(family, SOCK_STREAM, IPPROTO_TCP);
        if (created == INVALID_SOCKET) {
            result.status = DnsQueryStatus::Error;
            result.error = winsock_error("Could not create the direct DNS TCP socket", WSAGetLastError());
            return result;
        }
        SOCKET socket_value = INVALID_SOCKET;
        {
            std::lock_guard lock(state->mutex);
            if (state->cancelled.load()) {
                closesocket(created);
                result.status = DnsQueryStatus::Cancelled;
                return result;
            }
            state->socket = created;
            socket_value = created;
        }
        ActiveHandle close_socket(state);
        u_long nonblocking = 1;
        if (ioctlsocket(socket_value, FIONBIO, &nonblocking) == SOCKET_ERROR) {
            const int code = WSAGetLastError();
            if (stop.stop_requested() || state->cancelled.load()) {
                result.status = DnsQueryStatus::Cancelled;
            } else {
                result.status = DnsQueryStatus::Error;
                result.error = winsock_error("Could not bound the direct TCP DNS socket wait", code);
            }
            return result;
        }

        const auto start = std::chrono::steady_clock::now();
        const auto deadline = start + timeout;
        const auto is_cancelled = [&] {
            return stop.stop_requested() || state->cancelled.load();
        };
        const auto wait_ready = [&](short events, const char* timeout_error,
                                    const char* wait_action) -> bool {
            for (;;) {
                if (is_cancelled()) {
                    result.status = DnsQueryStatus::Cancelled;
                    return false;
                }
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) {
                    result.status = DnsQueryStatus::Timeout;
                    result.error = timeout_error;
                    return false;
                }
                const auto remaining = rounded_remaining(deadline, now);
                const int wait_ms = static_cast<int>(std::min<std::int64_t>(
                    socket_poll_limit_ms, std::max<std::int64_t>(1, remaining.count())));
                WSAPOLLFD descriptor{};
                descriptor.fd = socket_value;
                descriptor.events = events;
                const int polled = WSAPoll(&descriptor, 1, wait_ms);
                if (polled == SOCKET_ERROR) {
                    const int code = WSAGetLastError();
                    if (is_cancelled()) {
                        result.status = DnsQueryStatus::Cancelled;
                    } else {
                        result.status = DnsQueryStatus::Error;
                        result.error = winsock_error(wait_action, code);
                    }
                    return false;
                }
                if (polled == 0) continue;
                if ((descriptor.revents & POLLNVAL) != 0) {
                    if (is_cancelled()) {
                        result.status = DnsQueryStatus::Cancelled;
                    } else {
                        result.status = DnsQueryStatus::Error;
                        result.error = "Direct TCP DNS socket became invalid.";
                    }
                    return false;
                }
                if ((descriptor.revents & (events | POLLERR | POLLHUP)) != 0) return true;
            }
        };

        const auto connect_failed = [&](int code) {
            if (is_cancelled()) {
                result.status = DnsQueryStatus::Cancelled;
            } else if (code == WSAETIMEDOUT) {
                result.status = DnsQueryStatus::Timeout;
                result.error = "Direct TCP DNS connection timed out.";
            } else {
                result.status = DnsQueryStatus::Error;
                result.error = winsock_error("Direct TCP DNS connection failed", code);
            }
        };

        if (connect(socket_value, reinterpret_cast<const sockaddr*>(&destination),
                    destination_length) == SOCKET_ERROR) {
            const int code = WSAGetLastError();
            if (code != WSAEWOULDBLOCK && code != WSAEINPROGRESS && code != WSAEINVAL) {
                connect_failed(code);
                return result;
            }
            bool connected = false;
            for (;;) {
                if (!wait_ready(POLLWRNORM, "Direct TCP DNS connection timed out.",
                                "Direct TCP DNS connection wait failed")) {
                    return result;
                }
                int socket_error = 0;
                int socket_error_length = static_cast<int>(sizeof(socket_error));
                if (getsockopt(socket_value, SOL_SOCKET, SO_ERROR,
                               reinterpret_cast<char*>(&socket_error),
                               &socket_error_length) == SOCKET_ERROR) {
                    const int option_code = WSAGetLastError();
                    if (is_cancelled()) {
                        result.status = DnsQueryStatus::Cancelled;
                    } else {
                        result.status = DnsQueryStatus::Error;
                        result.error = winsock_error("Direct TCP DNS connection check failed",
                                                     option_code);
                    }
                    return result;
                }
                if (socket_error == 0) {
                    connected = true;
                    break;
                }
                connect_failed(socket_error);
                return result;
            }
            if (!connected) {
                result.status = DnsQueryStatus::Error;
                result.error = "Direct TCP DNS connection did not complete.";
                return result;
            }
        }

        std::vector<std::uint8_t> framed;
        framed.reserve(packet.size() + 2);
        append_u16(framed, static_cast<std::uint16_t>(packet.size()));
        framed.insert(framed.end(), packet.begin(), packet.end());
        std::size_t sent_total = 0;
        while (sent_total < framed.size()) {
            if (is_cancelled()) {
                result.status = DnsQueryStatus::Cancelled;
                return result;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                result.status = DnsQueryStatus::Timeout;
                result.error = "Direct TCP DNS send timed out.";
                return result;
            }
            const int sent = send(
                socket_value, reinterpret_cast<const char*>(framed.data() + sent_total),
                static_cast<int>(framed.size() - sent_total), 0);
            if (sent == SOCKET_ERROR) {
                const int code = WSAGetLastError();
                if (code == WSAEWOULDBLOCK) {
                    if (!wait_ready(POLLWRNORM, "Direct TCP DNS send timed out.",
                                    "Direct TCP DNS send wait failed")) {
                        return result;
                    }
                    continue;
                }
                if (is_cancelled()) {
                    result.status = DnsQueryStatus::Cancelled;
                } else {
                    result.status = DnsQueryStatus::Error;
                    result.error = winsock_error(
                        "Could not send directly to the DNS server on TCP port 53", code);
                }
                return result;
            }
            if (sent <= 0) {
                result.status = DnsQueryStatus::Error;
                result.error = "Direct TCP DNS connection closed while sending.";
                return result;
            }
            sent_total += static_cast<std::size_t>(sent);
        }

        const auto read_exact = [&](std::vector<std::uint8_t>& output, std::size_t count,
                                    const char* timeout_error) -> bool {
            output.assign(count, 0);
            std::size_t total = 0;
            while (total < count) {
                if (is_cancelled()) {
                    result.status = DnsQueryStatus::Cancelled;
                    return false;
                }
                const std::size_t remaining = count - total;
                const int chunk = static_cast<int>(std::min<std::size_t>(
                    remaining, static_cast<std::size_t>(std::numeric_limits<int>::max())));
                const int received = recv(socket_value,
                                          reinterpret_cast<char*>(output.data() + total), chunk, 0);
                if (received == SOCKET_ERROR) {
                    const int code = WSAGetLastError();
                    if (code == WSAEWOULDBLOCK) {
                        if (!wait_ready(POLLRDNORM, timeout_error,
                                        "Direct TCP DNS receive wait failed")) {
                            return false;
                        }
                        continue;
                    }
                    if (is_cancelled()) {
                        result.status = DnsQueryStatus::Cancelled;
                    } else {
                        result.status = DnsQueryStatus::Error;
                        result.error = winsock_error("Direct TCP DNS receive failed", code);
                    }
                    return false;
                }
                if (received == 0) {
                    result.status = DnsQueryStatus::Error;
                    result.error =
                        "Direct TCP DNS connection closed before a complete response.";
                    return false;
                }
                total += static_cast<std::size_t>(received);
            }
            return true;
        };

        std::vector<std::uint8_t> prefix;
        if (!read_exact(prefix, 2, "Direct TCP DNS query timed out.")) return result;
        const std::uint16_t response_length = static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(prefix[0]) << 8) | static_cast<std::uint16_t>(prefix[1]));
        if (response_length == 0) {
            result.status = DnsQueryStatus::Error;
            result.error = "Direct TCP DNS response has a zero length.";
            return result;
        }
        std::vector<std::uint8_t> bytes;
        if (!read_exact(bytes, response_length, "Direct TCP DNS query timed out.")) return result;
        const detail::DnsResponseCheck check = detail::validate_dns_response_packet(
            bytes, id, request.query_name, request.target.protocol, true);
        result.rcode = check.rcode;
        result.response_class = check.response_class;
        result.answer_count = check.answer_count;
        result.truncated = check.truncated;
        if (check.status == detail::DnsPacketStatus::Valid) {
            result.status = DnsQueryStatus::Success;
            result.response_time = std::chrono::steady_clock::now() - start;
            return result;
        }
        result.status = DnsQueryStatus::Error;
        if (check.status == detail::DnsPacketStatus::IdMismatch) {
            result.response_class = DnsResponseClass::MalformedOrMismatch;
            result.error = "DNS TCP response transaction ID does not match the query.";
        } else {
            result.error = check.error;
        }
        return result;
    } catch (const std::exception& error) {
        if (stop.stop_requested() || state->cancelled.load()) {
            result.status = DnsQueryStatus::Cancelled;
        } else {
            result.status = DnsQueryStatus::Error;
            result.error = std::string("Direct TCP DNS query failed: ") + error.what();
        }
    } catch (...) {
        result.status = DnsQueryStatus::Error;
        result.error = "Direct TCP DNS query failed with an unknown exception.";
    }
    return result;
}

struct WindowsIcmpEchoClient::Impl {
    struct EchoState {
        std::mutex mutex;
        HANDLE handle = INVALID_HANDLE_VALUE;
        bool cancelled = false;

        void cancel() noexcept {
            std::lock_guard lock(mutex);
            cancelled = true;
            if (handle != INVALID_HANDLE_VALUE) {
                const HANDLE current = handle;
                handle = INVALID_HANDLE_VALUE;
                IcmpCloseHandle(current);
            }
        }

        void close() noexcept {
            std::lock_guard lock(mutex);
            if (handle != INVALID_HANDLE_VALUE) {
                const HANDLE current = handle;
                handle = INVALID_HANDLE_VALUE;
                IcmpCloseHandle(current);
            }
        }
    };

    std::mutex registry_mutex;
    std::vector<std::shared_ptr<EchoState>> pending;

    void add(std::shared_ptr<EchoState> state) {
        std::lock_guard lock(registry_mutex);
        pending.push_back(std::move(state));
    }

    void remove(const std::shared_ptr<EchoState>& state) noexcept {
        std::lock_guard lock(registry_mutex);
        pending.erase(std::remove(pending.begin(), pending.end(), state), pending.end());
    }

    void cancel_all() noexcept {
        // EchoState::cancel never takes registry_mutex, so no allocation or
        // lock-order inversion is needed to interrupt pending echo calls.
        std::lock_guard lock(registry_mutex);
        for (const std::shared_ptr<EchoState>& state : pending) state->cancel();
    }
};

WindowsIcmpEchoClient::WindowsIcmpEchoClient() : impl_(std::make_unique<Impl>()) {}

WindowsIcmpEchoClient::~WindowsIcmpEchoClient() {
    cancel_pending();
}

void WindowsIcmpEchoClient::cancel_pending() noexcept {
    if (impl_) impl_->cancel_all();
}

IcmpEchoResult WindowsIcmpEchoClient::echo(const IcmpEchoRequest& request, std::stop_token stop) {
    IcmpEchoResult result;
    result.transmitted = false;
    if (stop.stop_requested()) {
        result.status = IcmpEchoStatus::Cancelled;
        return result;
    }
    const bool ipv6 = request.target.protocol == DnsProtocol::Ipv6;
    if (request.target.protocol != DnsProtocol::Ipv4 && !ipv6) {
        result.status = IcmpEchoStatus::NotSent;
        result.error = "ICMP target protocol must be IPv4 or IPv6; no echo probe was sent.";
        return result;
    }
    if (request.timeout <= std::chrono::milliseconds{0}) {
        result.status = IcmpEchoStatus::NotSent;
        result.error = "ICMP echo timeout must be positive; no echo probe was sent.";
        return result;
    }
    const auto timeout = std::min(request.timeout, dns_benchmark_max_query_timeout);
    IN_ADDR destination4{};
    IN6_ADDR destination6{};
    if (ipv6) {
        if (InetPtonA(AF_INET6, request.target.server_address.c_str(), &destination6) != 1) {
            result.status = IcmpEchoStatus::NotSent;
            result.error =
                "ICMP target must be a valid IPv6 literal; system resolution was not used.";
            return result;
        }
    } else if (InetPtonA(AF_INET, request.target.server_address.c_str(), &destination4) != 1) {
        result.status = IcmpEchoStatus::NotSent;
        result.error = "ICMP target must be a valid IPv4 literal; system resolution was not used.";
        return result;
    }

    auto state = std::make_shared<Impl::EchoState>();
    try {
        PendingRegistration registration(*impl_, state);
        std::stop_callback cancellation(stop, [state] { state->cancel(); });

        const HANDLE opened = ipv6 ? Icmp6CreateFile() : IcmpCreateFile();
        if (opened == INVALID_HANDLE_VALUE) {
            assign_icmp_open_failure(result, GetLastError(),
                                     ipv6 ? "ICMPv6 echo" : "ICMP echo");
            return result;
        }
        HANDLE handle = INVALID_HANDLE_VALUE;
        {
            std::lock_guard lock(state->mutex);
            if (state->cancelled) {
                IcmpCloseHandle(opened);
                result.status = IcmpEchoStatus::Cancelled;
                return result;
            }
            state->handle = opened;
            handle = opened;
        }
        ActiveHandle close_handle(state);

        const char payload[] = "mnm-dns-benchmark";
        const auto start = std::chrono::steady_clock::now();
        DWORD replies = 0;
        DWORD send_error = ERROR_SUCCESS;
        DWORD reply_status = IP_SUCCESS;
        if (ipv6) {
            // ICMPV6_ECHO_REPLY plus room for the echoed payload and ICMPv6
            // error data. An unspecified source lets the routing table choose.
            struct ReplyBuffer6 {
                ICMPV6_ECHO_REPLY header;
                unsigned char extra[64];
            } reply{};
            sockaddr_in6 source{};
            source.sin6_family = AF_INET6;
            sockaddr_in6 destination{};
            destination.sin6_family = AF_INET6;
            destination.sin6_addr = destination6;
            replies = Icmp6SendEcho2(handle, nullptr, nullptr, nullptr, &source, &destination,
                                     const_cast<char*>(payload),
                                     static_cast<WORD>(sizeof(payload)), nullptr, &reply,
                                     static_cast<DWORD>(sizeof(reply)),
                                     static_cast<DWORD>(timeout.count()));
            if (replies == 0) {
                send_error = GetLastError();
            } else {
                reply_status = reply.header.Status;
            }
        } else {
            struct ReplyBuffer4 {
                ICMP_ECHO_REPLY header;
                unsigned char extra[64];
            } reply{};
            replies = IcmpSendEcho(handle, destination4.S_un.S_addr,
                                   const_cast<char*>(payload),
                                   static_cast<WORD>(sizeof(payload)), nullptr, &reply,
                                   static_cast<DWORD>(sizeof(reply)),
                                   static_cast<DWORD>(timeout.count()));
            if (replies == 0) {
                send_error = GetLastError();
            } else {
                reply_status = reply.header.Status;
            }
        }
        if (stop.stop_requested() || state->cancelled) {
            result.status = IcmpEchoStatus::Cancelled;
            return result;
        }
        if (replies == 0) {
            assign_icmp_send_failure(result, send_error);
            return result;
        }
        if (reply_status != IP_SUCCESS) {
            assign_icmp_reply_failure(result, reply_status);
            return result;
        }
        result.status = IcmpEchoStatus::Success;
        result.transmitted = true;
        result.rtt = std::chrono::steady_clock::now() - start;
        return result;
    } catch (const std::exception& error) {
        if (stop.stop_requested() || state->cancelled) {
            result.status = IcmpEchoStatus::Cancelled;
        } else {
            result.status = IcmpEchoStatus::NotSent;
            result.error = std::string("ICMP echo failed before transmit: ") + error.what();
        }
    } catch (...) {
        result.status = IcmpEchoStatus::NotSent;
        result.error = "ICMP echo failed before transmit with an unknown exception.";
    }
    result.transmitted = false;
    return result;
}
}  // namespace mnm
