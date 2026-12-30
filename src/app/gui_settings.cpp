#include "mnm/app/gui_settings.hpp"

#include "mnm/infrastructure/data_migration.hpp"

#include <array>
#include <charconv>
#include <fstream>
#include <limits>
#include <string_view>
#include <system_error>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace mnm {
namespace {
constexpr std::string_view format_version = "4";

enum class SettingKey : std::size_t {
    Version,
    Interval,
    Timeout,
    SoundEnabled,
    VisualEnabled,
    Theme,
    NotificationSessionSound,
    NotificationSessionVisual,
    NotificationTargetUpDownSound,
    NotificationTargetUpDownVisual,
    NotificationPacketLossSound,
    NotificationPacketLossVisual,
    NotificationJitterSound,
    NotificationJitterVisual,
    NotificationDiagnosticsSound,
    NotificationDiagnosticsVisual,
    Accent,
    Density,
    SidebarLabels,
    ReducedMotion,
    DefaultHistoryRange,
    ChartGrid,
    ChartLegend,
    ChartDisabledTargets,
    Count
};

constexpr std::size_t key_index(SettingKey key) noexcept {
    return static_cast<std::size_t>(key);
}

constexpr std::array<std::string_view, key_index(SettingKey::Count)> setting_key_names{{
    "version",
    "interval_ms",
    "timeout_ms",
    "sound_enabled",
    "visual_enabled",
    "theme",
    "notification_session_sound",
    "notification_session_visual",
    "notification_target_up_down_sound",
    "notification_target_up_down_visual",
    "notification_packet_loss_sound",
    "notification_packet_loss_visual",
    "notification_jitter_sound",
    "notification_jitter_visual",
    "notification_diagnostics_sound",
    "notification_diagnostics_visual",
    "accent",
    "density",
    "sidebar_labels",
    "reduced_motion",
    "default_history_range",
    "chart_grid",
    "chart_legend",
    "chart_disabled_targets",
}};

struct NotificationBinding {
    std::string_view key;
    GuiNotificationPreference GuiNotificationPreferences::*category;
    bool GuiNotificationPreference::*channel;
    SettingKey setting_key;
};

constexpr std::array<NotificationBinding, 10> notification_keys{{
    {"notification_session_sound", &GuiNotificationPreferences::session,
     &GuiNotificationPreference::sound, SettingKey::NotificationSessionSound},
    {"notification_session_visual", &GuiNotificationPreferences::session,
     &GuiNotificationPreference::visual, SettingKey::NotificationSessionVisual},
    {"notification_target_up_down_sound", &GuiNotificationPreferences::target_up_down,
     &GuiNotificationPreference::sound, SettingKey::NotificationTargetUpDownSound},
    {"notification_target_up_down_visual", &GuiNotificationPreferences::target_up_down,
     &GuiNotificationPreference::visual, SettingKey::NotificationTargetUpDownVisual},
    {"notification_packet_loss_sound", &GuiNotificationPreferences::packet_loss,
     &GuiNotificationPreference::sound, SettingKey::NotificationPacketLossSound},
    {"notification_packet_loss_visual", &GuiNotificationPreferences::packet_loss,
     &GuiNotificationPreference::visual, SettingKey::NotificationPacketLossVisual},
    {"notification_jitter_sound", &GuiNotificationPreferences::jitter,
     &GuiNotificationPreference::sound, SettingKey::NotificationJitterSound},
    {"notification_jitter_visual", &GuiNotificationPreferences::jitter,
     &GuiNotificationPreference::visual, SettingKey::NotificationJitterVisual},
    {"notification_diagnostics_sound", &GuiNotificationPreferences::diagnostics,
     &GuiNotificationPreference::sound, SettingKey::NotificationDiagnosticsSound},
    {"notification_diagnostics_visual", &GuiNotificationPreferences::diagnostics,
     &GuiNotificationPreference::visual, SettingKey::NotificationDiagnosticsVisual},
}};

char upper_hex(unsigned value) noexcept {
    return static_cast<char>(value < 10 ? '0' + value : 'A' + (value - 10));
}

int hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool valid_target_id(std::string_view id) noexcept {
    if (id.empty()) return false;
    for (const unsigned char byte : id) {
        if (byte < 0x20 || byte == 0x7f) return false;
    }
    return true;
}

// Target IDs are arbitrary non-empty printable strings, so settings encode
// them as hex bytes to keep color and visibility lines unambiguous.
std::string encode_target_id(std::string_view id) {
    std::string result;
    result.reserve(id.size() * 2);
    for (const unsigned char byte : id) {
        result.push_back(upper_hex(byte >> 4));
        result.push_back(upper_hex(byte & 0x0f));
    }
    return result;
}

bool decode_target_id(std::string_view encoded, std::string& id) {
    if (encoded.empty() || encoded.size() % 2 != 0) return false;
    id.clear();
    id.reserve(encoded.size() / 2);
    for (std::size_t i = 0; i < encoded.size(); i += 2) {
        const int high = hex_value(encoded[i]);
        const int low = hex_value(encoded[i + 1]);
        if (high < 0 || low < 0) return false;
        const unsigned char byte = static_cast<unsigned char>((high << 4) | low);
        id.push_back(static_cast<char>(byte));
    }
    return valid_target_id(id);
}

std::string format_color(std::uint32_t color) {
    std::string result(6, '0');
    for (int i = 5; i >= 0; --i) {
        result[static_cast<std::size_t>(i)] = upper_hex(color & 0x0f);
        color >>= 4;
    }
    return result;
}

bool parse_color(std::string_view text, std::uint32_t& color) noexcept {
    if (text.size() != 6) return false;
    std::uint32_t value = 0;
    for (const char c : text) {
        const int digit = hex_value(c);
        if (digit < 0) return false;
        value = (value << 4) | static_cast<std::uint32_t>(digit);
    }
    color = value;
    return true;
}

bool parse_unsigned(std::string_view text, std::uint64_t& value) noexcept {
    if (text.empty()) return false;
    value = 0;
    const char* const begin = text.data();
    const char* const end = begin + text.size();
    const auto result = std::from_chars(begin, end, value);
    return result.ec == std::errc{} && result.ptr == end;
}

bool ascii_equal_ignore_case(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) return false;
    for (std::size_t i = 0; i < left.size(); ++i) {
        char a = left[i];
        char b = right[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

bool parse_bool(std::string_view text, bool& value) noexcept {
    if (text == "0" || ascii_equal_ignore_case(text, "false")) {
        value = false;
        return true;
    }
    if (text == "1" || ascii_equal_ignore_case(text, "true")) {
        value = true;
        return true;
    }
    return false;
}

std::string_view trim(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) {
        text.remove_suffix(1);
    }
    return text;
}

void append_bool_setting(std::string& text, std::string_view key, bool value) {
    text += key;
    text += '=';
    text += value ? "1" : "0";
    text += '\n';
}

std::string serialize_settings(const GuiSettings& settings) {
    std::string text;
    text += "version=";
    text += format_version;
    text += "\ninterval_ms=";
    text += std::to_string(settings.interval.count());
    text += "\ntimeout_ms=";
    text += std::to_string(settings.timeout.count());
    text += '\n';
    append_bool_setting(text, "sound_enabled", settings.sound_enabled);
    append_bool_setting(text, "visual_enabled", settings.visual_enabled);
    text += "theme=";
    text += gui_theme_name(settings.theme);
    text += '\n';
    append_bool_setting(text, "notification_session_sound", settings.notifications.session.sound);
    append_bool_setting(text, "notification_session_visual", settings.notifications.session.visual);
    append_bool_setting(text, "notification_target_up_down_sound",
                        settings.notifications.target_up_down.sound);
    append_bool_setting(text, "notification_target_up_down_visual",
                        settings.notifications.target_up_down.visual);
    append_bool_setting(text, "notification_packet_loss_sound", settings.notifications.packet_loss.sound);
    append_bool_setting(text, "notification_packet_loss_visual", settings.notifications.packet_loss.visual);
    append_bool_setting(text, "notification_jitter_sound", settings.notifications.jitter.sound);
    append_bool_setting(text, "notification_jitter_visual", settings.notifications.jitter.visual);
    append_bool_setting(text, "notification_diagnostics_sound", settings.notifications.diagnostics.sound);
    append_bool_setting(text, "notification_diagnostics_visual", settings.notifications.diagnostics.visual);
    text += "accent=";
    text += gui_accent_name(settings.accent);
    text += "\ndensity=";
    text += gui_density_name(settings.density);
    text += "\nsidebar_labels=";
    text += gui_sidebar_label_behavior_name(settings.sidebar_labels);
    text += '\n';
    append_bool_setting(text, "reduced_motion", settings.reduced_motion);
    text += "default_history_range=";
    text += gui_history_range_name(settings.default_history_range);
    text += '\n';
    append_bool_setting(text, "chart_grid", settings.chart_grid);
    append_bool_setting(text, "chart_legend", settings.chart_legend);
    append_bool_setting(text, "chart_disabled_targets", settings.chart_disabled_targets);
    for (const auto& [target_id, color] : settings.target_colors) {
        text += "color=";
        text += encode_target_id(target_id);
        text += ":";
        text += format_color(color);
        text += "\n";
    }
    for (const auto& [target_id, visible] : settings.series_visibility) {
        text += "series_visibility=";
        text += encode_target_id(target_id);
        text += ":";
        text += visible ? "1" : "0";
        text += "\n";
    }
    return text;
}

template <class Value>
bool validate_target_ids(const std::map<std::string, Value, std::less<>>& entries,
                         std::string_view setting_name, std::string& error) {
    for (const auto& [target_id, value] : entries) {
        (void)value;
        if (!valid_target_id(target_id)) {
            error = std::string(setting_name) +
                    " target IDs must be non-empty and contain no control characters.";
            return false;
        }
    }
    return true;
}
}  // namespace

std::string_view gui_theme_name(GuiTheme theme) noexcept {
    return theme == GuiTheme::Light ? "light" : "dark";
}

bool parse_gui_theme(std::string_view text, GuiTheme& theme) noexcept {
    if (text == "dark") {
        theme = GuiTheme::Dark;
        return true;
    }
    if (text == "light") {
        theme = GuiTheme::Light;
        return true;
    }
    return false;
}

std::string_view gui_accent_name(GuiAccent accent) noexcept {
    if (accent == GuiAccent::Blue) return "blue";
    if (accent == GuiAccent::Mono) return "mono";
    return "red";
}

bool parse_gui_accent(std::string_view text, GuiAccent& accent) noexcept {
    if (text == "red") {
        accent = GuiAccent::Red;
        return true;
    }
    if (text == "blue") {
        accent = GuiAccent::Blue;
        return true;
    }
    if (text == "mono") {
        accent = GuiAccent::Mono;
        return true;
    }
    return false;
}

std::string_view gui_density_name(GuiDensity density) noexcept {
    return density == GuiDensity::Compact ? "compact" : "comfortable";
}

bool parse_gui_density(std::string_view text, GuiDensity& density) noexcept {
    if (text == "comfortable") {
        density = GuiDensity::Comfortable;
        return true;
    }
    if (text == "compact") {
        density = GuiDensity::Compact;
        return true;
    }
    return false;
}

std::string_view gui_sidebar_label_behavior_name(GuiSidebarLabelBehavior behavior) noexcept {
    return behavior == GuiSidebarLabelBehavior::AlwaysVisible ? "always_visible" : "on_hover";
}

bool parse_gui_sidebar_label_behavior(std::string_view text,
                                     GuiSidebarLabelBehavior& behavior) noexcept {
    if (text == "on_hover") {
        behavior = GuiSidebarLabelBehavior::OnHover;
        return true;
    }
    if (text == "always_visible") {
        behavior = GuiSidebarLabelBehavior::AlwaysVisible;
        return true;
    }
    return false;
}

std::string_view gui_history_range_name(GuiHistoryRange range) noexcept {
    switch (range) {
        case GuiHistoryRange::Last24Hours: return "last_24_hours";
        case GuiHistoryRange::Last7Days: return "last_7_days";
        case GuiHistoryRange::Last30Days: return "last_30_days";
        case GuiHistoryRange::All: return "all";
    }
    return "last_7_days";
}

bool parse_gui_history_range(std::string_view text, GuiHistoryRange& range) noexcept {
    if (text == "last_24_hours") {
        range = GuiHistoryRange::Last24Hours;
        return true;
    }
    if (text == "last_7_days") {
        range = GuiHistoryRange::Last7Days;
        return true;
    }
    if (text == "last_30_days") {
        range = GuiHistoryRange::Last30Days;
        return true;
    }
    if (text == "all") {
        range = GuiHistoryRange::All;
        return true;
    }
    return false;
}

GuiSettings default_gui_settings() noexcept {
    return GuiSettings{};
}

bool validate_gui_settings(const GuiSettings& settings, std::string& error) {
    if (settings.interval < min_gui_interval || settings.interval > max_gui_interval) {
        error = "Probe interval must be between " + std::to_string(min_gui_interval.count()) +
                " and " + std::to_string(max_gui_interval.count()) + " ms.";
        return false;
    }
    if (settings.timeout < min_gui_timeout || settings.timeout > max_gui_timeout) {
        error = "Probe timeout must be between " + std::to_string(min_gui_timeout.count()) +
                " and " + std::to_string(max_gui_timeout.count()) + " ms.";
        return false;
    }
    if (settings.theme != GuiTheme::Dark && settings.theme != GuiTheme::Light) {
        error = "Theme must be dark or light.";
        return false;
    }
    if (settings.accent != GuiAccent::Red && settings.accent != GuiAccent::Blue &&
        settings.accent != GuiAccent::Mono) {
        error = "Accent must be red, blue or mono.";
        return false;
    }
    if (settings.density != GuiDensity::Comfortable && settings.density != GuiDensity::Compact) {
        error = "Density must be comfortable or compact.";
        return false;
    }
    if (settings.sidebar_labels != GuiSidebarLabelBehavior::OnHover &&
        settings.sidebar_labels != GuiSidebarLabelBehavior::AlwaysVisible) {
        error = "Sidebar labels must be on_hover or always_visible.";
        return false;
    }
    if (settings.default_history_range != GuiHistoryRange::Last24Hours &&
        settings.default_history_range != GuiHistoryRange::Last7Days &&
        settings.default_history_range != GuiHistoryRange::Last30Days &&
        settings.default_history_range != GuiHistoryRange::All) {
        error = "Default history range must be last_24_hours, last_7_days, last_30_days or all.";
        return false;
    }
    if (!validate_target_ids(settings.target_colors, "Target color entries", error)) return false;
    for (const auto& [target_id, color] : settings.target_colors) {
        (void)target_id;
        if (color > 0xFFFFFFu) {
            error = "Target colors must be 24-bit RGB values.";
            return false;
        }
    }
    if (!validate_target_ids(settings.series_visibility, "Series visibility entries", error)) return false;
    error.clear();
    return true;
}

GuiSettingsLoadResult load_gui_settings(const std::filesystem::path& file) {
    GuiSettingsLoadResult result;
    result.settings = default_gui_settings();
    std::error_code ec;
    const bool exists = std::filesystem::exists(file, ec);
    if (ec) {
        result.exists = true;
        result.valid = false;
        result.error = "Could not inspect GUI settings file: " + ec.message();
        return result;
    }
    if (!exists) return result;

    result.exists = true;
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        result.valid = false;
        result.error = "Could not open GUI settings file for reading.";
        return result;
    }
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size < 0) {
        result.valid = false;
        result.error = "Could not determine GUI settings file size.";
        return result;
    }
    if (static_cast<std::uint64_t>(size) > max_gui_settings_file_bytes) {
        result.valid = false;
        result.error = "GUI settings file exceeds the " +
                       std::to_string(max_gui_settings_file_bytes) + "-byte limit.";
        return result;
    }
    in.seekg(0, std::ios::beg);
    std::string contents(static_cast<std::size_t>(size), '\0');
    if (!contents.empty() && !in.read(contents.data(), static_cast<std::streamsize>(contents.size()))) {
        result.valid = false;
        result.error = "Could not read GUI settings file.";
        return result;
    }

    std::array<bool, key_index(SettingKey::Count)> seen{};
    GuiSettings parsed;
    int parsed_version = 0;
    std::size_t line_number = 0;
    std::size_t pos = 0;
    bool saw_color = false;
    bool saw_series_visibility = false;
    auto invalid = [&](std::string message) {
        result.valid = false;
        result.exists = true;
        result.source_version = 0;
        result.legacy_version = false;
        result.settings = default_gui_settings();
        result.error = "Invalid GUI settings (" + std::to_string(line_number) + "): " + std::move(message);
        return result;
    };
    auto seen_once = [&](SettingKey setting) {
        bool& already_seen = seen[key_index(setting)];
        if (already_seen) return false;
        already_seen = true;
        return true;
    };
    auto read_bool = [&](SettingKey setting, std::string_view key, std::string_view text, bool& destination) {
        if (!seen_once(setting)) {
            result = invalid("duplicate key '" + std::string(key) + "'.");
            return false;
        }
        if (!parse_bool(text, destination)) {
            result = invalid(std::string(key) + " must be 0, 1, true or false.");
            return false;
        }
        return true;
    };
    while (pos <= contents.size()) {
        const std::size_t newline = contents.find('\n', pos);
        const std::string_view raw = newline == std::string::npos
                                         ? std::string_view{contents}.substr(pos)
                                         : std::string_view{contents}.substr(pos, newline - pos);
        ++line_number;
        const std::string_view line = trim(raw);
        if (!line.empty() && line.front() != '#') {
            const std::size_t equals = line.find('=');
            if (equals == std::string_view::npos || equals == 0 || equals + 1 >= line.size()) {
                return invalid("expected key=value.");
            }
            const std::string_view key = trim(line.substr(0, equals));
            const std::string_view value = trim(line.substr(equals + 1));
            const NotificationBinding* notification = nullptr;
            for (const auto& binding : notification_keys) {
                if (key == binding.key) {
                    notification = &binding;
                    break;
                }
            }
            if (key == "version") {
                if (!seen_once(SettingKey::Version)) return invalid("duplicate key 'version'.");
                if (value == "1") {
                    parsed_version = 1;
                } else if (value == "2") {
                    parsed_version = 2;
                } else if (value == "3") {
                    parsed_version = 3;
                } else if (value == format_version) {
                    parsed_version = 4;
                } else {
                    return invalid("unsupported settings version '" + std::string(value) + "'.");
                }
            } else if (key == "interval_ms") {
                if (!seen_once(SettingKey::Interval)) return invalid("duplicate key 'interval_ms'.");
                std::uint64_t number = 0;
                if (!parse_unsigned(value, number) ||
                    number > static_cast<std::uint64_t>(std::numeric_limits<long long>::max())) {
                    return invalid("interval_ms must be a non-negative integer.");
                }
                parsed.interval = std::chrono::milliseconds{static_cast<long long>(number)};
            } else if (key == "timeout_ms") {
                if (!seen_once(SettingKey::Timeout)) return invalid("duplicate key 'timeout_ms'.");
                std::uint64_t number = 0;
                if (!parse_unsigned(value, number) ||
                    number > static_cast<std::uint64_t>(std::numeric_limits<long long>::max())) {
                    return invalid("timeout_ms must be a non-negative integer.");
                }
                parsed.timeout = std::chrono::milliseconds{static_cast<long long>(number)};
            } else if (key == "sound_enabled") {
                if (!read_bool(SettingKey::SoundEnabled, key, value, parsed.sound_enabled)) return result;
            } else if (key == "visual_enabled") {
                if (!read_bool(SettingKey::VisualEnabled, key, value, parsed.visual_enabled)) return result;
            } else if (key == "theme") {
                if (!seen_once(SettingKey::Theme)) return invalid("duplicate key 'theme'.");
                if (!parse_gui_theme(value, parsed.theme))
                    return invalid("theme must be 'dark' or 'light'.");
            } else if (notification != nullptr) {
                GuiNotificationPreference& preference = parsed.notifications.*(notification->category);
                if (!read_bool(notification->setting_key, key, value, preference.*(notification->channel)))
                    return result;
            } else if (key == "accent") {
                if (!seen_once(SettingKey::Accent)) return invalid("duplicate key 'accent'.");
                if (!parse_gui_accent(value, parsed.accent))
                    return invalid("accent must be 'red', 'blue' or 'mono'.");
            } else if (key == "density") {
                if (!seen_once(SettingKey::Density)) return invalid("duplicate key 'density'.");
                if (!parse_gui_density(value, parsed.density))
                    return invalid("density must be 'comfortable' or 'compact'.");
            } else if (key == "sidebar_labels") {
                if (!seen_once(SettingKey::SidebarLabels)) return invalid("duplicate key 'sidebar_labels'.");
                if (!parse_gui_sidebar_label_behavior(value, parsed.sidebar_labels))
                    return invalid("sidebar_labels must be 'on_hover' or 'always_visible'.");
            } else if (key == "reduced_motion") {
                if (!read_bool(SettingKey::ReducedMotion, key, value, parsed.reduced_motion)) return result;
            } else if (key == "default_history_range") {
                if (!seen_once(SettingKey::DefaultHistoryRange))
                    return invalid("duplicate key 'default_history_range'.");
                if (!parse_gui_history_range(value, parsed.default_history_range)) {
                    return invalid("default_history_range must be 'last_24_hours', 'last_7_days', "
                                   "'last_30_days' or 'all'.");
                }
            } else if (key == "chart_grid") {
                if (!read_bool(SettingKey::ChartGrid, key, value, parsed.chart_grid)) return result;
            } else if (key == "chart_legend") {
                if (!read_bool(SettingKey::ChartLegend, key, value, parsed.chart_legend)) return result;
            } else if (key == "chart_disabled_targets") {
                if (!read_bool(SettingKey::ChartDisabledTargets, key, value, parsed.chart_disabled_targets))
                    return result;
            } else if (key == "color") {
                saw_color = true;
                const std::size_t colon = value.find(':');
                if (colon == std::string_view::npos || value.find(':', colon + 1) != std::string_view::npos) {
                    return invalid("color must use <hex-target-id>:<rrggbb>.");
                }
                std::string target_id;
                std::uint32_t color = 0;
                if (!decode_target_id(value.substr(0, colon), target_id)) {
                    return invalid("color target id must encode a non-empty target ID without control characters.");
                }
                if (!parse_color(value.substr(colon + 1), color))
                    return invalid("color must be exactly six hex digits.");
                if (parsed.target_colors.find(target_id) != parsed.target_colors.end())
                    return invalid("duplicate color for target '" + target_id + "'.");
                parsed.target_colors.emplace(std::move(target_id), color);
            } else if (key == "series_visibility") {
                saw_series_visibility = true;
                const std::size_t colon = value.find(':');
                if (colon == std::string_view::npos || value.find(':', colon + 1) != std::string_view::npos) {
                    return invalid("series_visibility must use <hex-target-id>:<boolean>.");
                }
                std::string target_id;
                bool visible = false;
                if (!decode_target_id(value.substr(0, colon), target_id)) {
                    return invalid("series_visibility target id must encode a non-empty target ID without "
                                   "control characters.");
                }
                if (!parse_bool(value.substr(colon + 1), visible))
                    return invalid("series_visibility boolean must be 0, 1, true or false.");
                if (parsed.series_visibility.find(target_id) != parsed.series_visibility.end())
                    return invalid("duplicate series visibility for target '" + target_id + "'.");
                parsed.series_visibility.emplace(std::move(target_id), visible);
            } else {
                return invalid("unknown key '" + std::string(key) + "'.");
            }
        }
        if (newline == std::string::npos) break;
        pos = newline + 1;
    }
    if (!seen[key_index(SettingKey::Version)]) return invalid("missing required key 'version'.");
    if (!seen[key_index(SettingKey::Interval)]) return invalid("missing required key 'interval_ms'.");
    if (!seen[key_index(SettingKey::Timeout)]) return invalid("missing required key 'timeout_ms'.");
    if (!seen[key_index(SettingKey::SoundEnabled)]) return invalid("missing required key 'sound_enabled'.");
    if (!seen[key_index(SettingKey::VisualEnabled)]) return invalid("missing required key 'visual_enabled'.");
    if (parsed_version == 1) {
        if (seen[key_index(SettingKey::Theme)])
            return invalid("theme is not supported by settings version 1.");
    } else if (!seen[key_index(SettingKey::Theme)]) {
        return invalid("missing required key 'theme'.");
    }
    if (parsed_version < 3 && saw_color) {
        return invalid("color is not supported by settings version " + std::to_string(parsed_version) + ".");
    }
    if (parsed_version < 4) {
        for (std::size_t i = key_index(SettingKey::NotificationSessionSound);
             i <= key_index(SettingKey::ChartDisabledTargets); ++i) {
            if (seen[i]) {
                return invalid(std::string(setting_key_names[i]) + " is not supported by settings version " +
                               std::to_string(parsed_version) + ".");
            }
        }
        if (saw_series_visibility) {
            return invalid("series_visibility is not supported by settings version " +
                           std::to_string(parsed_version) + ".");
        }
    }
    std::string range_error;
    if (!validate_gui_settings(parsed, range_error)) return invalid(range_error);
    result.settings = parsed;
    result.valid = true;
    result.error.clear();
    result.source_version = parsed_version;
    result.legacy_version = parsed_version == 1;
    return result;
}

