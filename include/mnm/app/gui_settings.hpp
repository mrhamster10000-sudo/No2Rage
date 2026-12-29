#pragma once

#include <chrono>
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
inline constexpr int gui_settings_version = 3;

// Dark is the default theme. Light is fully supported since settings version 2.
enum class GuiTheme { Dark, Light };

[[nodiscard]] std::string_view gui_theme_name(GuiTheme theme) noexcept;
[[nodiscard]] bool parse_gui_theme(std::string_view text, GuiTheme& theme) noexcept;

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
};

struct GuiSettingsLoadResult {
    GuiSettings settings;
    bool exists = false;
    bool valid = true;
    // Version declared by a valid existing file (1, 2 or 3); 0 for
    // missing/invalid.
    int source_version = 0;
    // True when a valid version-1 file was loaded with the default dark theme.
    // Loading never rewrites that file; a later explicit save writes version 3.
    bool legacy_version = false;
    std::string error;
};

[[nodiscard]] GuiSettings default_gui_settings() noexcept;
// Validates ranges and returns a user-readable error without modifying settings.
[[nodiscard]] bool validate_gui_settings(const GuiSettings& settings, std::string& error);
// Missing file -> defaults with valid=true, exists=false. Valid version 1, 2 or
// 3 files load normally (version 1 defaults the theme to dark; versions 1 and 2
// have no per-target colors). Malformed, out-of-range or unsupported files ->
// defaults with valid=false, exists=true and an error; the file is never
// modified by loading.
[[nodiscard]] GuiSettingsLoadResult load_gui_settings(const std::filesystem::path& file);
// Atomically writes a validated version-3 file, creating parent directories as
// needed. Invalid settings are rejected before touching the target file.
[[nodiscard]] bool save_gui_settings(const std::filesystem::path& file, const GuiSettings& settings,
                                     std::string& error);

// Deterministic GUI data directory used by legacy portable-marker runs.
[[nodiscard]] std::filesystem::path resolve_gui_data_directory(
    const std::filesystem::path& executable_directory,
    const std::filesystem::path& working_directory, bool portable_layout);

struct GuiDataDirectory {
    std::filesystem::path path;
    bool fallback_used = false;
    // Non-empty when the executable directory could not be used. The message
    // names both locations and confirms existing files were left untouched.
    std::string warning;
};

// Standalone GUI layout: always prefers <executable_directory>/data and never
// depends on the working directory or a marker file. If that directory cannot
// be created or written, falls back to
// <local_app_data_directory>/MOBIN Network Monitor/data. The fallback creates
// only its own directory; it never deletes, moves or overwrites existing data.
[[nodiscard]] GuiDataDirectory resolve_standalone_gui_data_directory(
    const std::filesystem::path& executable_directory,
    const std::filesystem::path& local_app_data_directory);
}  // namespace mnm
