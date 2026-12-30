#pragma once

#include "dashboard_view.hpp"
#include "monitoring_host.hpp"

#include "mnm/app/connection_info_controller.hpp"
#include "mnm/app/dns_catalog.hpp"
#include "mnm/app/dns_benchmark.hpp"
#include "mnm/app/dns_controller.hpp"
#include "mnm/app/dns_manager.hpp"
#include "mnm/app/history_quality_controller.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>

namespace mnm::ui::win32 {
// Main dashboard window. The UI thread only paints immutable snapshots and
// posts asynchronous commands; MonitoringSession, SQLite, settings persistence
// and mailbox draining run on background threads owned by MonitoringHost.
class AppWindow final {
public:
    AppWindow() = default;
    ~AppWindow();
    AppWindow(const AppWindow&) = delete;
    AppWindow& operator=(const AppWindow&) = delete;

    // Initializes graphics/window resources, starts the background session
    // host, and shows the main window. On failure releases resources, fills
    // error with a user-readable message, and returns false.
    bool create(HINSTANCE instance, int show_command, std::wstring& error);
    // Runs the standard message loop and returns the process exit code.
    int run_message_loop() noexcept;

private:
    static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT handle_message(UINT message, WPARAM wparam, LPARAM lparam);
    void on_paint() noexcept;
    void on_dpi_changed(UINT new_dpi, const RECT& suggested) noexcept;
    void on_snapshot_message();
    void on_host_status_message();
    void record_snapshot_notifications(const MonitoringSnapshot& snapshot);
    void push_notification(NotificationKind kind, NotificationSeverity severity,
                           std::wstring title, std::wstring detail);
    void on_history_quality_message();
    void on_host_operation_message();
    void on_connection_info_message();
    void request_connection_info(bool force_refresh);
    void initialize_dns(const std::filesystem::path& data_directory);
    void initialize_dns_benchmark();
    void on_dns_message();
    void on_dns_benchmark_message();
    void open_dns_benchmark();
    void begin_dns_benchmark(DnsBenchmarkScope scope, std::size_t filtered_index = 0);
    void cancel_dns_benchmark();
    void close_dns_benchmark();
    void scroll_dns_benchmark(long wheel_delta);
    void set_dns_benchmark_scrollbar_from_y(float y_dip);
    [[nodiscard]] bool dns_benchmark_point_in_scroll_area(float x_dip,
                                                          float y_dip) const noexcept;
    void request_dns_load(bool force_refresh);
    void rebuild_dns_catalog_view();
    void sync_dns_snapshot(const DnsManagerSnapshot& snapshot);
    void select_dns_catalog_entry(std::size_t filtered_index);
    void set_dns_automatic(DnsProtocol protocol);
    void begin_dns_apply(bool ipv4, bool ipv6);
    void begin_dns_restore_previous();
    void confirm_dns_change();
    void cancel_dns_confirmation();
    void begin_dns_form(bool editing);
    void save_dns_form();
    void delete_dns_catalog_entry();
    void restore_dns_builtins();
    void request_dns_flush();
    void copy_dns_selection();
    void scroll_dns_catalog(long wheel_delta);
    void set_dns_catalog_scrollbar_from_y(float y_dip);
    bool dns_catalog_point_in_scroll_area(float x_dip, float y_dip) const noexcept;
    void on_char(WPARAM wparam);
    void on_key_down(WPARAM wparam);
    void on_timer(WPARAM wparam);
    void on_shutdown_done();
    void on_mouse_move(LPARAM lparam);
    void on_left_button_down(LPARAM lparam);
    void on_left_button_up(LPARAM lparam);
    [[nodiscard]] DashboardHit control_at(LPARAM lparam) const noexcept;
    void update_hover(DashboardControl control, std::size_t index = 0);
    void activate_control(DashboardControl control, std::size_t index);
    void request_start_stop(bool start);
    void request_toggle_monitoring();
    void request_history(std::size_t offset);
    void request_quality();
    void leave_history_quality_views();
    void select_target(std::size_t index);
    void reset_target_form();
    [[nodiscard]] bool targets_mutable() const noexcept;
    [[nodiscard]] bool settings_mutable() const noexcept;
    void send_target_save();
    void send_target_delete();
    void apply_target_color(bool use_default, std::uint32_t color);
    void send_settings_save();
    void apply_settings_to_ui(const GuiSettings& settings);
    void preview_appearance_settings();
    void apply_effective_motion();
    GuiNotificationPreference notification_preference(GuiNotificationCategory category) const noexcept;
    bool should_display_notification(GuiNotificationCategory category) const noexcept;
    void record_diagnostic_notifications();
    // Lightweight presentation transitions (view switch fade/slide, state
    // change pulse, hover blend). The timer only runs while values move.
    void trigger_view_transition(int direction);
    void update_live_state_pulse();
    [[nodiscard]] int live_state_key() const noexcept;
    void start_animation_timer();
    void stop_animation_timer();
    void tick_animation();
    // Keyboard focus navigation over the currently enabled controls.
    void move_focus(bool reverse);
    void validate_focus();
    void client_size_dip(float& width_dip, float& height_dip) const noexcept;

    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    UINT dpi_ = 96;
    GraphicsResources graphics_;
    DashboardView view_;
    DashboardModel model_;
    AlertDiagnosticsModel alerts_model_;
    DashboardUiState ui_state_;
    HistoryQualityUiState history_quality_;
    TargetsUiState targets_state_;
    SettingsUiState settings_state_;
    GuiSettings applied_settings_;
    GuiSettings pending_settings_;
    std::map<std::string, std::uint32_t, std::less<>> pending_target_colors_;
    std::filesystem::path database_path_;
    std::filesystem::path settings_path_;
    std::unique_ptr<MonitoringHost> host_;
    std::unique_ptr<HistoryQualityController> history_controller_;
    std::unique_ptr<ConnectionInfoController> connection_controller_;
    std::unique_ptr<DnsController> dns_controller_;
    std::unique_ptr<DnsBenchmarkSession> dns_benchmark_session_;
    std::atomic<bool> dns_benchmark_notify_pending_{false};
    DnsCatalog dns_catalog_;
    std::shared_ptr<DnsRollbackStore> dns_rollback_store_;
    std::filesystem::path dns_catalog_path_;
    std::filesystem::path dns_rollback_path_;
    std::vector<DnsCatalogEntry> dns_filtered_entries_;
    DnsApplyPlan dns_pending_plan_;
    bool dns_pending_restore_ = false;
    bool dns_requested_once_ = false;
    std::uint64_t history_generation_ = 0;
    std::uint64_t quality_generation_ = 0;
    std::uint64_t connection_generation_ = 0;
    std::uint64_t active_operation_id_ = 0;
    DashboardControl hot_control_ = DashboardControl::None;
    DashboardControl pressed_control_ = DashboardControl::None;
    std::size_t pressed_index_ = 0;
    DashboardControl focused_control_ = DashboardControl::None;
    std::size_t focused_index_ = 0;
    int last_live_state_ = -1;
    int last_notification_run_state_ = -1;
    std::map<std::string, int, std::less<>> last_target_notification_states_;
    std::map<std::string, int, std::less<>> last_diagnostic_states_;
    bool system_animations_enabled_ = true;
    SystemAlertSoundNotifier notification_sound_;
    bool animations_enabled_ = true;
    bool animation_timer_active_ = false;
    std::uint64_t last_animation_tick_ = 0;
    bool tracking_mouse_ = false;
    bool class_registered_ = false;
    bool graphics_error_reported_ = false;
    bool closing_ = false;
    bool shutdown_done_ = false;
};
}  // namespace mnm::ui::win32
