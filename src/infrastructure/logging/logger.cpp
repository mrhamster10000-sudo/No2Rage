#include "mnm/infrastructure/logging/logger.hpp"

#include <chrono>
#include <format>
#include <system_error>

namespace mnm {
namespace {
std::string_view label(LogLevel level) {
    switch (level) {
    case LogLevel::debug: return "DEBUG";
    case LogLevel::info: return "INFO";
    case LogLevel::warning: return "WARNING";
    case LogLevel::error: return "ERROR";
    }
    return "UNKNOWN";
}

std::string entry(LogLevel level, std::string_view message) {
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    return std::format("{:%FT%T}Z [{}] {}\n", now, label(level), message);
}
}

Logger::Logger(std::ostream& console, const std::filesystem::path& file_path) : console_(console) {
    std::error_code error;
    if (file_path.has_parent_path()) {
        std::filesystem::create_directories(file_path.parent_path(), error);
    }
    if (!error) {
        file_.open(file_path, std::ios::app);
    }
    if (!file_.is_open()) {
        console_ << entry(LogLevel::warning, "File logging unavailable; using console only: " + file_path.string());
    }
}

void Logger::log(LogLevel level, std::string_view message) {
    std::lock_guard lock(mutex_);
    const auto line = entry(level, message);
    console_ << line;
    if (file_.is_open()) {
        file_ << line << std::flush;
        if (!file_) {
            file_.close();
            console_ << entry(LogLevel::warning, "Log write failed; using console only.");
        }
    }
}
}
