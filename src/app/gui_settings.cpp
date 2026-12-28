#include "mnm/app/gui_settings.hpp"

#include <array>
#include <charconv>
#include <fstream>
#include <limits>
#include <string_view>
#include <system_error>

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
constexpr std::string_view format_version = "2";
constexpr std::size_t max_settings_file_bytes = 8192;

bool parse_unsigned(std::string_view text, std::uint64_t& value) noexcept {
    if (text.empty()) return false;
    value = 0;
    const char* const begin = text.data();
    const char* const end = begin + text.size();
    const auto result = std::from_chars(begin, end, value);
    return result.ec == std::errc{} && result.ptr == end;
}

bool parse_bool(std::string_view text, bool& value) noexcept {
    if (text == "0") {
        value = false;
        return true;
    }
    if (text == "1") {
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

std::string serialize_settings(const GuiSettings& settings) {
    std::string text;
    text += "version=";
    text += format_version;
    text += "\ninterval_ms=";
    text += std::to_string(settings.interval.count());
    text += "\ntimeout_ms=";
    text += std::to_string(settings.timeout.count());
    text += "\nsound_enabled=";
    text += settings.sound_enabled ? "1" : "0";
    text += "\nvisual_enabled=";
    text += settings.visual_enabled ? "1" : "0";
    text += "\ntheme=";
    text += gui_theme_name(settings.theme);
    text += "\n";
    return text;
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
    if (size < 0 || static_cast<std::uint64_t>(size) > max_settings_file_bytes) {
        result.valid = false;
        result.error = "GUI settings file is too large or unreadable.";
        return result;
    }
    in.seekg(0, std::ios::beg);
    std::string contents(static_cast<std::size_t>(size), '\0');
    if (!contents.empty() && !in.read(contents.data(), static_cast<std::streamsize>(contents.size()))) {
        result.valid = false;
        result.error = "Could not read GUI settings file.";
        return result;
    }

    // 0=version, 1=interval, 2=timeout, 3=sound, 4=visual, 5=theme.
    std::array<bool, 6> seen{};
    GuiSettings parsed;
    int parsed_version = 0;
    std::size_t line_number = 0;
    std::size_t pos = 0;
    auto invalid = [&](std::string message) {
        result.valid = false;
        result.exists = true;
        result.source_version = 0;
        result.legacy_version = false;
        result.settings = default_gui_settings();
        result.error = "Invalid GUI settings (" + std::to_string(line_number) + "): " + std::move(message);
        return result;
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
            if (key == "version") {
                if (seen[0]) return invalid("duplicate key 'version'.");
                seen[0] = true;
                if (value == "1") {
                    parsed_version = 1;
                } else if (value == format_version) {
                    parsed_version = 2;
                } else {
                    return invalid("unsupported settings version '" + std::string(value) + "'.");
                }
            } else if (key == "interval_ms") {
                if (seen[1]) return invalid("duplicate key 'interval_ms'.");
                seen[1] = true;
                std::uint64_t number = 0;
                if (!parse_unsigned(value, number) || number > static_cast<std::uint64_t>(std::numeric_limits<long long>::max()))
                    return invalid("interval_ms must be a non-negative integer.");
                parsed.interval = std::chrono::milliseconds{static_cast<long long>(number)};
            } else if (key == "timeout_ms") {
                if (seen[2]) return invalid("duplicate key 'timeout_ms'.");
                seen[2] = true;
                std::uint64_t number = 0;
                if (!parse_unsigned(value, number) || number > static_cast<std::uint64_t>(std::numeric_limits<long long>::max()))
                    return invalid("timeout_ms must be a non-negative integer.");
                parsed.timeout = std::chrono::milliseconds{static_cast<long long>(number)};
            } else if (key == "sound_enabled") {
                if (seen[3]) return invalid("duplicate key 'sound_enabled'.");
                seen[3] = true;
                if (!parse_bool(value, parsed.sound_enabled))
                    return invalid("sound_enabled must be 0 or 1.");
            } else if (key == "visual_enabled") {
                if (seen[4]) return invalid("duplicate key 'visual_enabled'.");
                seen[4] = true;
                if (!parse_bool(value, parsed.visual_enabled))
                    return invalid("visual_enabled must be 0 or 1.");
            } else if (key == "theme") {
                if (seen[5]) return invalid("duplicate key 'theme'.");
                seen[5] = true;
                if (!parse_gui_theme(value, parsed.theme))
                    return invalid("theme must be 'dark' or 'light'.");
            } else {
                return invalid("unknown key '" + std::string(key) + "'.");
            }
        }
        if (newline == std::string::npos) break;
        pos = newline + 1;
    }
    if (!seen[0]) return invalid("missing required key(s).");
    if (!seen[1] || !seen[2] || !seen[3] || !seen[4]) {
        return invalid("missing required key(s).");
    }
    if (parsed_version == 1) {
        if (seen[5]) return invalid("theme is not supported by settings version 1.");
    } else if (!seen[5]) {
        return invalid("missing required key(s).");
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
        const std::string text = serialize_settings(settings);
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
    if (!executable_directory.empty()) {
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
    result.path = fallback_root / L"MOBIN Network Monitor" / "data";
    result.fallback_used = true;
    const std::filesystem::path preferred =
        executable_directory.empty() ? std::filesystem::path(L"<executable folder>") / "data"
                                     : executable_directory / "data";
    result.warning =
        "Cannot write to the data folder next to the executable (" + utf8_path(preferred) +
        "). Using a per-user fallback folder instead: " + utf8_path(result.path) +
        ". Existing files next to the executable were not changed.";
    // Best-effort creation; MonitoringHost reports a clear error if this also fails.
    ensure_writable_directory(result.path);
    return result;
}
}  // namespace mnm
