#include "mnm/app/alert_engine.hpp"

#include <cmath>
#include <iomanip>
#include <locale>
#include <sstream>
#include <stdexcept>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace mnm {
namespace {
std::string format_fixed(double value) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::fixed << std::setprecision(2) << value;
    return out.str();
}

std::string format_milliseconds(ProbeLatency latency) {
    return format_fixed(std::chrono::duration<double, std::milli>(latency).count());
}

template <typename Notifier>
void dispatch_notification(Notifier* notifier, const AlertEvent& alert,
                           std::atomic<std::uint64_t>& failures) noexcept {
    if (!notifier) return;
    try {
        if (!notifier->notify(alert)) failures.fetch_add(1, std::memory_order_relaxed);
    } catch (...) {
        failures.fetch_add(1, std::memory_order_relaxed);
    }
}
}

std::string_view alert_type_name(AlertType type) noexcept {
    switch (type) {
    case AlertType::ConsecutiveTimeouts: return "Consecutive timeouts";
    case AlertType::PacketLoss: return "Packet loss";
    case AlertType::AverageJitter: return "Average jitter";
    case AlertType::ConnectionRecovery: return "Connection recovery";
    }
    return "Unknown";
}

bool SystemAlertSoundNotifier::notify(const AlertEvent&) {
    return play();
}

bool SystemAlertSoundNotifier::play() noexcept {
#ifdef _WIN32
    return MessageBeep(MB_ICONWARNING) != FALSE;
#else
    return false;
#endif
}

bool StreamAlertVisualNotifier::notify(const AlertEvent& event) {
    out_ << "ALERT [" << alert_type_name(event.type) << "] " << event.message << '\n';
    out_.flush();
    return static_cast<bool>(out_);
}

AlertEngine::AlertEngine(AlertConfig config, AlertSoundNotifier* sound, AlertVisualNotifier* visual)
    : config_(config), sound_(sound), visual_(visual) {
    if (config_.cooldown < std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("alert cooldown must be non-negative");
    }
    if (!std::isfinite(config_.rules.packet_loss_percent) || config_.rules.packet_loss_percent < 0.0 ||
        config_.rules.packet_loss_percent > 100.0) {
        throw std::invalid_argument("alert packet-loss threshold must be between 0 and 100");
    }
    if (config_.rules.average_jitter < ProbeLatency{0}) {
        throw std::invalid_argument("alert jitter threshold must be non-negative");
    }
}

std::vector<AlertEvent> AlertEngine::process(const CycleEvent& event, const MonitoringStatistics& statistics) {
    std::vector<AlertEvent> due;
    // Serialize evaluation and dispatch together. In particular, forget_target
    // cannot return while an older evaluation is still notifying its channels.
    std::lock_guard dispatch_lock(dispatch_mutex_);
    {
        std::lock_guard lock(mutex_);
        for (const auto& outcome : event.outcomes) {
            if (!outcome.result.counts_as_attempt()) continue;
            const auto& target = outcome.target;
            const auto snapshot = statistics.snapshot(target.id);
            const auto label = target.display_name + " (" + target.id + ") " + target.ipv4;

            auto consider = [&](AlertType type, std::string detail) {
                const RuleKey key{target.id, type};
                const auto previous = last_notified_.find(key);
                if (previous != last_notified_.end() &&
                    event.completed_at - previous->second < config_.cooldown) {
                    return;
                }
                last_notified_[key] = event.completed_at;
                due.push_back(AlertEvent{type, target.id, label, label + ": " + std::move(detail),
                                         event.completed_at});
            };

            if (config_.rules.consecutive_timeouts > 0 &&
                snapshot.current_timeout_streak >= config_.rules.consecutive_timeouts) {
                consider(AlertType::ConsecutiveTimeouts,
                         std::to_string(snapshot.current_timeout_streak) +
                             " consecutive timeouts (threshold " +
                             std::to_string(config_.rules.consecutive_timeouts) + ")");
            }
            if (config_.rules.packet_loss_percent > 0.0 && snapshot.attempted > 0 &&
                snapshot.packet_loss_percent >= config_.rules.packet_loss_percent) {
                consider(AlertType::PacketLoss,
                         "packet loss " + format_fixed(snapshot.packet_loss_percent) +
                             "% (threshold " + format_fixed(config_.rules.packet_loss_percent) + "%)");
            }
            if (config_.rules.average_jitter > ProbeLatency{0} && snapshot.average_jitter &&
                *snapshot.average_jitter >= config_.rules.average_jitter) {
                consider(AlertType::AverageJitter,
                         "average jitter " + format_milliseconds(*snapshot.average_jitter) +
                             " ms (threshold " + format_milliseconds(config_.rules.average_jitter) +
                             " ms)");
            }

            const bool was_offline = offline_[target.id];
            if (outcome.result.status == ProbeStatus::Success) {
                if (was_offline && config_.rules.connection_recovery) {
                    consider(AlertType::ConnectionRecovery, "connection recovered");
                }
                offline_[target.id] = false;
            } else {
                offline_[target.id] = true;
            }
        }
    }

    for (const auto& alert : due) {
        emitted_alerts_.fetch_add(1, std::memory_order_relaxed);
        if (config_.sound_enabled) dispatch_notification(sound_, alert, notification_failures_);
        if (config_.visual_enabled) dispatch_notification(visual_, alert, notification_failures_);
    }
    return due;
}

void AlertEngine::forget_target(std::string_view target_id) {
    std::scoped_lock lock(mutex_, dispatch_mutex_);
    for (auto it = last_notified_.begin(); it != last_notified_.end();) {
        if (it->first.target_id == target_id) {
            it = last_notified_.erase(it);
        } else {
            ++it;
        }
    }
    offline_.erase(std::string{target_id});
}

void AlertEngine::set_config(AlertConfig config) {
    if (config.cooldown < std::chrono::milliseconds::zero() ||
        !std::isfinite(config.rules.packet_loss_percent) ||
        config.rules.packet_loss_percent < 0.0 || config.rules.packet_loss_percent > 100.0 ||
        config.rules.average_jitter < ProbeLatency{0}) {
        throw std::invalid_argument("invalid alert configuration");
    }
    std::scoped_lock lock(mutex_, dispatch_mutex_);
    config_ = config;
}

AlertConfig AlertEngine::config() const {
    std::lock_guard lock(mutex_);
    return config_;
}

void AlertEngine::reset() {
    std::scoped_lock lock(mutex_, dispatch_mutex_);
    last_notified_.clear();
    offline_.clear();
    notification_failures_.store(0, std::memory_order_relaxed);
    emitted_alerts_.store(0, std::memory_order_relaxed);
}
}
