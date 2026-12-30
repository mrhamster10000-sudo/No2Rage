#include "mnm/app/gui_settings.hpp"
#include "mnm/app/monitoring_session.hpp"
#include "mnm/infrastructure/sqlite_cycle_sink.hpp"

#include <sqlite3.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace mnm;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

constexpr auto wait_limit = std::chrono::seconds{5};
constexpr auto clock_base = std::chrono::steady_clock::time_point{std::chrono::hours{3}};
std::atomic<int> scratch_sequence{0};

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

struct Scratch {
    fs::path dir = "gui-settings-test-" +
                   std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
                   std::to_string(scratch_sequence.fetch_add(1));
    Scratch() { check(fs::create_directory(dir), "scratch directory already exists"); }
    ~Scratch() {
        std::error_code ignored;
        fs::remove_all(dir, ignored);
    }
};

void write_bytes(const fs::path& file, std::string_view content) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    check(static_cast<bool>(out), "cannot open test file for writing");
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    check(static_cast<bool>(out), "cannot write test file");
}

std::string read_bytes(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    check(static_cast<bool>(in), "cannot open test file for reading");
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    check(size >= 0, "cannot size test file");
    in.seekg(0, std::ios::beg);
    std::string result(static_cast<std::size_t>(size), '\0');
    if (!result.empty()) {
        in.read(result.data(), static_cast<std::streamsize>(result.size()));
        check(static_cast<bool>(in), "cannot read test file");
    }
    return result;
}

template <class Exception, class Function>
void expect_throws(Function&& function, const char* why) {
    bool threw = false;
    try {
        function();
    } catch (const Exception&) {
        threw = true;
    }
    check(threw, why);
}

bool same_preference(const GuiNotificationPreference& left, const GuiNotificationPreference& right) {
    return left.sound == right.sound && left.visual == right.visual;
}

bool same_notifications(const GuiNotificationPreferences& left, const GuiNotificationPreferences& right) {
    return same_preference(left.session, right.session) &&
           same_preference(left.target_up_down, right.target_up_down) &&
           same_preference(left.packet_loss, right.packet_loss) &&
           same_preference(left.jitter, right.jitter) &&
           same_preference(left.diagnostics, right.diagnostics);
}

bool same_settings(const GuiSettings& left, const GuiSettings& right) {
    return left.interval == right.interval && left.timeout == right.timeout &&
           left.sound_enabled == right.sound_enabled && left.visual_enabled == right.visual_enabled &&
           left.theme == right.theme && left.target_colors == right.target_colors &&
           same_notifications(left.notifications, right.notifications) &&
           left.accent == right.accent && left.density == right.density &&
           left.sidebar_labels == right.sidebar_labels && left.reduced_motion == right.reduced_motion &&
           left.default_history_range == right.default_history_range && left.chart_grid == right.chart_grid &&
           left.chart_legend == right.chart_legend &&
           left.chart_disabled_targets == right.chart_disabled_targets &&
           left.series_visibility == right.series_visibility;
}

GuiNotificationPreference& notification_preference(GuiNotificationPreferences& preferences,
                                                   GuiNotificationCategory category) {
    switch (category) {
        case GuiNotificationCategory::Session: return preferences.session;
        case GuiNotificationCategory::TargetUpDown: return preferences.target_up_down;
        case GuiNotificationCategory::PacketLoss: return preferences.packet_loss;
        case GuiNotificationCategory::Jitter: return preferences.jitter;
        case GuiNotificationCategory::Diagnostics: return preferences.diagnostics;
    }
    throw std::runtime_error("unknown notification category in test");
}

const GuiNotificationPreference& notification_preference(const GuiNotificationPreferences& preferences,
                                                         GuiNotificationCategory category) {
    switch (category) {
        case GuiNotificationCategory::Session: return preferences.session;
        case GuiNotificationCategory::TargetUpDown: return preferences.target_up_down;
        case GuiNotificationCategory::PacketLoss: return preferences.packet_loss;
        case GuiNotificationCategory::Jitter: return preferences.jitter;
        case GuiNotificationCategory::Diagnostics: return preferences.diagnostics;
    }
    throw std::runtime_error("unknown notification category in test");
}

std::string_view notification_category_name(GuiNotificationCategory category) {
    switch (category) {
        case GuiNotificationCategory::Session: return "session";
        case GuiNotificationCategory::TargetUpDown: return "target_up_down";
        case GuiNotificationCategory::PacketLoss: return "packet_loss";
        case GuiNotificationCategory::Jitter: return "jitter";
        case GuiNotificationCategory::Diagnostics: return "diagnostics";
    }
    throw std::runtime_error("unknown notification category name in test");
}

// A deliberate independent mapping for testing every persisted boolean key.
bool* boolean_setting(GuiSettings& settings, std::string_view key) {
    if (key == "sound_enabled") return &settings.sound_enabled;
    if (key == "visual_enabled") return &settings.visual_enabled;
    if (key == "notification_session_sound") return &settings.notifications.session.sound;
    if (key == "notification_session_visual") return &settings.notifications.session.visual;
    if (key == "notification_target_up_down_sound") return &settings.notifications.target_up_down.sound;
    if (key == "notification_target_up_down_visual") return &settings.notifications.target_up_down.visual;
    if (key == "notification_packet_loss_sound") return &settings.notifications.packet_loss.sound;
    if (key == "notification_packet_loss_visual") return &settings.notifications.packet_loss.visual;
    if (key == "notification_jitter_sound") return &settings.notifications.jitter.sound;
    if (key == "notification_jitter_visual") return &settings.notifications.jitter.visual;
    if (key == "notification_diagnostics_sound") return &settings.notifications.diagnostics.sound;
    if (key == "notification_diagnostics_visual") return &settings.notifications.diagnostics.visual;
    if (key == "reduced_motion") return &settings.reduced_motion;
    if (key == "chart_grid") return &settings.chart_grid;
    if (key == "chart_legend") return &settings.chart_legend;
    if (key == "chart_disabled_targets") return &settings.chart_disabled_targets;
    return nullptr;
}

constexpr std::array<std::string_view, 16> boolean_keys{{
    "sound_enabled",
    "visual_enabled",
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
    "reduced_motion",
    "chart_grid",
    "chart_legend",
    "chart_disabled_targets",
}};

std::string base_settings_text(int version) {
    std::string text = "version=" + std::to_string(version) +
                       "\ninterval_ms=1000\ntimeout_ms=1000\nsound_enabled=1\nvisual_enabled=1\n";
    if (version >= 2) text += "theme=dark\n";
    return text;
}

