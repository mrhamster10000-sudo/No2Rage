#include "monitoring_host.hpp"

#include "mnm/infrastructure/instance_lock.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <utility>

namespace mnm::ui::win32 {
namespace {
constexpr auto mailbox_poll_interval = std::chrono::milliseconds{50};

std::string exception_text() {
    try {
        throw;
    } catch (const std::exception& error) {
        return error.what();
    } catch (...) {
        return "unknown error";
    }
}
}

void GuiAlertSoundNotifier::configure(bool master_sound,
                                        const GuiNotificationPreferences& preferences) {
    std::lock_guard lock(mutex_);
    master_sound_ = master_sound;
    preferences_ = preferences;
}

bool GuiAlertSoundNotifier::notify(const AlertEvent& event) {
    bool allowed = false;
    {
        std::lock_guard lock(mutex_);
        if (!master_sound_) return false;
        switch (event.type) {
        case AlertType::PacketLoss: allowed = preferences_.packet_loss.sound; break;
        case AlertType::AverageJitter: allowed = preferences_.jitter.sound; break;
        case AlertType::ConsecutiveTimeouts:
        case AlertType::ConnectionRecovery: allowed = preferences_.target_up_down.sound; break;
        }
    }
    return allowed ? sound_.notify(event) : false;
}

MonitoringHost::MonitoringHost(HWND window, UINT update_message, UINT status_message,
                               UINT shutdown_message, UINT operation_message,
                               GuiSettings initial_settings, std::filesystem::path database_path,
                               std::filesystem::path settings_path)
    : window_(window),
      update_message_(update_message),
      status_message_(status_message),
      shutdown_message_(shutdown_message),
      operation_message_(operation_message),
      initial_settings_(initial_settings),
      database_path_(std::move(database_path)),
      settings_path_(std::move(settings_path)) {}

MonitoringHost::~MonitoringHost() {
    if (lifecycle_thread_.joinable()) {
        request_shutdown();
        lifecycle_thread_.join();
    }
}

bool MonitoringHost::start(std::string& error) {
    if (lifecycle_thread_.joinable()) return true;
    try {
        lifecycle_thread_ = std::thread(&MonitoringHost::lifecycle_main, this);
        started_.store(true, std::memory_order_release);
        return true;
    } catch (const std::exception& exception) {
        error = std::string("Cannot start the monitoring host thread: ") + exception.what();
    } catch (...) {
        error = "Cannot start the monitoring host thread.";
    }
    set_status(HostPhase::Error, false, false, true, error);
    return false;
}

void MonitoringHost::request_start() {
    if (shutdown_requested_.load(std::memory_order_acquire)) return;
    {
        std::lock_guard lock(command_mutex_);
        if (!commands_.empty() && commands_.back().type == CommandType::Start) return;
        if (commands_.size() >= max_queued_commands) return;
        Command command;
        command.type = CommandType::Start;
        commands_.push_back(std::move(command));
    }
    command_cv_.notify_one();
}

void MonitoringHost::request_stop() {
    if (shutdown_requested_.load(std::memory_order_acquire)) return;
    {
        std::lock_guard lock(command_mutex_);
        if (!commands_.empty() && commands_.back().type == CommandType::Stop) return;
        if (commands_.size() >= max_queued_commands) return;
        Command command;
        command.type = CommandType::Stop;
        commands_.push_back(std::move(command));
    }
    command_cv_.notify_one();
}

void MonitoringHost::request_shutdown() noexcept {
    if (shutdown_requested_.exchange(true, std::memory_order_acq_rel)) return;
    {
        std::lock_guard lock(command_mutex_);
        Command command;
        command.type = CommandType::Shutdown;
        commands_.push_back(std::move(command));
    }
    command_cv_.notify_all();
    if (!started_.load(std::memory_order_acquire)) post(shutdown_message_);
}

std::uint64_t MonitoringHost::enqueue_operation(Command command) {
    if (shutdown_requested_.load(std::memory_order_acquire)) return 0;
    command.request_id = next_request_id_.fetch_add(1, std::memory_order_relaxed) + 1;
    const std::uint64_t id = command.request_id;
    {
        std::lock_guard lock(command_mutex_);
        commands_.push_back(std::move(command));
    }
    command_cv_.notify_one();
    return id;
}

std::uint64_t MonitoringHost::request_add_target(std::string display_name, std::string address,
                                                 bool enabled) {
    Command command;
    command.type = CommandType::AddTarget;
    command.display_name = std::move(display_name);
    command.address = std::move(address);
    command.enabled = enabled;
    return enqueue_operation(std::move(command));
}

std::uint64_t MonitoringHost::request_edit_target(std::string target_id, std::string display_name,
                                                  std::string address, bool enabled) {
    Command command;
    command.type = CommandType::EditTarget;
    command.target_id = std::move(target_id);
    command.display_name = std::move(display_name);
    command.address = std::move(address);
    command.enabled = enabled;
    return enqueue_operation(std::move(command));
}

std::uint64_t MonitoringHost::request_remove_target(std::string target_id) {
    Command command;
    command.type = CommandType::RemoveTarget;
    command.target_id = std::move(target_id);
    return enqueue_operation(std::move(command));
}

std::uint64_t MonitoringHost::request_apply_settings(const GuiSettings& settings) {
    Command command;
    command.type = CommandType::ApplySettings;
    command.settings = settings;
    return enqueue_operation(std::move(command));
}

std::uint64_t MonitoringHost::request_set_target_colors(
    std::map<std::string, std::uint32_t, std::less<>> target_colors) {
    Command command;
    command.type = CommandType::SetTargetColors;
    command.target_colors = std::move(target_colors);
    return enqueue_operation(std::move(command));
}

MonitoringHostStatus MonitoringHost::status() const {
    std::lock_guard lock(status_mutex_);
    MonitoringHostStatus result = status_;
    result.session_id = owned_session_id_.load(std::memory_order_acquire);
    return result;
}

MonitoringHostUpdate MonitoringHost::take_pending_update() {
    std::lock_guard lock(pending_mutex_);
    MonitoringHostUpdate result;
    if (pending_snapshot_) {
        result.snapshot = std::move(pending_snapshot_);
        pending_snapshot_.reset();
    }
    AlertQueueDrain drained = pending_alerts_.drain();
    result.alerts = std::move(drained.alerts);
    result.dropped_alerts = drained.dropped;
    update_posted_ = false;
    return result;
}

std::vector<HostOperationResult> MonitoringHost::take_operation_results() {
    std::lock_guard lock(operation_mutex_);
    std::vector<HostOperationResult> result;
    result.swap(operation_results_);
    return result;
}

void MonitoringHost::configure_notification_sound(bool master_sound,
                                                   const GuiNotificationPreferences& preferences) {
    sound_notifier_.configure(master_sound, preferences);
}

void MonitoringHost::post_operation_result(HostOperationResult result) {
    {
        std::lock_guard lock(operation_mutex_);
        operation_results_.push_back(std::move(result));
    }
    post(operation_message_);
}

void MonitoringHost::lifecycle_main() {
    std::unique_ptr<InstanceLock> lock;
    std::unique_ptr<MonitoringSession> session;
    GuiSettings current_settings = initial_settings_;
    std::uint64_t next_gui_target_id = 1;
    std::string startup_error;
    try {
        const std::filesystem::path& database_path = database_path_;
        const auto parent = database_path.parent_path();
        if (!parent.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(parent, ec);
            if (ec) {
                throw std::runtime_error("Cannot create database directory '" + parent.string() +
                                         "': " + ec.message());
            }
        }

        lock = std::make_unique<InstanceLock>();
        std::filesystem::path lock_path = database_path;
        lock_path += ".lock";
        bool already_locked = false;
        std::string lock_error;
        if (!lock->try_acquire(lock_path, already_locked, lock_error)) {
            if (already_locked) {
                throw std::runtime_error("Another No2Rage process is already using '" +
                                         database_path.string() + "'.");
            }
            throw std::runtime_error("Cannot acquire database lock '" + lock_path.string() +
                                     "': " + lock_error);
        }

        MonitoringSessionConfig config;
        config.database_path = database_path;
        config.interval = current_settings.interval;
        config.alerts.sound_enabled = current_settings.sound_enabled;
        config.alerts.visual_enabled = current_settings.visual_enabled;
        sound_notifier_.configure(current_settings.sound_enabled, current_settings.notifications);
        // Sound uses the existing native notifier with per-category filtering.
        // The visual channel is the GUI alerts panel.
        config.alert_sound = &sound_notifier_;
        session = std::make_unique<MonitoringSession>(std::move(config));
        owned_session_id_.store(session->session_id(), std::memory_order_release);
        for (const auto& target : session->targets()) {
            if (target.id.rfind("gui-", 0) != 0) continue;
            const std::string suffix = target.id.substr(4);
            if (suffix.empty()) continue;
            std::uint64_t value = 0;
            bool digits = true;
            for (const char c : suffix) {
                if (c < '0' || c > '9') {
                    digits = false;
                    break;
                }
                if (value > 1000000000ULL) {
                    digits = false;
                    break;
                }
                value = value * 10 + static_cast<std::uint64_t>(c - '0');
            }
            if (digits && value >= next_gui_target_id) next_gui_target_id = value + 1;
        }
        // Apply the persisted timeout to stored targets without a running
        // monitor; this is a no-op when every target already matches.
        session->apply_settings(current_settings.interval, current_settings.timeout,
                                session->alert_config());
        watcher_stop_.store(false, std::memory_order_release);
        watcher_thread_ = std::thread(&MonitoringHost::watcher_main, this, &session->mailbox());
    } catch (...) {
        startup_error = exception_text();
        if (session) {
            (void)session->shutdown();
            session.reset();
        }
        if (lock) {
            lock->release();
            lock.reset();
        }
        if (watcher_thread_.joinable()) {
            watcher_stop_.store(true, std::memory_order_release);
            watcher_thread_.join();
        }
        set_status(HostPhase::Error, false, false, true,
                   "Monitoring startup failed: " + startup_error);
    }

    if (session) {
        set_status(HostPhase::Ready, true, false, false,
                   "Monitoring session " + std::to_string(session->session_id()) +
                       " is ready. Start monitoring when needed.");
    }

    {
        std::unique_lock command_lock(command_mutex_);
        for (;;) {
            command_cv_.wait(command_lock, [&] { return !commands_.empty(); });
            const Command command = commands_.front();
            commands_.pop_front();
            command_lock.unlock();

            if (command.type == CommandType::Shutdown) break;

            if (command.type == CommandType::Start) {
                bool error = false;
                std::string message = "Monitoring started.";
                if (!session) {
                    error = true;
                    message = "Monitoring session is unavailable.";
                } else {
                    try {
                        const bool started_now = session->start();
                        if (!started_now && !session->running()) {
                            error = true;
                            message = "Monitoring did not start.";
                        } else if (!started_now) {
                            message = "Monitoring is already running.";
                        }
                    } catch (...) {
                        error = true;
                        message = "Could not start monitoring: " + exception_text();
                    }
                }
                if (session) {
                    set_status(HostPhase::Ready, true, session->running(), error, message);
                } else {
                    set_status(HostPhase::Error, false, false, true, message);
                }
            } else if (command.type == CommandType::Stop) {
                const bool was_available = session != nullptr;
                if (session) session->stop();
                if (was_available) {
                    set_status(HostPhase::Ready, true, session->running(), false, "Monitoring stopped.");
                } else {
                    set_status(HostPhase::Error, false, false, true, "Monitoring session is unavailable.");
                }
            } else {
                HostOperationResult result;
                result.request_id = command.request_id;
                switch (command.type) {
                case CommandType::AddTarget:
                    result.kind = HostOperationKind::AddTarget;
                    break;
                case CommandType::EditTarget:
                    result.kind = HostOperationKind::EditTarget;
                    break;
                case CommandType::RemoveTarget:
                    result.kind = HostOperationKind::RemoveTarget;
                    break;
                case CommandType::ApplySettings:
                    result.kind = HostOperationKind::ApplySettings;
                    break;
                case CommandType::SetTargetColors:
                    result.kind = HostOperationKind::SetTargetColors;
                    break;
                default:
                    break;
                }
                bool target_changed = false;
                try {
                    if (!session) {
                        throw std::runtime_error("Monitoring session is unavailable.");
                    }
                    if (command.type == CommandType::ApplySettings) {
                        std::string validation_error;
                        if (!validate_gui_settings(command.settings, validation_error))
                            throw std::invalid_argument(validation_error);
                        const GuiSettings previous = current_settings;
                        AlertConfig alerts = session->alert_config();
                        alerts.sound_enabled = command.settings.sound_enabled;
                        alerts.visual_enabled = command.settings.visual_enabled;
                        const bool timing_changed =
                            command.settings.interval != previous.interval ||
                            command.settings.timeout != previous.timeout;
                        if (timing_changed) {
                            session->apply_settings(command.settings.interval, command.settings.timeout,
                                                    alerts);
                        } else {
                            session->set_alert_config(alerts);
                        }
                        std::string save_error;
                        if (!save_gui_settings(settings_path_, command.settings, save_error)) {
                            // Keep the previous runtime settings when persistence fails.
                            try {
                                AlertConfig rollback = session->alert_config();
                                rollback.sound_enabled = previous.sound_enabled;
                                rollback.visual_enabled = previous.visual_enabled;
                                if (timing_changed) {
                                    session->apply_settings(previous.interval, previous.timeout, rollback);
                                } else {
                                    session->set_alert_config(rollback);
                                }
                            } catch (...) {
                            }
                            throw std::runtime_error("Could not save settings: " + save_error);
                        }
                        current_settings = command.settings;
                        sound_notifier_.configure(current_settings.sound_enabled,
                                                  current_settings.notifications);
                        result.success = true;
                        result.message = timing_changed ? "Settings saved and applied."
                                                       : "Notification preferences saved without restarting monitoring.";
                    } else if (command.type == CommandType::SetTargetColors) {
                        GuiSettings candidate = current_settings;
                        candidate.target_colors = command.target_colors;
                        std::string validation_error;
                        if (!validate_gui_settings(candidate, validation_error))
                            throw std::invalid_argument(validation_error);
                        std::string save_error;
                        if (!save_gui_settings(settings_path_, candidate, save_error)) {
                            throw std::runtime_error("Could not save settings: " + save_error);
                        }
                        current_settings = std::move(candidate);
                        result.success = true;
                        result.message = "Chart colors saved.";
                    } else {
                        if (command.type == CommandType::AddTarget) {
                            const std::string id =
                                "gui-" + std::to_string(next_gui_target_id++);
                            session->add_target(Target{id, command.display_name, command.address,
                                                       command.enabled, current_settings.timeout});
                            result.success = true;
                            result.message = "Target added.";
                            target_changed = true;
                        } else if (command.type == CommandType::EditTarget) {
                            const auto targets = session->targets();
                            const auto found = std::find_if(
                                targets.begin(), targets.end(),
                                [&](const Target& target) { return target.id == command.target_id; });
                            if (found == targets.end())
                                throw std::out_of_range("Target no longer exists.");
                            const bool unchanged = found->display_name == command.display_name &&
                                                   found->ipv4 == command.address &&
                                                   found->enabled == command.enabled;
                            if (unchanged) {
                                result.success = true;
                                result.message = "Target unchanged.";
                            } else {
                                const bool definition_unchanged =
                                    found->display_name == command.display_name &&
                                    found->ipv4 == command.address;
                                if (definition_unchanged) {
                                    session->set_enabled(found->id, command.enabled);
                                } else {
                                    Target updated = *found;
                                    updated.display_name = command.display_name;
                                    updated.ipv4 = command.address;
                                    updated.enabled = command.enabled;
                                    session->edit_target(updated);
                                }
                                result.success = true;
                                result.message = "Target saved.";
                                target_changed = true;
                            }
                        } else if (command.type == CommandType::RemoveTarget) {
                            if (!session->remove_target(command.target_id))
                                throw std::out_of_range("Target no longer exists.");
                            result.success = true;
                            result.message = "Target deleted.";
                            target_changed = true;
                        }
                    }
                    if (target_changed && session) {
                        // Queue a newer immutable snapshot before the operation
                        // notice. Both PostMessage calls come from this lifecycle
                        // thread, so the UI sees counts and target rows first.
                        queue_update(MonitoringMailboxUpdate{session->latest_snapshot(), {}});
                    }
                } catch (const std::exception& exception) {
                    result.success = false;
                    result.message = exception.what();
                } catch (...) {
                    result.success = false;
                    result.message = "Unknown target/settings error.";
                }
                post_operation_result(std::move(result));
            }
            command_lock.lock();
        }
    }

    if (watcher_thread_.joinable()) {
        watcher_stop_.store(true, std::memory_order_release);
        watcher_thread_.join();
    }

    bool clean_shutdown = true;
    if (session) {
        clean_shutdown = session->shutdown();
        session.reset();
    }
    owned_session_id_.store(0, std::memory_order_release);
    if (lock) {
        lock->release();
        lock.reset();
    }
    set_status(HostPhase::Stopped, false, false, !clean_shutdown,
               clean_shutdown ? "Monitoring session closed." : "Monitoring session closed with errors.");
    post(shutdown_message_);
}

void MonitoringHost::watcher_main(MonitoringMailbox* mailbox) {
    while (!watcher_stop_.load(std::memory_order_acquire)) {
        MonitoringMailboxUpdate update;
        if (!mailbox->wait_take(update, mailbox_poll_interval)) continue;
        queue_update(std::move(update));
    }
}

void MonitoringHost::queue_update(MonitoringMailboxUpdate update) {
    bool should_post = false;
    {
        std::lock_guard lock(pending_mutex_);
        if (update.snapshot) {
            const std::uint64_t sequence = update.snapshot->sequence;
            if (sequence == 0 || sequence > last_snapshot_sequence_) {
                pending_snapshot_ = std::move(update.snapshot);
                if (sequence != 0) last_snapshot_sequence_ = sequence;
            }
        }
        if (!update.alerts.empty()) {
            pending_alerts_.push_all(std::move(update.alerts));
        }
        if ((pending_snapshot_ || !pending_alerts_.empty()) && !update_posted_) {
            update_posted_ = true;
            should_post = true;
        }
    }
    if (should_post) post(update_message_);
}

void MonitoringHost::set_status(HostPhase phase, bool session_ready, bool monitoring_running,
                                bool error, std::string message) {
    {
        std::lock_guard lock(status_mutex_);
        status_.phase = phase;
        status_.session_ready = session_ready;
        status_.monitoring_running = monitoring_running;
        status_.error = error;
        status_.message = std::move(message);
    }
    post(status_message_);
}

void MonitoringHost::post(UINT message) const noexcept {
    if (window_) PostMessageW(window_, message, 0, 0);
}
}