bool save_gui_settings(const std::filesystem::path& file, const GuiSettings& settings, std::string& error) {
    if (file.empty() || file.filename().empty()) {
        error = "GUI settings path must name a file.";
        return false;
    }
    if (!validate_gui_settings(settings, error)) return false;
    const std::string text = serialize_settings(settings);
    if (text.size() > max_gui_settings_file_bytes) {
        error = "GUI settings would exceed the " + std::to_string(max_gui_settings_file_bytes) +
                "-byte limit; no settings were written.";
        return false;
    }
    const auto parent = file.parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            error = "Could not create settings directory: " + ec.message();
            return false;
        }
    }
    std::filesystem::path temporary = file;
    temporary += ".tmp";
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (!out) {
            error = "Could not open temporary GUI settings file for writing.";
            return false;
        }
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.flush();
        if (!out) {
            error = "Could not write GUI settings file.";
            out.close();
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
            return false;
        }
    }
#ifdef _WIN32
    if (!MoveFileExW(temporary.c_str(), file.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD code = GetLastError();
        error = "Could not replace GUI settings file: " +
                std::error_code(static_cast<int>(code), std::system_category()).message();
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        return false;
    }
#else
    std::error_code ec;
    std::filesystem::rename(temporary, file, ec);
    if (ec) {
        error = "Could not replace GUI settings file: " + ec.message();
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        return false;
    }
#endif
    error.clear();
    return true;
}