void test_defaults_and_validation() {
    const GuiSettings defaults = default_gui_settings();
    check(gui_settings_version == 4 && max_gui_settings_file_bytes == 32768,
          "unexpected GUI settings version or file limit");
    check(defaults.interval == 1000ms && defaults.timeout == 1000ms && defaults.sound_enabled &&
              defaults.visual_enabled && defaults.theme == GuiTheme::Dark &&
              defaults.target_colors.empty(),
          "unexpected existing GUI settings defaults");
    check(!defaults.notifications.session.sound && defaults.notifications.session.visual &&
              !defaults.notifications.target_up_down.sound && defaults.notifications.target_up_down.visual &&
              defaults.notifications.packet_loss.sound && defaults.notifications.packet_loss.visual &&
              defaults.notifications.jitter.sound && defaults.notifications.jitter.visual &&
              !defaults.notifications.diagnostics.sound && defaults.notifications.diagnostics.visual,
          "unexpected notification defaults");
    check(defaults.accent == GuiAccent::Red && defaults.density == GuiDensity::Comfortable &&
              defaults.sidebar_labels == GuiSidebarLabelBehavior::OnHover &&
              !defaults.reduced_motion && defaults.default_history_range == GuiHistoryRange::Last7Days &&
              defaults.chart_grid && defaults.chart_legend && defaults.chart_disabled_targets &&
              defaults.series_visibility.empty(),
          "unexpected version-4 GUI settings defaults");

    check(gui_theme_name(GuiTheme::Dark) == "dark" && gui_theme_name(GuiTheme::Light) == "light",
          "unexpected theme names");
    GuiTheme parsed_theme = GuiTheme::Dark;
    check(parse_gui_theme("light", parsed_theme) && parsed_theme == GuiTheme::Light &&
              parse_gui_theme("dark", parsed_theme) && parsed_theme == GuiTheme::Dark &&
              !parse_gui_theme("Light", parsed_theme) && !parse_gui_theme("auto", parsed_theme) &&
              parsed_theme == GuiTheme::Dark,
          "theme parsing mismatch or changed the output on failure");
    GuiAccent parsed_accent = GuiAccent::Red;
    for (const auto accent : {GuiAccent::Red, GuiAccent::Blue, GuiAccent::Mono}) {
        std::string error;
        GuiSettings settings = defaults;
        settings.accent = accent;
        check(validate_gui_settings(settings, error), "valid accent rejected");
        parsed_accent = GuiAccent::Red;
        check(parse_gui_accent(gui_accent_name(accent), parsed_accent) && parsed_accent == accent,
              "accent name parsing mismatch");
    }
    check(gui_accent_name(GuiAccent::Red) == "red" && gui_accent_name(GuiAccent::Blue) == "blue" &&
              gui_accent_name(GuiAccent::Mono) == "mono" &&
              !parse_gui_accent("Blue", parsed_accent) && !parse_gui_accent("purple", parsed_accent) &&
              parsed_accent == GuiAccent::Mono,
          "accent parsing mismatch or changed the output on failure");
    GuiDensity parsed_density = GuiDensity::Comfortable;
    for (const auto density : {GuiDensity::Comfortable, GuiDensity::Compact}) {
        GuiSettings settings = defaults;
        settings.density = density;
        std::string error;
        check(validate_gui_settings(settings, error), "valid density rejected");
        check(parse_gui_density(gui_density_name(density), parsed_density) && parsed_density == density,
              "density name parsing mismatch");
    }
    check(gui_density_name(GuiDensity::Comfortable) == "comfortable" &&
              gui_density_name(GuiDensity::Compact) == "compact" &&
              !parse_gui_density("Compact", parsed_density) && !parse_gui_density("dense", parsed_density) &&
              parsed_density == GuiDensity::Compact,
          "density parsing mismatch or changed the output on failure");
    GuiSidebarLabelBehavior parsed_labels = GuiSidebarLabelBehavior::OnHover;
    for (const auto labels : {GuiSidebarLabelBehavior::OnHover,
                              GuiSidebarLabelBehavior::AlwaysVisible}) {
        GuiSettings settings = defaults;
        settings.sidebar_labels = labels;
        std::string error;
        check(validate_gui_settings(settings, error), "valid sidebar label behavior rejected");
        check(parse_gui_sidebar_label_behavior(gui_sidebar_label_behavior_name(labels), parsed_labels) &&
                  parsed_labels == labels,
              "sidebar label name parsing mismatch");
    }
    check(gui_sidebar_label_behavior_name(GuiSidebarLabelBehavior::OnHover) == "on_hover" &&
              gui_sidebar_label_behavior_name(GuiSidebarLabelBehavior::AlwaysVisible) == "always_visible" &&
              !parse_gui_sidebar_label_behavior("OnHover", parsed_labels) &&
              !parse_gui_sidebar_label_behavior("expanded", parsed_labels) &&
              parsed_labels == GuiSidebarLabelBehavior::AlwaysVisible,
          "sidebar label parsing mismatch or changed the output on failure");
    GuiHistoryRange parsed_range = GuiHistoryRange::Last7Days;
    for (const auto range : {GuiHistoryRange::Last24Hours, GuiHistoryRange::Last7Days,
                             GuiHistoryRange::Last30Days, GuiHistoryRange::All}) {
        GuiSettings settings = defaults;
        settings.default_history_range = range;
        std::string error;
        check(validate_gui_settings(settings, error), "valid history range rejected");
        check(parse_gui_history_range(gui_history_range_name(range), parsed_range) && parsed_range == range,
              "history range name parsing mismatch");
    }
    check(gui_history_range_name(GuiHistoryRange::Last24Hours) == "last_24_hours" &&
              gui_history_range_name(GuiHistoryRange::Last7Days) == "last_7_days" &&
              gui_history_range_name(GuiHistoryRange::Last30Days) == "last_30_days" &&
              gui_history_range_name(GuiHistoryRange::All) == "all" &&
              !parse_gui_history_range("All", parsed_range) && !parse_gui_history_range("90d", parsed_range) &&
              parsed_range == GuiHistoryRange::All,
          "history range parsing mismatch or changed the output on failure");

    std::string error = "stale";
    check(validate_gui_settings(defaults, error) && error.empty(), "default settings were rejected");
    for (const auto theme : {GuiTheme::Dark, GuiTheme::Light}) {
        GuiSettings settings = defaults;
        settings.theme = theme;
        check(validate_gui_settings(settings, error), "valid theme rejected");
    }
    {
        GuiSettings settings = defaults;
        settings.theme = static_cast<GuiTheme>(99);
        error.clear();
        check(!validate_gui_settings(settings, error) && !error.empty(), "invalid theme accepted");
    }
    {
        GuiSettings settings = defaults;
        settings.accent = static_cast<GuiAccent>(-1);
        error.clear();
        check(!validate_gui_settings(settings, error) && !error.empty(), "invalid accent accepted");
        settings = defaults;
        settings.density = static_cast<GuiDensity>(99);
        error.clear();
        check(!validate_gui_settings(settings, error) && !error.empty(), "invalid density accepted");
        settings = defaults;
        settings.sidebar_labels = static_cast<GuiSidebarLabelBehavior>(99);
        error.clear();
        check(!validate_gui_settings(settings, error) && !error.empty(), "invalid sidebar labels accepted");
        settings = defaults;
        settings.default_history_range = static_cast<GuiHistoryRange>(-1);
        error.clear();
        check(!validate_gui_settings(settings, error) && !error.empty(), "invalid history range accepted");
    }

    for (const auto interval : {100ms, 60000ms}) {
        GuiSettings settings = defaults;
        settings.interval = interval;
        check(validate_gui_settings(settings, error), "valid interval boundary rejected");
    }
    for (const auto timeout : {50ms, 30000ms}) {
        GuiSettings settings = defaults;
        settings.timeout = timeout;
        check(validate_gui_settings(settings, error), "valid timeout boundary rejected");
    }
    for (const auto interval : {99ms, 60001ms, 0ms, -1ms}) {
        GuiSettings settings = defaults;
        settings.interval = interval;
        error.clear();
        check(!validate_gui_settings(settings, error) && !error.empty(),
              "invalid probe interval accepted");
    }
    for (const auto timeout : {49ms, 30001ms, 0ms, -1ms}) {
        GuiSettings settings = defaults;
        settings.timeout = timeout;
        error.clear();
        check(!validate_gui_settings(settings, error) && !error.empty(),
              "invalid probe timeout accepted");
    }
    for (const auto color : {0x000000u, 0x12AB34u, 0xFFFFFFu}) {
        GuiSettings settings = defaults;
        settings.target_colors.emplace("target-1", color);
        settings.series_visibility.emplace("target-1", false);
        settings.series_visibility.emplace("other target", true);
        check(validate_gui_settings(settings, error), "valid target maps rejected");
    }
    for (const std::string& invalid_id : {std::string{}, std::string("bad\nid"),
                                         std::string(1, static_cast<char>(0x7f)),
                                         std::string("bad\0id", 6)}) {
        GuiSettings settings = defaults;
        settings.target_colors.emplace(invalid_id, 0x123456u);
        error.clear();
        check(!validate_gui_settings(settings, error) && !error.empty(),
              "invalid target color id accepted");
        settings = defaults;
        settings.series_visibility.emplace(invalid_id, false);
        error.clear();
        check(!validate_gui_settings(settings, error) && !error.empty(),
              "invalid series visibility id accepted");
    }
    for (const auto color : {0x1000000u, 0xFFFFFFFFu}) {
        GuiSettings settings = defaults;
        settings.target_colors.emplace("target-1", color);
        error.clear();
        check(!validate_gui_settings(settings, error) && !error.empty(), "out-of-range target color accepted");
    }
}

