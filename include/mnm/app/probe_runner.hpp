#pragma once

#include "mnm/core/probe.hpp"
#include "mnm/core/target.hpp"

#include <cstdint>
#include <vector>

namespace mnm {
class LiveTargetCatalog;

struct TargetProbeOutcome {
    Target target;
    ProbeResult result;
    // Non-zero only for outcomes produced by the live catalog overload. It
    // identifies the exact target configuration that was probed.
    std::uint64_t target_revision = 0;
};

// Probes enabled targets once, sequentially and in manager order. Each request
// carries the target's IPv4 literal and timeout. Timeout or error results do
// not stop the run; one outcome is returned per attempted (enabled) target.
// Cancellation is checked before each probe and the token is passed to the
// source; a cancelled run stops without starting further probes.
[[nodiscard]] std::vector<TargetProbeOutcome> run_probes(const TargetManager& manager, const ProbeSource& source,
                                                         std::stop_token stop = {});

// Live variant for a catalog that may be mutated concurrently. Targets are
// snapshotted at most once per cycle; a target is skipped if it was deleted,
// disabled or edited before its probe starts, and an outcome is dropped if its
// revision stops being current while the probe was running or later in the
// same cycle. New targets become eligible on the next cycle.
[[nodiscard]] std::vector<TargetProbeOutcome> run_probes(const LiveTargetCatalog& catalog, const ProbeSource& source,
                                                         std::stop_token stop = {});
}
