#pragma once

#include "graphics_resources.hpp"
#include "mnm/app/alert_diagnostics_model.hpp"
#include "mnm/app/connection_info.hpp"
#include "mnm/app/dashboard_model.hpp"
#include "mnm/app/gui_settings.hpp"
#include "mnm/app/history_quality_controller.hpp"
#include "mnm/app/live_presentation.hpp"
#include "dns_view_state.hpp"

#include <dwrite.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace mnm::ui::win32 {
inline constexpr std::size_t target_page_size = 7;

// Live "Connection Information" card state. `loading` is true while any
// lookup (initial, cache hit, or manual Refresh) is pending; `result` holds
// only the latest accepted provider response, and `last_success` records the
// completion time of the latest successful lookup. A failed refresh replaces
// the displayed result with the error instead of presenting old values as
// current, while last_success remains available for the footer.
struct ConnectionInfoUiState {
    bool loading = false;
    bool has_result = false;
    bool result_ok = false;
    ConnectionLookupResult result;
    bool has_last_success = false;
    std::chrono::system_clock::time_point last_success{};
};

enum class NotificationKind { Monitoring, Target, Alert, Diagnostic };
enum class NotificationSeverity { Info, Success, Warning, Critical };

// UI-only notification row. Core alert and diagnostic models remain the source
// of truth; this presentation type also carries observed monitoring/target
// transitions that do not have a persistent core event type.
struct NotificationUi {
    NotificationKind kind = NotificationKind::Monitoring;
    NotificationSeverity severity = NotificationSeverity::Info;
    std::wstring title;
    std::wstring detail;
    std::chrono::system_clock::time_point observed_at{};
};

struct DashboardUiState {
    bool host_ready = false;
    bool host_running = false;
    bool command_pending = false;
    bool closing = false;
    // True only when the monitoring session itself is unavailable (startup
    // failed or the background host could not start).
    bool host_error = false;
    // True when the latest host message reports a recoverable command error,
    // for example a failed Start request while the session remains usable.
    bool host_message_error = false;
    std::string host_message;
    // Presentation-only transition values computed by AppWindow (0..1 fade,
    // small DIP slide offset, 0..1 state-change pulse, 0..1 hover blend).
    // Static defaults render the same layout with no animation.
    float view_fade = 1.0f;
    float view_slide = 0.0f;
    float state_pulse = 0.0f;
    float hover_blend = 1.0f;
    std::size_t hot_control_index = 0;
    std::size_t pressed_control_index = 0;
    // Per-target expanded detail rows on the Live view.
    LiveRowExpansionModel live_rows;
    // Current page of the wrapped, paged Live chart legend.
    std::size_t chart_legend_page = 0;
    // Persisted per-target chart colors mirrored from applied settings.
    std::map<std::string, std::uint32_t, std::less<>> target_colors;
    GuiAccent accent = GuiAccent::Red;
    GuiDensity density = GuiDensity::Comfortable;
    GuiSidebarLabelBehavior sidebar_labels = GuiSidebarLabelBehavior::OnHover;
    bool reduced_motion = false;
    bool show_disabled_target_series = true;
    // Public connection card on the Live view (async lookup, manual refresh).
    ConnectionInfoUiState connection;
    // DNS manager page state (catalog, adapter selection, apply/flush states).
    DnsUiState dns;
    // Bounded, newest-first UI-observed monitoring and target transitions.
    std::vector<NotificationUi> notifications;
};

enum class DashboardViewMode { Live, History, Quality, Targets, Dns, Settings };

struct HistoryQualityUiState {
    DashboardViewMode view = DashboardViewMode::Live;
    HistoryRangePreset history_range = HistoryRangePreset::Last7Days;
    QualityPeriodPreset quality_range = QualityPeriodPreset::Last7Days;
    std::size_t history_offset = 0;
    std::optional<HistoryViewData> history;
    std::optional<QualityViewData> quality;
    bool history_loading = false;
    bool quality_loading = false;
    // Live SQLite session owned by this process; only this row may be Active.
    std::int64_t current_session_id = 0;
    // Optional stored-history target selected from the Targets page. Empty keeps
    // the existing all-target history behavior unchanged.
    std::string history_target_id;
    std::wstring history_target_label;
    bool chart_grid = true;
    bool chart_legend = true;
    bool chart_disabled_targets = true;
    // Theme used for rendering; previews the Settings selection.
    GuiTheme theme = GuiTheme::Dark;
};

