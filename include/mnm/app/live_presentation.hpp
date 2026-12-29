#pragma once

#include "mnm/app/dashboard_model.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace mnm {
// Preset colors offered by the Targets chart color editor (0xRRGGBB).
inline constexpr std::array<std::uint32_t, 8> live_chart_preset_colors{
    0x58A6FFu, 0x3FB950u, 0xD29922u, 0xBC8CFFu,
    0xF778BAu, 0x39C5CFu, 0xFF7B72u, 0xA5D6FFu,
};

enum class MonitoringToggleAction { Start, Stop };

struct MonitoringToggleState {
    // Reflects the monitoring service itself, not a queued UI command.
    bool active = false;
    bool enabled = false;
    bool lamp_green = false;
    MonitoringToggleAction action = MonitoringToggleAction::Start;
    [[nodiscard]] const wchar_t* label() const noexcept {
        return active ? L"Stop" : L"Start";
    }
};

// Derives the single Start/Stop toggle and lamp state from host/session state.
[[nodiscard]] MonitoringToggleState monitoring_toggle_state(bool host_ready, bool host_running,
                                                            bool command_pending, bool closing,
                                                            bool host_error) noexcept;

// Per-target expansion state for the compact Live target rows. Keys are stable
// target IDs so expansion survives value updates and target reordering.
class LiveRowExpansionModel final {
public:
    [[nodiscard]] bool is_expanded(std::string_view target_id) const;
    void set_expanded(std::string_view target_id, bool expanded);
    bool toggle(std::string_view target_id);
    void prune(const std::vector<Target>& targets);
    void clear() noexcept;
    [[nodiscard]] const std::set<std::string, std::less<>>& expanded_ids() const noexcept {
        return expanded_;
    }

private:
    std::set<std::string, std::less<>> expanded_;
};

struct ChartSeriesDescriptor {
    std::string target_id;
    std::string display_name;
    std::uint32_t color = 0;
    bool visible = true;
};

[[nodiscard]] std::uint32_t chart_series_color(
    const TargetPingHistory& history, std::size_t index,
    const std::array<std::uint32_t, 8>& palette) noexcept;

// Resolves the live latency chart series (legend order, colors, visibility).
[[nodiscard]] std::vector<ChartSeriesDescriptor> chart_series_descriptors(
    const std::vector<TargetPingHistory>& histories,
    const std::array<std::uint32_t, 8>& palette);

// Bounded paged view over every chart legend entry. Columns are derived from
// the available width; rows is the number of legend rows that fit above the
// plot. Requested pages are clamped so callers can never point past the end.
inline constexpr std::size_t live_chart_legend_rows = 2;
struct ChartLegendPage {
    std::size_t page = 0;
    std::size_t page_count = 0;
    std::size_t first = 0;
    std::size_t count = 0;
};
[[nodiscard]] ChartLegendPage chart_legend_page(std::size_t total, std::size_t columns,
                                                 std::size_t rows,
                                                 std::size_t requested_page) noexcept;
}  // namespace mnm
