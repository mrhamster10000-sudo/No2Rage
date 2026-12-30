#include "mnm/infrastructure/data_migration.hpp"

#include <sqlite3.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <system_error>
#include <vector>

namespace mnm {
namespace {
constexpr wchar_t kStatusFileName[] = L"migration-status.txt";
constexpr wchar_t kLegacySourceLabel[] = L"MOBIN Network Monitor";

bool same_filename(const std::filesystem::path& path, const wchar_t* name) {
    return path.filename().native() == name;
}

bool is_database_main(const std::filesystem::path& path) {
    return same_filename(path, L"mnm.db");
}

bool is_database_sidecar(const std::filesystem::path& path) {
    return same_filename(path, L"mnm.db-wal") || same_filename(path, L"mnm.db-shm") ||
           same_filename(path, L"mnm.db-journal");
}

bool is_transient_top_level(const std::filesystem::path& path) {
    const std::wstring name = path.filename().native();
    return name == L"mnm.db.lock" || name == kStatusFileName ||
           name.rfind(L".mobin-write-probe-", 0) == 0 ||
           name == L"gui-settings.cfg.tmp" || name == L"migration-status.txt.tmp";
}

std::string utf8_path(const std::filesystem::path& path) {
    const std::u8string bytes = path.u8string();
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

std::string system_error_text(const std::error_code& ec) {
    return ec.message().empty() ? "unknown file system error" : ec.message();
}

bool read_entire_file(const std::filesystem::path& path, std::vector<char>& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return static_cast<bool>(in) || in.eof();
}

bool files_identical(const std::filesystem::path& left, const std::filesystem::path& right,
                     std::string& error) {
    std::error_code ec;
    const auto left_size = std::filesystem::file_size(left, ec);
    if (ec) {
        error = "Could not inspect staged file size: " + system_error_text(ec);
        return false;
    }
    const auto right_size = std::filesystem::file_size(right, ec);
    if (ec || left_size != right_size) {
        error = "Staged file size verification failed.";
        return false;
    }
    std::ifstream a(left, std::ios::binary);
    std::ifstream b(right, std::ios::binary);
    if (!a || !b) {
        error = "Could not open files for verification.";
        return false;
    }
    std::array<char, 65536> buffer_a{};
    std::array<char, 65536> buffer_b{};
    for (;;) {
        a.read(buffer_a.data(), static_cast<std::streamsize>(buffer_a.size()));
        b.read(buffer_b.data(), static_cast<std::streamsize>(buffer_b.size()));
        const std::streamsize read_a = a.gcount();
        const std::streamsize read_b = b.gcount();
        if (read_a != read_b) {
            error = "Staged file content differs from the original.";
            return false;
        }
        if (read_a == 0) break;
        if (!std::equal(buffer_a.begin(), buffer_a.begin() + read_a, buffer_b.begin())) {
            error = "Staged file content differs from the original.";
            return false;
        }
    }
    return true;
}

bool copy_file_verified(const std::filesystem::path& source, const std::filesystem::path& target,
                        std::string& error) {
    std::error_code ec;
    std::filesystem::create_directories(target.parent_path(), ec);
    if (ec) {
        error = "Could not create a staging folder: " + system_error_text(ec);
        return false;
    }
    if (!std::filesystem::copy_file(source, target, std::filesystem::copy_options::none, ec) || ec) {
        error = "Could not copy '" + utf8_path(source.filename()) + "': " +
                system_error_text(ec);
        return false;
    }
    return files_identical(source, target, error);
}

bool directory_has_any_entry(const std::filesystem::path& directory, bool& has_entry,
                             std::string& error) {
    has_entry = false;
    std::error_code ec;
    std::filesystem::directory_iterator it(directory, ec);
    if (ec) {
        error = "Could not inspect directory: " + system_error_text(ec);
        return false;
    }
    for (std::filesystem::directory_iterator end; it != end; it.increment(ec)) {
        if (ec) {
            error = "Could not inspect directory: " + system_error_text(ec);
            return false;
        }
        if (same_filename(it->path(), kStatusFileName)) continue;
        has_entry = true;
        return true;
    }
    if (ec) {
        error = "Could not inspect directory: " + system_error_text(ec);
        return false;
    }
    return true;
}

bool legacy_contains_data(const std::filesystem::path& legacy, bool& has_data, std::string& error) {
    has_data = false;
    std::error_code ec;
    std::filesystem::directory_iterator it(legacy, ec);
    if (ec) {
        error = "Could not inspect the legacy data directory: " + system_error_text(ec);
        return false;
    }
    for (std::filesystem::directory_iterator end; it != end; it.increment(ec)) {
        if (ec) {
            error = "Could not inspect the legacy data directory: " + system_error_text(ec);
            return false;
        }
        if (is_transient_top_level(it->path())) continue;
        has_data = true;
        return true;
    }
    if (ec) {
        error = "Could not inspect the legacy data directory: " + system_error_text(ec);
        return false;
    }
    return true;
}

bool path_exists_no_follow(const std::filesystem::path& path, bool& exists, std::string& error) {
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
        error = "Could not inspect a file path: " + system_error_text(ec);
        return false;
    }
    exists = !ec && std::filesystem::exists(status);
    return true;
}

bool make_staging_directory(const std::filesystem::path& new_directory,
                            std::filesystem::path& staging, std::string& error) {
    std::filesystem::path parent = new_directory.parent_path();
    if (parent.empty()) parent = L".";
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    if (ec) {
        error = "Could not prepare the migration staging location: " + system_error_text(ec);
        return false;
    }
#ifdef _WIN32
    const auto pid = static_cast<unsigned long>(GetCurrentProcessId());
    const auto tick = static_cast<unsigned long long>(GetTickCount64());
#else
    const auto pid = 0ul;
    const auto tick = static_cast<unsigned long long>(
        std::chrono::steady_clock::now().time_since_epoch().count());
#endif
    static std::atomic<unsigned> counter{0};
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
        const std::wstring name = L".no2rage-migration-" + std::to_wstring(pid) + L"-" +
                                  std::to_wstring(tick) + L"-" +
                                  std::to_wstring(++counter);
        staging = parent / name;
        if (std::filesystem::create_directory(staging, ec)) return true;
        if (ec && ec != std::errc::file_exists) {
            error = "Could not create the migration staging directory: " + system_error_text(ec);
            return false;
        }
    }
    error = "Could not allocate a unique migration staging directory.";
    return false;
}

bool move_without_replace(const std::filesystem::path& source, const std::filesystem::path& target,
                          std::string& error) {
#ifdef _WIN32
    if (!MoveFileExW(source.c_str(), target.c_str(), 0)) {
        const DWORD code = GetLastError();
        if (code == ERROR_ALREADY_EXISTS || code == ERROR_FILE_EXISTS) {
            error = "Refusing to overwrite an existing item in the new data directory.";
        } else {
            error = "Could not commit migrated data: " +
                    std::error_code(static_cast<int>(code), std::system_category()).message();
        }
        return false;
    }
    return true;
#else
    std::error_code ec;
    if (std::filesystem::exists(target, ec) || ec) {
        error = "Refusing to overwrite an existing item in the new data directory.";
        return false;
    }
    std::filesystem::rename(source, target, ec);
    if (ec) {
        error = "Could not commit migrated data: " + system_error_text(ec);
        return false;
    }
    return true;
#endif
}

bool sqlite_integrity_ok(const std::filesystem::path& database, std::string& error) {
    sqlite3* db = nullptr;
    const std::string wide_path = utf8_path(database);
    int rc = sqlite3_open_v2(wide_path.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr);
    if (rc != SQLITE_OK) {
        error = "Could not reopen the migrated SQLite database for verification: " +
                std::string(db ? sqlite3_errmsg(db) : "out of memory");
        if (db) sqlite3_close(db);
        return false;
    }
    sqlite3_stmt* statement = nullptr;
    rc = sqlite3_prepare_v2(db, "PRAGMA integrity_check", -1, &statement, nullptr);
    bool ok = false;
    if (rc == SQLITE_OK && statement) {
        rc = sqlite3_step(statement);
        if (rc == SQLITE_ROW) {
            const unsigned char* text = sqlite3_column_text(statement, 0);
            ok = text && std::string(reinterpret_cast<const char*>(text)) == "ok";
            rc = sqlite3_step(statement);
            if (ok && rc != SQLITE_DONE) ok = false;
        }
    }
    if (!ok) error = "The copied SQLite database failed integrity_check.";
    if (statement) sqlite3_finalize(statement);
    // Checkpoint and close cleanly so no pending WAL needs to be migrated.
    (void)sqlite3_exec(db, "PRAGMA wal_checkpoint(TRUNCATE)", nullptr, nullptr, nullptr);
    sqlite3_close(db);
    std::error_code ignored;
    std::filesystem::remove(database.parent_path() / L"mnm.db-wal", ignored);
    std::filesystem::remove(database.parent_path() / L"mnm.db-shm", ignored);
    std::filesystem::remove(database.parent_path() / L"mnm.db-journal", ignored);
    return ok;
}

bool backup_legacy_sqlite(const std::filesystem::path& legacy_database,
                          const std::filesystem::path& staging_directory,
                          const std::filesystem::path& destination_database, std::string& error) {
    const std::filesystem::path snapshot_directory = staging_directory / L".sqlite-snapshot";
    std::error_code ec;
    std::filesystem::create_directories(snapshot_directory, ec);
    if (ec) {
        error = "Could not create the SQLite snapshot folder: " + system_error_text(ec);
        return false;
    }
    const std::filesystem::path snapshot_database = snapshot_directory / L"mnm.db";
    const std::array<const wchar_t*, 4> database_files{
        L"mnm.db", L"mnm.db-wal", L"mnm.db-shm", L"mnm.db-journal"};
    for (const wchar_t* name : database_files) {
        const std::filesystem::path source = legacy_database.parent_path() / name;
        const std::filesystem::path target = snapshot_directory / name;
        bool exists = false;
        if (!path_exists_no_follow(source, exists, error)) {
            std::filesystem::remove_all(snapshot_directory, ec);
            return false;
        }
        if (!exists) continue;
        if (!std::filesystem::copy_file(source, target, std::filesystem::copy_options::none, ec) ||
            ec) {
            error = "Could not snapshot the legacy SQLite database: " + system_error_text(ec);
            std::filesystem::remove_all(snapshot_directory, ec);
            return false;
        }
    }

    sqlite3* source = nullptr;
    sqlite3* destination = nullptr;
    const std::string source_path = utf8_path(snapshot_database);
    const std::string destination_path = utf8_path(destination_database);
    bool ok = false;
    int rc = sqlite3_open_v2(source_path.c_str(), &source, SQLITE_OPEN_READWRITE, nullptr);
    if (rc != SQLITE_OK) {
        error = "Could not open the legacy SQLite snapshot: " +
                std::string(source ? sqlite3_errmsg(source) : "out of memory");
    } else {
        rc = sqlite3_open_v2(destination_path.c_str(), &destination,
                             SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
        if (rc != SQLITE_OK) {
            error = "Could not create the migrated SQLite database: " +
                    std::string(destination ? sqlite3_errmsg(destination) : "out of memory");
        } else {
            sqlite3_backup* backup = sqlite3_backup_init(destination, "main", source, "main");
            if (!backup) {
                error = "Could not start the SQLite backup: " +
                        std::string(sqlite3_errmsg(destination));
            } else {
                int step_rc = SQLITE_OK;
                do {
                    step_rc = sqlite3_backup_step(backup, 256);
                    if (step_rc == SQLITE_BUSY || step_rc == SQLITE_LOCKED) sqlite3_sleep(10);
                } while (step_rc == SQLITE_OK || step_rc == SQLITE_BUSY ||
                         step_rc == SQLITE_LOCKED);
                const int finish_rc = sqlite3_backup_finish(backup);
                if (step_rc == SQLITE_DONE && finish_rc == SQLITE_OK) {
                    ok = true;
                } else {
                    error = "SQLite backup failed: " +
                            std::string(sqlite3_errmsg(destination));
                }
            }
        }
    }
    if (destination) sqlite3_close(destination);
    if (source) sqlite3_close(source);
    std::filesystem::remove_all(snapshot_directory, ec);
    if (ok) ok = sqlite_integrity_ok(destination_database, error);
    return ok;
}

bool copy_legacy_tree(const std::filesystem::path& legacy,
                      const std::filesystem::path& staging, std::size_t& files_copied,
                      bool& had_database, bool& sqlite_backed_up, std::string& error) {
    files_copied = 0;
    had_database = false;
    sqlite_backed_up = false;
    std::error_code ec;
    std::filesystem::create_directories(staging, ec);
    if (ec) {
        error = "Could not create the staging data directory: " + system_error_text(ec);
        return false;
    }

    for (std::filesystem::directory_iterator root(legacy, ec), end; !ec && root != end;
         root.increment(ec)) {
        const std::filesystem::path source = root->path();
        const std::filesystem::path name = source.filename();
        if (is_transient_top_level(source)) continue;
        if (is_database_main(source)) {
            had_database = true;
            continue;
        }
        if (is_database_sidecar(source)) continue;
        const std::filesystem::file_status status = root->symlink_status(ec);
        if (ec) {
            error = "Could not inspect a legacy data item: " + system_error_text(ec);
            return false;
        }
        if (std::filesystem::is_symlink(status)) {
            error = "The legacy data directory contains a symbolic link ('" +
                    utf8_path(name) + "'), which is not migrated automatically.";
            return false;
        }
        if (std::filesystem::is_regular_file(status)) {
            if (!copy_file_verified(source, staging / name, error)) return false;
            ++files_copied;
        } else if (std::filesystem::is_directory(status)) {
            const std::filesystem::path target_root = staging / name;
            std::filesystem::create_directories(target_root, ec);
            if (ec) {
                error = "Could not create a staging directory: " + system_error_text(ec);
                return false;
            }
            for (std::filesystem::recursive_directory_iterator nested(
                     source, std::filesystem::directory_options::none, ec),
                 nested_end;
                 !ec && nested != nested_end; nested.increment(ec)) {
                const std::filesystem::file_status nested_status = nested->symlink_status(ec);
                if (ec) {
                    error = "Could not inspect a legacy data item: " + system_error_text(ec);
                    return false;
                }
                if (std::filesystem::is_symlink(nested_status)) {
                    error = "The legacy data directory contains a symbolic link, which is not "
                            "migrated automatically.";
                    return false;
                }
                const std::filesystem::path relative =
                    std::filesystem::relative(nested->path(), legacy, ec);
                if (ec) {
                    error = "Could not resolve a legacy data path: " + system_error_text(ec);
                    return false;
                }
                const std::filesystem::path target = staging / relative;
                if (std::filesystem::is_directory(nested_status)) {
                    std::filesystem::create_directories(target, ec);
                    if (ec) {
                        error = "Could not create a staging directory: " + system_error_text(ec);
                        return false;
                    }
                } else if (std::filesystem::is_regular_file(nested_status)) {
                    if (!copy_file_verified(nested->path(), target, error)) return false;
                    ++files_copied;
                }
            }
        }
    }
    if (ec) {
        error = "Could not read the legacy data directory: " + system_error_text(ec);
        return false;
    }
    if (had_database) {
        const std::filesystem::path legacy_database = legacy / L"mnm.db";
        std::filesystem::path destination_database = staging / L"mnm.db";
        if (!backup_legacy_sqlite(legacy_database, staging, destination_database, error)) {
            return false;
        }
        sqlite_backed_up = true;
        ++files_copied;
    }
    return true;
}

void write_status_file(const std::filesystem::path& directory, bool success, std::size_t files,
                       bool sqlite_backed_up) {
    std::error_code ec;
    if (!std::filesystem::is_directory(directory, ec) || ec) return;
    std::string text = success ? "status=migrated\n" : "status=failed\n";
    text += "from=MOBIN Network Monitor\n";
    if (success) {
        text += "files=" + std::to_string(files) + "\n";
        text += std::string("sqlite_backup=") + (sqlite_backed_up ? "ok" : "none") + "\n";
    }
    const std::filesystem::path status_path = directory / kStatusFileName;
    const std::filesystem::path temporary = directory / L"migration-status.txt.tmp";
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (!out) return;
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!out) {
            out.close();
            std::filesystem::remove(temporary, ec);
            return;
        }
    }
#ifdef _WIN32
    if (!MoveFileExW(temporary.c_str(), status_path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::filesystem::remove(temporary, ec);
    }
#else
    std::filesystem::rename(temporary, status_path, ec);
    if (ec) std::filesystem::remove(temporary, ec);
#endif
}

bool commit_staged_tree(const std::filesystem::path& staging,
                        const std::filesystem::path& new_directory, bool new_directory_existed,
                        std::string& error) {
    if (!new_directory_existed) {
        return move_without_replace(staging, new_directory, error);
    }
    std::vector<std::filesystem::path> moved;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(staging, ec), end; !ec && it != end;
         it.increment(ec)) {
        const std::filesystem::path source = it->path();
        const std::filesystem::path target = new_directory / source.filename();
        bool exists = false;
        if (!path_exists_no_follow(target, exists, error)) {
            error = "Could not verify the new data directory before committing.";
            break;
        }
        if (exists) {
            error = "Refusing to overwrite an existing item in the new data directory.";
            break;
        }
        if (!move_without_replace(source, target, error)) break;
        moved.push_back(target);
    }
    if (ec) {
        error = "Could not read the migration staging directory: " + system_error_text(ec);
    }
    if (!error.empty()) {
        for (auto it = moved.rbegin(); it != moved.rend(); ++it) {
            std::error_code ignored;
            std::filesystem::remove_all(*it, ignored);
        }
        return false;
    }
    std::filesystem::remove_all(staging, ec);
    return true;
}
}  // namespace

