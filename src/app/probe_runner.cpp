#include "mnm/app/probe_runner.hpp"

#include "mnm/app/live_target_catalog.hpp"

#include <algorithm>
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

std::vector<TargetProbeOutcome> run_probes(const LiveTargetCatalog& catalog, const ProbeSource& source,
                                           std::stop_token stop) {
    std::vector<TargetProbeOutcome> outcomes;
    const auto snapshot = catalog.snapshot();
    for (const auto& entry : snapshot.entries) {
        if (stop.stop_requested()) break;
        if (!entry.target.enabled) continue;
        if (!catalog.is_current(entry.target.id, entry.revision)) continue;
        auto result = source.probe({entry.target.ipv4, entry.target.timeout}, stop);
        const bool cancelled = result.status == ProbeStatus::Cancelled;
        if (catalog.is_current(entry.target.id, entry.revision)) {
            outcomes.push_back({entry.target, std::move(result), entry.revision});
        }
        if (cancelled) break;
    }
    std::vector<TargetProbeOutcome> current;
    current.reserve(outcomes.size());
    for (auto& outcome : outcomes) {
        if (catalog.is_current(outcome.target.id, outcome.target_revision)) {
            current.push_back(std::move(outcome));
        }
    }
    return current;
}
}  // namespace mnm