void test_missing_load_and_roundtrip() {
    Scratch scratch;
    const fs::path missing = scratch.dir / "not-created" / "gui-settings.cfg";
    const GuiSettingsLoadResult absent = load_gui_settings(missing);
    check(!absent.exists && absent.valid && absent.error.empty() && absent.source_version == 0 &&
              !absent.legacy_version,
          "missing file should load defaults cleanly");
    check(same_settings(absent.settings, default_gui_settings()), "missing file did not return defaults");
    check(!fs::exists(missing) && !fs::exists(missing.parent_path()), "loading missing file created files");

    const fs::path file = scratch.dir / "nested" / "data" / "gui-settings.cfg";
    GuiSettings custom;
    custom.interval = 1500ms;
    custom.timeout = 750ms;
    custom.sound_enabled = false;
    custom.visual_enabled = true;
    custom.theme = GuiTheme::Light;
    custom.target_colors.emplace("a", 0x12AB34u);
    custom.target_colors.emplace("a:b", 0x0A0B0Cu);
    custom.target_colors.emplace("wan-1", 0x00FF00u);
    custom.notifications.session = {true, false};
    custom.notifications.target_up_down = {false, false};
    custom.notifications.packet_loss = {false, false};
    custom.notifications.jitter = {false, true};
    custom.notifications.diagnostics = {true, true};
    custom.accent = GuiAccent::Blue;
    custom.density = GuiDensity::Compact;
    custom.sidebar_labels = GuiSidebarLabelBehavior::AlwaysVisible;
    custom.reduced_motion = true;
    custom.default_history_range = GuiHistoryRange::Last30Days;
    custom.chart_grid = false;
    custom.chart_legend = false;
    custom.chart_disabled_targets = true;
    custom.series_visibility.emplace("a", false);
    custom.series_visibility.emplace("a:b", true);
    custom.series_visibility.emplace("wan-1", false);
    std::string error = "stale";
    check(save_gui_settings(file, custom, error) && error.empty(), "valid settings save failed");
    check(fs::exists(file), "saved settings file missing");
    check(!fs::exists(fs::path(file.string() + ".tmp")), "temporary settings file was left behind");
    const std::string serialized = read_bytes(file);
    check(serialized == "version=4\ninterval_ms=1500\ntimeout_ms=750\nsound_enabled=0\n"
                        "visual_enabled=1\ntheme=light\n"
                        "notification_session_sound=1\nnotification_session_visual=0\n"
                        "notification_target_up_down_sound=0\nnotification_target_up_down_visual=0\n"
                        "notification_packet_loss_sound=0\nnotification_packet_loss_visual=0\n"
                        "notification_jitter_sound=0\nnotification_jitter_visual=1\n"
                        "notification_diagnostics_sound=1\nnotification_diagnostics_visual=1\n"
                        "accent=blue\ndensity=compact\nsidebar_labels=always_visible\nreduced_motion=1\n"
                        "default_history_range=last_30_days\nchart_grid=0\nchart_legend=0\n"
                        "chart_disabled_targets=1\n"
                        "color=61:12AB34\ncolor=613A62:0A0B0C\ncolor=77616E2D31:00FF00\n"
                        "series_visibility=61:0\nseries_visibility=613A62:1\nseries_visibility=77616E2D31:0\n",
          "serialized version-4 settings mismatch");

    const GuiSettingsLoadResult loaded = load_gui_settings(file);
    check(loaded.exists && loaded.valid && loaded.error.empty() && loaded.source_version == 4 &&
              !loaded.legacy_version,
          "saved settings did not load cleanly");
    check(same_settings(loaded.settings, custom), "saved settings roundtrip mismatch");
    check(read_bytes(file) == serialized && !fs::exists(fs::path(file.string() + ".tmp")),
          "loading saved settings modified the file");

    // CRLF, spaces around keys/values and absent optional v4 keys are supported.
    const fs::path manual = scratch.dir / "manual.cfg";
    write_bytes(manual, "\r\n# hand-written\r\n version = 4 \r\ninterval_ms = 250\r\n"
                        "timeout_ms=120\r\nsound_enabled = 0\r\nvisual_enabled = 1\r\n"
                        "theme = light\r\ncolor = 61:12ab34\r\ncolor=613a62:0a0b0c\r\n"
                        "color=77616e2d31:00ff00\r\n");
    const GuiSettingsLoadResult parsed = load_gui_settings(manual);
    check(parsed.exists && parsed.valid && parsed.error.empty() && parsed.source_version == 4,
          "CRLF settings were rejected");
    GuiSettings expected_manual = default_gui_settings();
    expected_manual.interval = 250ms;
    expected_manual.timeout = 120ms;
    expected_manual.sound_enabled = false;
    expected_manual.visual_enabled = true;
    expected_manual.theme = GuiTheme::Light;
    expected_manual.target_colors = custom.target_colors;
    check(same_settings(parsed.settings, expected_manual),
          "CRLF settings or omitted version-4 defaults parsed incorrectly");

    // A v2 load remains read-only and fills colors and all newer fields by default.
    const fs::path v2 = scratch.dir / "v2.cfg";
    const std::string v2_text = "version=2\ninterval_ms=1500\ntimeout_ms=750\nsound_enabled=0\n"
                               "visual_enabled=1\ntheme=light\n";
    write_bytes(v2, v2_text);
    const GuiSettingsLoadResult v2_loaded = load_gui_settings(v2);
    check(v2_loaded.exists && v2_loaded.valid && v2_loaded.error.empty() &&
              v2_loaded.source_version == 2 && !v2_loaded.legacy_version,
          "version-2 settings did not load cleanly");
    GuiSettings expected_v2 = default_gui_settings();
    expected_v2.interval = 1500ms;
    expected_v2.timeout = 750ms;
    expected_v2.sound_enabled = false;
    expected_v2.visual_enabled = true;
    expected_v2.theme = GuiTheme::Light;
    check(same_settings(v2_loaded.settings, expected_v2), "version-2 settings values or defaults mismatch");
    check(read_bytes(v2) == v2_text, "loading a version-2 file modified it");
}

void test_v1_to_v3_migration_defaults() {
    Scratch scratch;
    for (int version = 1; version <= 3; ++version) {
        const fs::path file = scratch.dir / ("v" + std::to_string(version) + ".cfg");
        std::string text = "version=" + std::to_string(version) +
                           "\ninterval_ms=1750\ntimeout_ms=650\nsound_enabled=false\nvisual_enabled=TRUE\n";
        GuiSettings expected = default_gui_settings();
        expected.interval = 1750ms;
        expected.timeout = 650ms;
        expected.sound_enabled = false;
        expected.visual_enabled = true;
        if (version >= 2) {
            text += "theme=light\n";
            expected.theme = GuiTheme::Light;
        }
        if (version == 3) {
            text += "color=61:ABCDEF\n";
            expected.target_colors.emplace("a", 0xABCDEFu);
        }
        write_bytes(file, text);
        const GuiSettingsLoadResult loaded = load_gui_settings(file);
        check(loaded.exists && loaded.valid && loaded.error.empty() && loaded.source_version == version &&
                  loaded.legacy_version == (version == 1),
              "legacy version was not reported correctly");
        check(same_settings(loaded.settings, expected),
              "legacy file values or version-4 defaults migrated incorrectly");
        check(same_preference(loaded.settings.notifications.session, {false, true}) &&
                  same_preference(loaded.settings.notifications.target_up_down, {false, true}) &&
                  same_preference(loaded.settings.notifications.packet_loss, {true, true}) &&
                  same_preference(loaded.settings.notifications.jitter, {true, true}) &&
                  same_preference(loaded.settings.notifications.diagnostics, {false, true}) &&
                  loaded.settings.accent == GuiAccent::Red &&
                  loaded.settings.density == GuiDensity::Comfortable &&
                  loaded.settings.sidebar_labels == GuiSidebarLabelBehavior::OnHover &&
                  !loaded.settings.reduced_motion &&
                  loaded.settings.default_history_range == GuiHistoryRange::Last7Days &&
                  loaded.settings.chart_grid && loaded.settings.chart_legend &&
                  loaded.settings.chart_disabled_targets && loaded.settings.series_visibility.empty(),
              "legacy migration did not preserve the specified new defaults");
        check(read_bytes(file) == text && !fs::exists(fs::path(file.string() + ".tmp")),
              "legacy load modified the original file");

        const fs::path migrated_file = scratch.dir / ("migrated-v" + std::to_string(version) + ".cfg");
        std::string error;
        check(save_gui_settings(migrated_file, loaded.settings, error) && error.empty(),
              "explicit migration save failed");
        const GuiSettingsLoadResult migrated = load_gui_settings(migrated_file);
        check(migrated.valid && migrated.source_version == 4 && !migrated.legacy_version &&
                  same_settings(migrated.settings, expected),
              "explicit migration did not write a readable version-4 file");
        check(read_bytes(file) == text, "explicit migration unexpectedly modified the source file");
    }
}

void test_chart_disabled_targets_compatibility_and_false_roundtrip() {
    Scratch scratch;
    const GuiSettings constructed;
    check(constructed.chart_disabled_targets && default_gui_settings().chart_disabled_targets,
          "chart_disabled_targets must default to true for backward compatibility");

    const fs::path omitted_file = scratch.dir / "omitted-disabled-targets.cfg";
    write_bytes(omitted_file, base_settings_text(4));
    const GuiSettingsLoadResult omitted = load_gui_settings(omitted_file);
    check(omitted.valid && omitted.error.empty() && omitted.source_version == 4 &&
              omitted.settings.chart_disabled_targets &&
              same_settings(omitted.settings, default_gui_settings()),
          "an omitted version-4 chart_disabled_targets key must preserve the true default");

    GuiSettings custom = constructed;
    custom.interval = 1250ms;
    custom.timeout = 900ms;
    custom.chart_disabled_targets = false;
    const fs::path file = scratch.dir / "hidden-disabled-targets.cfg";
    std::string error;
    check(save_gui_settings(file, custom, error) && error.empty(),
          "valid false chart_disabled_targets setting could not be saved");
    const std::string serialized = read_bytes(file);
    check(serialized.find("\nchart_disabled_targets=0\n") != std::string::npos,
          "false chart_disabled_targets was not serialized explicitly");
    const GuiSettingsLoadResult loaded = load_gui_settings(file);
    check(loaded.exists && loaded.valid && loaded.error.empty() && loaded.source_version == 4 &&
              !loaded.settings.chart_disabled_targets && same_settings(loaded.settings, custom) &&
              read_bytes(file) == serialized,
          "false chart_disabled_targets did not roundtrip without modifying the saved file");
}

