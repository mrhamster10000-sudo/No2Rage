#pragma once

#include "mnm/app/quality_analysis.hpp"

#include <functional>
#include <iosfwd>
#include <span>
#include <string_view>

namespace mnm {
class AlertSoundNotifier;
class AlertVisualNotifier;
class DiagnosticEngine;
class MonitorClock;
class ProbeSource;

// Optional seams for the --monitor command. Empty fields select the platform
// defaults (native ICMP probe source and the built-in steady clock).
struct ApplicationDependencies {
    const ProbeSource* probe_source = nullptr;
    const MonitorClock* clock = nullptr;
    // Called on the monitor thread after the controller starts. Receives a
    // thread-safe callback that requests the same graceful shutdown as Ctrl+C.
    std::function<void(std::function<void()>)> on_monitor_started;
    // Optional alert notification overrides for --monitor. Null selects the
    // native Windows sound and console-stream visual notifiers.
    AlertSoundNotifier* alert_sound = nullptr;
    AlertVisualNotifier* alert_visual = nullptr;
    // Optional diagnostic engine override for --monitor. Null selects the
    // built-in read-only diagnostic engine. Must outlive run_application().
    DiagnosticEngine* diagnostic_engine = nullptr;
    // Optional local-time mapping override for --analyze. Empty selects the
    // Windows local timezone.
    LocalTimeMapper analysis_local_time;
};

// Arguments exclude the executable name. Diagnostics and console logs go to err.
int run_application(std::span<const std::string_view> args, std::ostream& out, std::ostream& err);
int run_application(std::span<const std::string_view> args, std::ostream& out, std::ostream& err,
                    const ApplicationDependencies& deps);
}