std::filesystem::path resolve_gui_data_directory(const std::filesystem::path& executable_directory,
                                                 const std::filesystem::path& working_directory,
                                                 bool portable_layout) {
    return (portable_layout ? executable_directory : working_directory) / "data";
}

namespace {
std::string utf8_path(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

bool ensure_writable_directory(const std::filesystem::path& directory) {
    if (directory.empty()) return false;
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec || !std::filesystem::is_directory(directory, ec) || ec) return false;
#ifdef _WIN32
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
        const std::wstring name =
            L".mobin-write-probe-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
            std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(attempt);
        const std::filesystem::path probe = directory / name;
        const HANDLE handle = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                          FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
            return true;
        }
        const DWORD code = GetLastError();
        if (code != ERROR_FILE_EXISTS && code != ERROR_ALREADY_EXISTS) return false;
    }
    return false;
#else
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
        const std::filesystem::path probe =
            directory / (".mobin-write-probe-" + std::to_string(attempt) + ".tmp");
        std::ofstream out(probe, std::ios::binary | std::ios::trunc);
        if (out) {
            out.put('\0');
            out.flush();
            const bool ok = static_cast<bool>(out);
            out.close();
            std::error_code ignored;
            std::filesystem::remove(probe, ignored);
            if (ok) return true;
        }
    }
    return false;
