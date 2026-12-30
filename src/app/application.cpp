#include "mnm/app/application.hpp"
#include "mnm/app/alert_engine.hpp"
#include "mnm/app/diagnostics_engine.hpp"
#include "mnm/app/monitor.hpp"
#include "mnm/app/monitoring_display.hpp"
#include "mnm/app/quality_analysis.hpp"
#include "mnm/core/version.hpp"
#include "mnm/infrastructure/history_reader.hpp"
#include "mnm/infrastructure/instance_lock.hpp"
#include "mnm/infrastructure/logging/logger.hpp"
#include "mnm/infrastructure/sqlite_cycle_sink.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <ostream>
#include <string>
#include <string_view>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "mnm/app/probe_runner.hpp"
#include "mnm/infrastructure/windows_icmp_probe.hpp"
#else
#include <csignal>
#include <cstdio>
#include <thread>
#include <unistd.h>
#endif

namespace mnm {
#ifdef _WIN32
namespace {
std::atomic<HANDLE> g_ctrl_event{nullptr};

BOOL WINAPI console_ctrl_handler(DWORD type) {
    switch (type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        if (HANDLE event = g_ctrl_event.load(std::memory_order_acquire)) SetEvent(event);
        return TRUE;
    default:
        return FALSE;
    }
}

int run_probe(std::span<const std::string_view> args, std::ostream& out, std::ostream& err) {
    if (args.size() != 2 || args[1].empty()) {
        err << "Usage: No2Rage-cli --probe <IPv4-literal>\n";
        return 2;
    }
    const auto result = WindowsIcmpProbeSource{}.probe({std::string(args[1])});
    switch (result.status) {
    case ProbeStatus::Success:
        out << result.target << " Success " << std::chrono::duration<double, std::milli>(*result.latency).count() << " ms\n";
        return 0;
    case ProbeStatus::Timeout: err << result.target << " Timeout\n"; break;
    case ProbeStatus::Cancelled: err << result.target << " Cancelled\n"; break;
    case ProbeStatus::Error:
        err << result.target << " Error (" << result.error.value() << "): " << result.error.message() << '\n';
        break;
    }
    return 1;
}

int run_probe_all(const TargetManager& targets, std::span<const std::string_view> args, std::ostream& out, std::ostream& err) {
    if (args.size() != 1) {
        err << "Usage: No2Rage-cli --probe-all\n";
        return 2;
    }
    const auto outcomes = run_probes(targets, WindowsIcmpProbeSource{});
    int status = 0;
    for (const auto& outcome : outcomes) {
        const auto& result = outcome.result;
        const auto prefix = outcome.target.display_name + " (" + outcome.target.ipv4 + "): ";
        switch (result.status) {
        case ProbeStatus::Success:
            out << prefix << "Success "
                << std::chrono::duration<double, std::milli>(*result.latency).count() << " ms\n";
            break;
        case ProbeStatus::Timeout:
            out << prefix << "Timeout\n";
            status = 1;
            break;
        case ProbeStatus::Error:
            out << prefix << "Error (" << result.error.value() << "): " << result.error.message() << '\n';
            status = 1;
            break;
        case ProbeStatus::Cancelled:
            out << prefix << "Cancelled\n";
            status = 1;
            break;
        }
    }
    return status;
}
}
#else
namespace {
std::atomic<bool> g_interrupted{false};
void monitor_signal_handler(int) {
    g_interrupted.store(true, std::memory_order_release);
}
}
#endif

namespace {
std::string format_utc(std::chrono::system_clock::time_point time) {
    const std::time_t seconds = std::chrono::system_clock::to_time_t(time);
    std::tm parts{};
#ifdef _WIN32
    gmtime_s(&parts, &seconds);
#else
    gmtime_r(&seconds, &parts);
#endif
    char buffer[32]{};
    if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &parts) == 0) return "?";
    return buffer;
}