struct TargetsUiState {
    std::size_t page = 0;
    // Empty edit_id means the form is in Add mode.
    std::wstring edit_id;
    std::wstring name;
    std::wstring address;
    bool enabled = true;
    // 0 = none, 1 = name field, 2 = address field.
    int focus = 0;
    bool busy = false;
    std::string message;
    bool message_error = false;
};

enum class SettingsSection { Monitoring, Notifications, Appearance, Charts };

struct SettingsUiState {
    SettingsSection section = SettingsSection::Monitoring;
    std::wstring interval_text = L"1000";
    std::wstring timeout_text = L"1000";
    bool sound_enabled = true;
    bool visual_enabled = true;
    GuiTheme theme = GuiTheme::Dark;
    GuiNotificationPreferences notifications;
    GuiAccent accent = GuiAccent::Red;
    GuiDensity density = GuiDensity::Comfortable;
    GuiSidebarLabelBehavior sidebar_labels = GuiSidebarLabelBehavior::OnHover;
    bool reduced_motion = false;
    GuiHistoryRange default_history_range = GuiHistoryRange::Last7Days;
    bool chart_grid = true;
    bool chart_legend = true;
    bool chart_disabled_targets = true;
    // 0 = none, 1 = interval field, 2 = timeout field.
    int focus = 0;
    bool busy = false;
    std::string message;
    bool message_error = false;
    std::string file_notice;
    bool file_warning = false;
};

enum class DashboardControl {
    None,
    ToggleMonitoring,
    ViewLive,
    ViewHistory,
    ViewQuality,
    ViewTargets,
    ViewDns,
    ViewSettings,
    HistoryPrev,
    HistoryNext,
    HistoryRange24h,
    HistoryRange7d,
    HistoryRange30d,
    HistoryRangeAll,
    QualityRange24h,
    QualityRange7d,
    QualityRange30d,
    LiveRowToggle,
    ChartLegend,
    ChartLegendPrev,
    ChartLegendNext,
    ConnectionRefresh,
    TargetRow,
    TargetsPrev,
    TargetsNext,
    TargetsNew,
    TargetsSave,
    TargetsDelete,
    TargetFieldName,
    TargetFieldAddress,
    TargetEnabled,
    TargetColorDefault,
    TargetColor,
    TargetHistory,
    HistoryTargetClear,
    SettingsFieldInterval,
    SettingsFieldTimeout,
    SettingsSound,
    SettingsVisual,
    SettingsThemeDark,
    SettingsThemeLight,
    SettingsDefaults,
    SettingsSave,
    SettingsSectionTab,
    SettingsNotificationSound,
    SettingsNotificationVisual,
    SettingsAccent,
    SettingsDensity,
    SettingsSidebarLabels,
    SettingsReducedMotion,
    SettingsHistoryRange,
    SettingsChartGrid,
    SettingsChartLegend,
    SettingsChartDisabledTargets,
    DnsAdapterSelector,
    DnsAdapterRow,
    DnsAdapterListPrev,
    DnsAdapterListNext,
    DnsRefreshAdapters,
    DnsRestorePrevious,
    DnsFlush,
    DnsBenchmarkOpen,
    DnsCatalogTest,
    DnsCatalogApply,
    DnsBenchmarkQueriesDown,
    DnsBenchmarkQueriesUp,
    DnsBenchmarkIcmpProbesDown,
    DnsBenchmarkIcmpProbesUp,
    DnsBenchmarkConcurrencyDown,
    DnsBenchmarkConcurrencyUp,
    DnsBenchmarkQueryField,
    DnsBenchmarkUdpToggle,
    DnsBenchmarkTcpToggle,
    DnsBenchmarkIcmpToggle,
    DnsBenchmarkTestAll,
    DnsBenchmarkTestSelected,
    DnsBenchmarkTestIndividual,
    DnsBenchmarkAdvancedToggle,
    DnsBenchmarkCancel,
    DnsBenchmarkClose,
    DnsBenchmarkResultsPrev,
    DnsBenchmarkResultsNext,
    DnsBenchmarkResultsScrollbar,
    DnsCatalogFilter,
    DnsProtocolFilter,
    DnsSearchField,
    DnsSearchClear,
    DnsCatalogRow,
    DnsCatalogPrev,
    DnsCatalogNext,
    DnsCatalogScrollbar,
    DnsCatalogCopy,
    DnsCatalogAdd,
    DnsCatalogEdit,
    DnsCatalogDelete,
    DnsCatalogRestoreBuiltins,
    DnsIpv4Automatic,
    DnsIpv4Apply,
    DnsIpv6Automatic,
    DnsIpv6Apply,
    DnsApplyBoth,
    DnsConfirmApply,
    DnsConfirmCancel,
    DnsFormName,
    DnsFormPrimary,
    DnsFormSecondary,
    DnsFormProtocolIpv4,
    DnsFormProtocolIpv6,
    DnsFormSave,
    DnsFormCancel
};