void test_notification_matrix_and_boolean_forms() {
    Scratch scratch;
    std::size_t sequence = 0;
    for (const auto category : {GuiNotificationCategory::Session, GuiNotificationCategory::TargetUpDown,
                                GuiNotificationCategory::PacketLoss, GuiNotificationCategory::Jitter,
                                GuiNotificationCategory::Diagnostics}) {
        for (const bool sound : {false, true}) {
            for (const bool visual : {false, true}) {
                GuiSettings settings = default_gui_settings();
                notification_preference(settings.notifications, category) = {sound, visual};
                const fs::path file = scratch.dir / ("matrix-" + std::to_string(sequence++) + ".cfg");
                std::string error;
                check(save_gui_settings(file, settings, error) && error.empty(),
                      "notification matrix save failed");
                const GuiSettingsLoadResult loaded = load_gui_settings(file);
                check(loaded.valid && loaded.source_version == 4 &&
                          same_settings(loaded.settings, settings),
                      "notification sound/visual combination did not roundtrip");
                const GuiNotificationPreference actual =
                    notification_preference(loaded.settings.notifications, category);
                check(actual.sound == sound && actual.visual == visual,
                      "notification sound and visual were not independent");
            }
        }
    }

    for (const std::string_view key : boolean_keys) {
        for (const std::string_view value : {std::string_view{"0"}, std::string_view{"1"},
                                             std::string_view{"false"}, std::string_view{"true"},
                                             std::string_view{"FALSE"}, std::string_view{"TRUE"},
                                             std::string_view{"False"}, std::string_view{"True"}}) {
            const bool expected_value = value == "1" || value == "true" || value == "TRUE" || value == "True";
            const fs::path file = scratch.dir / ("bool-" + std::to_string(sequence++) + ".cfg");
            std::string text = base_settings_text(4);
            const std::string assignment = std::string(key) + "=" + std::string(value) + "\n";
            if (key == "sound_enabled" || key == "visual_enabled") {
                const std::string original_assignment = std::string(key) + "=1\n";
                const std::size_t position = text.find(original_assignment);
                check(position != std::string::npos, "cannot prepare existing boolean key test");
                text.replace(position, original_assignment.size(), assignment);
            } else {
                text += assignment;
            }
            write_bytes(file, text);
            const GuiSettingsLoadResult loaded = load_gui_settings(file);
            GuiSettings expected = default_gui_settings();
            bool* destination = boolean_setting(expected, key);
            check(destination != nullptr, "test boolean key mapping is incomplete");
            *destination = expected_value;
            if (!loaded.valid || !same_settings(loaded.settings, expected)) {
                throw std::runtime_error(std::string("boolean key/value form was not loaded correctly: ") +
                                         std::string(key) + "=" + std::string(value) + ": " + loaded.error);
            }
            check(read_bytes(file) == text, "boolean parsing modified a settings file");
        }
    }

    // Version need not be the first line, and literal booleans also work in legacy files.
    const fs::path reordered = scratch.dir / "reordered.cfg";
    write_bytes(reordered, "reduced_motion=true\n" + base_settings_text(4) + "chart_legend=FALSE\n");
    const GuiSettingsLoadResult reordered_result = load_gui_settings(reordered);
    GuiSettings expected = default_gui_settings();
    expected.reduced_motion = true;
    expected.chart_legend = false;
    check(reordered_result.valid && same_settings(reordered_result.settings, expected),
          "version-4 key order or textual booleans were rejected");
}

void test_series_visibility_persistence() {
    Scratch scratch;
    GuiSettings settings = default_gui_settings();
    settings.series_visibility.emplace("a", false);
    settings.series_visibility.emplace("a:b", true);
    settings.series_visibility.emplace("wan-1", false);
    settings.series_visibility.emplace("target with spaces", true);
    const fs::path file = scratch.dir / "series.cfg";
    std::string error;
    check(save_gui_settings(file, settings, error) && error.empty(), "series visibility save failed");
    const std::string text = read_bytes(file);
    check(text.find("series_visibility=61:0\n") != std::string::npos &&
              text.find("series_visibility=613A62:1\n") != std::string::npos &&
              text.find("series_visibility=77616E2D31:0\n") != std::string::npos,
          "series visibility serialization mismatch");
    const GuiSettingsLoadResult loaded = load_gui_settings(file);
    check(loaded.valid && loaded.source_version == 4 && same_settings(loaded.settings, settings),
          "series visibility did not roundtrip");
    check(read_bytes(file) == text, "series visibility load modified the file");

    const fs::path manual = scratch.dir / "series-manual.cfg";
    const std::string manual_text = base_settings_text(4) +
                                    "series_visibility=61:false\nseries_visibility=613A62:TRUE\n"
                                    "series_visibility=77616E2D31:0\nseries_visibility=62:1\n";
    write_bytes(manual, manual_text);
    const GuiSettingsLoadResult parsed = load_gui_settings(manual);
    check(parsed.valid && parsed.settings.series_visibility ==
                              std::map<std::string, bool, std::less<>>{{"a", false}, {"a:b", true},
                                                                      {"wan-1", false}, {"b", true}},
          "series visibility boolean forms parsed incorrectly");
    check(read_bytes(manual) == manual_text, "manual series visibility load modified the file");

    const fs::path absent = scratch.dir / "series-absent.cfg";
    write_bytes(absent, base_settings_text(4));
    const GuiSettingsLoadResult defaults = load_gui_settings(absent);
    check(defaults.valid && defaults.settings.series_visibility.empty(),
          "absent series visibility entries did not use the visible-by-default state");
}

void test_legacy_v1_migration_load_only() {
    Scratch scratch;
    const fs::path file = scratch.dir / "legacy.cfg";
    const std::string legacy_text =
        "version=1\ninterval_ms=1750\ntimeout_ms=650\nsound_enabled=0\nvisual_enabled=1\n";
    write_bytes(file, legacy_text);
    const GuiSettingsLoadResult legacy = load_gui_settings(file);
    check(legacy.exists && legacy.valid && legacy.error.empty(), "version-1 settings rejected");
    check(legacy.source_version == 1 && legacy.legacy_version, "version-1 source not reported");
    check(legacy.settings.interval == 1750ms && legacy.settings.timeout == 650ms &&
              !legacy.settings.sound_enabled && legacy.settings.visual_enabled &&
              legacy.settings.theme == GuiTheme::Dark,
          "version-1 settings did not load with the dark default");
    // Loading must never rewrite or touch the legacy file.
    check(read_bytes(file) == legacy_text, "loading a version-1 file modified it");
    check(!fs::exists(fs::path(file.string() + ".tmp")), "loading left a temporary file");

    // An explicit save migrates the file to version 4 with the requested theme
    // and colors while preserving the notification and preference defaults.
    GuiSettings migrated = legacy.settings;
    migrated.theme = GuiTheme::Light;
    migrated.target_colors.emplace("legacy-1", 0xABCDEFu);
    std::string error;
    check(save_gui_settings(file, migrated, error) && error.empty(), "migrating save failed");
    check(read_bytes(file) == "version=4\ninterval_ms=1750\ntimeout_ms=650\nsound_enabled=0\n"
                              "visual_enabled=1\ntheme=light\n"
                              "notification_session_sound=0\nnotification_session_visual=1\n"
                              "notification_target_up_down_sound=0\nnotification_target_up_down_visual=1\n"
                              "notification_packet_loss_sound=1\nnotification_packet_loss_visual=1\n"
                              "notification_jitter_sound=1\nnotification_jitter_visual=1\n"
                              "notification_diagnostics_sound=0\nnotification_diagnostics_visual=1\n"
                              "accent=red\ndensity=comfortable\nsidebar_labels=on_hover\nreduced_motion=0\n"
                              "default_history_range=last_7_days\nchart_grid=1\nchart_legend=1\n"
                              "chart_disabled_targets=1\ncolor=6C65676163792D31:ABCDEF\n",
          "migrated file text mismatch");
    const GuiSettingsLoadResult reloaded = load_gui_settings(file);
    check(reloaded.valid && reloaded.source_version == 4 && !reloaded.legacy_version &&
              same_settings(reloaded.settings, migrated),
          "migrated settings did not reload");
}

void test_data_directory_resolution() {
    const fs::path exe = fs::path("C:/Apps/MobinMonitor");
    const fs::path cwd = fs::path("C:/Users/tester/work");
    check(resolve_gui_data_directory(exe, cwd, true) == exe / "data",
          "portable layout did not resolve next to the executable");
    check(resolve_gui_data_directory(exe, cwd, false) == cwd / "data",
          "development layout did not resolve under the working directory");
}

void test_standalone_data_directory_resolution() {
    Scratch scratch;
    const fs::path exe = scratch.dir / "app";
    fs::create_directory(exe);
    const fs::path local = scratch.dir / "local";
    const GuiDataDirectory beside = resolve_standalone_gui_data_directory(exe, local);
    check(!beside.fallback_used && beside.warning.empty(), "writable exe directory fell back");
    check(beside.path == exe / "data", "standalone layout did not resolve beside the executable");
    check(fs::is_directory(beside.path), "standalone data directory was not created");

    // A regular file where the executable folder would be makes <exe>/data
    // impossible to create, forcing the per-user fallback deterministically.
    const fs::path blocked = scratch.dir / "blocked";
    write_bytes(blocked, "not a directory");
    const GuiDataDirectory fallback = resolve_standalone_gui_data_directory(blocked, local);
    check(fallback.fallback_used && !fallback.warning.empty(), "unwritable exe directory did not warn");
    check(fallback.path == local / "No2Rage",
          "fallback did not resolve under LocalAppData");
    check(fs::is_directory(fallback.path), "fallback data directory was not created");
    check(read_bytes(blocked) == "not a directory", "fallback modified existing data");

    // A per-machine installer marker intentionally keeps data outside the
    // installation directory even when that directory is writable.
    const fs::path installed = scratch.dir / "installed";
    fs::create_directory(installed);
    write_bytes(installed / "no2rage-install.marker", "generated by the installer");
    const fs::path installer_local = scratch.dir / "installer-local";
    const fs::path installer_legacy = installer_local / "MOBIN Network Monitor" / "data";
    fs::create_directories(installer_legacy);
    write_bytes(installer_legacy / "dns-catalog.json", "{\"installed-migration\":true}\n");
    const GuiDataDirectory installer =
        resolve_standalone_gui_data_directory(installed, installer_local);
    check(installer.installer_layout && installer.fallback_used && installer.warning.empty(),
          "installer marker did not select the silent per-user layout");
    check(installer.path == installer_local / "No2Rage",
          "installer marker did not use LocalAppData");
    check(!fs::exists(installed / "data"), "installer marker created data in the install directory");
    check(installer.migration_performed && !installer.migration_failed,
          "installer marker did not migrate legacy data");
    check(fs::exists(installer.path / "dns-catalog.json"),
          "legacy DNS catalog was not migrated in installer layout");
    check(fs::exists(installer_legacy / "dns-catalog.json"),
          "installer-layout migration changed the legacy source");
}

