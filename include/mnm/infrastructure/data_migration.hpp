#pragma once

#include <cstddef>
#include <filesystem>
#include <string>

namespace mnm {

enum class DataMigrationStatus {
    NoLegacyData,
    AlreadyPresent,
    Migrated,
    Failed,
};

struct DataMigrationResult {
    DataMigrationStatus status = DataMigrationStatus::NoLegacyData;
    bool migrated = false;
    bool sqlite_backed_up = false;
    std::size_t files_migrated = 0;
    std::string message;
};

// Safely migrates persistent user data from a legacy application data
// directory into a new directory. The new directory is only populated when it
// does not already contain user data. Files are staged and verified (SQLite
// databases through the SQLite backup API with integrity_check) before being
// committed without overwriting anything. The legacy directory is never
// modified or deleted. The operation is idempotent and safe to retry.
[[nodiscard]] DataMigrationResult migrate_legacy_data_directory(
    const std::filesystem::path& legacy_directory,
    const std::filesystem::path& new_directory);

}  // namespace mnm