struct DashboardHit {
    DashboardControl control = DashboardControl::None;
    std::size_t index = 0;
};

struct DnsScrollInfo {
    D2D1_RECT_F viewport{};
    D2D1_RECT_F track{};
    D2D1_RECT_F thumb{};
    std::size_t visible_rows = 0;
    std::size_t max_scroll = 0;
};

// Owns DPI-independent DirectWrite text formats and renders the dashboard
// through a GraphicsResources render target. UI-thread-only.
class DashboardView final {
public:
    DashboardView() = default;
    ~DashboardView();
    DashboardView(const DashboardView&) = delete;
    DashboardView& operator=(const DashboardView&) = delete;

    HRESULT initialize(IDWriteFactory* factory) noexcept;
    void release() noexcept;

    // Draws one frame in DIP coordinates using history_quality.theme. Returns
    // D2DERR_RECREATE_TARGET when the caller should release device resources
    // and repaint. `focused` is highlighted with a visible keyboard ring.
    HRESULT render(GraphicsResources& graphics, const DashboardModel& model,
                   const AlertDiagnosticsModel& alerts, const DashboardUiState& ui,
                   const HistoryQualityUiState& history_quality,
                   const TargetsUiState& targets, const SettingsUiState& settings,
                   DashboardControl hot, DashboardControl pressed,
                   DashboardControl focused = DashboardControl::None,
                   std::size_t focused_index = 0) noexcept;

    // Maps client DIP coordinates to an enabled monitoring or navigation control.
    [[nodiscard]] DashboardHit hit_test(float x_dip, float y_dip, float width_dip,
                                        float height_dip, const DashboardModel& model,
                                        const DashboardUiState& ui,
                                        const HistoryQualityUiState& history_quality,
                                        const TargetsUiState& targets,
                                        const SettingsUiState& settings,
                                        DashboardControl current_hot = DashboardControl::None) const noexcept;

    // Returns enabled controls in visual Tab order for the current view.
    [[nodiscard]] std::vector<DashboardHit> focusable_controls(
        float width_dip, float height_dip, const DashboardModel& model,
        const DashboardUiState& ui, const HistoryQualityUiState& history_quality,
        const TargetsUiState& targets, const SettingsUiState& settings) const;

    // Returns the requested Live chart legend page clamped to the pages that
    // currently exist at this client size.
    [[nodiscard]] std::size_t normalize_chart_legend_page(
        float width_dip, float height_dip, const DashboardModel& model,
        const DashboardUiState& ui) const noexcept;

    [[nodiscard]] DnsScrollInfo dns_scroll_info(float width_dip, float height_dip,
                                                const DashboardUiState& ui) const noexcept;
    [[nodiscard]] DnsScrollInfo dns_benchmark_scroll_info(
        float width_dip, float height_dip, const DashboardUiState& ui) const noexcept;

private:
    IDWriteFactory* dwrite_factory_ = nullptr;  // Non-owning; owned by GraphicsResources.
    IDWriteTextFormat* brand_format_ = nullptr;
    IDWriteTextFormat* status_value_format_ = nullptr;
    IDWriteTextFormat* kpi_value_format_ = nullptr;
    IDWriteTextFormat* kpi_label_format_ = nullptr;
    IDWriteTextFormat* section_format_ = nullptr;
    IDWriteTextFormat* body_bold_format_ = nullptr;
    IDWriteTextFormat* small_left_format_ = nullptr;
    IDWriteTextFormat* small_wrap_left_format_ = nullptr;
    IDWriteTextFormat* small_right_format_ = nullptr;
    IDWriteTextFormat* small_center_format_ = nullptr;
    IDWriteTextFormat* small_bold_left_format_ = nullptr;
    IDWriteTextFormat* small_bold_right_format_ = nullptr;
    IDWriteTextFormat* button_format_ = nullptr;
    IDWriteTextFormat* pill_format_ = nullptr;
    IDWriteTextFormat* center_format_ = nullptr;
    IDWriteTextFormat* input_format_ = nullptr;
    IDWriteTextFormat* tooltip_format_ = nullptr;
};
}  // namespace mnm::ui::win32