bool terminal_supports_in_place(std::ostream& out) {
#ifdef _WIN32
    if (&out != &std::cout) return false;
    const HANDLE handle = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE || !GetConsoleMode(handle, &mode)) return false;
    if ((mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0) return true;
    return SetConsoleMode(handle, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0;
#else
    return &out == &std::cout && isatty(fileno(stdout)) != 0;
#endif
}

// Prints every cycle to the console and forwards it to SQLite. The embedded
// sink keeps the original storage result observable to MonitorController.
// On a capable terminal the live statistics table is redrawn in place as a
// footer; redirected/test streams receive plain appended snapshots instead.
class ConsoleCycleSink final : public CycleEventSink {
public:
    ConsoleCycleSink(SqliteCycleSink& storage, std::ostream& out, std::ostream& err, bool in_place)
        : storage_(storage), out_(out), err_(err), session_id_(storage.session_id()), in_place_(in_place) {}

    void attach_statistics(const MonitoringStatistics& statistics, const TargetManager& targets) {
        std::lock_guard lock(output_mutex_);
        statistics_ = &statistics;
        targets_ = &targets;
    }

    void attach_alerts(AlertEngine& alerts) {
        std::lock_guard lock(output_mutex_);
        alerts_ = &alerts;
    }

    void attach_diagnostics(DiagnosticEngine& diagnostics) {
        std::lock_guard lock(output_mutex_);
        diagnostics_ = &diagnostics;
    }

    // Prints the startup banner and initial statistics, then releases cycle
    // output. Holding the output mutex keeps all console output ordered.
    void announce_started(std::string_view message) {
        std::lock_guard lock(output_mutex_);
        out_ << message;
        draw_statistics_locked();
        out_.flush();
        output_ready_ = true;
        output_cv_.notify_all();
    }

    bool deliver(const CycleEvent& event) override {
        {
            std::unique_lock lock(output_mutex_);
            output_cv_.wait(lock, [this] { return output_ready_; });
            erase_statistics_locked();
            out_ << "Cycle " << event.cycle_id << " (session " << session_id_ << ", "
                 << format_utc(event.completed_utc) << ")\n";
            for (const auto& outcome : event.outcomes) {
                const auto& result = outcome.result;
                const auto prefix = "  " + outcome.target.display_name + " (" + outcome.target.ipv4 + "): ";
                switch (result.status) {
                case ProbeStatus::Success:
                    out_ << prefix << "Success "
                         << std::chrono::duration<double, std::milli>(*result.latency).count() << " ms\n";
                    break;
                case ProbeStatus::Timeout:
                    out_ << prefix << "Timeout\n";
                    break;
                case ProbeStatus::Error:
                    out_ << prefix << "Error (" << result.error.value() << "): " << result.error.message() << '\n';
                    break;
                case ProbeStatus::Cancelled:
                    out_ << prefix << "Cancelled\n";
                    break;
                }
            }
            if (diagnostics_ && statistics_) {
                try {
                    diagnostics_->process(event, *statistics_);
                } catch (...) {
                    ++diagnostic_failures_;
                }
            }
            if (alerts_ && statistics_) alerts_->process(event, *statistics_);
            draw_statistics_locked();
            out_.flush();
        }
        const bool stored = storage_.deliver(event);
        if (!stored) {
            std::lock_guard lock(output_mutex_);
            erase_statistics_locked();
            out_.flush();
            err_ << "Warning: cycle " << event.cycle_id << " was not saved to storage: "
                 << storage_.last_error() << '\n';
            err_.flush();
            draw_statistics_locked();
            out_.flush();
        }
        return stored;
    }

    // Removes the in-place footer before final shutdown output is written.
    void clear_statistics() {
        std::lock_guard lock(output_mutex_);
        erase_statistics_locked();
        out_.flush();
    }

private:
    void erase_statistics_locked() {
        if (!in_place_ || footer_lines_ == 0) return;
        out_ << "\x1b[" << footer_lines_ << "A\r\x1b[J";
        footer_lines_ = 0;
    }

    void draw_statistics_locked() {
        if (!statistics_ || !targets_) return;
        const auto target_list = targets_->list();
        std::vector<DiagnosticFinding> diagnostic_findings;
        if (diagnostics_) {
            try {
                diagnostic_findings = diagnostics_->findings();
            } catch (...) {
                ++diagnostic_failures_;
            }
        }
        const auto block = format_live_statistics(target_list, *statistics_, diagnostic_findings);
        out_ << block;
        out_.flush();
        if (!in_place_) return;
        footer_lines_ = 0;
        for (const char ch : block) {
            if (ch == '\n') ++footer_lines_;
        }
    }

    SqliteCycleSink& storage_;
    std::ostream& out_;
    std::ostream& err_;
    SessionId session_id_;
    const bool in_place_;
    const MonitoringStatistics* statistics_ = nullptr;
    const TargetManager* targets_ = nullptr;
    AlertEngine* alerts_ = nullptr;
    DiagnosticEngine* diagnostics_ = nullptr;
    std::uint64_t diagnostic_failures_ = 0;
    std::mutex output_mutex_;
    std::condition_variable output_cv_;
    bool output_ready_ = false;
    std::size_t footer_lines_ = 0;
};

int run_monitor(std::span<const std::string_view> args, std::ostream& out, std::ostream& err,
                const ApplicationDependencies& deps) {
    std::chrono::milliseconds interval{1000};
    std::filesystem::path db_path{"data/mnm.db"};
    AlertConfig alert_config;
    auto usage = [&err] {
        err << "Usage: No2Rage-cli --monitor [--interval <ms>] [--db <path>]\n"
            << "       [--alert-timeouts <n>] [--alert-loss <percent>] [--alert-jitter <ms>]\n"
            << "       [--alert-recovery on|off] [--alert-cooldown <ms>]\n"
            << "       [--alert-sound on|off] [--alert-visual on|off]\n";
    };
    auto parse_non_negative = [&err](std::string_view text, std::int64_t& value) {
        const auto* begin = text.data();
        const auto* end = begin + text.size();
        const auto parsed = std::from_chars(begin, end, value);
        return !text.empty() && parsed.ec == std::errc{} && parsed.ptr == end && value >= 0;
    };
    auto parse_bool = [](std::string_view text, bool& value) {
        std::string lowered(text);
        std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        if (lowered == "on" || lowered == "true" || lowered == "1") {
            value = true;
            return true;
        }
        if (lowered == "off" || lowered == "false" || lowered == "0") {
            value = false;
            return true;
        }
        return false;
    };
    for (std::size_t i = 1; i < args.size(); ++i) {
        const auto arg = args[i];
        if (arg == "--interval") {
            if (i + 1 >= args.size()) {
                usage();
                return 2;
            }
            const auto text = args[++i];
            std::int64_t value = 0;
            const auto* begin = text.data();
            const auto* end = begin + text.size();
            const auto parsed = std::from_chars(begin, end, value);
            if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != end || value <= 0) {
                err << "Invalid interval: '" << text << "' (expected positive milliseconds).\n";
                usage();
                return 2;
            }
            interval = std::chrono::milliseconds{value};
        } else if (arg == "--db") {
            if (i + 1 >= args.size() || args[i + 1].empty()) {
                usage();
                return 2;
            }
            db_path = std::filesystem::path(std::string(args[++i]));
        } else if (arg == "--alert-timeouts") {
            if (i + 1 >= args.size()) {
                usage();
                return 2;
            }
            const auto text = args[++i];
            std::int64_t value = 0;
            if (!parse_non_negative(text, value)) {
                err << "Invalid alert timeout threshold: '" << text
                    << "' (expected non-negative integer; 0 disables).\n";
                usage();
                return 2;
            }
            alert_config.rules.consecutive_timeouts = static_cast<std::uint64_t>(value);
        } else if (arg == "--alert-loss") {
            if (i + 1 >= args.size()) {
                usage();
                return 2;
            }
            const auto text = args[++i];
            double value = 0.0;
            const auto* begin = text.data();
            const auto* end = begin + text.size();
            const auto parsed = std::from_chars(begin, end, value);
            if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != end || !std::isfinite(value) ||
                value < 0.0 || value > 100.0) {
                err << "Invalid alert loss threshold: '" << text
                    << "' (expected 0-100 percent; 0 disables).\n";
                usage();
                return 2;
            }
            alert_config.rules.packet_loss_percent = value;
        } else if (arg == "--alert-jitter") {
            if (i + 1 >= args.size()) {
                usage();
                return 2;
            }
            const auto text = args[++i];
            std::int64_t value = 0;
            if (!parse_non_negative(text, value)) {
                err << "Invalid alert jitter threshold: '" << text
                    << "' (expected non-negative milliseconds; 0 disables).\n";
                usage();
                return 2;
            }
            alert_config.rules.average_jitter = std::chrono::milliseconds{value};
        } else if (arg == "--alert-recovery") {
            if (i + 1 >= args.size() || !parse_bool(args[i + 1], alert_config.rules.connection_recovery)) {
                const auto text = i + 1 < args.size() ? args[i + 1] : std::string_view{};
                if (i + 1 >= args.size()) usage();
                else err << "Invalid alert recovery setting: '" << text << "' (expected on or off).\n";
                if (i + 1 < args.size()) usage();
                return 2;
            }
            ++i;
        } else if (arg == "--alert-cooldown") {
            if (i + 1 >= args.size()) {
                usage();
                return 2;
            }
            const auto text = args[++i];
            std::int64_t value = 0;
            if (!parse_non_negative(text, value)) {
                err << "Invalid alert cooldown: '" << text
                    << "' (expected non-negative milliseconds; 0 disables).\n";
                usage();
                return 2;
            }
            alert_config.cooldown = std::chrono::milliseconds{value};
        } else if (arg == "--alert-sound") {
            if (i + 1 >= args.size() || !parse_bool(args[i + 1], alert_config.sound_enabled)) {
                const auto text = i + 1 < args.size() ? args[i + 1] : std::string_view{};
                if (i + 1 >= args.size()) usage();
                else err << "Invalid alert sound setting: '" << text << "' (expected on or off).\n";
                if (i + 1 < args.size()) usage();
                return 2;
            }
            ++i;
        } else if (arg == "--alert-visual") {
            if (i + 1 >= args.size() || !parse_bool(args[i + 1], alert_config.visual_enabled)) {
                const auto text = i + 1 < args.size() ? args[i + 1] : std::string_view{};
                if (i + 1 >= args.size()) usage();
                else err << "Invalid alert visual setting: '" << text << "' (expected on or off).\n";
                if (i + 1 < args.size()) usage();
                return 2;
            }
            ++i;
        } else {
            err << "Unknown option for --monitor: '" << arg << "'.\n";
            usage();
            return 2;
        }
    }
    if (db_path.filename().empty()) {
        err << "Database path must name a file.\n";
        usage();
        return 2;
    }

    const ProbeSource* source = deps.probe_source;
