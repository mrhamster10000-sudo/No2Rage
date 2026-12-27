#pragma once

#include "mnm/core/probe.hpp"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <icmpapi.h>

namespace mnm::detail {
// Private seam for exercising the SDK's two result channels without a packet.
struct IcmpApi {
    decltype(&IcmpCreateFile) open;
    decltype(&IcmpSendEcho) send;
    decltype(&IcmpCloseHandle) close;
};
ProbeResult probe_ipv4(const ProbeRequest&, std::stop_token, const IcmpApi&);
}
