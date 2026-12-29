#include "mnm/app/live_presentation.hpp"

#include <algorithm>
#include <utility>

namespace mnm {
MonitoringToggleState monitoring_toggle_state(bool host_ready, bool host_running,
                                              bool command_pending, bool closing,
                                              bool host_error) noexcept {
    MonitoringToggleState state;
    state.active = host_ready && host_running;
    state.enabled = host_ready && !command_pending && !closing && !host_error;
    state.lamp_green = state.active;
    state.action = state.active ? MonitoringToggleAction::Stop : MonitoringToggleAction::Start;
    return state;
}

bool LiveRowExpansionModel::is_expanded(std::string_view target_id) const {
    return expanded_.find(target_id) != expanded_.end();
}

void LiveRowExpansionModel::set_expanded(std::string_view target_id, bool expanded) {
    if (target_id.empty()) return;
    if (expanded) {
        expanded_.emplace(target_id);
    } else {
        expanded_.erase(std::string(target_id));
    }
}

bool LiveRowExpansionModel::toggle(std::string_view target_id) {
    if (target_id.empty()) return false;
    const auto it = expanded_.find(target_id);
    if (it != expanded_.end()) {
        expanded_.erase(it);
        return false;
    }
    expanded_.emplace(target_id);
    return true;
}

void LiveRowExpansionModel::prune(const std::vector<Target>& targets) {
    for (auto it = expanded_.begin(); it != expanded_.end();) {
        const bool present =
            targets.end() !=
            std::find_if(targets.begin(), targets.end(),
                         [&](const Target& target) { return target.id == *it; });
        if (present) {
            ++it;
        } else {
            it = expanded_.erase(it);
        }
    }
}

void LiveRowExpansionModel::clear() noexcept {
    expanded_.clear();
}

std::uint32_t chart_series_color(const TargetPingHistory& history, std::size_t index,
                                 const std::array<std::uint32_t, 8>& palette) noexcept {
    if (history.custom_color) return *history.custom_color;
    if (palette.empty()) return 0;
    return palette[index % palette.size()];
}

std::vector<ChartSeriesDescriptor> chart_series_descriptors(
    const std::vector<TargetPingHistory>& histories,
    const std::array<std::uint32_t, 8>& palette) {
    std::vector<ChartSeriesDescriptor> descriptors;
    descriptors.reserve(histories.size());
    for (std::size_t i = 0; i < histories.size(); ++i) {
        const auto& history = histories[i];
        ChartSeriesDescriptor descriptor;
        descriptor.target_id = history.target_id;
        descriptor.display_name = history.display_name.empty() ? history.target_id : history.display_name;
        descriptor.color = chart_series_color(history, i, palette);
        descriptor.visible = history.visible;
        descriptors.push_back(std::move(descriptor));
    }
    return descriptors;
}

ChartLegendPage chart_legend_page(std::size_t total, std::size_t columns, std::size_t rows,
                                  std::size_t requested_page) noexcept {
    ChartLegendPage result;
    if (total == 0) return result;
    columns = std::max<std::size_t>(1, columns);
    rows = std::max<std::size_t>(1, rows);
    const std::size_t capacity = columns * rows;
    result.page_count = (total + capacity - 1) / capacity;
    result.page = std::min(requested_page, result.page_count - 1);
    result.first = result.page * capacity;
    result.count = std::min(capacity, total - result.first);
    return result;
}
}  // namespace mnm