#ifdef _WIN32
    WindowsIcmpProbeSource native_source;
    if (!source) source = &native_source;
#else
    if (!source) {
        err << "--monitor requires a probe source on this platform.\n";
        return 1;
    }
#endif

    const auto parent = db_path.parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            err << "Cannot create database directory '" << parent.string() << "': " << ec.message() << '\n';
            return 1;
        }
    }

    std::filesystem::path lock_path = db_path;
    lock_path += ".lock";
    InstanceLock lock;
    bool already_locked = false;
    std::string lock_error;
    if (!lock.try_acquire(lock_path, already_locked, lock_error)) {
        if (already_locked)
            err << "Another monitor session is already active for database: " << db_path.string() << '\n';
        else
            err << "Cannot lock database '" << db_path.string() << "': " << lock_error << '\n';
        return 1;
    }

    std::unique_ptr<SqliteCycleSink> storage_ptr;
    try {
        storage_ptr = std::make_unique<SqliteCycleSink>(db_path);
    } catch (const std::exception& e) {
        err << "Cannot open database '" << db_path.string() << "': " << e.what() << '\n';
        return 1;
    }
    SqliteCycleSink& storage = *storage_ptr;
    TargetManager targets;
    try {
        targets = storage.load_targets();
    } catch (const std::exception& e) {
        err << "Cannot load targets: " << e.what() << '\n';
        storage.close_session();
        return 1;
    }
    const auto session_id = storage.session_id();

