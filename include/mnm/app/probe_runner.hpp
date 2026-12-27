#pragma once

#include "mnm/core/probe.hpp"
#include "mnm/core/target.hpp"

#include <vector>

namespace mnm {
struct TargetProbeOutcome {
    Target target;
    ProbeResult result;
};

// Probes enabled targets once, sequentially and in manager order. Each request
// carries the target's IPv4 literal and timeout. Timeout or error results do
// not stop the run; one outcome is returned per attempted (enabled) target.
// Cancellation is checked before each probe and the token is passed to the
// source; a cancelled run stops without starting further probes.
[[nodiscard]] std::vector<TargetProbeOutcome> run_probes(const TargetManager& manager, const ProbeSource& source,
                                                         std::stop_token stop = {});
}
