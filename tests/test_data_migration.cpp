#include "mnm/app/gui_settings.hpp"
#include "mnm/infrastructure/data_migration.hpp"

#include <sqlite3.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

using namespace mnm;
namespace fs = std::filesystem;

namespace {
std::string current_test;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(current_test + ": " + message);
}

void write_text(const fs::path& path, const std::string& text) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error("could not create test file: " + path.string());
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    if (!out) throw std::runtime_error("could not write test file: " + path.string());
}

std::string read_text(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("could not read test file: " + path.string());
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

class Scratch {
public:
    Scratch() {
        static std::atomic<unsigned> counter{0};
        std::error_code ec;
        const fs::path temp = fs::temp_directory_path(ec);
        if (ec) throw std::runtime_error("could not locate temp directory");
        const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = temp / ("mnm-data-migration-tests-" + std::to_string(++counter) + "-" +
                      std::to_string(ticks));
        fs::create_directories(dir, ec);
        if (ec) throw std::runtime_error("could not create scratch directory");
    }
    ~Scratch() {
        std::error_code ignored;
        fs::remove_all(dir, ignored);
    }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
    fs::path dir;
};

void exec_sql(sqlite3* db, const char* sql) {
    char* message = nullptr;
    const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &message);
    if (rc != SQLITE_OK) {
        std::string text = message ? message : "sqlite error";
        sqlite3_free(message);
        throw std::runtime_error(text);
    }
}


sqlite3* open_wal_writer(const fs::path& path) {
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(path.string().c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                        nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        throw std::runtime_error("could not create test database");
    }
    exec_sql(db, "PRAGMA journal_mode=WAL");
    exec_sql(db, "PRAGMA wal_autocheckpoint=0");
    exec_sql(db, "CREATE TABLE sessions(id INTEGER PRIMARY KEY, note TEXT NOT NULL)");
    exec_sql(db, "INSERT INTO sessions(id, note) VALUES (100, 'pending-wal-row')");
    const fs::path wal = path.parent_path() / (path.filename().string() + "-wal");
    check(fs::exists(wal) && fs::file_size(wal) > 0,
          "test setup did not leave a pending WAL file");
    return db;
}

std::string query_note(const fs::path& path, int id) {
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(path.string().c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        throw std::runtime_error("could not open migrated database");
    }
    sqlite3_stmt* statement = nullptr;
    std::string note;
    if (sqlite3_prepare_v2(db, "SELECT note FROM sessions WHERE id=?", -1, &statement, nullptr) ==
        SQLITE_OK) {
        sqlite3_bind_int(statement, 1, id);
        if (sqlite3_step(statement) == SQLITE_ROW) {
            const unsigned char* text = sqlite3_column_text(statement, 0);
            if (text) note = reinterpret_cast<const char*>(text);
        }
    }
    if (statement) sqlite3_finalize(statement);
    sqlite3_close(db);
    return note;
}

std::string integrity_check(const fs::path& path) {
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(path.string().c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return "open-failed";
    }
    sqlite3_stmt* statement = nullptr;
    std::string result = "prepare-failed";
    if (sqlite3_prepare_v2(db, "PRAGMA integrity_check", -1, &statement, nullptr) == SQLITE_OK) {
        if (sqlite3_step(statement) == SQLITE_ROW) {
            const unsigned char* text = sqlite3_column_text(statement, 0);
            if (text) result = reinterpret_cast<const char*>(text);
        }
    }
    if (statement) sqlite3_finalize(statement);
    sqlite3_close(db);
    return result;
}