#ifdef _WIN32
    HANDLE stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stop_event) {
        err << "Cannot create shutdown event (Windows error " << GetLastError() << ").\n";
        if (!storage.close_session()) err << "Failed to close session: " << storage.last_error() << '\n';
        return 1;
    }
    if (!SetConsoleCtrlHandler(console_ctrl_handler, TRUE)) {
        err << "Cannot register Ctrl+C handler (Windows error " << GetLastError() << ").\n";
        CloseHandle(stop_event);
        if (!storage.close_session()) err << "Failed to close session: " << storage.last_error() << '\n';
        return 1;
    }
    g_ctrl_event.store(stop_event, std::memory_order_release);
    auto request_stop = [stop_event] { SetEvent(stop_event); };
#else
    g_interrupted.store(false, std::memory_order_release);
    const auto previous_sigint = std::signal(SIGINT, monitor_signal_handler);
    auto request_stop = [] { g_interrupted.store(true, std::memory_order_release); };
#endif

    ConsoleCycleSink console(storage, out, err, terminal_supports_in_place(out));
    SystemAlertSoundNotifier native_sound;
    StreamAlertVisualNotifier native_visual(out);
    AlertSoundNotifier* sound_notifier = deps.alert_sound ? deps.alert_sound : &native_sound;
    AlertVisualNotifier* visual_notifier = deps.alert_visual ? deps.alert_visual : &native_visual;
    DiagnosticEngine owned_diagnostics;
    DiagnosticEngine* diagnostics = deps.diagnostic_engine ? deps.diagnostic_engine : &owned_diagnostics;
    int status = 0;
    try {
        try {
            diagnostics->reset();
        } catch (...) {
        }
        console.attach_diagnostics(*diagnostics);
        AlertEngine alerts(alert_config, sound_notifier, visual_notifier);
        console.attach_alerts(alerts);
        MonitorController controller(targets, *source, {.interval = interval, .clock = deps.clock, .sink = &console});
        console.attach_statistics(controller.statistics(), targets);
        if (!controller.start()) {
            err << "Cannot start monitoring controller.\n";
            status = 1;
            request_stop();
        } else {
            // The worker's cycle output waits until this banner has been
            // written, so all console output remains ordered and thread-safe.
            console.announce_started("Monitoring started: session " + std::to_string(session_id) +
                                     ", interval " + std::to_string(interval.count()) +
                                     " ms, database " + db_path.string() + "\n");
            std::string hook_error;
            if (deps.on_monitor_started) {
                try {
                    deps.on_monitor_started(request_stop);
                } catch (const std::exception& e) {
                    hook_error = e.what();
                    status = 1;
                    request_stop();
                } catch (...) {
                    hook_error = "unknown error";
                    status = 1;
                    request_stop();
                }
            }
#ifdef _WIN32
            const DWORD wait_result = WaitForSingleObject(stop_event, INFINITE);
            const DWORD wait_error = wait_result != WAIT_OBJECT_0 ? GetLastError() : 0;
            controller.stop();
            console.clear_statistics();
            if (!hook_error.empty()) err << "Monitoring startup hook failed: " << hook_error << '\n';
            if (wait_result != WAIT_OBJECT_0) {
                err << "Waiting for shutdown signal failed (Windows error " << wait_error << ").\n";
                status = 1;
            }
#else
            while (!g_interrupted.load(std::memory_order_acquire)) std::this_thread::sleep_for(std::chrono::milliseconds{20});
            controller.stop();
            console.clear_statistics();
            if (!hook_error.empty()) err << "Monitoring startup hook failed: " << hook_error << '\n';
#endif
            if (controller.sink_failure_count() > 0) {
                err << "Warning: " << controller.sink_failure_count()
                    << " cycle(s) could not be saved to storage.\n";
            }
        }
    } catch (const std::exception& e) {
        err << "Monitoring failed: " << e.what() << '\n';
        status = 1;
        request_stop();
    } catch (...) {
        err << "Monitoring failed: unknown error.\n";
        status = 1;
        request_stop();
    }
    console.clear_statistics();

