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
#include <chrono>
#include <cstdint>
#include <cstring>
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
    default:
        return "ICMP echo failed with status " + std::to_string(status) + ".";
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
                                              std::string_view query_name, DnsProtocol protocol) {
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
        result.error = response_code_error(rcode);
        return result;
    }
    if ((flags & dns_flags_response_truncated) != 0) {
        result.error = "DNS response is truncated; TCP fallback is not available.";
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
    result.status = DnsPacketStatus::Valid;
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
    if (stop.stop_requested()) {
        result.status = IcmpEchoStatus::Cancelled;
        return result;
    }
    if (request.target.protocol == DnsProtocol::Ipv6) {
        result.status = IcmpEchoStatus::Unsupported;
        result.error = "Supplementary ICMP echo is unsupported for IPv6; direct DNS is unaffected.";
        return result;
    }
    if (request.target.protocol != DnsProtocol::Ipv4) {
        result.status = IcmpEchoStatus::Error;
        result.error = "ICMP target protocol must be IPv4.";
        return result;
    }
    if (request.timeout <= std::chrono::milliseconds{0}) {
        result.status = IcmpEchoStatus::Error;
        result.error = "ICMP echo timeout must be positive.";
        return result;
    }
    const auto timeout = std::min(request.timeout, dns_benchmark_max_query_timeout);
    IN_ADDR destination{};
    if (InetPtonA(AF_INET, request.target.server_address.c_str(), &destination) != 1) {
        result.status = IcmpEchoStatus::Error;
        result.error = "ICMP target must be a valid IPv4 literal; system resolution was not used.";
        return result;
    }

    auto state = std::make_shared<Impl::EchoState>();
    try {
        PendingRegistration registration(*impl_, state);
        std::stop_callback cancellation(stop, [state] { state->cancel(); });

        const HANDLE opened = IcmpCreateFile();
        if (opened == INVALID_HANDLE_VALUE) {
            const DWORD code = GetLastError();
            result.status = code == ERROR_ACCESS_DENIED ? IcmpEchoStatus::Unsupported
                                                       : IcmpEchoStatus::Error;
            result.error = code == ERROR_ACCESS_DENIED
                               ? "ICMP echo is unavailable or blocked by policy; direct DNS is unaffected."
                               : "Could not open a non-elevated ICMP handle (Windows error " +
                                     std::to_string(code) + ").";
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
        struct ReplyBuffer {
            ICMP_ECHO_REPLY header;
            unsigned char extra[32];
        } reply{};
        const auto start = std::chrono::steady_clock::now();
        const DWORD replies = IcmpSendEcho(handle, destination.S_un.S_addr,
                                           const_cast<char*>(payload),
                                           static_cast<WORD>(sizeof(payload)), nullptr, &reply,
                                           static_cast<DWORD>(sizeof(reply)),
                                           static_cast<DWORD>(timeout.count()));
        if (replies == 0) {
            const DWORD code = GetLastError();
            if (stop.stop_requested() || state->cancelled) {
                result.status = IcmpEchoStatus::Cancelled;
            } else if (code == IP_REQ_TIMED_OUT) {
                result.status = IcmpEchoStatus::Timeout;
                result.error = "ICMP echo timed out.";
            } else if (code == ERROR_ACCESS_DENIED) {
                result.status = IcmpEchoStatus::Unsupported;
                result.error = "ICMP echo is blocked by policy; direct DNS is unaffected.";
            } else {
                result.status = IcmpEchoStatus::Error;
                result.error = "ICMP echo failed (Windows error " + std::to_string(code) + ").";
            }
            return result;
        }
        if (stop.stop_requested() || state->cancelled) {
            result.status = IcmpEchoStatus::Cancelled;
            return result;
        }
        if (reply.header.Status != IP_SUCCESS) {
            result.status = reply.header.Status == IP_REQ_TIMED_OUT ? IcmpEchoStatus::Timeout
                                                                    : IcmpEchoStatus::Error;
            result.error = reply.header.Status == IP_REQ_TIMED_OUT ? "ICMP echo timed out."
                                                                   : icmp_status_error(reply.header.Status);
            return result;
        }
        result.status = IcmpEchoStatus::Success;
        result.rtt = std::chrono::steady_clock::now() - start;
        return result;
    } catch (const std::exception& error) {
        if (stop.stop_requested() || state->cancelled) {
            result.status = IcmpEchoStatus::Cancelled;
        } else {
            result.status = IcmpEchoStatus::Error;
            result.error = std::string("ICMP echo failed: ") + error.what();
        }
    } catch (...) {
        result.status = IcmpEchoStatus::Error;
        result.error = "ICMP echo failed with an unknown exception.";
    }
    return result;
}
}  // namespace mnm