#endif
}
}  // namespace

GuiDataDirectory resolve_standalone_gui_data_directory(
    const std::filesystem::path& executable_directory,
    const std::filesystem::path& local_app_data_directory) {
    GuiDataDirectory result;
    std::error_code marker_error;
    if (!executable_directory.empty()) {
        const std::filesystem::path marker =
            executable_directory / L"no2rage-install.marker";
        result.installer_layout = std::filesystem::is_regular_file(marker, marker_error);
    }
    if (!result.installer_layout && !executable_directory.empty()) {
        const std::filesystem::path beside_executable = executable_directory / "data";
        if (ensure_writable_directory(beside_executable)) {
            result.path = beside_executable;
            return result;
        }
    }

    std::filesystem::path fallback_root = local_app_data_directory;
    if (fallback_root.empty()) {
        std::error_code ec;
        fallback_root = std::filesystem::temp_directory_path(ec);
        if (ec) fallback_root = std::filesystem::path(L".");
    }
    result.path = fallback_root / L"No2Rage";
    result.fallback_used = true;
    const std::filesystem::path legacy_path =
        fallback_root / L"MOBIN Network Monitor" / L"data";
    const DataMigrationResult migration =
        migrate_legacy_data_directory(legacy_path, result.path);
    result.migration_performed = migration.migrated;
    result.migration_failed = migration.status == DataMigrationStatus::Failed;
    result.migration_message = migration.message;
    if (!result.installer_layout) {
        const std::filesystem::path preferred =
            executable_directory.empty() ? std::filesystem::path(L"<executable folder>") / "data"
                                         : executable_directory / "data";
        result.warning =
            "Cannot write to the data folder next to the executable (" + utf8_path(preferred) +
            "). Using a per-user fallback folder instead: " + utf8_path(result.path) +
            ". Existing files next to the executable were not changed.";
        if (migration.migrated && !migration.message.empty()) {
            result.warning += " " + migration.message;
        }
        if (result.migration_failed) {
            result.warning += " " + migration.message;
        }
    }
    // Best-effort creation; MonitoringHost reports a clear error if this also fails.
    ensure_writable_directory(result.path);
    return result;
}
}  // namespace mnm
