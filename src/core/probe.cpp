#include "mnm/core/probe.hpp"

#include <stdexcept>
#include <utility>

namespace mnm {
ProbeResult::ProbeResult(std::string target_id, ProbeStatus outcome,
                         std::optional<ProbeLatency> measured, std::error_code failure)
    : target(std::move(target_id)), status(outcome), latency(measured), error(failure) {
    if (target.empty()) throw std::invalid_argument("probe target cannot be empty");
    switch (status) {
    case ProbeStatus::Success:
        if (latency && *latency >= ProbeLatency::zero() && !error) return;
        break;
    case ProbeStatus::Error:
        if (!latency && error) return;
        break;
    case ProbeStatus::Timeout:
    case ProbeStatus::Cancelled:
        if (!latency && !error) return;
        break;
    }
    throw std::invalid_argument("invalid probe status, latency or error combination");
}

ProbeResult SimulatedProbeSource::probe(const ProbeRequest& request, std::stop_token stop) const {
    const auto outcome = stop.stop_requested() ? ProbeStatus::Cancelled : outcome_;
    switch (outcome) {
    case ProbeStatus::Success: return {request.target, outcome, std::chrono::milliseconds{5}};
    case ProbeStatus::Error: return {request.target, outcome, {}, std::make_error_code(std::errc::io_error)};
    case ProbeStatus::Timeout:
    case ProbeStatus::Cancelled: return {request.target, outcome};
    }
    throw std::invalid_argument("unknown simulated probe outcome");
}
}