void test_invalid_files_are_rejected_without_modification() {
    Scratch scratch;
    const std::string valid_v4 = base_settings_text(4);
    const std::string valid_v3 = base_settings_text(3);
    const std::string valid_v2 = base_settings_text(2);
    const std::string valid_v1 = base_settings_text(1);
    struct BadFile {
        std::string name;
        std::string content;
    };
    std::vector<BadFile> cases{
        {"empty", ""},
        {"garbage", "not-a-key-value-file\n"},
        {"unknown-key", valid_v4 + "unexpected=1\n"},
        {"unknown-notification-key", valid_v4 + "notifications.session.sound=1\n"},
        {"duplicate-version", valid_v4 + "version=4\n"},
        {"duplicate-key", valid_v4 + "interval_ms=1200\n"},
        {"duplicate-theme", valid_v4 + "theme=light\n"},
        {"duplicate-notification", valid_v4 + "notification_session_sound=0\nnotification_session_sound=1\n"},
        {"duplicate-reduced-motion", valid_v4 + "reduced_motion=0\nreduced_motion=1\n"},
        {"duplicate-series", valid_v4 + "series_visibility=61:0\nseries_visibility=61:1\n"},
        {"missing-key", "version=3\ninterval_ms=1000\ntimeout_ms=1000\nsound_enabled=1\nvisual_enabled=1\n"},
        {"missing-theme", "version=4\ninterval_ms=1000\ntimeout_ms=1000\nsound_enabled=1\nvisual_enabled=1\n"},
        {"missing-version",
         "interval_ms=1000\ntimeout_ms=1000\nsound_enabled=1\nvisual_enabled=1\ntheme=dark\n"},
        {"unsupported-version", "version=5\ninterval_ms=1000\ntimeout_ms=1000\nsound_enabled=1\nvisual_enabled=1\ntheme=dark\n"},
        {"unsupported-version-zero", "version=0\ninterval_ms=1000\ntimeout_ms=1000\nsound_enabled=1\nvisual_enabled=1\ntheme=dark\n"},
        {"unsupported-version-leading-zero", "version=04\ninterval_ms=1000\ntimeout_ms=1000\nsound_enabled=1\nvisual_enabled=1\ntheme=dark\n"},
        {"v1-with-theme", valid_v1 + "theme=dark\n"},
        {"v1-with-color", valid_v1 + "color=61:112233\n"},
        {"v2-with-color", valid_v2 + "color=61:112233\n"},
        {"bad-theme", valid_v4 + "theme=blue\n"},
        {"bad-theme-case", valid_v4 + "theme=Light\n"},
        {"bad-bool", "version=1\ninterval_ms=1000\ntimeout_ms=1000\nsound_enabled=yes\nvisual_enabled=1\n"},
        {"non-numeric", "version=1\ninterval_ms=fast\ntimeout_ms=1000\nsound_enabled=1\nvisual_enabled=1\n"},
        {"interval-low", "version=1\ninterval_ms=99\ntimeout_ms=1000\nsound_enabled=1\nvisual_enabled=1\n"},
        {"interval-high", "version=1\ninterval_ms=60001\ntimeout_ms=1000\nsound_enabled=1\nvisual_enabled=1\n"},
        {"timeout-low", "version=1\ninterval_ms=1000\ntimeout_ms=49\nsound_enabled=1\nvisual_enabled=1\n"},
        {"timeout-high", "version=1\ninterval_ms=1000\ntimeout_ms=30001\nsound_enabled=1\nvisual_enabled=1\n"},
        {"missing-value", "version=1\ninterval_ms=1000\ntimeout_ms=1000\nsound_enabled=\nvisual_enabled=1\n"},
        {"empty-key", valid_v4 + "=1\n"},
        {"missing-equals", valid_v4 + "reduced_motion\n"},
        {"extra-equals", valid_v4 + "reduced_motion=1=0\n"},
        {"quoted-bool", valid_v4 + "reduced_motion=\"true\"\n"},
        {"embedded-nul", valid_v4 + "reduced_motion=1" + '\0' + "\n"},
        {"malformed-inline-comment", valid_v4 + "reduced_motion=1 #comment\n"},
        {"color-short", valid_v3 + "color=61:12345\n"},
        {"color-long", valid_v3 + "color=61:1234567\n"},
        {"color-non-hex", valid_v3 + "color=61:GGGGGG\n"},
        {"color-empty", valid_v3 + "color=61:\n"},
        {"color-empty-id", valid_v3 + "color=:112233\n"},
        {"color-odd-id", valid_v3 + "color=6:112233\n"},
        {"color-missing-separator", valid_v3 + "color=61112233\n"},
        {"color-extra-separator", valid_v3 + "color=61:112233:00\n"},
        {"color-duplicate", valid_v3 + "color=61:112233\ncolor=61:445566\n"},
        {"color-control-byte-id", valid_v3 + "color=00:112233\n"},
        {"color-newline-byte-id", valid_v3 + "color=0A:112233\n"},
        {"color-del-byte-id", valid_v3 + "color=7F:112233\n"},
        {"series-empty-value", valid_v4 + "series_visibility=\n"},
        {"series-empty-id", valid_v4 + "series_visibility=:0\n"},
        {"series-odd-id", valid_v4 + "series_visibility=6:0\n"},
        {"series-non-hex-id", valid_v4 + "series_visibility=GG:0\n"},
        {"series-control-byte-id", valid_v4 + "series_visibility=00:0\n"},
        {"series-newline-byte-id", valid_v4 + "series_visibility=0A:0\n"},
        {"series-del-byte-id", valid_v4 + "series_visibility=7F:0\n"},
        {"series-missing-separator", valid_v4 + "series_visibility=61\n"},
        {"series-extra-separator", valid_v4 + "series_visibility=61:0:1\n"},
        {"series-empty-bool", valid_v4 + "series_visibility=61:\n"},
        {"series-bad-bool", valid_v4 + "series_visibility=61:yes\n"},
        {"series-bool-two", valid_v4 + "series_visibility=61:2\n"},
    };
    const auto without_setting = [](std::string text, std::string_view key) {
        const std::string prefix = std::string(key) + "=";
        const std::size_t begin = text.find(prefix);
        check(begin != std::string::npos, "cannot prepare missing required key test");
        const std::size_t end = text.find('\n', begin);
        check(end != std::string::npos, "cannot prepare missing required key line");
        text.erase(begin, end - begin + 1);
        return text;
    };
    for (int version = 1; version <= 4; ++version) {
        for (const std::string_view key : {std::string_view{"interval_ms"}, std::string_view{"timeout_ms"},
                                           std::string_view{"sound_enabled"}, std::string_view{"visual_enabled"}}) {
            cases.push_back({"v" + std::to_string(version) + "-missing-" + std::string(key),
                             without_setting(base_settings_text(version), key)});
        }
    }

    struct EnumCase {
        std::string_view key;
        std::string_view valid;
        std::string_view invalid_a;
        std::string_view invalid_b;
    };
    constexpr std::array<EnumCase, 4> enum_cases{{
        {"accent", "red", "purple", "Blue"},
        {"density", "comfortable", "dense", "Compact"},
        {"sidebar_labels", "on_hover", "expanded", "AlwaysVisible"},
        {"default_history_range", "last_7_days", "last_7_hours", "All"},
    }};
    for (const auto& entry : enum_cases) {
        for (const std::string_view invalid_value : {entry.invalid_a, entry.invalid_b}) {
            cases.push_back({"invalid-" + std::string(entry.key) + "-" + std::string(invalid_value),
                             valid_v4 + std::string(entry.key) + "=" + std::string(invalid_value) + "\n"});
        }
        cases.push_back({"empty-" + std::string(entry.key),
                         valid_v4 + std::string(entry.key) + "=\n"});
        cases.push_back({"duplicate-" + std::string(entry.key),
                         valid_v4 + std::string(entry.key) + "=" + std::string(entry.valid) + "\n" +
                             std::string(entry.key) + "=" + std::string(entry.valid) + "\n"});
    }
    for (const std::string_view key : boolean_keys) {
        for (const std::string_view value : {std::string_view{"yes"}, std::string_view{"2"},
                                             std::string_view{"true-ish"}}) {
            cases.push_back({"invalid-" + std::string(key) + "-" + std::string(value),
                             valid_v4 + std::string(key) + "=" + std::string(value) + "\n"});
        }
        cases.push_back({"empty-" + std::string(key),
                         valid_v4 + std::string(key) + "=\n"});
        cases.push_back({"duplicate-" + std::string(key),
                         valid_v4 + std::string(key) + "=0\n" + std::string(key) + "=1\n"});
    }

    struct KeyValue {
        std::string_view key;
        std::string_view value;
    };
    constexpr std::array<KeyValue, 18> version4_keys{{
        {"notification_session_sound", "0"},
        {"notification_session_visual", "1"},
        {"notification_target_up_down_sound", "0"},
        {"notification_target_up_down_visual", "1"},
        {"notification_packet_loss_sound", "1"},
        {"notification_packet_loss_visual", "1"},
        {"notification_jitter_sound", "1"},
        {"notification_jitter_visual", "1"},
        {"notification_diagnostics_sound", "0"},
        {"notification_diagnostics_visual", "1"},
        {"accent", "blue"},
        {"density", "compact"},
        {"sidebar_labels", "always_visible"},
        {"reduced_motion", "1"},
        {"default_history_range", "last_30_days"},
        {"chart_grid", "0"},
        {"chart_legend", "0"},
        {"chart_disabled_targets", "1"},
    }};
    for (int version = 1; version <= 3; ++version) {
        for (const auto& entry : version4_keys) {
            cases.push_back({"v" + std::to_string(version) + "-rejects-" + std::string(entry.key),
                             base_settings_text(version) + std::string(entry.key) + "=" +
                                 std::string(entry.value) + "\n"});
        }
        cases.push_back({"v" + std::to_string(version) + "-rejects-series",
                         base_settings_text(version) + "series_visibility=61:0\n"});
    }

    for (int version = 1; version <= 4; ++version) {
        const std::string control = base_settings_text(version);
        const fs::path control_file = scratch.dir / ("control-v" + std::to_string(version) + ".cfg");
        write_bytes(control_file, control);
        const GuiSettingsLoadResult loaded = load_gui_settings(control_file);
        check(loaded.valid && loaded.source_version == version,
              "control settings version was rejected");
    }
    std::size_t index = 0;
    for (const auto& entry : cases) {
        ++index;
        const fs::path file = scratch.dir / (std::string("bad-") + std::to_string(index) + ".cfg");
        write_bytes(file, entry.content);
        const GuiSettingsLoadResult result = load_gui_settings(file);
        if (result.exists && !result.valid && result.source_version == 0 && !result.legacy_version &&
            !result.error.empty() && same_settings(result.settings, default_gui_settings()) &&
            read_bytes(file) == entry.content && !fs::exists(fs::path(file.string() + ".tmp"))) {
            continue;
        }
        throw std::runtime_error(std::string("invalid settings file was not safely rejected: ") + entry.name +
                                 " (" + result.error + ")");
    }

    const fs::path clear_error_file = scratch.dir / "clear-errors.cfg";
    write_bytes(clear_error_file, valid_v4 + "reduced_motion=maybe\n");
    const GuiSettingsLoadResult clear_bool_error = load_gui_settings(clear_error_file);
    check(!clear_bool_error.valid && clear_bool_error.error.find("reduced_motion") != std::string::npos &&
              clear_bool_error.error.find("true or false") != std::string::npos,
          "invalid boolean error was not clear");
    write_bytes(clear_error_file, valid_v4 + "accent=purple\n");
    const GuiSettingsLoadResult clear_enum_error = load_gui_settings(clear_error_file);
    check(!clear_enum_error.valid && clear_enum_error.error.find("accent") != std::string::npos &&
              clear_enum_error.error.find("red") != std::string::npos,
          "invalid enum error was not clear");
    write_bytes(clear_error_file, valid_v4 + "series_visibility=00:0\n");
    const GuiSettingsLoadResult clear_id_error = load_gui_settings(clear_error_file);
    check(!clear_id_error.valid && clear_id_error.error.find("control characters") != std::string::npos,
          "invalid target ID error was not clear");

    const fs::path sentinel = scratch.dir / "sentinel.cfg";
    const std::string sentinel_text = "user-owned-invalid-content";
    write_bytes(sentinel, sentinel_text);
    std::string error;
    const auto reject_save = [&](const GuiSettings& candidate, const char* why) {
        error = "stale";
        check(!save_gui_settings(sentinel, candidate, error) && !error.empty(), why);
        check(read_bytes(sentinel) == sentinel_text, "failed save overwrote an existing settings file");
        check(!fs::exists(fs::path(sentinel.string() + ".tmp")), "failed save left a temporary file");
    };
    GuiSettings invalid = default_gui_settings();
    invalid.interval = 50ms;
    reject_save(invalid, "saving invalid interval should fail validation");
    invalid = default_gui_settings();
    invalid.target_colors.emplace("target-1", 0x1000000u);
    reject_save(invalid, "saving out-of-range target color should fail validation");
    for (const std::string& bad_id : {std::string{}, std::string("bad\nid"),
                                      std::string(1, static_cast<char>(0x7f)),
                                      std::string("bad\0id", 6)}) {
        invalid = default_gui_settings();
        invalid.target_colors.emplace(bad_id, 0x123456u);
        reject_save(invalid, "saving invalid target color id should fail validation");
        invalid = default_gui_settings();
        invalid.series_visibility.emplace(bad_id, false);
        reject_save(invalid, "saving invalid series visibility id should fail validation");
    }
    invalid = default_gui_settings();
    invalid.accent = static_cast<GuiAccent>(99);
    reject_save(invalid, "saving invalid accent should fail validation");
    invalid = default_gui_settings();
    invalid.density = static_cast<GuiDensity>(99);
    reject_save(invalid, "saving invalid density should fail validation");
    invalid = default_gui_settings();
    invalid.sidebar_labels = static_cast<GuiSidebarLabelBehavior>(99);
    reject_save(invalid, "saving invalid sidebar label behavior should fail validation");
    invalid = default_gui_settings();
    invalid.default_history_range = static_cast<GuiHistoryRange>(99);
    reject_save(invalid, "saving invalid history range should fail validation");

    const fs::path never_created = scratch.dir / "never-created" / "gui-settings.cfg";
    error.clear();
    check(!save_gui_settings(never_created, invalid, error) && !error.empty(),
          "saving invalid settings to a new path should fail");
    check(!fs::exists(never_created.parent_path()), "invalid save created a settings directory");

    const fs::path blocked = scratch.dir / "blocked.cfg";
    check(fs::create_directory(blocked), "cannot create blocking directory");
    GuiSettings good;
    good.interval = 2000ms;
    error = "stale";
    check(!save_gui_settings({}, good, error) && error.find("file") != std::string::npos,
          "empty settings path was not clearly rejected");
    error.clear();
    check(!save_gui_settings(blocked, good, error) && !error.empty(),
          "save over a directory should fail");
    check(fs::is_directory(blocked), "failed save replaced the blocking directory");
    check(!fs::exists(fs::path(blocked.string() + ".tmp")), "failed save left a temporary file beside directory");
}