void test_migrates_wal_database_and_preserves_source() {
    Scratch scratch;
    const fs::path legacy = scratch.dir / "local" / "MOBIN Network Monitor" / "data";
    const fs::path fresh = scratch.dir / "local" / "No2Rage";
    fs::create_directories(legacy);
    const fs::path legacy_db = legacy / "mnm.db";
    sqlite3* writer = open_wal_writer(legacy_db);
    const std::string v1_settings =
        "version=1\ninterval_ms=1500\ntimeout_ms=1200\nsound_enabled=1\nvisual_enabled=0\n";
    write_text(legacy / "gui-settings.cfg", v1_settings);
    const std::string catalog = "{\"entries\":[{\"id\":\"legacy\"}]}\n";
    write_text(legacy / "dns-catalog.json", catalog);
    write_text(legacy / "dns-rollback.json", "{\"saved\":true}\n");
    write_text(legacy / "dns-operations" / "request-0123456789abcdef0123456789abcdef.json",
               "{\"operation\":\"flush_dns\"}\n");
    write_text(legacy / "mnm.db.lock", "transient lock");
    write_text(legacy / ".mobin-write-probe-1", "transient probe");

    const std::string main_before = read_text(legacy_db);
    const std::string wal_before = read_text(legacy / "mnm.db-wal");
    const DataMigrationResult first = migrate_legacy_data_directory(legacy, fresh);
    check(first.status == DataMigrationStatus::Migrated && first.migrated,
          "legacy data was not migrated");
    check(first.sqlite_backed_up, "SQLite backup was not recorded");
    check(first.files_migrated == 5, "unexpected migrated file count");
    check(fs::exists(legacy_db) && fs::exists(legacy / "gui-settings.cfg"),
          "legacy source files were removed");
    check(read_text(legacy_db) == main_before &&
              read_text(legacy / "mnm.db-wal") == wal_before,
          "legacy SQLite source was modified during migration");
    check(read_text(fresh / "gui-settings.cfg") == v1_settings,
          "settings bytes changed during migration");
    check(read_text(fresh / "dns-catalog.json") == catalog,
          "DNS catalog bytes changed during migration");
    check(read_text(fresh / "dns-rollback.json") == "{\"saved\":true}\n",
          "DNS rollback bytes changed during migration");
    check(read_text(fresh / "dns-operations" /
                    "request-0123456789abcdef0123456789abcdef.json") ==
              "{\"operation\":\"flush_dns\"}\n",
          "DNS operation data was not migrated");
    check(!fs::exists(fresh / "mnm.db.lock"), "transient lock file was migrated");
    check(!fs::exists(fresh / ".mobin-write-probe-1"), "transient probe file was migrated");
    check(!fs::exists(fresh / "mnm.db-wal") && !fs::exists(fresh / "mnm.db-shm"),
          "raw WAL/SHM sidecars were copied into the new folder");
    check(integrity_check(fresh / "mnm.db") == "ok",
          "migrated SQLite database failed integrity_check");
    check(query_note(fresh / "mnm.db", 100) == "pending-wal-row",
          "pending WAL row was lost during migration");

    const GuiSettingsLoadResult loaded = load_gui_settings(fresh / "gui-settings.cfg");
    check(loaded.valid && loaded.legacy_version && loaded.source_version == 1 &&
              loaded.settings.interval.count() == 1500 &&
              loaded.settings.timeout.count() == 1200 && loaded.settings.visual_enabled == false,
          "migrated legacy v1 settings did not load correctly");

    const std::string status = read_text(fresh / "migration-status.txt");
    check(status.find("status=migrated") != std::string::npos,
          "migration status was not recorded");
    check(status.find("pending-wal-row") == std::string::npos &&
              status.find("interval_ms") == std::string::npos,
          "migration status leaked user data");

    const std::string db_after = read_text(fresh / "mnm.db");
    const std::string settings_after = read_text(fresh / "gui-settings.cfg");
    const DataMigrationResult second = migrate_legacy_data_directory(legacy, fresh);
    check(second.status == DataMigrationStatus::AlreadyPresent && !second.migrated,
          "second migration was not a no-op");
    check(read_text(fresh / "mnm.db") == db_after &&
              read_text(fresh / "gui-settings.cfg") == settings_after,
          "idempotent retry modified migrated files");
    check(fs::exists(legacy_db) && read_text(legacy / "gui-settings.cfg") == v1_settings,
          "idempotent retry modified the legacy source");
    sqlite3_close(writer);
}

void test_fresh_install_and_existing_destination() {
    Scratch scratch;
    const fs::path legacy = scratch.dir / "local" / "MOBIN Network Monitor" / "data";
    const fs::path fresh = scratch.dir / "local" / "No2Rage";
    DataMigrationResult result = migrate_legacy_data_directory(legacy, fresh);
    check(result.status == DataMigrationStatus::NoLegacyData && !result.migrated,
          "fresh install without legacy data reported migration");
    check(!fs::exists(fresh), "fresh install created data during migration");
    check(result.message.empty(), "no-legacy result should not carry an error");

    // Empty legacy directory is not user data.
    fs::create_directories(legacy);
    result = migrate_legacy_data_directory(legacy, fresh);
    check(result.status == DataMigrationStatus::NoLegacyData && !fs::exists(fresh),
          "empty legacy directory should not be migrated");

    // Existing destination data is never overwritten or mixed with legacy data.
    write_text(legacy / "gui-settings.cfg", "legacy settings\n");
    write_text(legacy / "dns-catalog.json", "legacy catalog\n");
    write_text(fresh / "gui-settings.cfg", "existing new settings\n");
    result = migrate_legacy_data_directory(legacy, fresh);
    check(result.status == DataMigrationStatus::AlreadyPresent && !result.migrated,
          "migration did not stop when the new directory already had data");
    check(read_text(fresh / "gui-settings.cfg") == "existing new settings\n",
          "existing new settings were overwritten");
    check(!fs::exists(fresh / "dns-catalog.json"),
          "legacy files were mixed into existing new data");
    check(read_text(legacy / "gui-settings.cfg") == "legacy settings\n",
          "legacy source changed when new data already existed");
    check(!fs::exists(fresh / "migration-status.txt"),
          "existing data directory gained a migration status file");
}