DataMigrationResult migrate_legacy_data_directory(
    const std::filesystem::path& legacy_directory,
    const std::filesystem::path& new_directory) {
    DataMigrationResult result;
    if (legacy_directory.empty() || new_directory.empty()) {
        result.status = DataMigrationStatus::Failed;
        result.message = "Data migration could not start because a data directory path is empty.";
        return result;
    }

    std::string error;
    bool legacy_exists = false;
    if (!path_exists_no_follow(legacy_directory, legacy_exists, error)) {
        result.status = DataMigrationStatus::Failed;
        result.message = "Could not inspect the legacy data directory: " + error;
        return result;
    }
    if (!legacy_exists) {
        result.status = DataMigrationStatus::NoLegacyData;
        return result;
    }
    std::error_code ec;
    if (!std::filesystem::is_directory(legacy_directory, ec) || ec) {
        result.status = DataMigrationStatus::Failed;
        result.message = "The legacy data location exists but is not a directory; it was left "
                         "untouched.";
        return result;
    }
    bool legacy_has_data = false;
    if (!legacy_contains_data(legacy_directory, legacy_has_data, error)) {
        result.status = DataMigrationStatus::Failed;
        result.message = "Could not read the legacy data directory: " + error;
        return result;
    }
    if (!legacy_has_data) {
        result.status = DataMigrationStatus::NoLegacyData;
        return result;
    }

    bool new_exists = false;
    if (!path_exists_no_follow(new_directory, new_exists, error)) {
        result.status = DataMigrationStatus::Failed;
        result.message = "Could not inspect the new data directory: " + error;
        return result;
    }
    if (new_exists) {
        if (!std::filesystem::is_directory(new_directory, ec) || ec) {
            result.status = DataMigrationStatus::Failed;
            result.message =
                "The new data location already exists but is not a directory; no data was "
                "migrated and the original data was left unchanged.";
            return result;
        }
        bool has_existing = false;
        if (!directory_has_any_entry(new_directory, has_existing, error)) {
            result.status = DataMigrationStatus::Failed;
            result.message = "Could not inspect the new data directory: " + error;
            return result;
        }
        if (has_existing) {
            result.status = DataMigrationStatus::AlreadyPresent;
            result.message =
                "The new data directory already contains user data; legacy data was not copied.";
            return result;
        }
    }

    std::filesystem::path staging;
    if (!make_staging_directory(new_directory, staging, error)) {
        result.status = DataMigrationStatus::Failed;
        result.message = error + " The original data was left unchanged.";
        return result;
    }

    std::size_t files_copied = 0;
    bool had_database = false;
    bool sqlite_backed_up = false;
    bool staged = false;
    try {
        staged = copy_legacy_tree(legacy_directory, staging, files_copied, had_database,
                                  sqlite_backed_up, error);
    } catch (const std::filesystem::filesystem_error& exception) {
        error = exception.code().message().empty() ? "file system error" : exception.code().message();
        staged = false;
    }
    if (!staged) {
        std::filesystem::remove_all(staging, ec);
        if (new_exists) write_status_file(new_directory, false, 0, false);
        result.status = DataMigrationStatus::Failed;
        result.message = "Existing user data could not be migrated: " + error +
                         " The original data was left unchanged and no new database was created.";
        return result;
    }

    if (!commit_staged_tree(staging, new_directory, new_exists, error)) {
        std::filesystem::remove_all(staging, ec);
        write_status_file(new_directory, false, 0, false);
        result.status = DataMigrationStatus::Failed;
        result.message = "Existing user data could not be moved into the new data directory: " +
                         error +
                         " The original data was left unchanged and no new database was created.";
        return result;
    }

    result.status = DataMigrationStatus::Migrated;
    result.migrated = true;
    result.sqlite_backed_up = sqlite_backed_up;
    result.files_migrated = files_copied;
    result.message = "Migrated " + std::to_string(files_copied) +
                     (files_copied == 1 ? " file" : " files") +
                     " of existing user data to the new No2Rage data folder.";
    write_status_file(new_directory, true, files_copied, sqlite_backed_up);
    return result;
}

}  // namespace mnm