GuiSettings settings_with_serialized_size(Scratch& scratch, std::size_t desired_size) {
    GuiSettings settings = default_gui_settings();
    const fs::path baseline_file = scratch.dir / ("boundary-base-" + std::to_string(desired_size) + ".cfg");
    std::string error;
    check(save_gui_settings(baseline_file, settings, error) && error.empty(),
          "cannot create serialization-size baseline");
    const std::size_t base_size = read_bytes(baseline_file).size();
    // A true visibility entry adds "series_visibility=" plus ":1\n".
    const std::size_t fixed_entry_size = std::string_view{"series_visibility="}.size() + 3;
    check(desired_size > base_size + fixed_entry_size, "desired boundary size is too small");
    std::size_t adjusted_base_size = base_size;
    if ((desired_size - adjusted_base_size - fixed_entry_size) % 2 != 0) {
        // 1000 -> 100 removes one decimal digit while remaining a valid interval.
        settings.interval = 100ms;
        --adjusted_base_size;
    }
    const std::size_t target_id_size = (desired_size - adjusted_base_size - fixed_entry_size) / 2;
    check(target_id_size > 0, "boundary target id unexpectedly empty");
    settings.series_visibility.emplace(std::string(target_id_size, 'x'), true);
    return settings;
}

void test_file_size_boundaries_and_read_only_load() {
    Scratch scratch;
    const GuiSettings defaults = default_gui_settings();
    const fs::path base_file = scratch.dir / "reader-base.cfg";
    std::string error;
    check(save_gui_settings(base_file, defaults, error) && error.empty(), "reader baseline save failed");
    const std::string base_text = read_bytes(base_file);
    check(base_text.size() < max_gui_settings_file_bytes, "default settings unexpectedly exceed the limit");

    std::string exact_text = base_text;
    exact_text.append(max_gui_settings_file_bytes - exact_text.size(), '#');
    check(exact_text.size() == max_gui_settings_file_bytes, "reader boundary construction failed");
    const fs::path exact_reader_file = scratch.dir / "reader-at-limit.cfg";
    write_bytes(exact_reader_file, exact_text);
    const GuiSettingsLoadResult exact_loaded = load_gui_settings(exact_reader_file);
    check(exact_loaded.exists && exact_loaded.valid && exact_loaded.error.empty() &&
              exact_loaded.source_version == 4 && same_settings(exact_loaded.settings, defaults),
          "reader rejected the inclusive file-size boundary");
    check(read_bytes(exact_reader_file) == exact_text, "boundary load modified the file");

    const fs::path oversized_reader_file = scratch.dir / "reader-over-limit.cfg";
    const std::string oversized_text = exact_text + '#';
    write_bytes(oversized_reader_file, oversized_text);
    const GuiSettingsLoadResult oversized_loaded = load_gui_settings(oversized_reader_file);
    check(oversized_loaded.exists && !oversized_loaded.valid && oversized_loaded.source_version == 0 &&
              !oversized_loaded.legacy_version &&
              same_settings(oversized_loaded.settings, defaults) &&
              oversized_loaded.error.find(std::to_string(max_gui_settings_file_bytes)) != std::string::npos,
          "reader did not clearly reject a file one byte over the limit");
    check(read_bytes(oversized_reader_file) == oversized_text &&
              !fs::exists(fs::path(oversized_reader_file.string() + ".tmp")),
          "oversized load modified the file or left a temporary file");

    const fs::path exact_writer_file = scratch.dir / "writer-at-limit.cfg";
    const GuiSettings exact_settings = settings_with_serialized_size(scratch, max_gui_settings_file_bytes);
    error = "stale";
    check(save_gui_settings(exact_writer_file, exact_settings, error) && error.empty(),
          "writer rejected settings exactly at the file-size limit");
    check(read_bytes(exact_writer_file).size() == max_gui_settings_file_bytes,
          "writer did not produce the expected boundary size");
    const GuiSettingsLoadResult exact_roundtrip = load_gui_settings(exact_writer_file);
    check(exact_roundtrip.valid && exact_roundtrip.source_version == 4 &&
              same_settings(exact_roundtrip.settings, exact_settings),
          "writer boundary file was not readable by the loader");

    const fs::path sentinel = scratch.dir / "writer-sentinel.cfg";
    const std::string sentinel_text = base_settings_text(3);
    write_bytes(sentinel, sentinel_text);
    const GuiSettings oversized_settings =
        settings_with_serialized_size(scratch, max_gui_settings_file_bytes + 1);
    error = "stale";
    check(!save_gui_settings(sentinel, oversized_settings, error) &&
              error.find(std::to_string(max_gui_settings_file_bytes)) != std::string::npos &&
              error.find("no settings were written") != std::string::npos,
          "writer did not clearly reject an unreadable oversized result");
    check(read_bytes(sentinel) == sentinel_text && !fs::exists(fs::path(sentinel.string() + ".tmp")),
          "oversized save modified the existing file or left a temporary file");

    const fs::path never_created = scratch.dir / "oversized-new" / "gui-settings.cfg";
    error.clear();
    check(!save_gui_settings(never_created, oversized_settings, error) && !error.empty() &&
              !fs::exists(never_created.parent_path()),
          "oversized save created directories or a target file");

    // Loading a read-only file succeeds without changing its contents or mode.
    const fs::path read_only_file = scratch.dir / "read-only.cfg";
    const std::string read_only_text = base_settings_text(3);
    write_bytes(read_only_file, read_only_text);
    const fs::perms original_permissions = fs::status(read_only_file).permissions();
    const fs::perms write_permissions = fs::perms::owner_write | fs::perms::group_write |
                                        fs::perms::others_write;
    fs::permissions(read_only_file, original_permissions & ~write_permissions);
    const GuiSettingsLoadResult read_only_loaded = load_gui_settings(read_only_file);
    const bool loaded_correctly = read_only_loaded.valid && read_only_loaded.source_version == 3 &&
                                  read_only_loaded.error.empty() &&
                                  same_settings(read_only_loaded.settings, defaults);
    const std::string contents_after_load = read_bytes(read_only_file);
    const fs::perms permissions_after_load = fs::status(read_only_file).permissions();
    fs::permissions(read_only_file, original_permissions);
    check(loaded_correctly && contents_after_load == read_only_text &&
              (permissions_after_load & write_permissions) == fs::perms::none,
          "read-only settings load failed or modified the file");
}

