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
    next_histories.reserve(incoming.targets.size());
    std::map<std::string, std::uint64_t, std::less<>> next_attempts;
    // Index prior histories once so carrying samples forward stays linear in
    // the number of configured targets, even with many chart series.
    std::map<std::string, std::size_t, std::less<>> previous_by_id;
    for (std::size_t i = 0; i < histories_.size(); ++i) {
        previous_by_id.emplace(histories_[i].target_id, i);
    }

    for (const auto& entry : incoming.targets) {
        TargetPingHistory history;
        history.target_id = entry.target.id;
        history.display_name = entry.target.display_name;
        history.ipv4 = entry.target.ipv4;
        const auto existing = previous_by_id.find(history.target_id);
        if (existing != previous_by_id.end()) {
            history.samples = std::move(histories_[existing->second].samples);
        }
        const auto color = chart_colors_.find(history.target_id);
        if (color != chart_colors_.end()) history.custom_color = color->second;
        const auto visibility = series_visibility_.find(history.target_id);
        if (visibility != series_visibility_.end()) history.visible = visibility->second;

        if (running) {
            const std::uint64_t attempted = entry.statistics.attempted;
            const auto seen = attempts_seen_.find(entry.target.id);
            std::uint64_t previous = seen == attempts_seen_.end() ? 0 : seen->second;
            if (attempted < previous) {
                // The target was edited and its runtime statistics restarted.
                history.samples.clear();
                previous = 0;
            }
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

void DashboardModel::set_chart_colors(std::map<std::string, std::uint32_t, std::less<>> colors) {
    chart_colors_ = std::move(colors);
    for (auto& history : histories_) {
        const auto color = chart_colors_.find(history.target_id);
        history.custom_color = color == chart_colors_.end() ? std::nullopt
                                                            : std::optional<std::uint32_t>{color->second};
    }
}

bool DashboardModel::toggle_series_visibility(std::string_view target_id) {
    const auto current = series_visibility_.find(target_id);
    const bool next = current == series_visibility_.end() ? false : !current->second;
    series_visibility_.insert_or_assign(std::string(target_id), next);
    for (auto& history : histories_) {
        if (history.target_id == target_id) history.visible = next;
    }
    return next;
}

void DashboardModel::set_series_visible(std::string_view target_id, bool visible) {
    series_visibility_.insert_or_assign(std::string(target_id), visible);
    for (auto& history : histories_) {
        if (history.target_id == target_id) history.visible = visible;
    }
}

void DashboardModel::set_series_visibility(std::map<std::string, bool, std::less<>> visibility) {
    series_visibility_ = std::move(visibility);
    for (auto& history : histories_) {
        const auto it = series_visibility_.find(history.target_id);
        history.visible = it == series_visibility_.end() ? true : it->second;
    }
}

bool DashboardModel::series_visible(std::string_view target_id) const noexcept {
    const auto it = series_visibility_.find(target_id);
    return it == series_visibility_.end() ? true : it->second;
}
}
