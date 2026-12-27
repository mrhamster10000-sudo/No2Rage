#include "mnm/app/monitoring_display.hpp"
#include "mnm/app/monitoring_statistics.hpp"

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace {
using namespace mnm;
using namespace std::chrono_literals;

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

ProbeResult success(std::string id, std::chrono::milliseconds latency) {
    return ProbeResult{std::move(id), ProbeStatus::Success, latency};
}

ProbeResult timeout(std::string id) {
    return ProbeResult{std::move(id), ProbeStatus::Timeout};
}

ProbeResult error(std::string id) {
    return ProbeResult{std::move(id), ProbeStatus::Error, {}, std::make_error_code(std::errc::io_error)};
}

ProbeResult cancelled(std::string id) {
    return ProbeResult{std::move(id), ProbeStatus::Cancelled};
}

// Returns the first line containing the given marker, or an empty string.
std::string line_with(const std::string& text, const std::string& marker) {
    const auto start = text.find(marker);
    if (start == std::string::npos) return {};
    const auto begin = text.rfind('\n', start);
    const auto first = begin == std::string::npos ? 0 : begin + 1;
    const auto end = text.find('\n', start);
    return text.substr(first, end == std::string::npos ? std::string::npos : end - first);
}

void test_connection_status_transitions() {
    TargetMonitoringStatistics statistics;
    check(connection_status(statistics) == ConnectionStatus::Pending, "zero attempts must be pending");
    check(connection_status_name(ConnectionStatus::Pending) == "Pending", "pending label mismatch");

    MonitoringStatistics totals;
    totals.record("a", success("a", 4ms));
    auto snapshot = totals.snapshot("a");
    check(connection_status(snapshot) == ConnectionStatus::Online, "success must be online");
    check(connection_status_name(ConnectionStatus::Online) == "Online", "online label mismatch");

    totals.record("a", timeout("a"));
    snapshot = totals.snapshot("a");
    check(connection_status(snapshot) == ConnectionStatus::Offline, "timeout must be offline");
    check(connection_status_name(ConnectionStatus::Offline) == "Offline", "offline label mismatch");

    totals.record("a", error("a"));
    snapshot = totals.snapshot("a");
    check(connection_status(snapshot) == ConnectionStatus::Offline, "error must stay offline");

    totals.record("a", cancelled("a"));
    snapshot = totals.snapshot("a");
    check(connection_status(snapshot) == ConnectionStatus::Offline, "cancelled probe must not change status");

    totals.record("a", success("a", 6ms));
    snapshot = totals.snapshot("a");
    check(connection_status(snapshot) == ConnectionStatus::Online, "recovery must be online");
}

void test_table_formatting_and_metrics() {
    const std::vector<Target> targets{
        {"a", "Alpha", "192.0.2.1", true, 100ms},
        {"b", "Beta", "192.0.2.2", true, 100ms},
        {"off", "Disabled", "192.0.2.3", false, 100ms},
        {"c", "Gamma", "192.0.2.4", true, 100ms},
    };
    MonitoringStatistics statistics;
    statistics.record("a", success("a", 10ms));
    statistics.record("a", success("a", 20ms));
    statistics.record("a", timeout("a"));
    statistics.record("a", error("a"));
    statistics.record("a", cancelled("a"));
    statistics.record("b", timeout("b"));
    statistics.record("b", success("b", 5ms));

    const auto text = format_live_statistics(targets, statistics);
    check(text.rfind("Live statistics:\n", 0) == 0, "statistics title missing");
    const auto header = line_with(text, "Packet Loss %");
    check(header.find("Target") != std::string::npos && header.find("Status") != std::string::npos &&
              header.find("Sent") != std::string::npos && header.find("Received") != std::string::npos &&
              header.find("Min / Avg / Max latency (ms)") != std::string::npos &&
              header.find("Consecutive failures") != std::string::npos,
          "statistics header missing a required column");

    const auto alpha = line_with(text, "Alpha (a) 192.0.2.1");
    check(alpha.find("Offline") != std::string::npos, "alpha status mismatch");
    check(alpha.find("4") != std::string::npos && alpha.find("2") != std::string::npos,
          "alpha sent/received mismatch");
    check(alpha.find("50.00%") != std::string::npos, "alpha packet loss mismatch");
    check(alpha.find("10.00 / 15.00 / 20.00") != std::string::npos, "alpha latency summary mismatch");
    check(alpha.ends_with(" 2"), "alpha consecutive failures mismatch");

    const auto beta = line_with(text, "Beta (b) 192.0.2.2");
    check(beta.find("Online") != std::string::npos, "beta status mismatch");
    check(beta.find("50.00%") != std::string::npos && beta.find("5.00 / 5.00 / 5.00") != std::string::npos,
          "beta statistics mismatch");
    check(beta.ends_with(" 0"), "beta consecutive failures mismatch");

    const auto gamma = line_with(text, "Gamma (c) 192.0.2.4");
    check(gamma.find("Pending") != std::string::npos, "gamma status mismatch");
    check(gamma.find("0.00%") != std::string::npos && gamma.find("- / - / -") != std::string::npos,
          "gamma pending values mismatch");
    check(gamma.ends_with(" 0"), "gamma consecutive failures mismatch");

    check(text.find("Disabled") == std::string::npos && text.find("192.0.2.3") == std::string::npos,
          "disabled target must not be displayed");
    check(text.find("Alpha") < text.find("Beta") && text.find("Beta") < text.find("Gamma"),
          "targets must retain manager order");
}

void test_failure_only_and_all_loss_formatting() {
    const std::vector<Target> targets{
        {"down", "Down", "198.51.100.1", true, 100ms},
    };
    MonitoringStatistics statistics;
    statistics.record("down", timeout("down"));
    statistics.record("down", error("down"));
    statistics.record("down", error("down"));

    const auto text = format_live_statistics(targets, statistics);
    const auto line = line_with(text, "Down (down) 198.51.100.1");
    check(line.find("Offline") != std::string::npos, "failure-only status mismatch");
    check(line.find("100.00%") != std::string::npos, "failure-only packet loss mismatch");
    check(line.find("- / - / -") != std::string::npos, "failure-only latency must be dashes");
    check(line.ends_with(" 3"), "consecutive failures mismatch");
}

void test_no_enabled_targets() {
    const std::vector<Target> targets{
        {"off", "Disabled", "192.0.2.3", false, 100ms},
    };
    MonitoringStatistics statistics;
    const auto text = format_live_statistics(targets, statistics);
    check(text == "Live statistics:\n(no enabled targets)\n", "empty target list formatting mismatch");
}
}

int main() {
    try {
        test_connection_status_transitions();
        test_table_formatting_and_metrics();
        test_failure_only_and_all_loss_formatting();
        test_no_enabled_targets();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