#ifdef _WIN32
    g_ctrl_event.store(nullptr, std::memory_order_release);
    SetConsoleCtrlHandler(console_ctrl_handler, FALSE);
    CloseHandle(stop_event);
#else
    std::signal(SIGINT, previous_sigint);
#endif
    if (!storage.close_session()) {
        err << "Failed to close monitoring session " << session_id << " cleanly: " << storage.last_error() << '\n';
        status = 1;
    } else if (status == 0) {
        out << "Monitoring stopped: session " << session_id << " closed cleanly.\n";
        out.flush();
    }
    return status;
}

int run_analyze(std::span<const std::string_view> args, std::ostream& out, std::ostream& err,
                const ApplicationDependencies& deps) {
    std::filesystem::path db_path{"data/mnm.db"};
    std::int64_t period_hours = 168;
    auto usage = [&err] {
        err << "Usage: No2Rage-cli --analyze [--db <path>] [--period <hours>]\n"
            << "       Reads monitoring history without modifying it and summarizes quality by local hour of day.\n";
    };
    for (std::size_t i = 1; i < args.size(); ++i) {
        const auto arg = args[i];
        if (arg == "--db") {
            if (i + 1 >= args.size() || args[i + 1].empty()) {
                usage();
                return 2;
            }
            db_path = std::filesystem::path(std::string(args[++i]));
        } else if (arg == "--period") {
            if (i + 1 >= args.size()) {
                usage();
                return 2;
            }
            const auto text = args[++i];
            std::int64_t value = 0;
            const auto* begin = text.data();
            const auto* end = begin + text.size();
            const auto parsed = std::from_chars(begin, end, value);
            if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != end || value <= 0 ||
                value > 8760) {
                err << "Invalid analysis period: '" << text << "' (expected 1-8760 hours).\n";
                usage();
                return 2;
            }
            period_hours = value;
        } else {
            err << "Unknown option for --analyze: '" << arg << "'.\n";
            usage();
            return 2;
        }
    }
    if (db_path.filename().empty()) {
        err << "Database path must name a file.\n";
        usage();
        return 2;
    }

    try {
        HistoryReader reader(db_path);
        const auto stored = reader.load_samples();
        std::vector<AnalysisSample> samples;
        samples.reserve(stored.size());
        for (const auto& sample : stored) {
            samples.push_back(AnalysisSample{sample.target_id, sample.completed_utc, sample.status,
                                             sample.latency});
        }
        QualityAnalysisConfig config;
        config.period = std::chrono::hours{period_hours};
        const LocalTimeMapper mapper =
            deps.analysis_local_time ? deps.analysis_local_time
                                     : LocalTimeMapper{windows_local_time};
        const auto result = analyze_quality(samples, config, mapper);
        out << format_quality_analysis(result, db_path.string());
        out.flush();
        return 0;
    } catch (const std::exception& e) {
        err << "Cannot analyze database '" << db_path.string() << "': " << e.what() << '\n';
        return 1;
    }
}
}

