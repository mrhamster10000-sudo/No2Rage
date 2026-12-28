#include "mnm/app/dashboard_model.hpp"

#include <algorithm>
#include <utility>

namespace mnm {
void DashboardModel::reset() {
    snapshot_ = MonitoringSnapshot{};
    has_snapshot_ = false;
    last_sequence_ = 0;
    histories_.clear();
    attempts_seen_.clear();
}

bool DashboardModel::apply(const MonitoringSnapshot& incoming) {
    if (incoming.sequence != 0 && last_sequence_ != 0 && incoming.sequence <= last_sequence_) {
        return false;
    }

    const bool new_run =
        has_snapshot_ && incoming.state == MonitoringRunState::Running &&
        (snapshot_.state != MonitoringRunState::Running || incoming.session_id != snapshot_.session_id ||
         incoming.cycles_completed < snapshot_.cycles_completed);
    if (new_run) {
        histories_.clear();
        attempts_seen_.clear();
    }

    const bool running = incoming.state == MonitoringRunState::Running;
    std::vector<TargetPingHistory> next_histories;
    next_histories.reserve(std::min(incoming.targets.size(), dashboard_max_chart_targets));
    std::map<std::string, std::uint64_t, std::less<>> next_attempts;

    for (const auto& entry : incoming.targets) {
        if (next_histories.size() >= dashboard_max_chart_targets) break;
        TargetPingHistory history;
        history.target_id = entry.target.id;
        history.display_name = entry.target.display_name;
        history.ipv4 = entry.target.ipv4;
        const auto existing =
            std::find_if(histories_.begin(), histories_.end(), [&](const TargetPingHistory& candidate) {
                return candidate.target_id == entry.target.id;
            });
        if (existing != histories_.end()) history.samples = std::move(existing->samples);

        if (running) {
            const std::uint64_t attempted = entry.statistics.attempted;
            const auto seen = attempts_seen_.find(entry.target.id);
            const std::uint64_t previous = seen == attempts_seen_.end() ? 0 : seen->second;
            if (attempted > previous && entry.last_probe) {
                PingHistorySample sample;
                if (entry.last_probe->status == ProbeStatus::Success && entry.last_probe->latency) {
                    sample.latency_ms =
                        std::chrono::duration<double, std::milli>(*entry.last_probe->latency).count();
                }
                history.samples.push_back(sample);
                while (history.samples.size() > dashboard_max_ping_samples) history.samples.pop_front();
            }
            next_attempts.emplace(entry.target.id, attempted);
        } else {
            const auto seen = attempts_seen_.find(entry.target.id);
            if (seen != attempts_seen_.end()) next_attempts.emplace(entry.target.id, seen->second);
        }
        next_histories.push_back(std::move(history));
    }

    snapshot_ = incoming;
    has_snapshot_ = true;
    if (incoming.sequence != 0) last_sequence_ = incoming.sequence;
    histories_ = std::move(next_histories);
    attempts_seen_ = std::move(next_attempts);
    return true;
}

std::size_t DashboardModel::active_target_count() const noexcept {
    if (!has_snapshot_ || snapshot_.state != MonitoringRunState::Running) return 0;
    return static_cast<std::size_t>(
        std::count_if(snapshot_.targets.begin(), snapshot_.targets.end(),
                      [](const TargetSnapshot& entry) { return entry.target.enabled; }));
}

const TargetPingHistory* DashboardModel::find_ping_history(std::string_view target_id) const noexcept {
    for (const auto& history : histories_) {
        if (history.target_id == target_id) return &history;
    }
    return nullptr;
}
}
