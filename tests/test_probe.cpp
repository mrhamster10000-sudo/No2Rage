#include "mnm/core/probe.hpp"

#include <iostream>
#include <stdexcept>

namespace {
using namespace mnm;
using enum ProbeStatus;
using namespace std::chrono_literals;

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

template<class F> void rejects(F make_result) {
    try { make_result(); }
    catch (const std::invalid_argument&) { return; }
    throw std::runtime_error("accepted invalid result");
}

void combinations() {
    const auto failure = std::make_error_code(std::errc::io_error);
    for (auto status : {Success, Timeout, Error, Cancelled}) {
        for (bool timed : {false, true}) {
            for (bool failed : {false, true}) {
                const auto latency = timed ? std::optional<ProbeLatency>{0ms} : std::nullopt;
                auto make = [&] { return ProbeResult{"A", status, latency, failed ? failure : std::error_code{}}; };
                if (timed == (status == Success) && failed == (status == Error)) {
                    check(make().status == status, "valid combination changed");
                } else {
                    rejects(make);
                }
            }
        }
    }
    rejects([] { return ProbeResult{"A", Success, -1ms}; });
    rejects([] { return ProbeResult{"", Cancelled}; });
}

void outcomes() {
    std::stop_source stopped;
    stopped.request_stop();
    for (auto status : {Success, Timeout, Error, Cancelled}) {
        SimulatedProbeSource simulator(status);
        const ProbeSource& source = simulator;
        const auto cancelled = source.probe({"first"}, stopped.get_token());
        check(cancelled.target == "first" && cancelled.status == Cancelled && !cancelled.latency &&
              !cancelled.error && !cancelled.counts_as_attempt(), "pre-cancellation did not take precedence");
        for (int repeat = 0; repeat < 2; ++repeat) {
            const auto result = source.probe({"second"});
            check(result.target == "second" && result.status == status, "wrong target or outcome");
            check(result.counts_as_attempt() == (status != Cancelled), "incorrect attempt accounting");
            check(result.latency == (status == Success ? std::optional<ProbeLatency>{5ms} : std::nullopt), "wrong latency");
            check(result.error == (status == Error ? std::make_error_code(std::errc::io_error) : std::error_code{}), "wrong error code");
        }
    }
}
}

int main() {
    try { combinations(); outcomes(); }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
