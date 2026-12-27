#pragma once

#include <filesystem>
#include <fstream>
#include <mutex>
#include <ostream>
#include <string_view>

namespace mnm {
enum class LogLevel { debug, info, warning, error };

class Logger {
public:
    // The caller owns console and must keep it alive for this logger's lifetime.
    Logger(std::ostream& console, const std::filesystem::path& file_path);
    void log(LogLevel level, std::string_view message);

private:
    std::ostream& console_;
    std::ofstream file_;
    std::mutex mutex_;
};
}
