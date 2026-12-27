#include "mnm/app/probe_runner.hpp"

#include <utility>

namespace mnm {
std::vector<TargetProbeOutcome> run_probes(const TargetManager& manager, const ProbeSource& source,
                                           std::stop_token stop) {
    std::vector<TargetProbeOutcome> outcomes;
    for (auto target : manager.list()) {
        if (stop.stop_requested()) break;
        if (!target.enabled) continue;
        auto result = source.probe({target.ipv4, target.timeout}, stop);
        const bool cancelled = result.status == ProbeStatus::Cancelled;
        outcomes.push_back({std::move(target), std::move(result)});
        if (cancelled) break;
    }
    return outcomes;
}
}
