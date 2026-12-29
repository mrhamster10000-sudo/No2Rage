#include "mnm/app/gui_settings.hpp"
#include "mnm/app/monitoring_session.hpp"
#include "mnm/infrastructure/sqlite_cycle_sink.hpp"

#include <sqlite3.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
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

bool same_settings(const GuiSettings& left, const GuiSettings& right) {
    return left.interval == right.interval && left.timeout == right.timeout &&
           left.sound_enabled == right.sound_enabled && left.visual_enabled == right.visual_enabled &&
           left.theme == right.theme && left.target_colors == right.target_colors;
}

void test_defaults_and_validation() {
    const GuiSettings defaults = default_gui_settings();
    check(defaults.interval == 1000ms && defaults.timeout == 1000ms && defaults.sound_enabled &&
              defaults.visual_enabled && defaults.theme == GuiTheme::Dark &&
              defaults.target_colors.empty(),
          "unexpected GUI settings defaults");
    check(gui_theme_name(GuiTheme::Dark) == "dark" && gui_theme_name(GuiTheme::Light) == "light",
          "unexpected theme names");
    GuiTheme parsed_theme = GuiTheme::Dark;
    check(parse_gui_theme("light", parsed_theme) && parsed_theme == GuiTheme::Light &&
              parse_gui_theme("dark", parsed_theme) && parsed_theme == GuiTheme::Dark &&
              !parse_gui_theme("Light", parsed_theme) && !parse_gui_theme("auto", parsed_theme),
          "theme parsing mismatch");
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
        check(validate_gui_settings(settings, error), "valid target color rejected");
    }
    {
        GuiSettings settings = defaults;
        settings.target_colors.emplace("", 0x123456u);
        error.clear();
        check(!validate_gui_settings(settings, error) && !error.empty(), "empty target color id accepted");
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
    std::string error = "stale";
    check(save_gui_settings(file, custom, error) && error.empty(), "valid settings save failed");
    check(fs::exists(file), "saved settings file missing");
    check(!fs::exists(fs::path(file.string() + ".tmp")), "temporary settings file was left behind");
    const std::string serialized = read_bytes(file);
    check(serialized == "version=3\ninterval_ms=1500\ntimeout_ms=750\nsound_enabled=0\n"
                        "visual_enabled=1\ntheme=light\n"
                        "color=61:12AB34\ncolor=613A62:0A0B0C\ncolor=77616E2D31:00FF00\n",
          "serialized version-3 settings mismatch");

    const GuiSettingsLoadResult loaded = load_gui_settings(file);
    check(loaded.exists && loaded.valid && loaded.error.empty() && loaded.source_version == 3 &&
              !loaded.legacy_version,
          "saved settings did not load cleanly");
    check(same_settings(loaded.settings, custom), "saved settings roundtrip mismatch");

    const fs::path manual = scratch.dir / "manual.cfg";
    write_bytes(manual, "\r\n# hand-written\r\n version = 3 \r\ninterval_ms = 250\r\n"
                        "timeout_ms=120\r\nsound_enabled = 0\r\nvisual_enabled = 1\r\n"
                        "theme = light\r\ncolor = 61:12ab34\r\ncolor=613a62:0a0b0c\r\n"
                        "color=77616e2d31:00ff00\r\n");
    const GuiSettingsLoadResult parsed = load_gui_settings(manual);
    check(parsed.exists && parsed.valid && parsed.error.empty() && parsed.source_version == 3,
          "CRLF settings were rejected");
    check(parsed.settings.interval == 250ms && parsed.settings.timeout == 120ms &&
              !parsed.settings.sound_enabled && parsed.settings.visual_enabled &&
              parsed.settings.theme == GuiTheme::Light &&
              parsed.settings.target_colors == custom.target_colors,
          "CRLF settings parsed incorrectly");

    // Version 2 files remain loadable and gain no target colors.
    const fs::path v2 = scratch.dir / "v2.cfg";
    write_bytes(v2, "version=2\ninterval_ms=1500\ntimeout_ms=750\nsound_enabled=0\n"
                    "visual_enabled=1\ntheme=light\n");
    const GuiSettingsLoadResult v2_loaded = load_gui_settings(v2);
    check(v2_loaded.exists && v2_loaded.valid && v2_loaded.error.empty() &&
              v2_loaded.source_version == 2 && v2_loaded.settings.target_colors.empty(),
          "version-2 settings did not load cleanly");
    GuiSettings expected_v2 = custom;
    expected_v2.target_colors.clear();
    check(same_settings(v2_loaded.settings, expected_v2), "version-2 settings values mismatch");
    check(read_bytes(v2) == "version=2\ninterval_ms=1500\ntimeout_ms=750\nsound_enabled=0\n"
                            "visual_enabled=1\ntheme=light\n",
          "loading a version-2 file modified it");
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

    // An explicit save migrates the file to version 3 with the requested theme
    // and colors.
    GuiSettings migrated = legacy.settings;
    migrated.theme = GuiTheme::Light;
    migrated.target_colors.emplace("legacy-1", 0xABCDEFu);
    std::string error;
    check(save_gui_settings(file, migrated, error) && error.empty(), "migrating save failed");
    check(read_bytes(file) == "version=3\ninterval_ms=1750\ntimeout_ms=650\nsound_enabled=0\n"
                              "visual_enabled=1\ntheme=light\ncolor=6C65676163792D31:ABCDEF\n",
          "migrated file text mismatch");
    const GuiSettingsLoadResult reloaded = load_gui_settings(file);
    check(reloaded.valid && reloaded.source_version == 3 && !reloaded.legacy_version &&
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
    check(fallback.path == local / "MOBIN Network Monitor" / "data",
          "fallback did not resolve under LocalAppData");
    check(fs::is_directory(fallback.path), "fallback data directory was not created");
    check(read_bytes(blocked) == "not a directory", "fallback modified existing data");
}

void test_invalid_files_are_rejected_without_modification() {
    Scratch scratch;
    const std::string valid_v3 =
        "version=3\ninterval_ms=1000\ntimeout_ms=1000\nsound_enabled=1\nvisual_enabled=1\ntheme=dark\n";
    const std::string valid_v2 =
        "version=2\ninterval_ms=1000\ntimeout_ms=1000\nsound_enabled=1\nvisual_enabled=1\ntheme=dark\n";
    const std::string valid_v1 =
        "version=1\ninterval_ms=1000\ntimeout_ms=1000\nsound_enabled=1\nvisual_enabled=1\n";
    struct BadFile {
        const char* name;
        std::string content;
    };
    std::vector<BadFile> cases{
        {"empty", ""},
        {"garbage", "not-a-key-value-file\n"},
        {"unknown-key", valid_v3 + "unexpected=1\n"},
        {"duplicate-key", valid_v3 + "interval_ms=1200\n"},
        {"duplicate-theme", valid_v3 + "theme=light\n"},
        {"missing-key", "version=3\ninterval_ms=1000\ntimeout_ms=1000\nsound_enabled=1\nvisual_enabled=1\n"},
        {"missing-theme", "version=3\ninterval_ms=1000\ntimeout_ms=1000\nsound_enabled=1\nvisual_enabled=1\n"},
        {"missing-version",
         "interval_ms=1000\ntimeout_ms=1000\nsound_enabled=1\nvisual_enabled=1\ntheme=dark\n"},
        {"unsupported-version",
         "version=4\ninterval_ms=1000\ntimeout_ms=1000\nsound_enabled=1\nvisual_enabled=1\ntheme=dark\n"},
        {"v1-with-theme",
         "version=1\ninterval_ms=1000\ntimeout_ms=1000\nsound_enabled=1\nvisual_enabled=1\ntheme=dark\n"},
        {"v1-with-color", valid_v1 + "color=61:112233\n"},
        {"v2-with-color", valid_v2 + "color=61:112233\n"},
        {"bad-theme",
         "version=3\ninterval_ms=1000\ntimeout_ms=1000\nsound_enabled=1\nvisual_enabled=1\ntheme=blue\n"},
        {"bad-bool", "version=1\ninterval_ms=1000\ntimeout_ms=1000\nsound_enabled=true\nvisual_enabled=1\n"},
        {"non-numeric", "version=1\ninterval_ms=fast\ntimeout_ms=1000\nsound_enabled=1\nvisual_enabled=1\n"},
        {"interval-low", "version=1\ninterval_ms=99\ntimeout_ms=1000\nsound_enabled=1\nvisual_enabled=1\n"},
        {"interval-high", "version=1\ninterval_ms=60001\ntimeout_ms=1000\nsound_enabled=1\nvisual_enabled=1\n"},
        {"timeout-low", "version=1\ninterval_ms=1000\ntimeout_ms=49\nsound_enabled=1\nvisual_enabled=1\n"},
        {"timeout-high", "version=1\ninterval_ms=1000\ntimeout_ms=30001\nsound_enabled=1\nvisual_enabled=1\n"},
        {"missing-value", "version=1\ninterval_ms=1000\ntimeout_ms=1000\nsound_enabled=\nvisual_enabled=1\n"},
        {"oversized", std::string(9000, '#')},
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
        {"color-del-byte-id", valid_v3 + "color=7F:112233\n"},
    };
    check(load_gui_settings([&] {
              const fs::path f = scratch.dir / "valid-v3.cfg";
              write_bytes(f, valid_v3);
              return f;
          }()).valid,
          "control version-3 file rejected");
    check(load_gui_settings([&] {
              const fs::path f = scratch.dir / "valid-v2.cfg";
              write_bytes(f, valid_v2);
              return f;
          }()).valid,
          "control version-2 file rejected");
    check(load_gui_settings([&] {
              const fs::path f = scratch.dir / "valid-v1.cfg";
              write_bytes(f, valid_v1);
              return f;
          }()).valid,
          "control version-1 file rejected");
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
        throw std::runtime_error(std::string("invalid settings file was not safely rejected: ") + entry.name);
    }

    const fs::path sentinel = scratch.dir / "sentinel.cfg";
    write_bytes(sentinel, "user-owned-invalid-content");
    GuiSettings invalid;
    invalid.interval = 50ms;
    std::string error;
    check(!save_gui_settings(sentinel, invalid, error) && !error.empty(),
          "saving invalid settings should fail validation");
    check(read_bytes(sentinel) == "user-owned-invalid-content",
          "failed save overwrote an existing settings file");
    check(!fs::exists(fs::path(sentinel.string() + ".tmp")), "failed save left a temporary file");

    GuiSettings bad_color;
    bad_color.target_colors.emplace("target-1", 0x1000000u);
    error.clear();
    check(!save_gui_settings(sentinel, bad_color, error) && !error.empty(),
          "saving out-of-range target color should fail validation");
    GuiSettings bad_color_id;
    bad_color_id.target_colors.emplace("", 0x123456u);
    error.clear();
    check(!save_gui_settings(sentinel, bad_color_id, error) && !error.empty(),
          "saving empty target color id should fail validation");
    check(read_bytes(sentinel) == "user-owned-invalid-content",
          "failed color save overwrote an existing settings file");

    const fs::path never_created = scratch.dir / "never-created" / "gui-settings.cfg";
    error.clear();
    check(!save_gui_settings(never_created, invalid, error) && !error.empty(),
          "saving invalid settings to a new path should fail");
    check(!fs::exists(never_created.parent_path()), "invalid save created a settings directory");

    const fs::path blocked = scratch.dir / "blocked.cfg";
    check(fs::create_directory(blocked), "cannot create blocking directory");
    GuiSettings good;
    good.interval = 2000ms;
    error.clear();
    check(!save_gui_settings(blocked, good, error) && !error.empty(),
          "save over a directory should fail");
    check(fs::is_directory(blocked), "failed save replaced the blocking directory");
    check(!fs::exists(fs::path(blocked.string() + ".tmp")), "failed save left a temporary file beside directory");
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
        test_legacy_v1_migration_load_only();
        test_data_directory_resolution();
        test_standalone_data_directory_resolution();
        test_invalid_files_are_rejected_without_modification();
        test_storage_duplicate_and_timeout_constraints();
        test_session_apply_settings_while_running();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
