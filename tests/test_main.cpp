#include "mnm/app/application.hpp"
#include "mnm/core/version_config.h"
#include "mnm/core/version.hpp"
#include "mnm/infrastructure/logging/logger.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
namespace fs = std::filesystem;
using namespace std::string_view_literals;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void test_version() {
    check(!mnm::version().empty(), "missing version");
    check(mnm::version() == MNM_APP_VERSION, "version does not match the generated project version");
}

void test_arguments() {
    auto expect = [](std::initializer_list<std::string_view> args, int status,
                     std::string_view output, std::string_view diagnostic) {
        std::ostringstream out, err;
        check(mnm::run_application({args.begin(), args.size()}, out, err) == status, "wrong exit code");
        auto matches = [](std::string_view text, std::string_view part) {
            return part.empty() ? text.empty() : text.find(part) != text.npos;
        };
        check(matches(out.str(), output), "unexpected stdout");
        check(matches(err.str(), diagnostic), "unexpected stderr");
    };
    expect({"--version"}, 0, mnm::version(), "");
    expect({"--help"}, 0, "[--help | --version]", "");
    expect({"--help", "--bad"}, 2, "", "--bad");
    expect({"--help", "--version"}, 2, "", "at most one");
}

// Only remove a directory this invocation actually created, even on assertion failure.
struct ScratchDirectory {
    fs::path path = "mnm-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    ScratchDirectory() { check(fs::create_directory(path), "could not reserve scratch directory"); }
    ~ScratchDirectory() { std::error_code ec; fs::remove_all(path, ec); }
};

void test_logger() {
    ScratchDirectory scratch;
    auto path = scratch.path / "nested" / "mnm.log";
    std::ostringstream console;
    {
        mnm::Logger logger(console, path);
        logger.log(mnm::LogLevel::debug, "first");
        logger.log(mnm::LogLevel::warning, "second");
        logger.log(mnm::LogLevel::error, "third");
        std::vector<std::jthread> workers;
        for (int i = 0; i < 8; ++i) {
            workers.emplace_back([&logger, i] { logger.log(mnm::LogLevel::info, std::to_string(i)); });
        }
    }
    {
        mnm::Logger reopened(console, path);
        reopened.log(mnm::LogLevel::info, "reopened");
    }
    std::ifstream file(path);
    std::string contents{std::istreambuf_iterator<char>(file), {}};
    check(contents == console.str(), "file did not match console across reopen");
    std::set<std::string> expected{"[DEBUG] first", "[WARNING] second", "[ERROR] third", "[INFO] reopened"};
    for (int i = 0; i < 8; ++i) expected.insert("[INFO] " + std::to_string(i));
    const std::regex timestamp(R"(^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ (.+)$)");
    std::istringstream lines(contents);
    for (std::string line; std::getline(lines, line);) {
        std::smatch match;
        check(std::regex_match(line, match, timestamp), "malformed timestamp or interleaved entry");
        check(expected.erase(match[1].str()) == 1, "duplicate or unexpected entry");
    }
    check(expected.empty(), "missing log entries");

    std::ostringstream fallback;
    mnm::Logger blocked(fallback, path / "child.log"); // parent is a regular file
    blocked.log(mnm::LogLevel::info, "still running");
    check(fallback.str().find("[WARNING]") != std::string::npos, "missing fallback warning");
    check(fallback.str().find("[INFO] still running") != std::string::npos, "lost console fallback");
}
}

int main(int argc, char* argv[]) {
    try {
        check(argc == 2, "expected test suite name");
        const std::string_view suite(argv[1]);
        if (suite == "version"sv) test_version();
        else if (suite == "arguments"sv) test_arguments();
        else if (suite == "logger"sv) test_logger();
        else throw std::runtime_error("unknown suite");
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "FAIL: " << ex.what() << '\n';
        return 1;
    }
}
