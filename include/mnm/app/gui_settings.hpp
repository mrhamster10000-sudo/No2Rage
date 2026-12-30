#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>

namespace mnm {
inline constexpr std::chrono::milliseconds min_gui_interval{100};
inline constexpr std::chrono::milliseconds max_gui_interval{60000};
inline constexpr std::chrono::milliseconds min_gui_timeout{50};
inline constexpr std::chrono::milliseconds max_gui_timeout{30000};
inline constexpr int gui_settings_version = 4;
// Inclusive on both read and write; oversized settings are rejected explicitly.
inline constexpr std::size_t max_gui_settings_file_bytes = 32768;

// Dark is the default theme. Light is fully supported since settings version 2.
enum class GuiTheme { Dark, Light };

[[nodiscard]] std::string_view gui_theme_name(GuiTheme theme) noexcept;
[[nodiscard]] bool parse_gui_theme(std::string_view text, GuiTheme& theme) noexcept;

enum class GuiNotificationCategory { Session, TargetUpDown, PacketLoss, Jitter, Diagnostics };

struct GuiNotificationPreference {
    bool sound;
    bool visual;
};

// The existing master switches remain authoritative. These are independent
// per-category preferences, applied in addition to the master switches.
struct GuiNotificationPreferences {
    GuiNotificationPreference session{false, true};
    GuiNotificationPreference target_up_down{false, true};
    GuiNotificationPreference packet_loss{true, true};
    GuiNotificationPreference jitter{true, true};
    GuiNotificationPreference diagnostics{false, true};
};

enum class GuiAccent { Red, Blue, Mono };
enum class GuiDensity { Comfortable, Compact };
enum class GuiSidebarLabelBehavior { OnHover, AlwaysVisible };
enum class GuiHistoryRange { Last24Hours, Last7Days, Last30Days, All };

[[nodiscard]] std::string_view gui_accent_name(GuiAccent accent) noexcept;
[[nodiscard]] bool parse_gui_accent(std::string_view text, GuiAccent& accent) noexcept;
[[nodiscard]] std::string_view gui_density_name(GuiDensity density) noexcept;
[[nodiscard]] bool parse_gui_density(std::string_view text, GuiDensity& density) noexcept;
[[nodiscard]] std::string_view gui_sidebar_label_behavior_name(
    GuiSidebarLabelBehavior behavior) noexcept;
[[nodiscard]] bool parse_gui_sidebar_label_behavior(std::string_view text,
                                                   GuiSidebarLabelBehavior& behavior) noexcept;
[[nodiscard]] std::string_view gui_history_range_name(GuiHistoryRange range) noexcept;
[[nodiscard]] bool parse_gui_history_range(std::string_view text, GuiHistoryRange& range) noexcept;

// Persisted, UI-owned settings. These are separate from CLI defaults, the
// SQLite schema and AlertConfig rule thresholds (which stay unchanged).
struct GuiSettings {
    std::chrono::milliseconds interval{1000};
    std::chrono::milliseconds timeout{1000};
    bool sound_enabled{true};
    bool visual_enabled{true};
    GuiTheme theme{GuiTheme::Dark};
    // Per-target latency chart colors keyed by stable target ID, stored as
    // 0xRRGGBB. Targets without an entry use a deterministic default palette.
    std::map<std::string, std::uint32_t, std::less<>> target_colors;
    GuiNotificationPreferences notifications;
    GuiAccent accent{GuiAccent::Red};
    GuiDensity density{GuiDensity::Comfortable};
    GuiSidebarLabelBehavior sidebar_labels{GuiSidebarLabelBehavior::OnHover};
    bool reduced_motion{false};
    GuiHistoryRange default_history_range{GuiHistoryRange::Last7Days};
    bool chart_grid{true};
    bool chart_legend{true};
    bool chart_disabled_targets{true};
    // True means visible, false means hidden. An absent target is visible.
    std::map<std::string, bool, std::less<>> series_visibility;
};

struct GuiSettingsLoadResult {
    GuiSettings settings;
    bool exists = false;
    bool valid = true;
    // Version declared by a valid existing file (1 through 4); 0 for
    // missing/invalid.
    int source_version = 0;
    // True when a valid version-1 file was loaded with the default dark theme.
    // Loading never rewrites the file; a later explicit save writes version 4.
    bool legacy_version = false;
    std::string error;
};

[[nodiscard]] GuiSettings default_gui_settings() noexcept;
// Validates ranges, enums and target IDs and returns a user-readable error
// without modifying settings.
[[nodiscard]] bool validate_gui_settings(const GuiSettings& settings, std::string& error);
// Missing file -> defaults with valid=true, exists=false. Valid version 1-4
// files load normally. Missing fields use defaults; version 1 defaults the
// theme to dark, and versions 1-2 have no per-target colors. Version-4 fields
// are optional in a version-4 file and default to the values in GuiSettings.
// Boolean values accept 0, 1, true or false (text forms are case-insensitive);
// the writer always emits 0 or 1. Enum tokens are lower-case.
// Malformed, out-of-range or unsupported files -> defaults with valid=false,
// exists=true and an error; the file is never modified by loading.
[[nodiscard]] GuiSettingsLoadResult load_gui_settings(const std::filesystem::path& file);
// Atomically writes a validated version-4 file, creating parent directories as
// needed. Invalid settings and serialized files over max_gui_settings_file_bytes
// are rejected before touching the target or creating directories.
[[nodiscard]] bool save_gui_settings(const std::filesystem::path& file, const GuiSettings& settings,
                                     std::string& error);

// Deterministic GUI data directory used by legacy portable-marker runs.
[[nodiscard]] std::filesystem::path resolve_gui_data_directory(
    const std::filesystem::path& executable_directory,
    const std::filesystem::path& working_directory, bool portable_layout);

struct GuiDataDirectory {
    std::filesystem::path path;
    bool fallback_used = false;
    // True for a per-machine installer layout. User data is always stored in
    // the per-user No2Rage folder even when the installation directory is
    // writable by an administrator.
    bool installer_layout = false;
    // Non-empty when the executable directory could not be used. The message
    // names both locations and confirms existing files were left untouched.
    std::string warning;
    // Legacy-data migration outcome for the per-user fallback directory.
    bool migration_performed = false;
    bool migration_failed = false;
    std::string migration_message;
};

// Standalone GUI layout: always prefers <executable_directory>/data unless a
// per-machine installer layout marker is present. A marker forces all user
// data, monitoring history, settings, DNS files, and elevation-operation files
// under <local_app_data_directory>/No2Rage, even when Program Files is
// writable. Without a marker, if the directory beside the executable cannot be
// created or written, falls back to <local_app_data_directory>/No2Rage.
// Before the per-user location is used, user data from the legacy
// <local_app_data_directory>/MOBIN Network Monitor/data folder is migrated
// safely without overwriting existing files or modifying the legacy folder.
// The fallback creates only its own directory; it never deletes, moves or
// overwrites existing data.
[[nodiscard]] GuiDataDirectory resolve_standalone_gui_data_directory(
    const std::filesystem::path& executable_directory,
    const std::filesystem::path& local_app_data_directory);
}  // namespace mnm