void test_failure_preserves_source_and_allows_retry() {
    Scratch scratch;
    const fs::path legacy = scratch.dir / "local" / "MOBIN Network Monitor" / "data";
    const fs::path fresh = scratch.dir / "local" / "No2Rage";
    write_text(legacy / "gui-settings.cfg", "version=4\ninterval_ms=1000\n");
    write_text(legacy / "mnm.db", "this is not a valid sqlite database");
    DataMigrationResult result = migrate_legacy_data_directory(legacy, fresh);
    check(result.status == DataMigrationStatus::Failed && !result.migrated,
          "corrupt legacy database was not reported as a failure");
    check(!result.message.empty(), "migration failure did not include a message");
    check(!fs::exists(fresh), "failed migration committed partial data");
    check(fs::exists(legacy / "mnm.db") && fs::exists(legacy / "gui-settings.cfg"),
          "failed migration removed legacy data");
    check(read_text(legacy / "mnm.db") == "this is not a valid sqlite database",
          "failed migration modified the legacy database");

    // Fix the legacy database and retry in the same location.
    std::error_code ec;
    fs::remove(legacy / "mnm.db", ec);
    sqlite3* writer = open_wal_writer(legacy / "mnm.db");
    result = migrate_legacy_data_directory(legacy, fresh);
    check(result.status == DataMigrationStatus::Migrated && result.migrated,
          "retry after a failed migration did not succeed");
    check(query_note(fresh / "mnm.db", 100) == "pending-wal-row",
          "retry migration lost the WAL row");
    sqlite3_close(writer);

    // A stale failed status marker in an otherwise empty new directory does
    // not block a later migration.
    Scratch scratch2;
    const fs::path legacy2 = scratch2.dir / "legacy";
    const fs::path fresh2 = scratch2.dir / "No2Rage";
    write_text(legacy2 / "dns-catalog.json", "{\"ok\":true}\n");
    write_text(fresh2 / "migration-status.txt", "status=failed\nfrom=MOBIN Network Monitor\n");
    result = migrate_legacy_data_directory(legacy2, fresh2);
    check(result.status == DataMigrationStatus::Migrated && result.migrated,
          "empty new directory with a stale status record blocked migration");
    check(read_text(fresh2 / "dns-catalog.json") == "{\"ok\":true}\n",
          "migration after stale status did not copy data");
    check(read_text(fresh2 / "migration-status.txt").find("status=migrated") !=
              std::string::npos,
          "successful retry did not update status");
}

void test_resolve_fallback_migrates_legacy_local_app_data() {
    Scratch scratch;
    const fs::path blocked_exe = scratch.dir / "blocked-exe";
    write_text(blocked_exe, "not a directory");
    const fs::path local = scratch.dir / "LocalAppData";
    const fs::path legacy = local / "MOBIN Network Monitor" / "data";
    write_text(legacy / "gui-settings.cfg",
               "version=4\ninterval_ms=1000\ntimeout_ms=1000\nsound_enabled=1\n"
               "visual_enabled=1\ntheme=light\n");
    write_text(legacy / "dns-catalog.json", "legacy catalog\n");
    const GuiDataDirectory resolved =
        resolve_standalone_gui_data_directory(blocked_exe, local);
    check(resolved.fallback_used, "unwritable executable directory did not use fallback");
    check(resolved.path == local / "No2Rage",
          "fallback did not use the new No2Rage LocalAppData folder");
    check(resolved.migration_performed && !resolved.migration_failed,
          "fallback resolution did not migrate legacy data");
    check(fs::exists(resolved.path / "dns-catalog.json"),
          "legacy DNS catalog missing after fallback migration");
    const GuiSettingsLoadResult loaded = load_gui_settings(resolved.path / "gui-settings.cfg");
    check(loaded.valid && loaded.source_version == 4 && loaded.settings.theme == GuiTheme::Light,
          "migrated settings did not load through fallback resolution");
    check(fs::exists(legacy / "dns-catalog.json"),
          "fallback migration removed the legacy source");
    const GuiDataDirectory second =
        resolve_standalone_gui_data_directory(blocked_exe, local);
    check(!second.migration_performed && !second.migration_failed,
          "second fallback resolution repeated migration");
}
}  // namespace

int main() {
    try {
        current_test = "migrates_wal_database_and_preserves_source";
        test_migrates_wal_database_and_preserves_source();
        current_test = "fresh_install_and_existing_destination";
        test_fresh_install_and_existing_destination();
        current_test = "failure_preserves_source_and_allows_retry";
        test_failure_preserves_source_and_allows_retry();
        current_test = "resolve_fallback_migrates_legacy_local_app_data";
        test_resolve_fallback_migrates_legacy_local_app_data();
        std::cout << "data migration tests passed\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "FAILED [" << current_test << "]: " << exception.what() << '\n';
        return 1;
    }
}
