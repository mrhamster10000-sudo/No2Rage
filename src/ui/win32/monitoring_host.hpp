#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "mnm/app/alert_diagnostics_model.hpp"
#include "mnm/app/gui_settings.hpp"
#include "mnm/app/monitoring_session.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace mnm::ui::win32 {
enum class HostPhase { Starting, Ready, Error, Stopped };

struct MonitoringHostStatus {
    HostPhase phase = HostPhase::Starting;
    bool session_ready = false;
    bool monitoring_running = false;
    bool error = false;
    // SQLite session currently owned by this process; 0 when none is open.
    std::int64_t session_id = 0;
    std::string message;
};

// Coalesced snapshot plus ordered discrete alerts drained for the UI thread.
// dropped_alerts counts notices dropped by the bounded pending alert queue
// since the previous take.
struct MonitoringHostUpdate {
    std::optional<MonitoringSnapshot> snapshot;
    std::vector<MonitoringAlertNotice> alerts;
    std::uint64_t dropped_alerts = 0;
};

enum class HostOperationKind {
    AddTarget,
    EditTarget,
    RemoveTarget,
    ApplySettings,
    SetTargetColors
};

struct HostOperationResult {
    std::uint64_t request_id = 0;
    HostOperationKind kind = HostOperationKind::AddTarget;
    bool success = false;
    std::string message;
};

// Thread-safe GUI alert notifier. The monitoring engine still decides when an
// alert occurs; this wrapper applies the saved master and per-category sound
// preferences immediately before playing the existing Windows warning sound.
class GuiAlertSoundNotifier final : public AlertSoundNotifier {
public:
    void configure(bool master_sound, const GuiNotificationPreferences& preferences);
    bool notify(const AlertEvent& event) override;

private:
    mutable std::mutex mutex_;
    bool master_sound_ = true;
    GuiNotificationPreferences preferences_;
    SystemAlertSoundNotifier sound_;
};

// Owns the MonitoringSession and its SQLite/history work on a dedicated worker
// thread. The UI thread only receives coalesced immutable snapshots and short
// status/operation notices through PostMessage. Target mutations apply live
// whether monitoring is running or stopped; settings are saved atomically and
// applied to the running session at most once. Chart color changes persist
// without restarting the monitoring worker.
class MonitoringHost final {
public:
    MonitoringHost(HWND window, UINT update_message, UINT status_message, UINT shutdown_message,
                    UINT operation_message, GuiSettings initial_settings,
                    std::filesystem::path database_path, std::filesystem::path settings_path);
    ~MonitoringHost();
    MonitoringHost(const MonitoringHost&) = delete;
    MonitoringHost& operator=(const MonitoringHost&) = delete;

    // Starts the background lifecycle thread. On thread startup failure fills
    // error and returns false.
    bool start(std::string& error);
    // Queues a non-blocking command for the lifecycle thread. Consecutive
    // Start/Stop duplicates are coalesced and the queue is bounded.
    void request_start();
    void request_stop();
    // Requests clean shutdown; shutdown_message is posted when session close
    // and the worker join have completed. Idempotent.
    void request_shutdown() noexcept;

    // Asynchronous management requests. Each returns its request ID (0 when
    // the host is shutting down). Results arrive through operation_message and
    // are drained with take_operation_results().
    std::uint64_t request_add_target(std::string display_name, std::string address, bool enabled);
    std::uint64_t request_edit_target(std::string target_id, std::string display_name,
                                      std::string address, bool enabled);
    std::uint64_t request_remove_target(std::string target_id);
    std::uint64_t request_apply_settings(const GuiSettings& settings);
    std::uint64_t request_set_target_colors(
        std::map<std::string, std::uint32_t, std::less<>> target_colors);

    [[nodiscard]] MonitoringHostStatus status() const;
    // Removes the single coalesced pending snapshot and drains the bounded
    // pending alert queue (plus its dropped count) for the UI thread.
    [[nodiscard]] MonitoringHostUpdate take_pending_update();
    [[nodiscard]] std::vector<HostOperationResult> take_operation_results();
    void configure_notification_sound(bool master_sound,
                                      const GuiNotificationPreferences& preferences);

private:
    enum class CommandType {
        Start,
        Stop,
        Shutdown,
        AddTarget,
        EditTarget,
        RemoveTarget,
        ApplySettings,
        SetTargetColors
    };
    struct Command {
        CommandType type = CommandType::Start;
        std::uint64_t request_id = 0;
        std::string target_id;
        std::string display_name;
        std::string address;
        bool enabled = true;
        GuiSettings settings;
        std::map<std::string, std::uint32_t, std::less<>> target_colors;
    };
    static constexpr std::size_t max_queued_commands = 32;

    void lifecycle_main();
    void watcher_main(MonitoringMailbox* mailbox);
    void set_status(HostPhase phase, bool session_ready, bool monitoring_running, bool error,
                    std::string message);
    void post(UINT message) const noexcept;
    std::uint64_t enqueue_operation(Command command);
    void queue_update(MonitoringMailboxUpdate update);
    void post_operation_result(HostOperationResult result);

    HWND window_ = nullptr;
    UINT update_message_ = 0;
    UINT status_message_ = 0;
    UINT shutdown_message_ = 0;
    UINT operation_message_ = 0;
    GuiSettings initial_settings_;
    std::filesystem::path database_path_;
    std::filesystem::path settings_path_;

    std::thread lifecycle_thread_;
    std::thread watcher_thread_;
    std::atomic<bool> started_{false};
    std::atomic<bool> shutdown_requested_{false};
    std::atomic<bool> watcher_stop_{false};
    std::atomic<std::int64_t> owned_session_id_{0};
    std::atomic<std::uint64_t> next_request_id_{0};

    std::mutex command_mutex_;
    std::condition_variable command_cv_;
    std::deque<Command> commands_;

    mutable std::mutex status_mutex_;
    MonitoringHostStatus status_;

    std::mutex pending_mutex_;
    std::optional<MonitoringSnapshot> pending_snapshot_;
    // Newest mailbox sequence already queued, including snapshots already
    // drained by the UI. Prevents a delayed watcher batch replacing a target
    // mutation's newer snapshot.
    std::uint64_t last_snapshot_sequence_ = 0;
    AlertNoticeQueue pending_alerts_;
    bool update_posted_ = false;

    std::mutex operation_mutex_;
    std::vector<HostOperationResult> operation_results_;

    // Category-aware native notifier for GUI alert sounds.
    GuiAlertSoundNotifier sound_notifier_;
};
}
