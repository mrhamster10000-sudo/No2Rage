#include "icmp_api.hpp"

#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
using namespace mnm;
using enum ProbeStatus;
struct Scenario {
    DWORD replies = 1, status = IP_SUCCESS, last_error = ERROR_ACCESS_DENIED;
    bool fail_open = false, stop_on_open = false;
    std::stop_source stop;
    int opens = 0, sends = 0, closes = 0;
} state;

void check(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }
HANDLE WINAPI open_handle() {
    ++state.opens;
    if (state.stop_on_open) state.stop.request_stop();
    SetLastError(state.last_error);
    return state.fail_open ? INVALID_HANDLE_VALUE : static_cast<HANDLE>(&state);
}
DWORD WINAPI send_echo(HANDLE h, IPAddr, LPVOID, WORD, PIP_OPTION_INFORMATION, LPVOID reply, DWORD, DWORD) {
    check(h == &state, "wrong handle sent");
    ++state.sends;
    static_cast<PICMP_ECHO_REPLY>(reply)->Status = state.status;
    SetLastError(state.last_error);
    return state.replies;
}
BOOL WINAPI close_handle(HANDLE h) {
    if (h == &state) ++state.closes;
    else state.closes = -100;
    SetLastError(ERROR_INVALID_HANDLE); // Must not replace the captured error.
    return TRUE;
}
void expect(ProbeStatus status, int opens, int sends, int closes, int code = 0,
            std::string_view category = {}) {
    const auto r = detail::probe_ipv4({"127.0.0.1"}, state.stop.get_token(), {open_handle, send_echo, close_handle});
    check(r.status == status && r.error.value() == code, "wrong status/error code");
    check(r.latency.has_value() == (status == Success), "wrong latency presence");
    if (code != 0) {
        check(r.error.category().name() == category, "wrong error domain");
        if (code == IP_DEST_HOST_UNREACHABLE) check(r.error.message() == "Destination host unreachable", "missing diagnostic");
    }
    check(state.opens == opens && state.sends == sends && state.closes == closes, "wrong handle lifecycle");
    state = Scenario{};
}
void test() {
    expect(Success, 1, 1, 1); // Stale last error is ignored on a reply.
    for (DWORD replies : {0UL, 1UL}) {
        state.replies = replies;
        (replies ? state.status : state.last_error) = IP_REQ_TIMED_OUT;
        expect(Timeout, 1, 1, 1);
        for (DWORD code : {IP_DEST_NET_UNREACHABLE, IP_DEST_HOST_UNREACHABLE, IP_TTL_EXPIRED_TRANSIT}) {
            state.replies = replies;
            (replies ? state.status : state.last_error) = code;
            expect(Error, 1, 1, 1, static_cast<int>(code), "icmp");
        }
    }
    for (std::string_view invalid : {"bad_host", "example..com", "256.1.1.1", "-example.com"}) {
        const auto r = detail::probe_ipv4({std::string(invalid)}, state.stop.get_token(),
                                          {open_handle, send_echo, close_handle});
        check(r.status == Error && r.error.value() == ERROR_INVALID_PARAMETER,
              "invalid target address reached the probe API");
        check(state.opens == 0 && state.sends == 0 && state.closes == 0,
              "invalid target address opened an ICMP handle");
        state = Scenario{};
    }
    state.replies = 0;
    expect(Error, 1, 1, 1, ERROR_ACCESS_DENIED, std::system_category().name());
    state.fail_open = true;
    expect(Error, 1, 0, 0, ERROR_ACCESS_DENIED, std::system_category().name());
    state.stop.request_stop();
    expect(Cancelled, 0, 0, 0);
    state.stop_on_open = true;
    expect(Cancelled, 1, 0, 1);
}
}
int main() {
    try { test(); }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