class ManualClock final : public MonitorClock {
public:
    explicit ManualClock(std::chrono::steady_clock::time_point start) : now_(start) {}

    std::chrono::steady_clock::time_point now() const override {
        std::lock_guard lock(mutex_);
        return now_;
    }

    bool wait_until(std::chrono::steady_clock::time_point deadline, std::stop_token stop) const override {
        std::unique_lock lock(mutex_);
        const std::size_t index = deadlines_.size();
        deadlines_.push_back(deadline);
        cv_.notify_all();
        cv_.wait(lock, stop, [&] { return released_ > index; });
        return !stop.stop_requested();
    }

    bool wait_for_deadline_count(std::size_t count) const {
        std::unique_lock lock(mutex_);
        return cv_.wait_for(lock, wait_limit, [&] { return deadlines_.size() >= count; });
    }

    std::size_t deadline_count() const {
        std::lock_guard lock(mutex_);
        return deadlines_.size();
    }

    std::vector<std::chrono::steady_clock::time_point> deadlines() const {
        std::lock_guard lock(mutex_);
        return deadlines_;
    }

    void release_wait(std::size_t index) {
        std::lock_guard lock(mutex_);
        released_ = index + 1;
        cv_.notify_all();
    }

private:
    mutable std::mutex mutex_;
    mutable std::condition_variable_any cv_;
    std::chrono::steady_clock::time_point now_;
    mutable std::vector<std::chrono::steady_clock::time_point> deadlines_;
    std::size_t released_ = 0;
};

class FakeProbeSource final : public ProbeSource {
public:
    using Handler = std::function<ProbeResult(const ProbeRequest&, std::stop_token)>;
    explicit FakeProbeSource(Handler handler) : handler_(std::move(handler)) {}
    ProbeResult probe(const ProbeRequest& request, std::stop_token stop) const override {
        return handler_(request, stop);
    }

private:
    Handler handler_;
};

struct RawDb {
    sqlite3* db = nullptr;
    RawDb(const fs::path& file, int flags) {
        check(sqlite3_open_v2(file.string().c_str(), &db, flags, nullptr) == SQLITE_OK,
              "cannot open raw database");
    }
    ~RawDb() {
        if (db) sqlite3_close(db);
    }
    RawDb(const RawDb&) = delete;
    RawDb& operator=(const RawDb&) = delete;

    int scalar(const char* sql) {
        sqlite3_stmt* stmt = nullptr;
        check(sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK, "raw prepare failed");
        const int rc = sqlite3_step(stmt);
        const int result = rc == SQLITE_ROW ? sqlite3_column_int(stmt, 0) : -1;
        sqlite3_finalize(stmt);
        check(rc == SQLITE_ROW, "raw scalar failed");
        return result;
    }
};

struct Collector {
    explicit Collector(MonitoringMailbox& mailbox_in) : mailbox(mailbox_in) {}

    bool wait_for(const std::function<bool(const MonitoringSnapshot&)>& predicate,
                  std::chrono::milliseconds timeout = wait_limit) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for (;;) {
            if (has_latest && predicate(latest)) return true;
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return has_latest && predicate(latest);
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
            MonitoringMailboxUpdate update;
            if (!mailbox.wait_take(update, remaining)) return has_latest && predicate(latest);
            if (update.snapshot) {
                latest = std::move(*update.snapshot);
                has_latest = true;
            }
        }
    }

    MonitoringMailbox& mailbox;
    MonitoringSnapshot latest;
    bool has_latest = false;
};

const TargetSnapshot* find_target(const MonitoringSnapshot& snapshot, std::string_view id) {
    for (const auto& target : snapshot.targets) {
        if (target.target.id == id) return &target;
    }
    return nullptr;
}