int run_application(std::span<const std::string_view> args, std::ostream& out, std::ostream& err) {
    return run_application(args, out, err, ApplicationDependencies{});
}

int run_application(std::span<const std::string_view> args, std::ostream& out, std::ostream& err,
                    const ApplicationDependencies& deps) {
#ifdef _WIN32
    if (!args.empty() && args.front() == "--probe") return run_probe(args, out, err);
    if (!args.empty() && args.front() == "--probe-all") return run_probe_all(TargetManager::with_default_targets(), args, out, err);
#endif
    if (!args.empty() && args.front() == "--monitor") return run_monitor(args, out, err, deps);
    if (!args.empty() && args.front() == "--analyze") return run_analyze(args, out, err, deps);
    for (const auto arg : args) {
        if (arg != "--help" && arg != "--version") {
            err << "Unknown argument: '" << arg << "'. Use --help for available options.\n";
            return 2;
        }
    }
    if (args.size() > 1) {
        err << "Expected at most one option. Use --help for usage.\n";
        return 2;
    }
    if (!args.empty() && args.front() == "--help") {
        out << application_name << "\nUsage: No2Rage-cli [--help | --version]\n"
            << "  --help     Show available options.\n  --version  Show the application version.\n";
#ifdef _WIN32
        out << "  --probe <IPv4-literal>  Send one ICMP echo (default timeout: 1000 ms).\n";
        out << "  --probe-all             Probe enabled default targets sequentially.\n";
#endif
        out << "  --monitor [--interval <ms>] [--db <path>]  Continuous monitoring with SQLite storage\n"
            << "              (defaults: interval 1000 ms, database data/mnm.db).\n"
            << "  --alert-timeouts <n> --alert-loss <percent> --alert-jitter <ms>\n"
            << "  --alert-recovery on|off --alert-cooldown <ms>\n"
            << "  --alert-sound on|off --alert-visual on|off  Alert rules and notifications (0 disables thresholds).\n"
            << "  --analyze [--db <path>] [--period <hours>]  Read-only history analysis by local hour of day\n"
            << "              (defaults: database data/mnm.db, period 168 hours, max 8760 hours).\n";
        return 0;
    }
    out << application_name << "\nVersion: " << version() << '\n';
    if (args.empty()) {
        Logger logger(err, "logs/mnm.log");
        logger.log(LogLevel::info, "Application initialized successfully.");
    }
    return 0;
}
}