void test_storage_duplicate_and_timeout_constraints() {
    Scratch scratch;
    const fs::path file = scratch.dir / "targets.db";
    {
        SqliteCycleSink db(file);
        auto defaults = db.load_targets().list();
        check(defaults.size() == 2, "unexpected default targets");
        db.add_target({"dom", "Example", "Example.COM", true, 400ms});
        db.add_target({"dom2", "Other", "example.org", false, 500ms});

        expect_throws<std::invalid_argument>(
            [&] { db.add_target({"dup1", "Dup", "example.com"}); },
            "storage accepted a case-insensitive duplicate domain");
        expect_throws<std::invalid_argument>(
            [&] { db.add_target({"dup2", "Dup", "8.8.8.8"}); },
            "storage accepted a duplicate default address");
        expect_throws<std::invalid_argument>(
            [&] { db.edit_target({"dom", "Dup", "8.8.8.8", true, 400ms}); },
            "storage accepted an edit to a duplicate address");
        expect_throws<std::invalid_argument>(
            [&] { db.add_target({"bad", "Bad", "example..com"}); },
            "storage accepted an invalid domain");

        db.edit_target({"dom", "Example Case", "EXAMPLE.COM", false, 600ms});
        const auto edited = db.load_targets().list();
        bool found = false;
        for (const auto& target : edited) {
            if (target.id != "dom") continue;
            found = true;
            check(target.display_name == "Example Case" && target.ipv4 == "EXAMPLE.COM" &&
                      !target.enabled && target.timeout == 600ms,
                  "storage edit did not persist fields");
        }
        check(found, "edited target missing");

        db.set_all_timeouts(450ms);
        for (const auto& target : db.load_targets().list()) {
            check(target.timeout == 450ms, "set_all_timeouts did not update every target");
        }
        expect_throws<std::invalid_argument>([&] { db.set_all_timeouts(0ms); },
                                             "storage accepted a non-positive timeout");
        for (const auto& target : db.load_targets().list()) {
            check(target.timeout == 450ms, "invalid set_all_timeouts changed stored timeouts");
        }
    }
    {
        SqliteCycleSink db(file);
        const auto targets = db.load_targets().list();
        check(targets.size() == 4, "expected default plus added storage targets");
        bool saw_domain = false;
        for (const auto& target : targets) {
            check(target.timeout == 450ms, "updated timeouts were not persisted");
            if (target.id == "dom") {
                saw_domain = target.display_name == "Example Case" && target.ipv4 == "EXAMPLE.COM" &&
                             !target.enabled;
            }
        }
        check(saw_domain, "edited domain target was not persisted");
    }
}

void test_session_apply_settings_while_running() {
    Scratch scratch;
    const fs::path db = scratch.dir / "runtime.db";
    ManualClock clock(clock_base);
    FakeProbeSource source([](const ProbeRequest& request, std::stop_token) {
        return ProbeResult{request.target, ProbeStatus::Success, 5ms};
    });
    MonitoringSessionConfig config;
    config.database_path = db;
    config.interval = 250ms;
    config.probe_source = &source;
    config.clock = &clock;
    config.alerts.cooldown = 0ms;
    config.alerts.sound_enabled = false;
    config.alerts.visual_enabled = false;
    config.alerts.rules.consecutive_timeouts = 0;
    config.alerts.rules.packet_loss_percent = 0.0;
    config.alerts.rules.average_jitter = ProbeLatency{0};
    config.alerts.rules.connection_recovery = false;

    MonitoringSession session(config);
    for (const auto& target : session.targets()) check(session.remove_target(target.id), "cannot remove default");
    session.add_target({"a", "Alpha", "192.0.2.1", true, 300ms});
    session.add_target({"b", "Beta", "example.com", true, 400ms});
    {
        RawDb verify(db, SQLITE_OPEN_READONLY);
        check(verify.scalar("SELECT COUNT(*) FROM targets WHERE timeout_ms=300") == 1,
              "initial timeout A not persisted");
        check(verify.scalar("SELECT COUNT(*) FROM targets WHERE timeout_ms=400") == 1,
              "initial timeout B not persisted");
    }

    Collector collected(session.mailbox());
    check(session.start(), "session start failed");
    check(clock.wait_for_deadline_count(1), "initial deadline missing");
    clock.release_wait(0);
    check(collected.wait_for([](const MonitoringSnapshot& snapshot) {
              return snapshot.state == MonitoringRunState::Running && snapshot.cycles_completed == 1 &&
                     snapshot.interval == 250ms && snapshot.targets.size() == 2;
          }),
          "initial running snapshot missing");
    check(clock.wait_for_deadline_count(2), "second deadline missing after first cycle");
    const std::size_t before_apply = clock.deadline_count();

    AlertConfig desired = session.alert_config();
    desired.cooldown = 12345ms;
    desired.sound_enabled = true;
    desired.visual_enabled = false;
    session.apply_settings(500ms, 750ms, desired);
    check(session.running() && session.interval() == 500ms, "settings were not applied while running");
    const AlertConfig applied = session.alert_config();
    check(applied.cooldown == 12345ms && applied.sound_enabled && !applied.visual_enabled &&
              applied.rules.consecutive_timeouts == 0 && applied.rules.packet_loss_percent == 0.0,
          "alert settings were not applied");
    check(clock.wait_for_deadline_count(before_apply + 1), "settings apply did not restart the monitor once");
    check(clock.deadline_count() == before_apply + 1, "settings apply restarted the monitor more than once");
    check(clock.deadlines().back() == clock_base + 500ms, "restarted monitor used the wrong interval");
    check(collected.wait_for([](const MonitoringSnapshot& snapshot) {
              if (snapshot.state != MonitoringRunState::Running || snapshot.interval != 500ms ||
                  snapshot.targets.size() != 2) {
                  return false;
              }
              const auto* a = find_target(snapshot, "a");
              const auto* b = find_target(snapshot, "b");
              return a && b && a->target.timeout == 750ms && b->target.timeout == 750ms;
          }),
          "restarted snapshot did not contain the updated settings");
    for (const auto& target : session.targets()) {
        check(target.timeout == 750ms, "target timeout not updated in session catalog");
    }
    {
        RawDb verify(db, SQLITE_OPEN_READONLY);
        check(verify.scalar("SELECT COUNT(*) FROM targets WHERE timeout_ms=750") == 2,
              "updated timeouts not persisted for every target");
        check(verify.scalar("SELECT COUNT(*) FROM targets WHERE timeout_ms=300 OR timeout_ms=400") == 0,
              "old target timeouts remain persisted");
    }

    const std::size_t before_noop = clock.deadline_count();
    session.apply_settings(500ms, 750ms, desired);
    check(session.running() && clock.deadline_count() == before_noop,
          "identical settings unexpectedly restarted the monitor");

    AlertConfig bad_alerts = desired;
    bad_alerts.cooldown = -1ms;
    expect_throws<std::invalid_argument>([&] { session.apply_settings(0ms, 750ms, desired); },
                                         "zero interval accepted by apply_settings");
    expect_throws<std::invalid_argument>([&] { session.apply_settings(500ms, 0ms, desired); },
                                         "zero timeout accepted by apply_settings");
    expect_throws<std::invalid_argument>([&] { session.apply_settings(600ms, 800ms, bad_alerts); },
                                         "invalid alerts accepted by apply_settings");
    check(session.running() && session.interval() == 500ms && clock.deadline_count() == before_noop,
          "invalid settings interrupted the running monitor");
    check(session.alert_config().cooldown == 12345ms && !session.alert_config().visual_enabled,
          "invalid settings partially changed alert configuration");
    for (const auto& target : session.targets()) {
        check(target.timeout == 750ms, "invalid settings partially changed target timeouts");
    }

    AlertConfig alerts_only = desired;
    alerts_only.cooldown = 2000ms;
    alerts_only.sound_enabled = false;
    alerts_only.visual_enabled = true;
    const std::size_t before_alerts = clock.deadline_count();
    session.apply_settings(500ms, 750ms, alerts_only);
    check(clock.wait_for_deadline_count(before_alerts + 1), "alert-only change did not restart the monitor");
    check(clock.deadline_count() == before_alerts + 1, "alert-only change restarted the monitor more than once");
    check(session.alert_config().cooldown == 2000ms && !session.alert_config().sound_enabled &&
              session.alert_config().visual_enabled,
          "alert-only settings were not applied");

    session.stop();
    check(!session.running(), "stop failed");
    const std::size_t before_stopped_apply = clock.deadline_count();
    AlertConfig stopped_alerts = alerts_only;
    stopped_alerts.cooldown = 4444ms;
    session.apply_settings(700ms, 900ms, stopped_alerts);
    check(!session.running() && session.interval() == 700ms, "stopped settings apply failed");
    check(clock.deadline_count() == before_stopped_apply, "stopped settings apply started the monitor");
    check(session.alert_config().cooldown == 4444ms, "stopped alert settings were not applied");
    for (const auto& target : session.targets()) {
        check(target.timeout == 900ms, "stopped settings apply did not update target timeout");
    }
    {
        RawDb verify(db, SQLITE_OPEN_READONLY);
        check(verify.scalar("SELECT COUNT(*) FROM targets WHERE timeout_ms=900") == 2,
              "stopped settings apply did not persist timeouts");
        check(verify.scalar("PRAGMA user_version") == 5, "schema version changed");
    }

    check(session.shutdown(), "session shutdown failed");
    RawDb final_verify(db, SQLITE_OPEN_READONLY);
    check(final_verify.scalar("SELECT COUNT(*) FROM targets WHERE timeout_ms=900") == 2,
          "persisted timeouts changed after shutdown");
}
}

int main() {
    try {
        test_defaults_and_validation();
        test_missing_load_and_roundtrip();
        test_v1_to_v3_migration_defaults();
        test_chart_disabled_targets_compatibility_and_false_roundtrip();
        test_notification_matrix_and_boolean_forms();
        test_series_visibility_persistence();
        test_legacy_v1_migration_load_only();
        test_data_directory_resolution();
        test_standalone_data_directory_resolution();
        test_invalid_files_are_rejected_without_modification();
        test_file_size_boundaries_and_read_only_load();
        test_storage_duplicate_and_timeout_constraints();
        test_session_apply_settings_while_running();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
