#include "dashboard_view.hpp"

#include "mnm/app/quality_presentation.hpp"

#include <d2d1helper.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <ctime>
#include <cwchar>
#include <iomanip>
#include <iterator>
#include <locale>
#include <sstream>
#include <string_view>
#include <utility>
#include <vector>

namespace mnm::ui::win32 {
namespace {
constexpr wchar_t kFontFamily[] = L"Segoe UI";
constexpr float kMargin = 18.0f;
constexpr float kGap = 12.0f;
constexpr float kButtonWidth = 104.0f;
constexpr float kButtonHeight = 30.0f;
constexpr float kButtonGap = 8.0f;
constexpr float kStatusTop = 68.0f;
constexpr float kKpiHeight = 50.0f;
constexpr float kKpiGap = 8.0f;
constexpr float kBannerHeight = 32.0f;
constexpr float kBannerGap = 8.0f;
constexpr float kContentGap = 12.0f;
constexpr float kTableTitleHeight = 44.0f;
constexpr float kRowHeight = 28.0f;
constexpr float kLiveRowHeight = 34.0f;
constexpr float kLiveDetailHeight = 52.0f;
constexpr float kLiveToggleWidth = 96.0f;
constexpr float kChartMinHeight = 160.0f;
constexpr float kSidebarMinWidth = 280.0f;
constexpr float kSidebarMaxWidth = 350.0f;
constexpr float kSidebarGap = 12.0f;
constexpr float kAlertRowHeight = 50.0f;
constexpr float kDiagnosticRowHeight = 58.0f;
constexpr float kNotificationRowHeight = 56.0f;
constexpr float kNavSidebarWidth = 68.0f;
constexpr float kNavButtonWidth = 44.0f;
constexpr float kNavButtonHeight = 42.0f;
constexpr float kNavButtonGap = 8.0f;
constexpr float kNavTop = 18.0f;
constexpr float kManageToolbarHeight = 48.0f;
constexpr float kTargetRowHeight = 42.0f;
constexpr float kManageButtonHeight = 32.0f;
constexpr float kDnsCatalogRowHeight = 56.0f;
constexpr float kDnsBenchmarkResultRowHeight = 92.0f;
constexpr std::size_t kDnsAdapterDropdownRows = 6;
constexpr float kRangeButtonWidth = 48.0f;
constexpr float kRangeButtonGap = 6.0f;
constexpr float kHistoryRowHeight = 40.0f;
constexpr float kHistoryToolbarHeight = 50.0f;
constexpr float kQualityToolbarHeight = 50.0f;
constexpr float kQualityInfoHeight = 100.0f;
constexpr std::size_t kHistoryVisibleSessions = history_session_page_size;

bool g_compact_density = false;
bool g_sidebar_always_visible = false;

float nav_sidebar_width() noexcept {
    // Labels are floating overlays; the navigation rail never expands.
    return kNavSidebarWidth;
}
float live_row_height() noexcept { return g_compact_density ? 30.0f : kLiveRowHeight; }
float live_detail_height() noexcept { return g_compact_density ? 46.0f : kLiveDetailHeight; }
float target_row_height() noexcept { return g_compact_density ? 36.0f : kTargetRowHeight; }
float dns_catalog_row_height() noexcept { return g_compact_density ? 46.0f : kDnsCatalogRowHeight; }
float history_row_height() noexcept { return g_compact_density ? 34.0f : kHistoryRowHeight; }

float content_left() noexcept {
    return nav_sidebar_width() + (g_compact_density ? 12.0f : kMargin);
}

// ---------------------------------------------------------------------------
// Design tokens and themes. Every surface, text and state colour comes from
// the active palette; dark is the default and light is persisted via settings.
// ---------------------------------------------------------------------------
struct Palette {
    UINT32 bg = 0;
    UINT32 header = 0;
    UINT32 surface = 0;
    UINT32 surface_alt = 0;
    UINT32 border = 0;
    UINT32 grid = 0;
    UINT32 divider = 0;
    UINT32 text = 0;
    UINT32 text_secondary = 0;
    UINT32 text_muted = 0;
    UINT32 accent = 0;
    UINT32 accent_hover = 0;
    UINT32 accent_pressed = 0;
    UINT32 accent_soft = 0;
    UINT32 on_accent = 0xFFFFFFFFu;
    UINT32 focus_ring = 0;
    UINT32 danger = 0;
    UINT32 danger_hover = 0;
    UINT32 danger_pressed = 0;
    UINT32 danger_text = 0;
    UINT32 success = 0;
    UINT32 warning = 0;
    UINT32 warning_soft = 0;
    UINT32 info = 0;
    UINT32 disabled_bg = 0;
    UINT32 disabled_border = 0;
    UINT32 disabled_text = 0;
    std::array<UINT32, 8> series{};
};

const Palette& dark_palette() {
    static const Palette p{
        0x0A0B0Du,  // bg
        0x111214u,  // header / navigation rail
        0x15171Au,  // surface
        0x101214u,  // surface_alt
        0x292C31u,  // border
        0x22252Au,  // grid
        0x202328u,  // divider
        0xF2F3F5u,  // text
        0xA1A5ACu,  // text_secondary
        0x6D737Cu,  // text_muted
        0xD64B4Bu,  // accent
        0xEB6262u,  // accent_hover
        0xA93636u,  // accent_pressed
        0x341C1Fu,  // accent_soft
        0xFFFFFFFFu,  // on_accent
        0xF08A8Au,  // focus_ring
        0xD64B4Bu,  // danger
        0xEB6262u,  // danger_hover
        0xA93636u,  // danger_pressed
        0xF18B87u,  // danger_text
        0x8BCB9Bu,  // success
        0xD0A15Bu,  // warning
        0x33291Cu,  // warning_soft
        0xA4ACB8u,  // info
        0x1D2025u,  // disabled_bg
        0x2D3137u,  // disabled_border
        0x656B73u,  // disabled_text
        std::array<UINT32, 8>{
            0x58A6FFu, 0x3FB950u, 0xD29922u, 0xBC8CFFu,
            0xF778BAu, 0x39C5CFu, 0xFF7B72u, 0xA5D6FFu,
        }};
    return p;
}

const Palette& light_palette() {
    static const Palette p{
        0xF1F1F2u,  // bg
        0xFFFFFFu,  // header / navigation rail
        0xFFFFFFu,  // surface
        0xF6F6F7u,  // surface_alt
        0xD9D9DCu,  // border
        0xE7E7E9u,  // grid
        0xE4E4E6u,  // divider
        0x202226u,  // text
        0x5B5E65u,  // text_secondary
        0x858991u,  // text_muted
        0xC83F43u,  // accent
        0xE25B5Fu,  // accent_hover
        0x9E2E32u,  // accent_pressed
        0xF7E4E5u,  // accent_soft
        0xFFFFFFFFu,  // on_accent
        0xC83F43u,  // focus_ring
        0xC83F43u,  // danger
        0xE25B5Fu,  // danger_hover
        0x9E2E32u,  // danger_pressed
        0xA92F33u,  // danger_text
        0x367A49u,  // success
        0x9A6A1Fu,  // warning
        0xFAF0DFu,  // warning_soft
        0x626873u,  // info
        0xEEEEF0u,  // disabled_bg
        0xD9D9DCu,  // disabled_border
        0x989BA2u,  // disabled_text
        std::array<UINT32, 8>{
            0x2563EBu, 0x1A7F37u, 0xB45309u, 0x8250DFu,
            0xBF3989u, 0x0E7490u, 0xCF222Eu, 0x57606Au,
        }};
    return p;
}

Palette g_palette_storage = dark_palette();
const Palette* g_active_palette = &g_palette_storage;
const Palette& pal() noexcept { return *g_active_palette; }

void activate_palette(GuiTheme theme, GuiAccent accent) noexcept {
    g_palette_storage = theme == GuiTheme::Light ? light_palette() : dark_palette();
    if (accent == GuiAccent::Blue) {
        if (theme == GuiTheme::Light) {
            g_palette_storage.accent = 0x2563EBu;
            g_palette_storage.accent_hover = 0x1D4ED8u;
            g_palette_storage.accent_pressed = 0x1E40AFu;
            g_palette_storage.accent_soft = 0xE4EDFFu;
            g_palette_storage.focus_ring = 0x1D4ED8u;
        } else {
            g_palette_storage.accent = 0x2F7BEAu;
            g_palette_storage.accent_hover = 0x4A92F5u;
            g_palette_storage.accent_pressed = 0x1E5FC4u;
            g_palette_storage.accent_soft = 0x1A2E4Au;
            g_palette_storage.focus_ring = 0x7DB5FFu;
        }
    } else if (accent == GuiAccent::Mono) {
        if (theme == GuiTheme::Light) {
            g_palette_storage.accent = 0x34373Du;
            g_palette_storage.accent_hover = 0x555A62u;
            g_palette_storage.accent_pressed = 0x202226u;
            g_palette_storage.accent_soft = 0xE6E7E9u;
            g_palette_storage.on_accent = 0xFFFFFFFFu;
            g_palette_storage.focus_ring = 0x34373Du;
        } else {
            g_palette_storage.accent = 0xE8E8E8u;
            g_palette_storage.accent_hover = 0xFFFFFFFFu;
            g_palette_storage.accent_pressed = 0xB5B5B5u;
            g_palette_storage.accent_soft = 0x2A2C30u;
            g_palette_storage.on_accent = 0x111214u;
            g_palette_storage.focus_ring = 0xFFFFFFFFu;
        }
    }
    g_active_palette = &g_palette_storage;
}
float g_hover_blend = 1.0f;
bool g_chart_grid = true;
bool g_chart_legend = true;
bool g_chart_disabled_targets = true;

#define kBg (pal().bg)
#define kCardBg (pal().surface)
#define kCardBgDark (pal().surface_alt)
#define kBorder (pal().border)
#define kGrid (pal().grid)
#define kText (pal().text)
#define kTextSecondary (pal().text_secondary)
#define kTextMuted (pal().text_muted)
#define kBlue (pal().accent)
#define kBlueHover (pal().accent_hover)
#define kBluePressed (pal().accent_pressed)
#define kRed (pal().danger)
#define kRedHover (pal().danger_hover)
#define kRedPressed (pal().danger_pressed)
#define kGreen (pal().success)
#define kOrange (pal().warning)
#define kDisabledBg (pal().disabled_bg)
#define kDisabledBorder (pal().disabled_border)
#define kDisabledText (pal().disabled_text)
#define kSeriesPalette (pal().series)

struct LiveRowGeometry {
    std::size_t target_index = 0;
    float top = 0.0f;
    float height = live_row_height();
    bool expanded = false;
    D2D1_RECT_F toggle{};
    D2D1_RECT_F detail{};
};

struct Layout {
    D2D1_RECT_F title{};
    D2D1_RECT_F subtitle{};
    D2D1_RECT_F toggle_button{};
    D2D1_POINT_2F lamp_center{};
    float lamp_radius = 5.0f;
    D2D1_RECT_F kpi_targets{};
    D2D1_RECT_F kpi_cycles{};
    D2D1_RECT_F banner{};
    D2D1_RECT_F table_card{};
    D2D1_RECT_F chart_card{};
    D2D1_RECT_F chart_plot{};
    D2D1_RECT_F connection_card{};
    D2D1_RECT_F connection_refresh_button{};
    D2D1_RECT_F alerts_card{};
    D2D1_RECT_F diagnostics_card{};
    D2D1_RECT_F notifications_card{};
    D2D1_RECT_F nav_live{};
    D2D1_RECT_F nav_history{};
    D2D1_RECT_F nav_quality{};
    D2D1_RECT_F nav_targets{};
    D2D1_RECT_F nav_dns{};
    D2D1_RECT_F nav_settings{};
    float table_first_row_y = 0.0f;
    std::vector<LiveRowGeometry> live_rows;
    std::size_t table_visible_rows = 0;
    bool table_overflow = false;
    float table_overflow_y = 0.0f;
    std::size_t chart_legend_columns = 1;
    std::size_t chart_legend_page = 0;
    std::size_t chart_legend_page_count = 0;
    std::size_t chart_legend_first = 0;
    std::size_t chart_legend_count = 0;
    D2D1_RECT_F chart_caption{};
    D2D1_RECT_F chart_legend_page_label{};
    D2D1_RECT_F chart_legend_prev{};
    D2D1_RECT_F chart_legend_next{};
};

struct HistoryPageLayout {
    D2D1_RECT_F toolbar{};
    D2D1_RECT_F sessions{};
    D2D1_RECT_F latency{};
    D2D1_RECT_F loss{};
    D2D1_RECT_F latency_plot{};
    D2D1_RECT_F loss_plot{};
    D2D1_RECT_F prev_button{};
    D2D1_RECT_F next_button{};
    std::array<D2D1_RECT_F, 4> range_buttons{};
    D2D1_RECT_F target_filter{};
    D2D1_RECT_F target_filter_clear{};
};

struct QualityPageLayout {
    D2D1_RECT_F toolbar{};
    D2D1_RECT_F comparison{};
    D2D1_RECT_F hourly{};
    D2D1_RECT_F info{};
    std::array<D2D1_RECT_F, 3> range_buttons{};
};

struct TargetsPageLayout {
    D2D1_RECT_F toolbar{};
    D2D1_RECT_F new_button{};
    D2D1_RECT_F list{};
    D2D1_RECT_F form{};
    D2D1_RECT_F prev_button{};
    D2D1_RECT_F next_button{};
    std::array<D2D1_RECT_F, target_page_size> history_buttons{};
    D2D1_RECT_F name_field{};
    D2D1_RECT_F address_field{};
    D2D1_RECT_F enabled_box{};
    std::array<D2D1_RECT_F, 8> color_swatches{};
    D2D1_RECT_F color_default_button{};
    D2D1_RECT_F save_button{};
    D2D1_RECT_F delete_button{};
};

struct SettingsPageLayout {
    D2D1_RECT_F toolbar{};
    D2D1_RECT_F card{};
    std::array<D2D1_RECT_F, 4> section_tabs{};
    D2D1_RECT_F content{};
    D2D1_RECT_F monitoring_group{};
    D2D1_RECT_F notifications_group{};
    D2D1_RECT_F appearance_group{};
    D2D1_RECT_F charts_group{};
    D2D1_RECT_F interval_field{};
    D2D1_RECT_F timeout_field{};
    D2D1_RECT_F sound_box{};
    D2D1_RECT_F visual_box{};
    D2D1_RECT_F theme_dark_button{};
    D2D1_RECT_F theme_light_button{};
    D2D1_RECT_F reduced_motion_box{};
    std::array<D2D1_RECT_F, 5> notification_sound{};
    std::array<D2D1_RECT_F, 5> notification_visual{};
    std::array<D2D1_RECT_F, 3> accent_buttons{};
    std::array<D2D1_RECT_F, 2> density_buttons{};
    std::array<D2D1_RECT_F, 2> sidebar_label_buttons{};
    std::array<D2D1_RECT_F, 4> history_range_buttons{};
    D2D1_RECT_F chart_grid_box{};
    D2D1_RECT_F chart_legend_box{};
    D2D1_RECT_F chart_disabled_targets_box{};
    D2D1_RECT_F defaults_button{};
    D2D1_RECT_F save_button{};
};

struct DnsPageLayout {
    D2D1_RECT_F toolbar{};
    D2D1_RECT_F refresh_button{};
    D2D1_RECT_F restore_button{};
    D2D1_RECT_F flush_button{};
    D2D1_RECT_F benchmark_button{};
    D2D1_RECT_F adapter_card{};
    D2D1_RECT_F adapter_selector{};
    D2D1_RECT_F adapter_dropdown{};
    std::array<D2D1_RECT_F, kDnsAdapterDropdownRows> adapter_rows{};
    D2D1_RECT_F adapter_list_prev{};
    D2D1_RECT_F adapter_list_next{};
    D2D1_RECT_F apply_card{};
    D2D1_RECT_F ipv4_auto_button{};
    D2D1_RECT_F ipv4_apply_button{};
    D2D1_RECT_F ipv6_auto_button{};
    D2D1_RECT_F ipv6_apply_button{};
    D2D1_RECT_F apply_both_button{};
    D2D1_RECT_F catalog_card{};
    std::array<D2D1_RECT_F, 5> category_buttons{};
    std::array<D2D1_RECT_F, 3> protocol_buttons{};
    D2D1_RECT_F search_field{};
    D2D1_RECT_F search_clear{};
    D2D1_RECT_F copy_button{};
    D2D1_RECT_F catalog_viewport{};
    D2D1_RECT_F catalog_scrollbar_track{};
    D2D1_RECT_F catalog_scrollbar_thumb{};
    std::array<D2D1_RECT_F, dns_catalog_max_visible_rows> catalog_rows{};
    std::array<D2D1_RECT_F, dns_catalog_max_visible_rows> catalog_test_buttons{};
    std::array<D2D1_RECT_F, dns_catalog_max_visible_rows> catalog_apply_buttons{};
    std::size_t visible_catalog_rows = dns_catalog_page_size;
    D2D1_RECT_F add_button{};
    D2D1_RECT_F edit_button{};
    D2D1_RECT_F delete_button{};
    D2D1_RECT_F restore_builtins_button{};
    D2D1_RECT_F confirmation_card{};
    D2D1_RECT_F confirm_apply_button{};
    D2D1_RECT_F confirm_cancel_button{};
    D2D1_RECT_F form_card{};
    D2D1_RECT_F form_name_field{};
    D2D1_RECT_F form_primary_field{};
    D2D1_RECT_F form_secondary_field{};
    D2D1_RECT_F form_protocol_ipv4{};
    D2D1_RECT_F form_protocol_ipv6{};
    D2D1_RECT_F form_save_button{};
    D2D1_RECT_F form_cancel_button{};

    // Dedicated benchmark body. It does not overlap or reconfigure DNS Apply.
    D2D1_RECT_F benchmark_panel{};
    D2D1_RECT_F benchmark_queries_down{};
    D2D1_RECT_F benchmark_queries_value{};
    D2D1_RECT_F benchmark_queries_up{};
    D2D1_RECT_F benchmark_icmp_probes_down{};
    D2D1_RECT_F benchmark_icmp_probes_value{};
    D2D1_RECT_F benchmark_icmp_probes_up{};
    D2D1_RECT_F benchmark_concurrency_down{};
    D2D1_RECT_F benchmark_concurrency_value{};
    D2D1_RECT_F benchmark_concurrency_up{};
    D2D1_RECT_F benchmark_query_field{};
    D2D1_RECT_F benchmark_udp_toggle{};
    D2D1_RECT_F benchmark_tcp_toggle{};
    D2D1_RECT_F benchmark_icmp_toggle{};
    D2D1_RECT_F benchmark_test_all_button{};
    D2D1_RECT_F benchmark_test_selected_button{};
    D2D1_RECT_F benchmark_test_individual_button{};
    D2D1_RECT_F benchmark_advanced_toggle{};
    D2D1_RECT_F benchmark_cancel_button{};
    D2D1_RECT_F benchmark_close_button{};
    D2D1_RECT_F benchmark_progress{};
    D2D1_RECT_F benchmark_results_card{};
    D2D1_RECT_F benchmark_results_viewport{};
    D2D1_RECT_F benchmark_results_scrollbar_track{};
    D2D1_RECT_F benchmark_results_scrollbar_thumb{};
    D2D1_RECT_F benchmark_results_prev_button{};
    D2D1_RECT_F benchmark_results_next_button{};
    std::array<D2D1_RECT_F, dns_benchmark_max_visible_results> benchmark_result_rows{};
    std::size_t visible_benchmark_result_rows = 1;
    float benchmark_result_row_height = 64.0f;
};

TargetsPageLayout compute_targets_layout(float width, float height) noexcept {
    TargetsPageLayout page;
    const float left = content_left();
    const float right = std::max(left + 320.0f, width - kMargin);
    const float top = kStatusTop;
    const float bottom = std::max(top + 240.0f, height - kMargin);
    page.toolbar = D2D1::RectF(left, top, right, top + kManageToolbarHeight);
    page.new_button = D2D1::RectF(page.toolbar.right - 16.0f - 124.0f, page.toolbar.top + 9.0f,
                                  page.toolbar.right - 16.0f, page.toolbar.top + 39.0f);
    const float body_top = page.toolbar.bottom + kGap;
    const float list_width = std::clamp((right - left) * 0.40f, 320.0f, 420.0f);
    page.list = D2D1::RectF(left, body_top, left + list_width, bottom);
    page.form = D2D1::RectF(page.list.right + kGap, body_top, right, bottom);
    page.prev_button = D2D1::RectF(page.list.left + 16.0f, page.list.bottom - 38.0f,
                                   page.list.left + 88.0f, page.list.bottom - 12.0f);
    page.next_button = D2D1::RectF(page.list.right - 88.0f, page.list.bottom - 38.0f,
                                   page.list.right - 16.0f, page.list.bottom - 12.0f);
    for (std::size_t i = 0; i < page.history_buttons.size(); ++i) {
        const float y = page.list.top + 44.0f + static_cast<float>(i) * target_row_height();
        page.history_buttons[i] =
            D2D1::RectF(page.list.right - 88.0f, y + 5.0f, page.list.right - 10.0f, y + 33.0f);
    }
    const float field_left = page.form.left + 22.0f;
    const float field_right = page.form.right - 22.0f;
    page.name_field = D2D1::RectF(field_left, page.form.top + 64.0f, field_right, page.form.top + 98.0f);
    page.address_field = D2D1::RectF(field_left, page.form.top + 126.0f, field_right,
                                     page.form.top + 160.0f);
    page.enabled_box = D2D1::RectF(field_left, page.form.top + 182.0f, field_left + 190.0f,
                                   page.form.top + 208.0f);
    const float swatch_top = page.form.top + 226.0f;
    for (std::size_t i = 0; i < page.color_swatches.size(); ++i) {
        const float x = field_left + static_cast<float>(i) * 30.0f;
        page.color_swatches[i] = D2D1::RectF(x, swatch_top, x + 24.0f, swatch_top + 24.0f);
    }
    page.color_default_button =
        D2D1::RectF(field_left + 8.0f * 30.0f + 10.0f, swatch_top - 2.0f,
                    field_left + 8.0f * 30.0f + 10.0f + 110.0f, swatch_top + 26.0f);
    page.delete_button = D2D1::RectF(field_left, page.form.bottom - 46.0f, field_left + 110.0f,
                                     page.form.bottom - 16.0f);
    page.save_button = D2D1::RectF(field_left + 122.0f, page.form.bottom - 46.0f,
                                   field_left + 122.0f + 150.0f, page.form.bottom - 16.0f);
    return page;
}

SettingsPageLayout compute_settings_layout(float width, float height, SettingsSection section) noexcept {
    SettingsPageLayout page;
    const float left = content_left();
    const float right = std::max(left + 320.0f, width - kMargin);
    const float top = kStatusTop;
    const float bottom = std::max(top + 240.0f, height - kMargin);
    page.toolbar = D2D1::RectF(left, top, right, top + kManageToolbarHeight);
    const float body_top = page.toolbar.bottom + kGap;
    const float card_width = std::min(right - left, 900.0f);
    page.card = D2D1::RectF(left, body_top, left + card_width, bottom);
    const float tab_left = page.card.left + 20.0f;
    const float tab_right = page.card.right - 20.0f;
    const float tab_width = (tab_right - tab_left - 3.0f * 6.0f) / 4.0f;
    for (std::size_t i = 0; i < page.section_tabs.size(); ++i) {
        const float x = tab_left + static_cast<float>(i) * (tab_width + 6.0f);
        page.section_tabs[i] = D2D1::RectF(x, page.card.top + 14.0f, x + tab_width, page.card.top + 44.0f);
    }
    page.content = D2D1::RectF(page.card.left + 20.0f, page.card.top + 60.0f, page.card.right - 20.0f,
                               page.card.bottom - 66.0f);
    page.monitoring_group = page.content;
    page.notifications_group = page.content;
    page.appearance_group = page.content;
    page.charts_group = page.content;

    const float content_left_in = page.content.left + 8.0f;
    const float field_right = std::min(page.content.right - 8.0f, content_left_in + 300.0f);
    page.interval_field = D2D1::RectF(content_left_in, page.content.top + 54.0f, field_right,
                                      page.content.top + 90.0f);
    page.timeout_field = D2D1::RectF(content_left_in, page.content.top + 124.0f, field_right,
                                     page.content.top + 160.0f);
    page.sound_box = D2D1::RectF(content_left_in, page.content.top + 22.0f, content_left_in + 180.0f,
                                 page.content.top + 50.0f);
    page.visual_box = D2D1::RectF(content_left_in + 200.0f, page.content.top + 22.0f,
                                  content_left_in + 390.0f, page.content.top + 50.0f);
    for (std::size_t i = 0; i < page.notification_sound.size(); ++i) {
        const float y = page.content.top + 76.0f + static_cast<float>(i) * 40.0f;
        page.notification_sound[i] = D2D1::RectF(content_left_in + 230.0f, y,
                                                 content_left_in + 390.0f, y + 28.0f);
        page.notification_visual[i] = D2D1::RectF(content_left_in + 410.0f, y,
                                                  content_left_in + 570.0f, y + 28.0f);
    }
    page.theme_dark_button = D2D1::RectF(content_left_in, page.content.top + 42.0f,
                                         content_left_in + 110.0f, page.content.top + 68.0f);
    page.theme_light_button = D2D1::RectF(content_left_in + 120.0f, page.content.top + 42.0f,
                                          content_left_in + 230.0f, page.content.top + 68.0f);
    for (std::size_t i = 0; i < page.accent_buttons.size(); ++i) {
        const float x = content_left_in + static_cast<float>(i) * 118.0f;
        page.accent_buttons[i] = D2D1::RectF(x, page.content.top + 90.0f, x + 108.0f,
                                             page.content.top + 116.0f);
    }
    for (std::size_t i = 0; i < page.density_buttons.size(); ++i) {
        const float x = content_left_in + static_cast<float>(i) * 148.0f;
        page.density_buttons[i] = D2D1::RectF(x, page.content.top + 138.0f, x + 138.0f,
                                              page.content.top + 164.0f);
    }
    for (std::size_t i = 0; i < page.sidebar_label_buttons.size(); ++i) {
        const float x = content_left_in + static_cast<float>(i) * 174.0f;
        page.sidebar_label_buttons[i] = D2D1::RectF(x, page.content.top + 186.0f, x + 164.0f,
                                                    page.content.top + 212.0f);
    }
    page.reduced_motion_box = D2D1::RectF(content_left_in, page.content.top + 226.0f,
                                          content_left_in + 250.0f, page.content.top + 254.0f);
    const std::array<float, 4> range_widths{86.0f, 76.0f, 76.0f, 66.0f};
    float range_x = content_left_in;
    for (std::size_t i = 0; i < page.history_range_buttons.size(); ++i) {
        page.history_range_buttons[i] = D2D1::RectF(range_x, page.content.top + 44.0f,
                                                     range_x + range_widths[i],
                                                     page.content.top + 74.0f);
        range_x += range_widths[i] + 7.0f;
    }
    page.chart_grid_box = D2D1::RectF(content_left_in, page.content.top + 92.0f,
                                      content_left_in + 240.0f, page.content.top + 120.0f);
    page.chart_legend_box = D2D1::RectF(content_left_in, page.content.top + 130.0f,
                                        content_left_in + 240.0f, page.content.top + 158.0f);
    page.chart_disabled_targets_box = D2D1::RectF(content_left_in, page.content.top + 168.0f,
                                                  content_left_in + 280.0f,
                                                  page.content.top + 196.0f);
    page.defaults_button = D2D1::RectF(page.card.left + 20.0f, page.card.bottom - 50.0f,
                                       page.card.left + 166.0f, page.card.bottom - 18.0f);
    page.save_button = D2D1::RectF(page.defaults_button.right + 10.0f, page.card.bottom - 50.0f,
                                   page.defaults_button.right + 164.0f, page.card.bottom - 18.0f);
    (void)section;
    return page;
}

DnsPageLayout compute_dns_layout(float width, float height, bool benchmark_advanced_open = false) noexcept {
    DnsPageLayout page;
    const float left = content_left();
    const float right = std::max(left + 320.0f, width - kMargin);
    const float top = kStatusTop;
    const float bottom = std::max(top + 300.0f, height - kMargin);
    const float body_top = top + 64.0f;

    page.toolbar = D2D1::RectF(left, top, right, top + 52.0f);
    page.restore_builtins_button =
        D2D1::RectF(right - 14.0f - 124.0f, top + 11.0f, right - 14.0f, top + 39.0f);
    page.flush_button =
        D2D1::RectF(page.restore_builtins_button.left - 6.0f - 112.0f, top + 11.0f,
                    page.restore_builtins_button.left - 6.0f, top + 39.0f);
    page.restore_button = D2D1::RectF(page.flush_button.left - 6.0f - 142.0f, top + 11.0f,
                                      page.flush_button.left - 6.0f, top + 39.0f);
    page.refresh_button = D2D1::RectF(page.restore_button.left - 6.0f - 126.0f, top + 11.0f,
                                      page.restore_button.left - 6.0f, top + 39.0f);
    // Add benchmark without moving the four existing DNS management actions.
    page.benchmark_button = D2D1::RectF(page.refresh_button.left - 6.0f - 112.0f, top + 11.0f,
                                        page.refresh_button.left - 6.0f, top + 39.0f);

    const float total_width = right - left;
    const float left_width = std::clamp(total_width * 0.38f, 330.0f, 410.0f);
    page.adapter_card = D2D1::RectF(left, body_top, left + left_width,
                                    std::min(body_top + 208.0f, bottom - 180.0f));
    page.apply_card = D2D1::RectF(left, page.adapter_card.bottom + kGap, left + left_width, bottom);
    const float catalog_left = page.adapter_card.right + kGap;
    page.catalog_card = D2D1::RectF(catalog_left, body_top, right, bottom);

    // Adapter selector and its dropdown overlay.
    page.adapter_selector = D2D1::RectF(page.adapter_card.left + 16.0f,
                                        page.adapter_card.top + 30.0f, page.adapter_card.right - 16.0f,
                                        page.adapter_card.top + 62.0f);
    page.adapter_dropdown =
        D2D1::RectF(page.adapter_selector.left, page.adapter_selector.bottom + 2.0f,
                    page.adapter_selector.right, page.adapter_selector.bottom + 2.0f + 206.0f);
    for (std::size_t i = 0; i < page.adapter_rows.size(); ++i) {
        const float y = page.adapter_dropdown.top + 6.0f + static_cast<float>(i) * 27.0f;
        page.adapter_rows[i] = D2D1::RectF(page.adapter_dropdown.left + 6.0f, y,
                                           page.adapter_dropdown.right - 6.0f, y + 24.0f);
    }
    const float pager_y = page.adapter_dropdown.bottom - 28.0f;
    page.adapter_list_prev = D2D1::RectF(page.adapter_dropdown.left + 8.0f, pager_y,
                                         page.adapter_dropdown.left + 88.0f, pager_y + 22.0f);
    page.adapter_list_next = D2D1::RectF(page.adapter_dropdown.right - 88.0f, pager_y,
                                         page.adapter_dropdown.right - 8.0f, pager_y + 22.0f);

    // Apply card rows.
    const float apply_left = page.apply_card.left + 14.0f;
    const float apply_right = page.apply_card.right - 14.0f;
    const float apply_top = page.apply_card.top;
    const float ipv4_y = apply_top + 27.0f;
    const float ipv6_y = apply_top + 75.0f;
    page.ipv4_apply_button =
        D2D1::RectF(apply_right - 94.0f, ipv4_y + 1.0f, apply_right, ipv4_y + 27.0f);
    page.ipv4_auto_button = D2D1::RectF(page.ipv4_apply_button.left - 7.0f - 82.0f, ipv4_y + 1.0f,
                                        page.ipv4_apply_button.left - 7.0f, ipv4_y + 27.0f);
    page.ipv6_apply_button =
        D2D1::RectF(apply_right - 94.0f, ipv6_y + 1.0f, apply_right, ipv6_y + 27.0f);
    page.ipv6_auto_button = D2D1::RectF(page.ipv6_apply_button.left - 7.0f - 82.0f, ipv6_y + 1.0f,
                                        page.ipv6_apply_button.left - 7.0f, ipv6_y + 27.0f);
    page.apply_both_button = D2D1::RectF(apply_left, apply_top + 116.0f, apply_left + 146.0f,
                                         apply_top + 144.0f);
    const float action_y = std::max(apply_top + 156.0f, page.apply_card.bottom - 36.0f);
    page.add_button = D2D1::RectF(apply_left, action_y, apply_left + 108.0f, action_y + 28.0f);
    page.edit_button = D2D1::RectF(page.add_button.right + 7.0f, action_y,
                                   page.add_button.right + 78.0f, action_y + 28.0f);
    page.delete_button = D2D1::RectF(page.edit_button.right + 7.0f, action_y,
                                     std::min(apply_right, page.edit_button.right + 93.0f),
                                     action_y + 28.0f);

    // Catalog filters, search, rows and scrollbar.
    const float catalog_left_in = page.catalog_card.left + 14.0f;
    const float catalog_right_in = page.catalog_card.right - 14.0f;
    const float catalog_top = page.catalog_card.top;
    const float filter_width = (catalog_right_in - catalog_left_in - 4.0f * 5.0f) / 5.0f;
    for (std::size_t i = 0; i < page.category_buttons.size(); ++i) {
        const float x = catalog_left_in + static_cast<float>(i) * (filter_width + 5.0f);
        page.category_buttons[i] = D2D1::RectF(x, catalog_top + 28.0f, x + filter_width,
                                               catalog_top + 52.0f);
    }
    const float protocol_y = catalog_top + 58.0f;
    for (std::size_t i = 0; i < page.protocol_buttons.size(); ++i) {
        const float x = catalog_left_in + static_cast<float>(i) * 72.0f;
        page.protocol_buttons[i] = D2D1::RectF(x, protocol_y, x + 66.0f, protocol_y + 24.0f);
    }
    page.search_field = D2D1::RectF(catalog_left_in + 222.0f, protocol_y, catalog_right_in,
                                    protocol_y + 24.0f);
    page.search_clear = D2D1::RectF(page.search_field.right - 58.0f, protocol_y + 1.0f,
                                    page.search_field.right - 3.0f, protocol_y + 23.0f);
    page.copy_button = D2D1::RectF(catalog_right_in - 82.0f, catalog_top + 4.0f,
                                   catalog_right_in, catalog_top + 27.0f);
    const float rows_top = catalog_top + 90.0f;
    const float rows_bottom = page.catalog_card.bottom - 10.0f;
    const float row_budget = std::max(dns_catalog_row_height(), rows_bottom - rows_top);
    const std::size_t visible_rows = std::clamp<std::size_t>(
        static_cast<std::size_t>(row_budget / dns_catalog_row_height()), 3,
        dns_catalog_max_visible_rows);
    page.visible_catalog_rows = visible_rows;
    page.catalog_viewport = D2D1::RectF(page.catalog_card.left + 10.0f, rows_top,
                                        page.catalog_card.right - 10.0f,
                                        rows_top + static_cast<float>(visible_rows) * dns_catalog_row_height());
    for (std::size_t i = 0; i < page.catalog_rows.size(); ++i) {
        const float y = rows_top + static_cast<float>(i) * dns_catalog_row_height();
        page.catalog_rows[i] = D2D1::RectF(page.catalog_card.left + 12.0f, y,
                                           page.catalog_card.right - 22.0f,
                                           y + dns_catalog_row_height() - 4.0f);
        const D2D1_RECT_F row = page.catalog_rows[i];
        page.catalog_apply_buttons[i] = D2D1::RectF(row.right - 95.0f, row.top + 5.0f,
                                                    row.right - 7.0f, row.top + 28.0f);
        page.catalog_test_buttons[i] = D2D1::RectF(row.right - 144.0f, row.top + 5.0f,
                                                   row.right - 100.0f, row.top + 28.0f);
    }
    page.catalog_scrollbar_track =
        D2D1::RectF(page.catalog_card.right - 12.0f, rows_top, page.catalog_card.right - 6.0f,
                    rows_top + static_cast<float>(visible_rows) * dns_catalog_row_height());
    page.catalog_scrollbar_thumb = page.catalog_scrollbar_track;

    // Explicit confirmation overlay.
    const float content_width = right - left;
    const float confirm_width = std::min(620.0f, content_width - 48.0f);
    const float confirm_height = 264.0f;
    const float confirm_left = left + (content_width - confirm_width) * 0.5f;
    const float confirm_top = body_top + (bottom - body_top - confirm_height) * 0.5f;
    page.confirmation_card =
        D2D1::RectF(confirm_left, confirm_top, confirm_left + confirm_width,
                    confirm_top + confirm_height);
    page.confirm_apply_button =
        D2D1::RectF(page.confirmation_card.right - 16.0f - 140.0f,
                    page.confirmation_card.bottom - 48.0f, page.confirmation_card.right - 16.0f,
                    page.confirmation_card.bottom - 16.0f);
    page.confirm_cancel_button =
        D2D1::RectF(page.confirm_apply_button.left - 8.0f - 110.0f,
                    page.confirmation_card.bottom - 48.0f, page.confirm_apply_button.left - 8.0f,
                    page.confirmation_card.bottom - 16.0f);

    // Custom entry form overlay.
    const float form_width = std::min(560.0f, content_width - 48.0f);
    const float form_height = 360.0f;
    const float form_left = left + (content_width - form_width) * 0.5f;
    const float form_top = body_top + (bottom - body_top - form_height) * 0.5f;
    page.form_card = D2D1::RectF(form_left, form_top, form_left + form_width,
                                 form_top + form_height);
    const float form_field_left = page.form_card.left + 20.0f;
    const float form_field_right = page.form_card.right - 20.0f;
    page.form_name_field = D2D1::RectF(form_field_left, page.form_card.top + 68.0f,
                                       form_field_right, page.form_card.top + 102.0f);
    page.form_primary_field = D2D1::RectF(form_field_left, page.form_card.top + 140.0f,
                                          form_field_right, page.form_card.top + 174.0f);
    page.form_secondary_field = D2D1::RectF(form_field_left, page.form_card.top + 212.0f,
                                            form_field_right, page.form_card.top + 246.0f);
    page.form_protocol_ipv4 = D2D1::RectF(form_field_left, page.form_card.top + 268.0f,
                                          form_field_left + 96.0f, page.form_card.top + 296.0f);
    page.form_protocol_ipv6 = D2D1::RectF(page.form_protocol_ipv4.right + 8.0f,
                                          page.form_card.top + 268.0f,
                                          page.form_protocol_ipv4.right + 8.0f + 96.0f,
                                          page.form_card.top + 296.0f);
    page.form_save_button = D2D1::RectF(page.form_card.right - 20.0f - 136.0f,
                                        page.form_card.bottom - 50.0f, page.form_card.right - 20.0f,
                                        page.form_card.bottom - 18.0f);
    page.form_cancel_button = D2D1::RectF(page.form_save_button.left - 8.0f - 104.0f,
                                          page.form_card.bottom - 50.0f,
                                          page.form_save_button.left - 8.0f,
                                          page.form_card.bottom - 18.0f);

    // Benchmark uses the existing DNS body area, so it remains fully usable at
    // the 1042x560 minimum client size without shrinking the catalog layout.
    page.benchmark_panel = D2D1::RectF(left, body_top, right, bottom);
    const float benchmark_left = page.benchmark_panel.left + 16.0f;
    const float benchmark_right = page.benchmark_panel.right - 16.0f;
    const float benchmark_top = page.benchmark_panel.top;
    page.benchmark_close_button =
        D2D1::RectF(benchmark_right - 80.0f, benchmark_top + 7.0f, benchmark_right, benchmark_top + 33.0f);
    page.benchmark_cancel_button =
        D2D1::RectF(page.benchmark_close_button.left - 8.0f - 106.0f, benchmark_top + 7.0f,
                    page.benchmark_close_button.left - 8.0f, benchmark_top + 33.0f);
    page.benchmark_advanced_toggle =
        D2D1::RectF(page.benchmark_cancel_button.left - 8.0f - 196.0f, benchmark_top + 7.0f,
                    page.benchmark_cancel_button.left - 8.0f, benchmark_top + 33.0f);

    // Primary actions stay visible in the simplified view.
    const float benchmark_action_y = benchmark_top + 44.0f;
    page.benchmark_test_all_button =
        D2D1::RectF(benchmark_left, benchmark_action_y, benchmark_left + 158.0f, benchmark_action_y + 30.0f);
    page.benchmark_test_selected_button =
        D2D1::RectF(page.benchmark_test_all_button.right + 8.0f, benchmark_action_y,
                    page.benchmark_test_all_button.right + 186.0f, benchmark_action_y + 30.0f);
    page.benchmark_test_individual_button =
        D2D1::RectF(page.benchmark_test_selected_button.right + 8.0f, benchmark_action_y,
                    page.benchmark_test_selected_button.right + 198.0f, benchmark_action_y + 30.0f);

    // Technical controls live inside the optional Advanced Diagnostics section.
    const float settings_y = benchmark_top + 86.0f;
    const float stepper_top = settings_y + 1.0f;
    const float stepper_bottom = settings_y + 28.0f;
    const auto stepper = [&](float x, D2D1_RECT_F& down, D2D1_RECT_F& value, D2D1_RECT_F& up) {
        down = D2D1::RectF(x, stepper_top, x + 26.0f, stepper_bottom);
        value = D2D1::RectF(x + 28.0f, stepper_top, x + 62.0f, stepper_bottom);
        up = D2D1::RectF(x + 64.0f, stepper_top, x + 90.0f, stepper_bottom);
    };
    stepper(benchmark_left + 82.0f, page.benchmark_queries_down, page.benchmark_queries_value,
            page.benchmark_queries_up);
    stepper(benchmark_left + 274.0f, page.benchmark_icmp_probes_down,
            page.benchmark_icmp_probes_value, page.benchmark_icmp_probes_up);
    stepper(benchmark_left + 462.0f, page.benchmark_concurrency_down,
            page.benchmark_concurrency_value, page.benchmark_concurrency_up);
    page.benchmark_icmp_toggle =
        D2D1::RectF(benchmark_right - 132.0f, settings_y + 1.0f, benchmark_right, settings_y + 28.0f);
    const float query_y = benchmark_top + 120.0f;
    page.benchmark_query_field =
        D2D1::RectF(benchmark_left + 104.0f, query_y, std::min(benchmark_left + 360.0f,
                                                                benchmark_right - 196.0f),
                    query_y + 24.0f);
    page.benchmark_udp_toggle =
        D2D1::RectF(benchmark_right - 146.0f, query_y + 1.0f, benchmark_right - 74.0f,
                    query_y + 25.0f);
    page.benchmark_tcp_toggle =
        D2D1::RectF(benchmark_right - 72.0f, query_y + 1.0f, benchmark_right, query_y + 25.0f);
    page.benchmark_progress =
        D2D1::RectF(benchmark_left, benchmark_top + (benchmark_advanced_open ? 181.0f : 102.0f),
                    benchmark_right, benchmark_top + (benchmark_advanced_open ? 188.0f : 109.0f));

    page.benchmark_result_row_height =
        benchmark_advanced_open ? 104.0f : 64.0f;
    const float results_top_offset = benchmark_advanced_open ? 234.0f : 118.0f;
    page.benchmark_results_card =
        D2D1::RectF(benchmark_left, benchmark_top + results_top_offset, benchmark_right, bottom - 40.0f);
    const float results_top = page.benchmark_results_card.top;
    const float results_right = page.benchmark_results_card.right;
    page.benchmark_results_prev_button =
        D2D1::RectF(results_right - 176.0f, results_top + 5.0f, results_right - 118.0f,
                    results_top + 27.0f);
    page.benchmark_results_next_button =
        D2D1::RectF(results_right - 110.0f, results_top + 5.0f, results_right - 52.0f,
                    results_top + 27.0f);
    page.benchmark_results_viewport =
        D2D1::RectF(page.benchmark_results_card.left + 8.0f, results_top + 32.0f,
                    results_right - 18.0f, page.benchmark_results_card.bottom - 8.0f);
    const float result_height = std::max(1.0f, page.benchmark_results_viewport.bottom -
                                                   page.benchmark_results_viewport.top);
    page.visible_benchmark_result_rows = std::clamp<std::size_t>(
        static_cast<std::size_t>(result_height / page.benchmark_result_row_height), 1,
        dns_benchmark_max_visible_results);
    for (std::size_t i = 0; i < page.benchmark_result_rows.size(); ++i) {
        const float y = page.benchmark_results_viewport.top +
                        static_cast<float>(i) * page.benchmark_result_row_height;
        page.benchmark_result_rows[i] =
            D2D1::RectF(page.benchmark_results_viewport.left, y, page.benchmark_results_viewport.right,
                        y + page.benchmark_result_row_height - 4.0f);
    }
    page.benchmark_results_scrollbar_track =
        D2D1::RectF(results_right - 10.0f, results_top + 32.0f, results_right - 4.0f,
                    page.benchmark_results_card.bottom - 8.0f);
    page.benchmark_results_scrollbar_thumb = page.benchmark_results_scrollbar_track;
    return page;
}

D2D1_RECT_F target_row_rect(const TargetsPageLayout& page, std::size_t visible_row) noexcept {
    const float y = page.list.top + 48.0f + static_cast<float>(visible_row) * target_row_height();
    return D2D1::RectF(page.list.left + 12.0f, y, page.list.right - 12.0f, y + target_row_height() - 4.0f);
}

HistoryPageLayout compute_history_layout(float width, float height) noexcept {
    HistoryPageLayout page;
    const float left = content_left();
    const float right = std::max(left + 320.0f, width - kMargin);
    const float top = kStatusTop;
    const float bottom = std::max(top + 220.0f, height - kMargin);
    page.toolbar = D2D1::RectF(left, top, right, top + kHistoryToolbarHeight);
    const float range_width = 4.0f * kRangeButtonWidth + 3.0f * kRangeButtonGap;
    const float range_left = right - 16.0f - range_width;
    for (std::size_t i = 0; i < page.range_buttons.size(); ++i) {
        const float x = range_left + static_cast<float>(i) * (kRangeButtonWidth + kRangeButtonGap);
        page.range_buttons[i] = D2D1::RectF(x, top + 10.0f, x + kRangeButtonWidth, top + 40.0f);
    }
    const float filter_right = std::min(left + 410.0f, range_left - 12.0f);
    page.target_filter = D2D1::RectF(left + 150.0f, top + 10.0f, filter_right, top + 40.0f);
    page.target_filter_clear = D2D1::RectF(filter_right - 28.0f, top + 12.0f, filter_right - 4.0f,
                                           top + 38.0f);
    const float body_top = page.toolbar.bottom + kGap;
    const float session_width = std::clamp((right - left) * 0.28f, 260.0f, 340.0f);
    page.sessions = D2D1::RectF(left, body_top, left + session_width, bottom);
    page.prev_button = D2D1::RectF(page.sessions.left + 16.0f, page.sessions.bottom - 36.0f,
                                   page.sessions.left + 96.0f, page.sessions.bottom - 10.0f);
    page.next_button = D2D1::RectF(page.sessions.right - 96.0f, page.sessions.bottom - 36.0f,
                                   page.sessions.right - 16.0f, page.sessions.bottom - 10.0f);
    const float chart_left = page.sessions.right + kGap;
    const float chart_height = bottom - body_top;
    const float latency_height = (chart_height - kGap) * 0.52f;
    page.latency = D2D1::RectF(chart_left, body_top, right, body_top + latency_height);
    page.loss = D2D1::RectF(chart_left, page.latency.bottom + kGap, right, bottom);
    page.latency_plot = D2D1::RectF(page.latency.left + 52.0f, page.latency.top + 58.0f,
                                    page.latency.right - 16.0f, page.latency.bottom - 24.0f);
    page.loss_plot = D2D1::RectF(page.loss.left + 48.0f, page.loss.top + 58.0f,
                                 page.loss.right - 16.0f, page.loss.bottom - 24.0f);
    return page;
}

QualityPageLayout compute_quality_layout(float width, float height) noexcept {
    QualityPageLayout page;
    const float left = content_left();
    const float right = std::max(left + 320.0f, width - kMargin);
    const float top = kStatusTop;
    const float bottom = std::max(top + 220.0f, height - kMargin);
    page.toolbar = D2D1::RectF(left, top, right, top + kQualityToolbarHeight);
    const float range_width = 3.0f * kRangeButtonWidth + 2.0f * kRangeButtonGap;
    const float range_left = right - 16.0f - range_width;
    for (std::size_t i = 0; i < page.range_buttons.size(); ++i) {
        const float x = range_left + static_cast<float>(i) * (kRangeButtonWidth + kRangeButtonGap);
        page.range_buttons[i] = D2D1::RectF(x, top + 10.0f, x + kRangeButtonWidth, top + 40.0f);
    }
    const float body_top = page.toolbar.bottom + kGap;
    const float compare_width = std::clamp((right - left) * 0.36f, 300.0f, 440.0f);
    const float info_top = bottom - kQualityInfoHeight;
    const float middle_bottom = info_top - kGap;
    page.comparison = D2D1::RectF(left, body_top, left + compare_width, middle_bottom);
    page.hourly = D2D1::RectF(page.comparison.right + kGap, body_top, right, middle_bottom);
    page.info = D2D1::RectF(left, info_top, right, bottom);
    return page;
}

template <class T>
void safe_release(T*& resource) noexcept {
    if (resource) {
        resource->Release();
        resource = nullptr;
    }
}

struct BrushGuard {
    ID2D1SolidColorBrush* brush = nullptr;
    ~BrushGuard() { safe_release(brush); }
};

D2D1_COLOR_F color(UINT32 rgb, float alpha = 1.0f) noexcept {
    return D2D1::ColorF(rgb, alpha);
}

float clamp01(float value) noexcept { return std::clamp(value, 0.0f, 1.0f); }

UINT32 lerp_color(UINT32 from, UINT32 to, float t) noexcept {
    t = clamp01(t);
    const auto channel = [t](UINT32 a, UINT32 b) {
        const float value = static_cast<float>((a >> 16) & 0xFFu) * (1.0f - t) +
                            static_cast<float>((b >> 16) & 0xFFu) * t;
        return static_cast<UINT32>(value + 0.5f) & 0xFFu;
    };
    const auto channel_g = [t](UINT32 a, UINT32 b) {
        const float value = static_cast<float>((a >> 8) & 0xFFu) * (1.0f - t) +
                            static_cast<float>((b >> 8) & 0xFFu) * t;
        return static_cast<UINT32>(value + 0.5f) & 0xFFu;
    };
    const auto channel_b = [t](UINT32 a, UINT32 b) {
        const float value = static_cast<float>(a & 0xFFu) * (1.0f - t) +
                            static_cast<float>(b & 0xFFu) * t;
        return static_cast<UINT32>(value + 0.5f) & 0xFFu;
    };
    return (channel(from, to) << 16) | (channel_g(from, to) << 8) | channel_b(from, to);
}

bool is_light_fill(UINT32 rgb) noexcept {
    const float r = static_cast<float>((rgb >> 16) & 0xFFu);
    const float g = static_cast<float>((rgb >> 8) & 0xFFu);
    const float b = static_cast<float>(rgb & 0xFFu);
    return (0.2126f * r + 0.7152f * g + 0.0722f * b) > 150.0f;
}

std::wstring widen(std::string_view text) {
    if (text.empty()) return {};
    int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                     static_cast<int>(text.size()), nullptr, 0);
    UINT code_page = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (length <= 0) {
        code_page = CP_ACP;
        flags = 0;
        length = MultiByteToWideChar(code_page, flags, text.data(), static_cast<int>(text.size()), nullptr, 0);
    }
    if (length <= 0) return {};
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(code_page, flags, text.data(), static_cast<int>(text.size()), result.data(), length);
    return result;
}

std::string narrow_utf8(std::wstring_view text) {
    if (text.empty()) return {};
    const int length = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (length <= 0) return {};
    std::string result(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(),
                        length, nullptr, nullptr);
    return result;
}

std::wstring format_number(double value, int precision) {
    std::wostringstream out;
    out.imbue(std::locale::classic());
    out << std::fixed << std::setprecision(precision) << value;
    return out.str();
}

std::wstring format_latency(const std::optional<ProbeLatency>& latency) {
    if (!latency) return L"-";
    return format_number(std::chrono::duration<double, std::milli>(*latency).count(), 1);
}

std::wstring target_label(const Target& target) {
    if (target.display_name == target.ipv4 || target.display_name.empty()) return widen(target.ipv4);
    return widen(target.display_name) + L" (" + widen(target.ipv4) + L")";
}

enum class LiveState { Starting, Error, Running, Stopped };

LiveState live_state(const DashboardModel& model, const DashboardUiState& ui) noexcept {
    if (ui.host_error) return LiveState::Error;
    if (!ui.host_ready) return LiveState::Starting;
    if (model.run_state() == MonitoringRunState::Running) return LiveState::Running;
    return LiveState::Stopped;
}

Layout compute_layout(float width, float height, const DashboardModel& model,
                      const DashboardUiState& ui) noexcept {
    Layout layout;
    const float left = content_left();
    const float full_right = std::max(left + 320.0f, width - kMargin);
    const float button_top = 19.0f;

    layout.toggle_button = D2D1::RectF(full_right - kButtonWidth, button_top, full_right,
                                       button_top + kButtonHeight);
    layout.lamp_radius = 4.0f;
    layout.lamp_center =
        D2D1::Point2F(layout.toggle_button.left - 20.0f, button_top + kButtonHeight * 0.5f);

    const float nav_left = (kNavSidebarWidth - kNavButtonWidth) * 0.5f;
    float nav_y = kNavTop;
    const auto next_nav_rect = [&]() {
        const D2D1_RECT_F rect =
            D2D1::RectF(nav_left, nav_y, nav_left + kNavButtonWidth, nav_y + kNavButtonHeight);
        nav_y += kNavButtonHeight + kNavButtonGap;
        return rect;
    };
    layout.nav_live = next_nav_rect();
    layout.nav_history = next_nav_rect();
    layout.nav_quality = next_nav_rect();
    layout.nav_targets = next_nav_rect();
    layout.nav_dns = next_nav_rect();
    layout.nav_settings = next_nav_rect();

    const float header_right = layout.toggle_button.left - 38.0f;
    layout.title = D2D1::RectF(left + 114.0f, 8.0f, header_right, 32.0f);
    layout.subtitle = D2D1::RectF(left + 114.0f, 33.0f, header_right, 54.0f);

    const float sidebar_width = std::clamp(width * 0.29f, kSidebarMinWidth, kSidebarMaxWidth);
    const float content_right = std::max(left + 280.0f, full_right - sidebar_width - kSidebarGap);
    const float sidebar_left = content_right + kSidebarGap;

    const float kpi_total = content_right - left;
    const float targets_w = std::clamp(kpi_total * 0.23f, 132.0f, 174.0f);
    const float cycles_w = std::clamp(kpi_total * 0.23f, 132.0f, 174.0f);
    layout.kpi_targets = D2D1::RectF(left, kStatusTop, left + targets_w, kStatusTop + kKpiHeight);
    layout.kpi_cycles = D2D1::RectF(layout.kpi_targets.right + kKpiGap, kStatusTop,
                                    layout.kpi_targets.right + kKpiGap + cycles_w,
                                    kStatusTop + kKpiHeight);
    const float banner_left = layout.kpi_cycles.right + kGap;
    if (content_right - banner_left >= 150.0f) {
        layout.banner = D2D1::RectF(banner_left, kStatusTop + 9.0f, content_right,
                                    kStatusTop + 9.0f + kBannerHeight);
    } else {
        layout.banner = D2D1::RectF(left, kStatusTop + kKpiHeight + kBannerGap, content_right,
                                    kStatusTop + kKpiHeight + kBannerGap + kBannerHeight);
    }

    const float right = content_right;
    const float content_top = std::max(layout.kpi_targets.bottom, layout.banner.bottom) + kContentGap;
    const float bottom = std::max(content_top + 100.0f, height - kMargin);
    const float available = bottom - content_top;
    const std::size_t total_targets =
        model.has_snapshot() ? model.snapshot().targets.size() : static_cast<std::size_t>(0);

    float desired_rows = 0.0f;
    if (model.has_snapshot()) {
        for (const auto& entry : model.snapshot().targets) {
            desired_rows += live_row_height();
            if (ui.live_rows.is_expanded(entry.target.id)) desired_rows += live_detail_height();
        }
    }
    float table_height = 104.0f;
    if (total_targets > 0) {
        const float desired = kTableTitleHeight + desired_rows + 8.0f;
        const float max_by_space = std::max(120.0f, available - kGap - kChartMinHeight);
        table_height = std::clamp(desired, 120.0f, max_by_space);
        const float tight_max = std::max(112.0f, available - kGap - 104.0f);
        table_height = std::min(table_height, tight_max);
    }
    layout.table_card = D2D1::RectF(left, content_top, right, content_top + table_height);
    layout.table_first_row_y = layout.table_card.top + kTableTitleHeight;

    const float rows_space = std::max(0.0f, table_height - kTableTitleHeight - 8.0f);
    float used = 0.0f;
    if (model.has_snapshot()) {
        const auto& targets = model.snapshot().targets;
        for (std::size_t i = 0; i < targets.size(); ++i) {
            const bool wanted_expanded = ui.live_rows.is_expanded(targets[i].target.id);
            bool expanded = wanted_expanded;
            float row_height = live_row_height() + (expanded ? live_detail_height() : 0.0f);
            if (used + row_height > rows_space + 0.01f) {
                if (!layout.live_rows.empty()) break;
                // Preserve at least one compact row in a very tight window.
                expanded = false;
                row_height = live_row_height();
            }
            LiveRowGeometry row;
            row.target_index = i;
            row.top = layout.table_first_row_y + used;
            row.height = row_height;
            row.expanded = expanded;
            row.toggle = D2D1::RectF(layout.table_card.right - 16.0f - kLiveToggleWidth,
                                     row.top + 4.0f, layout.table_card.right - 16.0f,
                                     row.top + 28.0f);
            if (expanded) {
                row.detail = D2D1::RectF(left + 16.0f, row.top + live_row_height() - 2.0f,
                                         layout.table_card.right - 16.0f,
                                         row.top + row_height - 4.0f);
            }
            layout.live_rows.push_back(row);
            used += row_height;
        }
    }
    layout.table_visible_rows = layout.live_rows.size();
    if (layout.live_rows.size() < total_targets) {
        layout.table_overflow = true;
        layout.table_overflow_y = layout.table_first_row_y + used + 1.0f;
    }

    const float chart_top = layout.table_card.bottom + kGap;
    layout.chart_card = D2D1::RectF(left, chart_top, right, bottom);
    const std::size_t history_count = model.ping_histories().size();
    const float legend_width = std::max(60.0f, right - left - 32.0f);
    const std::size_t legend_columns =
        std::max<std::size_t>(1, static_cast<std::size_t>(legend_width / 150.0f));
    const ChartLegendPage legend =
        chart_legend_page(history_count, legend_columns, live_chart_legend_rows, ui.chart_legend_page);
    layout.chart_legend_columns = legend_columns;
    layout.chart_legend_page = legend.page;
    layout.chart_legend_page_count = legend.page_count;
    layout.chart_legend_first = legend.first;
    layout.chart_legend_count = legend.count;
    const std::size_t legend_rows =
        legend.count == 0 ? 0 : (legend.count + legend_columns - 1) / legend_columns;
    const float card_right = right - 16.0f;
    layout.chart_legend_next = D2D1::RectF(card_right - 24.0f, chart_top + 9.0f, card_right,
                                           chart_top + 27.0f);
    layout.chart_legend_prev = D2D1::RectF(layout.chart_legend_next.left - 30.0f, chart_top + 9.0f,
                                           layout.chart_legend_next.left - 6.0f, chart_top + 27.0f);
    layout.chart_legend_page_label = D2D1::RectF(layout.chart_legend_prev.left - 42.0f,
                                                 chart_top + 11.0f, layout.chart_legend_prev.left - 6.0f,
                                                 chart_top + 28.0f);
    const bool paged = legend.page_count > 1;
    layout.chart_caption = D2D1::RectF(
        card_right - (paged ? 430.0f : 360.0f), chart_top + 11.0f,
        paged ? layout.chart_legend_page_label.left - 8.0f : card_right, chart_top + 28.0f);
    float plot_top = chart_top + 34.0f + static_cast<float>(legend_rows) * 18.0f + 8.0f;
    plot_top = std::min(plot_top, std::max(chart_top + 44.0f, bottom - 58.0f));
    layout.chart_plot = D2D1::RectF(left + 58.0f, plot_top, right - 18.0f, bottom - 28.0f);

    // Right sidebar: Connection Information above one unified Notifications panel.
    const float sidebar_available = std::max(120.0f, bottom - kStatusTop);
    const float connection_height = std::clamp(sidebar_available * 0.28f, 148.0f, 168.0f);
    layout.connection_card =
        D2D1::RectF(sidebar_left, kStatusTop, full_right, kStatusTop + connection_height);
    layout.connection_refresh_button =
        D2D1::RectF(layout.connection_card.right - 12.0f - 64.0f, layout.connection_card.top + 6.0f,
                    layout.connection_card.right - 12.0f, layout.connection_card.top + 28.0f);
    const float rest_top = layout.connection_card.bottom + kGap;
    layout.notifications_card = D2D1::RectF(sidebar_left, rest_top, full_right, bottom);
    layout.alerts_card = layout.notifications_card;
    layout.diagnostics_card = layout.notifications_card;
    return layout;
}

HRESULT create_text_format(
    IDWriteFactory* factory, float size, DWRITE_FONT_WEIGHT weight,
    DWRITE_TEXT_ALIGNMENT alignment, DWRITE_PARAGRAPH_ALIGNMENT paragraph,
    IDWriteTextFormat** out, DWRITE_WORD_WRAPPING wrapping = DWRITE_WORD_WRAPPING_NO_WRAP) noexcept {
    HRESULT hr = factory->CreateTextFormat(kFontFamily, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                           DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", out);
    if (FAILED(hr)) return hr;
    hr = (*out)->SetTextAlignment(alignment);
    if (SUCCEEDED(hr)) hr = (*out)->SetParagraphAlignment(paragraph);
    if (SUCCEEDED(hr)) hr = (*out)->SetWordWrapping(wrapping);
    return hr;
}

void draw_text(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush, IDWriteTextFormat* format,
               const std::wstring& text, const D2D1_RECT_F& rect, UINT32 rgb, float alpha = 1.0f) {
    if (text.empty()) return;
    brush->SetColor(color(rgb, alpha));
    target->DrawText(text.c_str(), static_cast<UINT32>(text.size()), format, rect, brush,
                     D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

// Draws one line and replaces any overflow with a signalled ellipsis instead of
// clipping mid-glyph. Falls back to plain clipped text if layout fails.
void draw_text_ellipsis(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                        IDWriteFactory* factory, IDWriteTextFormat* format,
                        const std::wstring& text, const D2D1_RECT_F& rect, UINT32 rgb,
                        float alpha = 1.0f) {
    if (text.empty() || rect.right <= rect.left || rect.bottom <= rect.top) return;
    if (!factory || !format) {
        draw_text(target, brush, format, text, rect, rgb, alpha);
        return;
    }
    IDWriteTextLayout* layout = nullptr;
    if (FAILED(factory->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), format,
                                         rect.right - rect.left, rect.bottom - rect.top,
                                         &layout)) ||
        !layout) {
        draw_text(target, brush, format, text, rect, rgb, alpha);
        return;
    }
    DWRITE_TRIMMING trimming{};
    trimming.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
    trimming.delimiter = 0;
    trimming.delimiterCount = 0;
    IDWriteInlineObject* sign = nullptr;
    if (SUCCEEDED(factory->CreateEllipsisTrimmingSign(layout, &sign)) && sign) {
        layout->SetTrimming(&trimming, sign);
        sign->Release();
    }
    brush->SetColor(color(rgb, alpha));
    target->DrawTextLayout(D2D1::Point2F(rect.left, rect.top), layout, brush,
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
    layout->Release();
}

void draw_card(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush, const D2D1_RECT_F& rect,
               UINT32 fill = kCardBg, UINT32 border = kBorder, float radius = 10.0f) {
    brush->SetColor(color(fill));
    target->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), brush);
    brush->SetColor(color(border));
    target->DrawRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), brush, 1.0f);
}

void draw_focus_ring(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush, const D2D1_RECT_F& rect) {
    const D2D1_RECT_F ring = D2D1::RectF(rect.left - 2.5f, rect.top - 2.5f, rect.right + 2.5f,
                                         rect.bottom + 2.5f);
    brush->SetColor(color(pal().focus_ring));
    target->DrawRoundedRectangle(D2D1::RoundedRect(ring, 9.0f, 9.0f), brush, 2.0f);
}

void draw_empty_state(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                      IDWriteTextFormat* title_format, IDWriteTextFormat* detail_format,
                      const D2D1_RECT_F& rect, const std::wstring& title,
                      const std::wstring& detail) {
    const float center_x = (rect.left + rect.right) * 0.5f;
    const float center_y = (rect.top + rect.bottom) * 0.5f;
    brush->SetColor(color(pal().accent, 0.85f));
    target->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(center_x, center_y - 25.0f), 12.0f, 12.0f),
                        brush, 1.5f);
    brush->SetColor(color(pal().text_muted));
    target->DrawLine(D2D1::Point2F(center_x - 5.0f, center_y - 25.0f),
                     D2D1::Point2F(center_x + 5.0f, center_y - 25.0f), brush, 1.4f);
    draw_text(target, brush, title_format, title,
              D2D1::RectF(rect.left + 16.0f, center_y - 2.0f, rect.right - 16.0f, center_y + 22.0f),
              kText);
    draw_text(target, brush, detail_format, detail,
              D2D1::RectF(rect.left + 28.0f, center_y + 26.0f, rect.right - 28.0f, center_y + 68.0f),
              kTextMuted);
}

void draw_button(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush, IDWriteTextFormat* format,
                 const D2D1_RECT_F& rect, const wchar_t* label, bool enabled, bool hot, bool pressed,
                 UINT32 base_color, UINT32 hover_color, UINT32 pressed_color) {
    UINT32 fill = kDisabledBg;
    UINT32 border = kDisabledBorder;
    UINT32 text = kDisabledText;
    if (enabled) {
        fill = pressed ? pressed_color
                       : (hot ? lerp_color(base_color, hover_color, g_hover_blend) : base_color);
        border = fill;
        text = is_light_fill(fill) ? pal().text : pal().on_accent;
    }
    if (enabled && hot && !pressed) {
        // Subtle neutral border lift for hovered controls, works in both themes.
        border = is_light_fill(fill) ? lerp_color(fill, pal().text, 0.18f)
                                     : lerp_color(fill, pal().on_accent, 0.20f);
    }
    brush->SetColor(color(fill));
    target->FillRoundedRectangle(D2D1::RoundedRect(rect, 7.0f, 7.0f), brush);
    brush->SetColor(color(border));
    target->DrawRoundedRectangle(D2D1::RoundedRect(rect, 7.0f, 7.0f), brush, 1.0f);
    draw_text(target, brush, format, label, rect, text);
}

enum class NavIcon { Live, History, Quality, Targets, Dns, Settings };

void draw_nav_icon(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                   const D2D1_RECT_F& rect, NavIcon icon, UINT32 icon_color) {
    const float cx = (rect.left + rect.right) * 0.5f;
    const float cy = (rect.top + rect.bottom) * 0.5f;
    const float r = 9.0f;
    brush->SetColor(color(icon_color));
    const auto line = [&](float x1, float y1, float x2, float y2, float width = 1.8f) {
        target->DrawLine(D2D1::Point2F(x1, y1), D2D1::Point2F(x2, y2), brush, width);
    };
    switch (icon) {
    case NavIcon::Live:
        line(cx - r, cy, cx - 5.0f, cy);
        line(cx - 5.0f, cy, cx - 2.0f, cy - 6.0f);
        line(cx - 2.0f, cy - 6.0f, cx + 2.0f, cy + 6.0f);
        line(cx + 2.0f, cy + 6.0f, cx + 5.0f, cy);
        line(cx + 5.0f, cy, cx + r, cy);
        break;
    case NavIcon::History:
        target->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), brush, 1.8f);
        line(cx, cy, cx, cy - 5.0f);
        line(cx, cy, cx + 4.0f, cy + 2.0f);
        line(cx - r - 1.0f, cy - 3.0f, cx - r - 3.0f, cy - 1.0f);
        break;
    case NavIcon::Quality:
        line(cx - r, cy + 6.0f, cx + r, cy + 6.0f);
        line(cx - 6.0f, cy + 3.0f, cx - 6.0f, cy - 1.0f);
        line(cx - 1.0f, cy + 3.0f, cx - 1.0f, cy - 5.0f);
        line(cx + 4.0f, cy + 3.0f, cx + 4.0f, cy - 8.0f);
        break;
    case NavIcon::Targets:
        target->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), brush, 1.6f);
        target->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 3.0f, 3.0f), brush, 1.6f);
        line(cx - r - 3.0f, cy, cx - 5.0f, cy);
        line(cx + 5.0f, cy, cx + r + 3.0f, cy);
        line(cx, cy - r - 3.0f, cx, cy - 5.0f);
        line(cx, cy + 5.0f, cx, cy + r + 3.0f);
        break;
    case NavIcon::Dns:
        target->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), brush, 1.6f);
        target->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 4.0f, r), brush, 1.4f);
        line(cx - r, cy, cx + r, cy, 1.4f);
        line(cx - 7.0f, cy - 5.0f, cx + 7.0f, cy - 5.0f, 1.2f);
        line(cx - 7.0f, cy + 5.0f, cx + 7.0f, cy + 5.0f, 1.2f);
        break;
    case NavIcon::Settings:
        target->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 5.0f, 5.0f), brush, 1.7f);
        target->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 9.0f, 9.0f), brush, 1.4f);
        for (int i = 0; i < 8; ++i) {
            const float angle = static_cast<float>(i) * 0.785398163f;
            const float x1 = cx + std::cos(angle) * 8.0f;
            const float y1 = cy + std::sin(angle) * 8.0f;
            const float x2 = cx + std::cos(angle) * 11.0f;
            const float y2 = cy + std::sin(angle) * 11.0f;
            line(x1, y1, x2, y2, 1.5f);
        }
        break;
    }
}

void draw_nav_item(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush, IDWriteTextFormat* format,
                   const D2D1_RECT_F& rect, const wchar_t* label, NavIcon icon, bool active, bool hot,
                   bool pressed) {
    (void)format;
    (void)label;
    UINT32 fill = pal().header;
    UINT32 icon_color = pal().text_secondary;
    if (active) {
        fill = pal().accent_soft;
        icon_color = pal().accent;
    } else if (pressed) {
        fill = pal().accent_soft;
        icon_color = pal().text;
    } else if (hot) {
        fill = lerp_color(pal().header, pal().border, 0.65f * g_hover_blend);
        icon_color = lerp_color(pal().text_secondary, pal().text, g_hover_blend);
    }
    brush->SetColor(color(fill));
    target->FillRoundedRectangle(D2D1::RoundedRect(rect, 10.0f, 10.0f), brush);
    if (active) {
        const D2D1_RECT_F marker = D2D1::RectF(3.0f, rect.top + 9.0f, 5.0f, rect.bottom - 9.0f);
        brush->SetColor(color(pal().accent));
        target->FillRoundedRectangle(D2D1::RoundedRect(marker, 1.0f, 1.0f), brush);
    }
    draw_nav_icon(target, brush, rect, icon, icon_color);
}

D2D1_RECT_F nav_hover_label_rect(const D2D1_RECT_F& nav_rect, const wchar_t* label,
                                 float viewport_width, float viewport_height) noexcept {
    const float height = 28.0f;
    const float width = std::clamp(44.0f + static_cast<float>(std::wcslen(label)) * 8.0f, 78.0f, 132.0f);
    float x = nav_rect.right + 10.0f;
    float y = nav_rect.top + (nav_rect.bottom - nav_rect.top - height) * 0.5f;
    if (y + height > viewport_height - 6.0f) y = nav_rect.top - height - 6.0f;
    x = std::clamp(x, 6.0f, std::max(6.0f, viewport_width - width - 6.0f));
    y = std::clamp(y, 6.0f, std::max(6.0f, viewport_height - height - 6.0f));
    return D2D1::RectF(x, y, x + width, y + height);
}

bool nav_label_hover_contains(float x, float y, const D2D1_RECT_F& nav_rect, const wchar_t* label,
                              float viewport_width, float viewport_height) noexcept {
    const D2D1_RECT_F label_rect =
        nav_hover_label_rect(nav_rect, label, viewport_width, viewport_height);
    // Keep the label alive across the gap between the icon and the overlay so
    // moving the pointer onto the label does not make it flicker.
    const float left = std::min(nav_rect.left, label_rect.left);
    const float top = std::min(nav_rect.top, label_rect.top);
    const float right = std::max(nav_rect.right, label_rect.right);
    const float bottom = std::max(nav_rect.bottom, label_rect.bottom);
    return x >= left && x <= right && y >= top && y <= bottom;
}

void draw_nav_hover_label(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                          IDWriteTextFormat* format, const D2D1_RECT_F& nav_rect,
                          const wchar_t* label) {
    const D2D1_SIZE_F viewport = target->GetSize();
    const D2D1_RECT_F rect =
        nav_hover_label_rect(nav_rect, label, viewport.width, viewport.height);
    draw_card(target, brush, rect, kCardBg, kBorder, 7.0f);
    draw_text(target, brush, format, label,
              D2D1::RectF(rect.left + 8.0f, rect.top, rect.right - 8.0f, rect.bottom), kText);
}

void draw_pill(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush, IDWriteTextFormat* format,
               const D2D1_RECT_F& rect, const std::wstring& label, UINT32 accent_color) {
    brush->SetColor(color(accent_color, 0.14f));
    target->FillRoundedRectangle(D2D1::RoundedRect(rect, rect.bottom - rect.top, rect.bottom - rect.top),
                                 brush);
    brush->SetColor(color(accent_color, 0.45f));
    target->DrawRoundedRectangle(D2D1::RoundedRect(rect, rect.bottom - rect.top, rect.bottom - rect.top),
                                 brush, 1.0f);
    const float radius = 7.0f;
    const D2D1_RECT_F dot = D2D1::RectF(rect.left + 10.0f, (rect.top + rect.bottom) * 0.5f - radius * 0.5f,
                                        rect.left + 10.0f + radius, (rect.top + rect.bottom) * 0.5f + radius * 0.5f);
    brush->SetColor(color(accent_color));
    target->FillEllipse(D2D1::Ellipse(D2D1::Point2F((dot.left + dot.right) * 0.5f, (dot.top + dot.bottom) * 0.5f),
                                      radius * 0.5f, radius * 0.5f),
                        brush);
    draw_text(target, brush, format, label,
              D2D1::RectF(rect.left + 20.0f, rect.top, rect.right - 4.0f, rect.bottom), accent_color);
}

struct ChartAxis {
    double maximum = 10.0;
    int decimals = 0;
};

// Picks a round tick step so the four grid intervals always carry readable
// labels (for example 0 / 0.5 / 1 / 1.5 / 2 instead of 0 / 2 / 5 / 8 / 10).
ChartAxis chart_axis(double value) noexcept {
    const double scaled = std::max(value, 0.0) / 4.0;
    double step = 1.0;
    if (scaled > 0.0) {
        const double exponent = std::floor(std::log10(scaled));
        const double base = std::pow(10.0, exponent);
        const double fraction = scaled / base;
        if (fraction <= 1.0) step = base;
        else if (fraction <= 2.0) step = 2.0 * base;
        else if (fraction <= 5.0) step = 5.0 * base;
        else step = 10.0 * base;
    }
    ChartAxis axis;
    axis.maximum = step * 4.0;
    axis.decimals = step >= 1.0 ? 0 : static_cast<int>(std::ceil(-std::log10(step) - 1e-9));
    return axis;
}

// Wrapped clickable legend used by the live chart. Two rows are shown per
// page; every configured target is reachable through the legend pager.
std::optional<D2D1_RECT_F> chart_legend_entry_rect(const D2D1_RECT_F& card, std::size_t columns,
                                                   std::size_t visible_index) noexcept {
    const float left = card.left + 16.0f;
    const float width = std::max(60.0f, card.right - card.left - 32.0f);
    columns = std::max<std::size_t>(1, columns);
    const float slot = width / static_cast<float>(columns);
    const std::size_t row = visible_index / columns;
    const std::size_t col = visible_index % columns;
    const float x = left + static_cast<float>(col) * slot;
    const float y = card.top + 34.0f + static_cast<float>(row) * 18.0f;
    return D2D1::RectF(x, y, x + slot - 4.0f, y + 18.0f);
}

bool history_series_allowed(const DashboardModel& model, const TargetPingHistory& history) {
    if (g_chart_disabled_targets) return true;
    if (!model.has_snapshot()) return true;
    for (const auto& entry : model.snapshot().targets) {
        if (entry.target.id == history.target_id) return entry.target.enabled;
    }
    return true;
}

void draw_legend(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                 IDWriteTextFormat* small_format, const Layout& layout,
                 const DashboardModel& model) {
    const auto& histories = model.ping_histories();
    if (histories.empty() || layout.chart_legend_count == 0) return;
    const auto& card = layout.chart_card;
    const float left = card.left + 16.0f;
    const float width = std::max(60.0f, card.right - card.left - 32.0f);
    const std::size_t columns = std::max<std::size_t>(1, layout.chart_legend_columns);
    const float slot = width / static_cast<float>(columns);
    for (std::size_t visible = 0; visible < layout.chart_legend_count; ++visible) {
        const std::size_t i = layout.chart_legend_first + visible;
        if (i >= histories.size()) break;
        const auto& history = histories[i];
        const std::size_t row = visible / columns;
        const std::size_t col = visible % columns;
        const float x = left + static_cast<float>(col) * slot;
        const float y = card.top + 34.0f + static_cast<float>(row) * 18.0f;
        const UINT32 series_color = chart_series_color(history, i, kSeriesPalette);
        const D2D1_POINT_2F dot_center = D2D1::Point2F(x + 5.0f, y + 9.0f);
        if (history.visible) {
            brush->SetColor(color(series_color));
            target->FillEllipse(D2D1::Ellipse(dot_center, 3.5f, 3.5f), brush);
            draw_text(target, brush, small_format, widen(history.display_name),
                      D2D1::RectF(x + 14.0f, y, x + slot - 8.0f, y + 18.0f), kTextSecondary);
        } else {
            brush->SetColor(color(series_color, 0.55f));
            target->DrawEllipse(D2D1::Ellipse(dot_center, 3.5f, 3.5f), brush, 1.2f);
            brush->SetColor(color(kTextMuted, 0.9f));
            target->DrawLine(D2D1::Point2F(x + 1.5f, y + 12.5f), D2D1::Point2F(x + 8.5f, y + 5.5f),
                             brush, 1.2f);
            draw_text(target, brush, small_format, widen(history.display_name),
                      D2D1::RectF(x + 14.0f, y, x + slot - 8.0f, y + 18.0f), kTextMuted);
        }
    }
}

void draw_chart(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush, IDWriteTextFormat* section_format,
                IDWriteTextFormat* small_left, IDWriteTextFormat* small_right,
                IDWriteTextFormat* center_format, const Layout& layout, const DashboardModel& model,
                DashboardControl hot, DashboardControl pressed) {
    const auto& card = layout.chart_card;
    draw_card(target, brush, card);
    draw_text(target, brush, section_format, L"LATENCY HISTORY",
              D2D1::RectF(card.left + 16.0f, card.top + 11.0f, card.right - 280.0f, card.top + 28.0f),
              kTextSecondary);
    const std::wstring history_caption =
        L"Last " + std::to_wstring(dashboard_max_ping_samples) +
        (g_chart_legend ? L" attempts per target \u00B7 click legend to show/hide"
                        : L" attempts per target");
    draw_text(target, brush, small_right, history_caption, layout.chart_caption, kTextMuted);
    if (g_chart_legend && layout.chart_legend_page_count > 1) {
        const std::wstring page_label =
            std::to_wstring(layout.chart_legend_page + 1) + L"/" +
            std::to_wstring(layout.chart_legend_page_count);
        draw_text(target, brush, small_right, page_label, layout.chart_legend_page_label, kTextMuted);
        const bool has_prev = layout.chart_legend_page > 0;
        const bool has_next = layout.chart_legend_page + 1 < layout.chart_legend_page_count;
        draw_button(target, brush, center_format, layout.chart_legend_prev, L"<", has_prev,
                    hot == DashboardControl::ChartLegendPrev, pressed == DashboardControl::ChartLegendPrev,
                    kCardBgDark, kBorder, pal().accent_soft);
        draw_button(target, brush, center_format, layout.chart_legend_next, L">", has_next,
                    hot == DashboardControl::ChartLegendNext, pressed == DashboardControl::ChartLegendNext,
                    kCardBgDark, kBorder, pal().accent_soft);
    }
    if (g_chart_legend) draw_legend(target, brush, small_left, layout, model);

    const auto& plot = layout.chart_plot;
    const float plot_width = std::max(1.0f, plot.right - plot.left);
    const float plot_height = std::max(1.0f, plot.bottom - plot.top);

    bool has_samples = false;
    bool has_visible_series = false;
    bool has_valid = false;
    double max_latency = 0.0;
    for (const auto& history : model.ping_histories()) {
        if (!history.visible || !history_series_allowed(model, history)) continue;
        has_visible_series = true;
        for (const auto& sample : history.samples) {
            has_samples = true;
            if (sample.latency_ms) {
                has_valid = true;
                max_latency = std::max(max_latency, *sample.latency_ms);
            }
        }
    }
    const ChartAxis axis = chart_axis(max_latency * 1.1);
    const double y_max = axis.maximum;

    brush->SetColor(color(kCardBgDark));
    target->FillRoundedRectangle(D2D1::RoundedRect(plot, 6.0f, 6.0f), brush);

    if (g_chart_grid) {
        brush->SetColor(color(kGrid, 0.65f));
        for (int i = 0; i <= 4; ++i) {
            const float ratio = static_cast<float>(i) / 4.0f;
            const float y = plot.bottom - ratio * plot_height;
            target->DrawLine(D2D1::Point2F(plot.left, y), D2D1::Point2F(plot.right, y), brush, 1.0f);
        }
        for (int i = 0; i <= 6; ++i) {
            const float x = plot.left + plot_width * static_cast<float>(i) / 6.0f;
            target->DrawLine(D2D1::Point2F(x, plot.top), D2D1::Point2F(x, plot.bottom), brush, 1.0f);
        }
    }
    brush->SetColor(color(kBorder, 0.9f));
    target->DrawRoundedRectangle(D2D1::RoundedRect(plot, 6.0f, 6.0f), brush, 1.0f);

    if (has_valid) {
        for (int i = 0; i <= 4; ++i) {
            const float ratio = static_cast<float>(i) / 4.0f;
            const float y = plot.bottom - ratio * plot_height;
            const std::wstring label =
                format_number(y_max * static_cast<double>(i) / 4.0, axis.decimals);
            draw_text(target, brush, small_right, label,
                      D2D1::RectF(card.left + 6.0f, y - 9.0f, plot.left - 10.0f, y + 9.0f), kTextMuted);
        }
    }

    if (plot.bottom + 20.0f <= card.bottom) {
        draw_text(target, brush, small_left, L"oldest",
                  D2D1::RectF(plot.left, plot.bottom + 4.0f, plot.left + 80.0f, plot.bottom + 20.0f),
                  kTextMuted);
        draw_text(target, brush, small_right, L"latest",
                  D2D1::RectF(plot.right - 80.0f, plot.bottom + 4.0f, plot.right, plot.bottom + 20.0f),
                  kTextMuted);
    }

    for (std::size_t index = 0; index < model.ping_histories().size(); ++index) {
        const auto& history = model.ping_histories()[index];
        if (!history.visible || !history_series_allowed(model, history) || history.samples.empty()) continue;
        const UINT32 series_color = chart_series_color(history, index, kSeriesPalette);
        const std::size_t count = history.samples.size();
        const std::size_t visible_slots = std::clamp<std::size_t>(count, 10, dashboard_max_ping_samples);
        const float denominator =
            static_cast<float>(visible_slots > 1 ? visible_slots - 1 : static_cast<std::size_t>(1));
        bool have_previous = false;
        float previous_x = 0.0f;
        float previous_y = 0.0f;
        bool have_last_valid = false;
        float last_valid_x = 0.0f;
        float last_valid_y = 0.0f;
        brush->SetColor(color(series_color));

        for (std::size_t i = 0; i < count; ++i) {
            const std::size_t slot = visible_slots - count + i;
            const float x = plot.left + plot_width * static_cast<float>(slot) / denominator;
            const auto& sample = history.samples[i];
            if (!sample.latency_ms) {
                brush->SetColor(color(pal().danger_text, 0.85f));
                const float y = std::max(plot.top + 2.0f, plot.bottom - 3.0f);
                target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, y), 2.0f, 2.0f), brush);
                brush->SetColor(color(series_color));
                have_previous = false;
                have_last_valid = false;
                continue;
            }
            const double clamped = std::clamp(*sample.latency_ms, 0.0, y_max);
            const float y = plot.bottom - static_cast<float>(clamped / y_max) * plot_height;
            if (have_previous) {
                target->DrawLine(D2D1::Point2F(previous_x, previous_y), D2D1::Point2F(x, y), brush, 2.0f);
            }
            previous_x = x;
            previous_y = y;
            have_previous = true;
            last_valid_x = x;
            last_valid_y = y;
            have_last_valid = true;
        }
        if (have_last_valid) {
            target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(last_valid_x, last_valid_y), 3.5f, 3.5f), brush);
        }
    }

    if (!has_valid) {
        const wchar_t* message =
            !model.ping_histories().empty() && !has_visible_series
                ? L"All chart series are hidden. Click a legend item to show it."
                : (has_samples ? L"No successful latency samples for visible series yet."
                               : L"Start monitoring to collect live ping history.");
        draw_text(target, brush, center_format, message,
                  D2D1::RectF(plot.left + 12.0f, plot.top + 12.0f, plot.right - 12.0f, plot.bottom - 12.0f),
                  kTextSecondary);
    }
}

void draw_kpi_strip(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                    IDWriteTextFormat* kpi_label, IDWriteTextFormat* kpi_value,
                    IDWriteTextFormat* small_right, const Layout& layout,
                    const DashboardModel& model, const DashboardUiState& ui) {
    (void)ui;
    const auto draw_stat = [&](const D2D1_RECT_F& card, const wchar_t* label,
                               const std::wstring& value, const std::wstring& detail) {
        draw_card(target, brush, card);
        brush->SetColor(color(pal().accent));
        target->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(card.left, card.top + 10.0f, card.left + 3.0f,
                                          card.bottom - 10.0f),
                              1.5f, 1.5f),
            brush);
        draw_text(target, brush, kpi_label, label,
                  D2D1::RectF(card.left + 12.0f, card.top + 7.0f, card.right - 8.0f, card.top + 22.0f),
                  kTextMuted);
        draw_text(target, brush, kpi_value, value,
                  D2D1::RectF(card.left + 12.0f, card.top + 21.0f, card.left + 58.0f, card.bottom - 2.0f),
                  kText);
        if (!detail.empty()) {
            draw_text(target, brush, small_right, detail,
                      D2D1::RectF(card.left + 58.0f, card.bottom - 22.0f, card.right - 8.0f,
                                  card.bottom - 5.0f),
                      kTextMuted);
        }
    };
    const std::wstring configured =
        model.has_snapshot() ? L"of " + std::to_wstring(model.snapshot().targets.size()) + L" set"
                             : std::wstring{};
    draw_stat(layout.kpi_targets, L"ACTIVE TARGETS", std::to_wstring(model.active_target_count()),
              configured);
    const std::uint64_t cycles = model.has_snapshot() ? model.snapshot().cycles_completed : 0;
    const std::wstring interval =
        model.has_snapshot() ? std::to_wstring(model.snapshot().interval.count()) + L" ms" : std::wstring{};
    draw_stat(layout.kpi_cycles, L"CYCLES", std::to_wstring(cycles), interval);
}

void draw_banner(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                 IDWriteTextFormat* small_left, const Layout& layout, const DashboardModel& model,
                 const DashboardUiState& ui) {
    const LiveState state = live_state(model, ui);
    std::wstring banner;
    UINT32 banner_color = kTextSecondary;
    bool error = false;
    if (ui.host_error) {
        banner = widen(ui.host_message);
        banner_color = pal().danger_text;
        error = true;
    } else if (ui.host_message_error) {
        banner = widen(ui.host_message);
        banner_color = pal().danger_text;
        error = true;
    } else if (state == LiveState::Starting) {
        banner = L"Opening monitoring session...";
    } else if (model.has_snapshot() && !model.snapshot().last_error.empty()) {
        banner = L"Monitoring error: " + widen(model.snapshot().last_error);
        banner_color = pal().danger_text;
        error = true;
    } else if (model.has_snapshot()) {
        const auto& snapshot = model.snapshot();
        const std::uint64_t failures = snapshot.delivery_failures + snapshot.alert_failures +
                                       snapshot.diagnostic_failures + snapshot.notification_failures;
        if (failures > 0) {
            banner = L"Monitor failures \u2014 delivery " + std::to_wstring(snapshot.delivery_failures) +
                     L", alert " + std::to_wstring(snapshot.alert_failures) + L", diagnostics " +
                     std::to_wstring(snapshot.diagnostic_failures) + L", notifications " +
                     std::to_wstring(snapshot.notification_failures);
            banner_color = kOrange;
        } else if (snapshot.state == MonitoringRunState::Running) {
            banner = L"Cycle " + std::to_wstring(snapshot.cycles_completed) + L"  \u00B7  " +
                     std::to_wstring(snapshot.interval.count()) + L" ms interval  \u00B7  monitoring active";
        } else if (snapshot.cycles_completed > 0) {
            banner = L"Stopped after " + std::to_wstring(snapshot.cycles_completed) + L" cycles";
        } else {
            banner = L"Ready \u2014 monitoring is not running";
        }
    } else {
        banner = widen(ui.host_message.empty() ? "Waiting for initial snapshot..." : ui.host_message);
    }

    const auto& rect = layout.banner;
    const UINT32 fill = error ? lerp_color(kCardBgDark, pal().danger, 0.14f) : kCardBgDark;
    const UINT32 border = error ? lerp_color(kBorder, pal().danger, 0.45f) : kBorder;
    brush->SetColor(color(fill));
    target->FillRoundedRectangle(D2D1::RoundedRect(rect, 7.0f, 7.0f), brush);
    brush->SetColor(color(border));
    target->DrawRoundedRectangle(D2D1::RoundedRect(rect, 7.0f, 7.0f), brush, 1.0f);
    brush->SetColor(color(error ? pal().danger_text : pal().accent));
    target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(rect.left + 13.0f,
                                                   (rect.top + rect.bottom) * 0.5f),
                                      2.5f, 2.5f),
                        brush);
    draw_text(target, brush, small_left, banner,
              D2D1::RectF(rect.left + 23.0f, rect.top + 3.0f, rect.right - 10.0f, rect.bottom),
              banner_color);
}

void draw_targets(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                  IDWriteTextFormat* section_format, IDWriteTextFormat* small_left,
                  IDWriteTextFormat* small_right, IDWriteTextFormat* small_bold_left,
                  IDWriteTextFormat* small_bold_right, const Layout& layout, const DashboardModel& model,
                  const DashboardUiState& ui, DashboardControl hot, DashboardControl pressed) {
    const auto& card = layout.table_card;
    draw_card(target, brush, card);
    brush->SetColor(color(pal().accent));
    target->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(card.left + 10.0f, card.top + 12.0f, card.left + 13.0f,
                                      card.top + 29.0f),
                          1.5f, 1.5f),
        brush);
    draw_text(target, brush, section_format, L"TARGETS",
              D2D1::RectF(card.left + 22.0f, card.top + 9.0f, card.right - 140.0f, card.top + 28.0f),
              kTextSecondary);
    if (model.has_snapshot()) {
        const std::size_t count = model.snapshot().targets.size();
        draw_text(target, brush, small_right,
                  std::to_wstring(count) + (count == 1 ? L" target" : L" targets"),
                  D2D1::RectF(card.right - 130.0f, card.top + 10.0f, card.right - 16.0f, card.top + 28.0f),
                  kTextMuted);
    }

    const float left = card.left + 16.0f;
    const float right_edge = card.right - 16.0f;
    const float width = std::max(100.0f, right_edge - left);
    const float toggle_left = right_edge - kLiveToggleWidth;
    const float target_x = left;
    const float ping_x = left + width * 0.38f;
    const float loss_x = left + width * 0.57f;
    const float jitter_x = left + width * 0.74f;
    const float col_gap = 8.0f;

    const float header_top = card.top + 26.0f;
    draw_text(target, brush, small_bold_left, L"TARGET",
              D2D1::RectF(target_x, header_top, ping_x - col_gap, header_top + 16.0f), kTextMuted);
    draw_text(target, brush, small_bold_right, L"CURRENT PING",
              D2D1::RectF(ping_x, header_top, loss_x - col_gap, header_top + 16.0f), kTextMuted);
    draw_text(target, brush, small_bold_right, L"PACKET LOSS",
              D2D1::RectF(loss_x, header_top, jitter_x - col_gap, header_top + 16.0f), kTextMuted);
    draw_text(target, brush, small_bold_right, L"JITTER",
              D2D1::RectF(jitter_x, header_top, toggle_left - col_gap, header_top + 16.0f), kTextMuted);

    brush->SetColor(color(pal().divider));
    target->DrawLine(D2D1::Point2F(left, card.top + 42.0f), D2D1::Point2F(right_edge, card.top + 42.0f),
                     brush, 1.0f);

    if (!model.has_snapshot() || model.snapshot().targets.empty()) {
        draw_text(target, brush, small_left,
                  model.has_snapshot() ? L"No targets configured." : L"Waiting for monitoring session...",
                  D2D1::RectF(left, layout.table_first_row_y + 6.0f, right_edge,
                              layout.table_first_row_y + 26.0f),
                  kTextSecondary);
        return;
    }

    const auto& targets = model.snapshot().targets;
    for (std::size_t r = 0; r < layout.live_rows.size(); ++r) {
        const LiveRowGeometry& geometry = layout.live_rows[r];
        if (geometry.target_index >= targets.size()) break;
        const auto& entry = targets[geometry.target_index];
        const float row_top = geometry.top;
        const D2D1_RECT_F row_rect = D2D1::RectF(left, row_top + 6.0f, right_edge, row_top + 30.0f);

        std::wstring status = L"Disabled";
        UINT32 status_color = kTextMuted;
        if (entry.target.enabled) {
            const std::string_view name = connection_status_name(entry.status);
            status = widen(name);
            if (entry.status == ConnectionStatus::Online) status_color = kGreen;
            else if (entry.status == ConnectionStatus::Offline) status_color = pal().danger_text;
            else status_color = kTextSecondary;
        }
        brush->SetColor(color(status_color));
        target->FillEllipse(
            D2D1::Ellipse(D2D1::Point2F(left + 4.0f, (row_rect.top + row_rect.bottom) * 0.5f),
                          3.0f, 3.0f),
            brush);

        auto cell = [&](float x, float next_x, IDWriteTextFormat* format, const std::wstring& text,
                        UINT32 rgb) {
            draw_text(target, brush, format, text,
                      D2D1::RectF(x, row_rect.top, next_x - col_gap, row_rect.bottom), rgb);
        };
        cell(target_x + 14.0f, ping_x, small_left, target_label(entry.target), kText);
        const std::wstring ping = format_latency(entry.last_probe ? entry.last_probe->latency
                                                                  : std::nullopt);
        cell(ping_x, loss_x, small_right, ping, kText);
        cell(loss_x, jitter_x, small_right,
             format_number(entry.statistics.packet_loss_percent, 1) + L"%", kText);
        cell(jitter_x, toggle_left, small_right,
             format_latency(entry.statistics.average_jitter), kText);

        // Per-row eye / Show More toggle.
        const bool row_hot = hot == DashboardControl::LiveRowToggle &&
                             ui.hot_control_index == geometry.target_index;
        const bool row_pressed = pressed == DashboardControl::LiveRowToggle &&
                                 ui.pressed_control_index == geometry.target_index;
        brush->SetColor(color(row_pressed ? pal().accent_soft
                                          : (row_hot ? lerp_color(kCardBgDark, kBorder, 0.65f * g_hover_blend)
                                                     : kCardBgDark)));
        target->FillRoundedRectangle(D2D1::RoundedRect(geometry.toggle, 6.0f, 6.0f), brush);
        brush->SetColor(color(row_hot ? pal().focus_ring : pal().divider));
        target->DrawRoundedRectangle(D2D1::RoundedRect(geometry.toggle, 6.0f, 6.0f), brush, 1.0f);
        const float eye_cx = geometry.toggle.left + 14.0f;
        const float eye_cy = (geometry.toggle.top + geometry.toggle.bottom) * 0.5f;
        brush->SetColor(color(kBlue));
        target->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(eye_cx, eye_cy), 6.5f, 4.0f), brush, 1.2f);
        target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(eye_cx, eye_cy), 2.1f, 2.1f), brush);
        draw_text(target, brush, small_bold_left, geometry.expanded ? L"Hide" : L"Show More",
                  D2D1::RectF(geometry.toggle.left + 26.0f, geometry.toggle.top,
                              geometry.toggle.right - 6.0f, geometry.toggle.bottom),
                  kBlue);

        if (geometry.expanded) {
            const auto& detail = geometry.detail;
            brush->SetColor(color(kCardBgDark));
            target->FillRoundedRectangle(D2D1::RoundedRect(detail, 6.0f, 6.0f), brush);
            brush->SetColor(color(pal().divider, 0.9f));
            target->DrawRoundedRectangle(D2D1::RoundedRect(detail, 6.0f, 6.0f), brush, 1.0f);
            const float detail_left = detail.left + 12.0f;
            const float detail_right = detail.right - 12.0f;
            const std::wstring line1 =
                L"LATENCY MIN " + format_latency(entry.statistics.min_latency) + L"  \u00B7  AVG " +
                format_latency(entry.statistics.average_latency) + L"  \u00B7  MAX " +
                format_latency(entry.statistics.max_latency) + L" ms    \u00B7    SENT " +
                std::to_wstring(entry.statistics.attempted) + L"  \u00B7  RECEIVED " +
                std::to_wstring(entry.statistics.successful) + L"    \u00B7    JITTER AVG " +
                format_latency(entry.statistics.average_jitter) + L"  \u00B7  MAX " +
                format_latency(entry.statistics.max_jitter) + L" ms";
            const std::wstring line2 =
                L"STATUS " + status + L"    \u00B7    ADDRESS " + widen(entry.target.ipv4) +
                L"    \u00B7    TIMEOUT " + std::to_wstring(entry.target.timeout.count()) +
                L" ms    \u00B7    TIMEOUTS " + std::to_wstring(entry.statistics.timeouts) +
                L"  \u00B7  ERRORS " + std::to_wstring(entry.statistics.errors);
            draw_text(target, brush, small_left, line1,
                      D2D1::RectF(detail_left, detail.top + 6.0f, detail_right, detail.top + 24.0f),
                      kText);
            draw_text(target, brush, small_left, line2,
                      D2D1::RectF(detail_left, detail.top + 25.0f, detail_right, detail.top + 43.0f),
                      kTextSecondary);
        }

        if (r + 1 < layout.live_rows.size()) {
            brush->SetColor(color(pal().divider));
            target->DrawLine(D2D1::Point2F(left, row_top + geometry.height),
                             D2D1::Point2F(right_edge, row_top + geometry.height), brush, 1.0f);
        }
    }

    if (layout.table_overflow) {
        const std::size_t hidden = targets.size() - layout.live_rows.size();
        draw_text(target, brush, small_left, L"+" + std::to_wstring(hidden) + L" more targets",
                  D2D1::RectF(left, layout.table_overflow_y, right_edge, layout.table_overflow_y + 17.0f),
                  kTextSecondary);
    }
    (void)ui;
}

std::wstring format_local_time(std::chrono::system_clock::time_point at) {
    const std::time_t raw = std::chrono::system_clock::to_time_t(at);
    std::tm local{};
    if (localtime_s(&local, &raw) != 0) return L"--:--:--";
    wchar_t buffer[16]{};
    std::swprintf(buffer, std::size(buffer), L"%02d:%02d:%02d", local.tm_hour, local.tm_min,
                  local.tm_sec);
    return buffer;
}

UINT32 alert_color(AlertType type) noexcept {
    switch (type) {
    case AlertType::ConnectionRecovery: return kGreen;
    case AlertType::AverageJitter: return kOrange;
    case AlertType::ConsecutiveTimeouts:
    case AlertType::PacketLoss: return pal().danger_text;
    }
    return kTextSecondary;
}

UINT32 diagnostic_color(const DiagnosticFinding& finding) noexcept {
    if (finding.state == DiagnosticState::Cleared) return kTextSecondary;
    switch (finding.severity) {
    case DiagnosticSeverity::Critical: return pal().danger_text;
    case DiagnosticSeverity::Warning: return kOrange;
    case DiagnosticSeverity::Info: return kGreen;
    }
    return kText;
}

std::wstring alert_target(const AlertEvent& event) {
    if (!event.target_label.empty()) return widen(event.target_label);
    if (!event.target_id.empty()) return widen(event.target_id);
    return L"Network";
}

std::wstring diagnostic_scope(const DiagnosticFinding& finding) {
    if (!finding.target_label.empty()) return widen(finding.target_label);
    if (!finding.scope_id.empty()) return widen(finding.scope_id);
    return L"Network-wide";
}

void draw_alerts(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                 IDWriteTextFormat* section_format, IDWriteTextFormat* small_left,
                 IDWriteTextFormat* small_right, IDWriteTextFormat* small_bold_left,
                 IDWriteTextFormat* small_wrap_left, const Layout& layout,
                 const AlertDiagnosticsModel& data) {
    const auto& card = layout.alerts_card;
    draw_card(target, brush, card);
    const float left = card.left + 16.0f;
    const float right = card.right - 16.0f;
    draw_text(target, brush, section_format, L"ALERTS",
              D2D1::RectF(left, card.top + 12.0f, right - 120.0f, card.top + 28.0f), kTextSecondary);
    const std::wstring caption = std::to_wstring(data.total_alerts_received()) + L" total";
    draw_text(target, brush, small_right, caption,
              D2D1::RectF(right - 120.0f, card.top + 12.0f, right, card.top + 28.0f), kTextMuted);
    brush->SetColor(color(pal().divider));
    target->DrawLine(D2D1::Point2F(left, card.top + 33.0f), D2D1::Point2F(right, card.top + 33.0f),
                     brush, 1.0f);

    const auto& entries = data.alerts();
    const float content_top = card.top + 40.0f;
    const float content_bottom = card.bottom - 24.0f;
    const std::size_t fit =
        content_bottom > content_top
            ? static_cast<std::size_t>((content_bottom - content_top) / kAlertRowHeight)
            : 0;
    const std::size_t visible = std::min(fit, entries.size());

    if (entries.empty()) {
        draw_text(target, brush, small_left, L"No alerts yet.",
                  D2D1::RectF(left, content_top + 4.0f, right, content_top + 22.0f), kTextSecondary);
        draw_text(target, brush, small_left,
                  L"Alerts appear here when monitoring detects an issue.",
                  D2D1::RectF(left, content_top + 22.0f, right, content_top + 40.0f), kTextMuted);
    } else {
        for (std::size_t i = 0; i < visible; ++i) {
            const auto& entry = entries[entries.size() - 1 - i];
            const auto& alert = entry.notice.alert;
            const float y = content_top + static_cast<float>(i) * kAlertRowHeight;
            const UINT32 accent = alert_color(alert.type);
            brush->SetColor(color(accent));
            target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(left + 3.0f, y + 8.0f), 3.0f, 3.0f),
                                brush);
            const std::wstring heading =
                format_local_time(entry.received_utc) + L"  " + alert_target(alert);
            draw_text(target, brush, small_bold_left, heading,
                      D2D1::RectF(left + 12.0f, y, right, y + 17.0f), accent);
            std::wstring detail = L"[" + widen(alert_type_name(alert.type)) + L"]";
            if (!alert.message.empty()) detail += L" " + widen(alert.message);
            // Long messages wrap to a second line inside the row instead of
            // being clipped at the card edge.
            draw_text(target, brush, small_wrap_left, detail,
                      D2D1::RectF(left + 12.0f, y + 16.0f, right, y + kAlertRowHeight - 5.0f),
                      kTextSecondary);
            if (i + 1 < visible) {
                brush->SetColor(color(pal().divider));
                target->DrawLine(D2D1::Point2F(left + 12.0f, y + kAlertRowHeight - 2.0f),
                                 D2D1::Point2F(right, y + kAlertRowHeight - 2.0f), brush, 1.0f);
            }
        }
    }

    const std::size_t hidden = entries.size() - visible;
    std::wstring footer;
    UINT32 footer_color = kTextMuted;
    if (data.dropped_alerts() > 0) {
        footer = std::to_wstring(data.dropped_alerts()) + L" alert" +
                 (data.dropped_alerts() == 1 ? L"" : L"s") + L" dropped (UI busy)";
        if (hidden > 0) footer += L" \u00B7 " + std::to_wstring(hidden) + L" earlier";
        footer_color = kOrange;
    } else if (hidden > 0) {
        footer = L"+" + std::to_wstring(hidden) + L" earlier alert" +
                 (hidden == 1 ? L"" : L"s");
    }
    draw_text(target, brush, small_left, footer,
              D2D1::RectF(left, card.bottom - 20.0f, right, card.bottom - 4.0f), footer_color);
}

void draw_diagnostics(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                      IDWriteTextFormat* section_format, IDWriteTextFormat* small_left,
                      IDWriteTextFormat* small_right, IDWriteTextFormat* small_bold_left,
                      IDWriteTextFormat* small_wrap_left, const Layout& layout,
                      const AlertDiagnosticsModel& data) {
    const auto& card = layout.diagnostics_card;
    draw_card(target, brush, card);
    const float left = card.left + 16.0f;
    const float right = card.right - 16.0f;
    draw_text(target, brush, section_format, L"DIAGNOSTICS",
              D2D1::RectF(left, card.top + 12.0f, right - 150.0f, card.top + 28.0f), kTextSecondary);
    const std::wstring caption = std::to_wstring(data.active_diagnostics().size()) +
                                 L" active \u00B7 " +
                                 std::to_wstring(data.cleared_diagnostics().size()) + L" cleared";
    draw_text(target, brush, small_right, caption,
              D2D1::RectF(right - 160.0f, card.top + 12.0f, right, card.top + 28.0f), kTextMuted);
    brush->SetColor(color(pal().divider));
    target->DrawLine(D2D1::Point2F(left, card.top + 33.0f), D2D1::Point2F(right, card.top + 33.0f),
                     brush, 1.0f);

    const std::size_t total =
        data.active_diagnostics().size() + data.cleared_diagnostics().size();
    const float content_top = card.top + 40.0f;
    const float content_bottom = card.bottom - 24.0f;
    const std::size_t fit =
        content_bottom > content_top
            ? static_cast<std::size_t>((content_bottom - content_top) / kDiagnosticRowHeight)
            : 0;
    const std::size_t visible = std::min(fit, total);

    if (total == 0) {
        draw_text(target, brush, small_left, L"No diagnostic findings.",
                  D2D1::RectF(left, content_top + 4.0f, right, content_top + 22.0f), kTextSecondary);
        draw_text(target, brush, small_wrap_left,
                  L"Active and cleared findings appear while monitoring runs.",
                  D2D1::RectF(left, content_top + 22.0f, right, content_top + 52.0f), kTextMuted);
    } else {
        std::size_t drawn = 0;
        auto draw_one = [&](const DiagnosticFinding& finding) {
            const float y = content_top + static_cast<float>(drawn) * kDiagnosticRowHeight;
            const UINT32 accent = diagnostic_color(finding);
            const std::wstring heading = widen(diagnostic_state_name(finding.state)) +
                                         L" \u00B7 " +
                                         widen(diagnostic_severity_name(finding.severity)) +
                                         L" \u00B7 " +
                                         widen(diagnostic_category_name(finding.category));
            draw_text(target, brush, small_bold_left, heading,
                      D2D1::RectF(left, y, right, y + 16.0f), accent);
            const std::wstring meta = widen(diagnostic_basis_name(finding.basis)) + L" \u00B7 " +
                                      diagnostic_scope(finding);
            draw_text(target, brush, small_left, meta,
                      D2D1::RectF(left, y + 16.0f, right, y + 31.0f), kTextSecondary);
            draw_text(target, brush, small_wrap_left, widen(finding.explanation),
                      D2D1::RectF(left, y + 31.0f, right, y + 63.0f), kTextSecondary);
            ++drawn;
            if (drawn < visible) {
                brush->SetColor(color(pal().divider));
                target->DrawLine(D2D1::Point2F(left, y + kDiagnosticRowHeight - 3.0f),
                                 D2D1::Point2F(right, y + kDiagnosticRowHeight - 3.0f), brush, 1.0f);
            }
        };
        for (const auto& finding : data.active_diagnostics()) {
            if (drawn >= visible) break;
            draw_one(finding);
        }
        for (const auto& finding : data.cleared_diagnostics()) {
            if (drawn >= visible) break;
            draw_one(finding);
        }
    }

    if (total > visible) {
        const std::size_t hidden = total - visible;
        const std::wstring footer = L"+" + std::to_wstring(hidden) + L" more finding" +
                                    (hidden == 1 ? L"" : L"s");
        draw_text(target, brush, small_left, footer,
                  D2D1::RectF(left, card.bottom - 20.0f, right, card.bottom - 4.0f), kTextMuted);
    }
}

struct NotificationDisplay {
    std::wstring category;
    std::wstring title;
    std::wstring detail;
    std::wstring time;
    UINT32 color = 0;
    bool has_time = false;
};

void draw_notifications(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                        IDWriteTextFormat* section_format, IDWriteTextFormat* small_left,
                        IDWriteTextFormat* small_bold_left, IDWriteTextFormat* small_wrap_left,
                        const Layout& layout, const AlertDiagnosticsModel& alerts,
                        const DashboardUiState& ui) {
    const D2D1_RECT_F& card = layout.notifications_card;
    draw_card(target, brush, card);
    const float left = card.left + 14.0f;
    const float right = card.right - 14.0f;
    draw_text(target, brush, section_format, L"NOTIFICATIONS",
              D2D1::RectF(left, card.top + 10.0f, right - 110.0f, card.top + 29.0f), kTextSecondary);
    const std::wstring count = std::to_wstring(alerts.active_diagnostics().size()) + L" active \u00B7 " +
                               std::to_wstring(alerts.total_alerts_received() + ui.notifications.size()) +
                               L" events";
    draw_text(target, brush, small_left, count,
              D2D1::RectF(right - 170.0f, card.top + 11.0f, right, card.top + 29.0f), kTextMuted);
    brush->SetColor(color(pal().divider));
    target->DrawLine(D2D1::Point2F(left, card.top + 35.0f), D2D1::Point2F(right, card.top + 35.0f),
                     brush, 1.0f);

    std::vector<NotificationDisplay> rows;
    for (const auto& item : ui.notifications) {
        NotificationDisplay row;
        switch (item.kind) {
        case NotificationKind::Monitoring: row.category = L"MONITORING"; break;
        case NotificationKind::Target: row.category = L"TARGET"; break;
        case NotificationKind::Alert: row.category = L"ALERT"; break;
        case NotificationKind::Diagnostic: row.category = L"DIAGNOSTIC"; break;
        }
        row.title = item.title;
        row.detail = item.detail;
        row.has_time = item.observed_at.time_since_epoch().count() != 0;
        if (row.has_time) row.time = format_local_time(item.observed_at);
        switch (item.severity) {
        case NotificationSeverity::Success: row.color = pal().success; break;
        case NotificationSeverity::Warning: row.color = pal().warning; break;
        case NotificationSeverity::Critical: row.color = pal().danger_text; break;
        case NotificationSeverity::Info: row.color = pal().info; break;
        }
        rows.push_back(std::move(row));
    }
    for (auto it = alerts.alerts().rbegin(); it != alerts.alerts().rend(); ++it) {
        const AlertEvent& alert = it->notice.alert;
        NotificationDisplay row;
        row.category = L"ALERT \u00B7 " + widen(alert_type_name(alert.type));
        row.title = widen(alert.target_label.empty() ? alert.target_id : alert.target_label);
        row.detail = widen(alert.message);
        row.time = format_local_time(it->received_utc);
        row.has_time = true;
        row.color = alert.type == AlertType::ConnectionRecovery ? pal().success : pal().warning;
        rows.push_back(std::move(row));
    }

    const float list_top = card.top + 44.0f;
    const float list_bottom = card.bottom - (alerts.dropped_alerts() > 0 ? 26.0f : 10.0f);
    const std::size_t visible_rows =
        list_bottom > list_top ? static_cast<std::size_t>((list_bottom - list_top) / kNotificationRowHeight) : 0;
    if (rows.empty()) {
        const float center_y = (list_top + list_bottom) * 0.5f;
        target->DrawEllipse(D2D1::Ellipse(D2D1::Point2F((left + right) * 0.5f, center_y - 28.0f),
                                          14.0f, 14.0f),
                            brush, 1.5f);
        brush->SetColor(color(pal().text_muted));
        target->DrawLine(D2D1::Point2F((left + right) * 0.5f - 6.0f, center_y - 28.0f),
                         D2D1::Point2F((left + right) * 0.5f + 6.0f, center_y - 28.0f), brush, 1.5f);
        draw_text(target, brush, small_bold_left, L"No notifications",
                  D2D1::RectF(left + 8.0f, center_y - 2.0f, right - 8.0f, center_y + 20.0f), kText);
        draw_text(target, brush, small_wrap_left,
                  L"Monitoring events, target changes, alerts and diagnostics appear here.",
                  D2D1::RectF(left + 8.0f, center_y + 24.0f, right - 8.0f, center_y + 66.0f),
                  kTextMuted);
        return;
    }

    for (std::size_t i = 0; i < std::min(visible_rows, rows.size()); ++i) {
        const NotificationDisplay& row = rows[i];
        const float top = list_top + static_cast<float>(i) * kNotificationRowHeight;
        const float bottom = top + kNotificationRowHeight - 4.0f;
        brush->SetColor(color(row.color));
        target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(left + 4.0f, top + 11.0f), 2.5f, 2.5f), brush);
        draw_text(target, brush, small_bold_left, row.category,
                  D2D1::RectF(left + 13.0f, top + 1.0f, right - (row.has_time ? 62.0f : 0.0f),
                              top + 16.0f),
                  row.color);
        if (row.has_time) {
            draw_text(target, brush, small_left, row.time,
                      D2D1::RectF(right - 62.0f, top + 1.0f, right, top + 16.0f), kTextMuted);
        }
        draw_text(target, brush, small_bold_left, row.title,
                  D2D1::RectF(left + 13.0f, top + 16.0f, right, top + 32.0f), kText);
        draw_text(target, brush, small_wrap_left, row.detail,
                  D2D1::RectF(left + 13.0f, top + 32.0f, right, bottom), kTextSecondary);
        if (i + 1 < std::min(visible_rows, rows.size())) {
            brush->SetColor(color(pal().divider, 0.75f));
            target->DrawLine(D2D1::Point2F(left + 13.0f, bottom + 1.0f),
                             D2D1::Point2F(right, bottom + 1.0f), brush, 1.0f);
        }
    }
    if (rows.size() > visible_rows) {
        draw_text(target, brush, small_left,
                  L"+" + std::to_wstring(rows.size() - visible_rows) + L" more notifications",
                  D2D1::RectF(left, list_bottom - 2.0f, right, list_bottom + 15.0f), kTextMuted);
    }
    if (alerts.dropped_alerts() > 0) {
        draw_text(target, brush, small_left,
                  std::to_wstring(alerts.dropped_alerts()) + L" alert notice(s) dropped",
                  D2D1::RectF(left, card.bottom - 20.0f, right, card.bottom - 4.0f), pal().danger_text);
    }
}

void draw_flag_tile(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                    GraphicsResources& graphics, const D2D1_RECT_F& rect,
                    const std::string& country_code) {
    ID2D1Bitmap* bitmap = country_code.empty() ? nullptr : graphics.flag_bitmap(country_code);
    if (bitmap) {
        target->DrawBitmap(bitmap, rect, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        return;
    }
    // Unknown/unmapped country codes and unavailable artwork share one neutral
    // placeholder tile instead of an emoji or an online image.
    brush->SetColor(color(kCardBgDark));
    target->FillRoundedRectangle(D2D1::RoundedRect(rect, 3.0f, 3.0f), brush);
    brush->SetColor(color(kBorder));
    target->DrawRoundedRectangle(D2D1::RoundedRect(rect, 3.0f, 3.0f), brush, 1.0f);
}

void draw_connection_info(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                          GraphicsResources& graphics, IDWriteTextFormat* section_format,
                          IDWriteTextFormat* small_left, IDWriteTextFormat* small_bold_left,
                          IDWriteTextFormat* small_wrap_left, IDWriteTextFormat* button_format,
                          const Layout& layout, const DashboardUiState& ui, DashboardControl hot,
                          DashboardControl pressed) {
    const auto& card = layout.connection_card;
    draw_card(target, brush, card);
    const float left = card.left + 14.0f;
    const float right = card.right - 14.0f;
    const D2D1_RECT_F refresh = layout.connection_refresh_button;
    draw_text(target, brush, section_format, L"CONNECTION INFORMATION",
              D2D1::RectF(left, card.top + 8.0f, refresh.left - 6.0f, card.top + 24.0f),
              kTextSecondary);
    const bool refresh_enabled = !ui.closing && !ui.connection.loading;
    draw_button(target, brush, button_format, refresh, L"Refresh", refresh_enabled,
                hot == DashboardControl::ConnectionRefresh,
                pressed == DashboardControl::ConnectionRefresh, pal().accent, pal().accent_hover,
                pal().accent_pressed);
    brush->SetColor(color(pal().divider));
    target->DrawLine(D2D1::Point2F(left, card.top + 29.0f), D2D1::Point2F(right, card.top + 29.0f),
                     brush, 1.0f);

    const auto& conn = ui.connection;
    const float footer_top = card.bottom - 22.0f;
    const float footer_bottom = card.bottom - 5.0f;

    // Initial lookup (no completed result yet).
    if (!conn.has_result) {
        draw_text(target, brush, small_left, L"Checking public IP information...",
                  D2D1::RectF(left, card.top + 37.0f, right, card.top + 53.0f), kText);
        draw_text(target, brush, small_left, L"Contacting ipwho.is.",
                  D2D1::RectF(left, card.top + 54.0f, right, card.top + 70.0f), kTextMuted);
        draw_text(target, brush, small_left, L"Approximate results appear here.",
                  D2D1::RectF(left, card.top + 71.0f, right, card.top + 87.0f), kTextMuted);
        draw_text(target, brush, small_left,
                  conn.loading ? L"Lookup in progress..." : L"Waiting to start lookup.",
                  D2D1::RectF(left, footer_top, right, footer_bottom), kTextSecondary);
        return;
    }

    // Failed latest lookup: the previous values are not presented as current.
    if (!conn.result_ok) {
        const std::wstring error = conn.result.error.empty()
                                       ? L"Could not retrieve public IP information."
                                       : widen(conn.result.error);
        draw_text(target, brush, small_wrap_left, error,
                  D2D1::RectF(left, card.top + 36.0f, right, card.top + 94.0f), pal().danger_text);
        std::wstring footer;
        if (conn.loading) {
            footer = L"Refreshing...";
        } else if (conn.has_last_success) {
            footer = L"Last successful update " + format_local_time(conn.last_success) +
                     L" \u00B7 via ipwho.is";
        } else {
            footer = L"Not updated yet \u00B7 click Refresh to try again.";
        }
        draw_text(target, brush, small_left, footer,
                  D2D1::RectF(left, footer_top, right, footer_bottom),
                  conn.loading ? pal().info : kTextMuted);
        return;
    }

    // Successful result: public IPv4 and IPv6 addresses for the detected families.
    const auto& result = conn.result;
    auto draw_ip_row = [&](float y, const wchar_t* label, const IpConnectionDetails& details) {
        draw_text(target, brush, small_bold_left, label,
                  D2D1::RectF(left, y, left + 38.0f, y + 15.0f), kTextMuted);
        std::wstring value;
        UINT32 value_color = kText;
        if (details.state == IpInfoState::Ready) {
            value = widen(details.ip);
        } else if (details.state == IpInfoState::Failed) {
            value = L"Lookup failed";
            value_color = pal().danger_text;
        } else {
            value = L"Not available";
            value_color = kTextMuted;
        }
        draw_text(target, brush, small_bold_left, value,
                  D2D1::RectF(left + 38.0f, y, right, y + 15.0f), value_color);
    };
    draw_ip_row(card.top + 34.0f, L"IPv4", result.ipv4);
    draw_ip_row(card.top + 49.0f, L"IPv6", result.ipv6);

    // Single compact location/ISP block: IPv4 details when available, else IPv6.
    const IpConnectionDetails* geo = connection_geo_source(result);
    const bool geo_error = geo && !geo->geo_error.empty();
    const std::wstring location = geo ? connection_location_text(*geo) : std::wstring();
    const std::wstring network = geo ? connection_network_text(*geo) : std::wstring();
    const std::string country_code = geo ? geo->country_code : std::string();
    const D2D1_RECT_F flag_rect =
        D2D1::RectF(left, card.top + 69.0f, left + 24.0f, card.top + 87.0f);
    draw_flag_tile(target, brush, graphics, flag_rect, country_code);

    const float detail_left = left + 32.0f;
    draw_text(target, brush, small_bold_left, location.empty() ? L"Not reported" : location,
              D2D1::RectF(detail_left, card.top + 67.0f, right, card.top + 82.0f),
              location.empty() ? kTextSecondary : kText);
    draw_text(target, brush, small_left,
              geo_error      ? L"Approx. location unavailable"
              : location.empty() ? L"Location not reported"
                                 : L"Approximate IP-based location",
              D2D1::RectF(detail_left, card.top + 81.0f, right, card.top + 96.0f),
              geo_error ? kOrange : kTextMuted);

    draw_text(target, brush, small_bold_left, network.empty() ? L"Not reported" : network,
              D2D1::RectF(detail_left, card.top + 97.0f, right, card.top + 112.0f),
              network.empty() ? kTextSecondary : kText);
    draw_text(target, brush, small_left,
              geo_error         ? L"Network lookup unavailable"
              : network.empty() ? L"ISP / organization not reported"
                                : L"ISP / organization \u00B7 provider-reported",
              D2D1::RectF(detail_left, card.top + 111.0f, right, card.top + 126.0f),
              geo_error ? kOrange : kTextMuted);

    std::wstring footer;
    if (conn.loading) {
        footer = conn.has_last_success
                     ? L"Refreshing... last update " + format_local_time(conn.last_success)
                     : L"Refreshing...";
    } else if (conn.has_last_success) {
        // Persistent, compact disclosure that the card queried the external
        // providers; the location row itself is labelled approximate IP-based.
        footer = L"Last updated " + format_local_time(conn.last_success) +
                 L" \u00B7 via ipwho.is";
    } else {
        footer = L"Last updated just now";
    }
    draw_text(target, brush, small_left, footer, D2D1::RectF(left, footer_top, right, footer_bottom),
              conn.loading ? pal().info : kTextMuted);
}
}  // namespace

std::wstring format_local_datetime(std::chrono::system_clock::time_point at, bool seconds) {
    const std::time_t raw = std::chrono::system_clock::to_time_t(at);
    std::tm local{};
    if (localtime_s(&local, &raw) != 0) return L"--";
    wchar_t buffer[32]{};
    if (seconds) {
        std::swprintf(buffer, std::size(buffer), L"%04d-%02d-%02d %02d:%02d:%02d",
                      local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_hour,
                      local.tm_min, local.tm_sec);
    } else {
        std::swprintf(buffer, std::size(buffer), L"%04d-%02d-%02d %02d:%02d",
                      local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_hour,
                      local.tm_min);
    }
    return buffer;
}

std::wstring format_local_short(std::chrono::system_clock::time_point at) {
    const std::time_t raw = std::chrono::system_clock::to_time_t(at);
    std::tm local{};
    if (localtime_s(&local, &raw) != 0) return L"--";
    wchar_t buffer[24]{};
    std::swprintf(buffer, std::size(buffer), L"%02d-%02d %02d:%02d", local.tm_mon + 1, local.tm_mday,
                  local.tm_hour, local.tm_min);
    return buffer;
}

std::wstring join_strings(const std::vector<std::string>& items) {
    std::wstring out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out += L", ";
        out += widen(items[i]);
    }
    return out;
}

const wchar_t* session_state_text(HistorySessionState state) noexcept {
    switch (state) {
    case HistorySessionState::Active: return L"Active";
    case HistorySessionState::Clean: return L"Clean";
    case HistorySessionState::Unclean: return L"Unclean";
    case HistorySessionState::Unfinished: return L"Unfinished";
    }
    return L"Unknown";
}

UINT32 session_state_color(HistorySessionState state) noexcept {
    switch (state) {
    case HistorySessionState::Active: return pal().info;
    case HistorySessionState::Clean: return kGreen;
    case HistorySessionState::Unclean: return pal().danger_text;
    case HistorySessionState::Unfinished: return kOrange;
    }
    return kTextSecondary;
}

UINT32 quality_status_color(QualityStatus status) noexcept {
    switch (status) {
    case QualityStatus::Good: return kGreen;
    case QualityStatus::Poor: return kOrange;
    case QualityStatus::RecurringPoor: return pal().danger_text;
    case QualityStatus::InsufficientData: return kTextMuted;
    }
    return kTextSecondary;
}

std::wstring history_summary_text(const HistoryQualityUiState& hq) {
    if (!hq.history) {
        return hq.history_loading ? L"Loading history..." : L"Select a range to load history.";
    }
    const auto& data = *hq.history;
    if (!data.error.empty()) return L"History query failed: " + widen(data.error);
    std::wstring text;
    if (data.from_utc && data.to_utc) {
        text = format_local_datetime(*data.from_utc, false) + L" - " +
               format_local_datetime(*data.to_utc, false);
    } else {
        text = L"No stored samples yet";
    }
    text += L" \u00B7 " + std::to_wstring(data.samples_scanned) + L" samples";
    if (data.chart.targets_truncated) text += L" \u00B7 chart shows first 8 targets";
    if (hq.history_loading) text += L" \u00B7 refreshing...";
    return text;
}

bool targets_are_editable(const DashboardUiState& ui, const TargetsUiState& state) noexcept {
    return ui.host_ready && !ui.command_pending && !ui.host_error && !ui.closing && !state.busy;
}

bool settings_are_editable(const DashboardUiState& ui, const SettingsUiState& state) noexcept {
    return ui.host_ready && !ui.host_error && !ui.closing && !state.busy;
}

void draw_input(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                IDWriteTextFormat* input_format, const D2D1_RECT_F& rect,
                const std::wstring& text, const wchar_t* placeholder, bool focused,
                bool enabled) {
    const UINT32 fill = enabled ? kCardBgDark : kDisabledBg;
    const UINT32 border = focused && enabled ? pal().focus_ring : (enabled ? kBorder : kDisabledBorder);
    brush->SetColor(color(fill));
    target->FillRoundedRectangle(D2D1::RoundedRect(rect, 6.0f, 6.0f), brush);
    brush->SetColor(color(border));
    target->DrawRoundedRectangle(D2D1::RoundedRect(rect, 6.0f, 6.0f), brush, focused ? 1.5f : 1.0f);
    const D2D1_RECT_F text_rect =
        D2D1::RectF(rect.left + 10.0f, rect.top + 2.0f, rect.right - 10.0f, rect.bottom - 2.0f);
    if (text.empty()) {
        draw_text(target, brush, input_format, placeholder, text_rect,
                  enabled ? kTextMuted : kDisabledText);
        return;
    }
    std::wstring shown = text;
    if (focused && enabled) shown += L"|";
    draw_text(target, brush, input_format, shown, text_rect,
              enabled ? kText : kDisabledText);
}

void draw_checkbox(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                   IDWriteTextFormat* label_format, const D2D1_RECT_F& rect,
                   const wchar_t* label, bool checked, bool enabled, bool hot) {
    const D2D1_RECT_F box = D2D1::RectF(rect.left, rect.top + 2.0f, rect.left + 18.0f,
                                        rect.top + 20.0f);
    brush->SetColor(color(checked ? (enabled ? kBlue : kDisabledBorder) : kCardBgDark));
    target->FillRoundedRectangle(D2D1::RoundedRect(box, 4.0f, 4.0f), brush);
    const UINT32 border = hot && enabled ? lerp_color(kBorder, pal().focus_ring, g_hover_blend)
                                         : (enabled ? kBorder : kDisabledBorder);
    brush->SetColor(color(border));
    target->DrawRoundedRectangle(D2D1::RoundedRect(box, 4.0f, 4.0f), brush, 1.0f);
    if (checked) {
        draw_text(target, brush, label_format, L"\u2713",
                  D2D1::RectF(box.left, box.top - 1.0f, box.right, box.bottom - 1.0f), pal().on_accent);
    }
    draw_text(target, brush, label_format, label,
              D2D1::RectF(rect.left + 27.0f, rect.top, rect.right, rect.bottom),
              enabled ? kText : kDisabledText);
}

void draw_range_button(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                       IDWriteTextFormat* button_format, const D2D1_RECT_F& rect,
                       const wchar_t* label, bool active, DashboardControl control,
                       DashboardControl hot, DashboardControl pressed) {
    draw_button(target, brush, button_format, rect, label, true, hot == control,
                pressed == control, active ? kBlue : kCardBgDark,
                active ? kBlueHover : kBorder, kBluePressed);
}

void draw_targets_view(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                       IDWriteTextFormat* section_format, IDWriteTextFormat* small_left,
                       IDWriteTextFormat* small_right, IDWriteTextFormat* small_bold_left,
                       IDWriteTextFormat* small_bold_right, IDWriteTextFormat* button_format,
                       IDWriteTextFormat* wrap_format,
                       IDWriteTextFormat* input_format, const TargetsPageLayout& page,
                       const DashboardModel& model, const DashboardUiState& ui,
                       const TargetsUiState& state, DashboardControl hot, DashboardControl pressed) {
    const bool editable = targets_are_editable(ui, state);
    std::wstring summary;
    UINT32 summary_color = kTextSecondary;
    if (state.busy) {
        summary = L"Applying target change...";
    } else if (!state.message.empty()) {
        summary = widen(state.message);
        summary_color = state.message_error ? pal().danger_text : kGreen;
    } else if (!ui.host_ready) {
        summary = L"Waiting for monitoring session...";
    } else if (ui.host_running) {
        summary = L"Monitoring is running \u2014 target changes apply live without stopping.";
    } else {
        summary = L"Add IPv4 or domain targets. Changes persist immediately in SQLite.";
    }
    draw_card(target, brush, page.toolbar);
    draw_text(target, brush, section_format, L"TARGET MANAGEMENT",
              D2D1::RectF(page.toolbar.left + 16.0f, page.toolbar.top + 9.0f,
                          page.new_button.left - 12.0f, page.toolbar.top + 25.0f),
              kTextSecondary);
    draw_text(target, brush, small_left, summary,
              D2D1::RectF(page.toolbar.left + 16.0f, page.toolbar.top + 29.0f,
                          page.new_button.left - 12.0f, page.toolbar.top + 49.0f),
              summary_color);
    draw_button(target, brush, button_format, page.new_button, L"New Target", editable,
                hot == DashboardControl::TargetsNew, pressed == DashboardControl::TargetsNew,
                kBlue, kBlueHover, kBluePressed);

    const auto targets = model.has_snapshot()
                             ? std::vector<TargetSnapshot>(model.snapshot().targets)
                             : std::vector<TargetSnapshot>{};
    const std::size_t total = targets.size();
    const std::size_t max_page = total == 0 ? 0 : (total - 1) / target_page_size;
    const std::size_t page_index = std::min(state.page, max_page);
    const std::size_t first = page_index * target_page_size;

    draw_card(target, brush, page.list);
    draw_text(target, brush, section_format, L"TARGETS",
              D2D1::RectF(page.list.left + 16.0f, page.list.top + 10.0f,
                          page.list.right - 120.0f, page.list.top + 26.0f), kTextSecondary);
    draw_text(target, brush, small_right,
              std::to_wstring(total) + (total == 1 ? L" target" : L" targets"),
              D2D1::RectF(page.list.right - 130.0f, page.list.top + 10.0f,
                          page.list.right - 16.0f, page.list.top + 26.0f), kTextMuted);

    if (!model.has_snapshot()) {
        draw_text(target, brush, small_left, L"Waiting for targets from the monitoring session...",
                  D2D1::RectF(page.list.left + 16.0f, page.list.top + 48.0f,
                              page.list.right - 16.0f, page.list.top + 70.0f), kTextSecondary);
    } else if (total == 0) {
        draw_text(target, brush, small_left, L"No targets configured.",
                  D2D1::RectF(page.list.left + 16.0f, page.list.top + 48.0f,
                              page.list.right - 16.0f, page.list.top + 70.0f), kTextSecondary);
        draw_text(target, brush, small_left, L"Click New Target to add one.",
                  D2D1::RectF(page.list.left + 16.0f, page.list.top + 68.0f,
                              page.list.right - 16.0f, page.list.top + 90.0f), kTextMuted);
    } else {
        const std::size_t visible = std::min(target_page_size, total - first);
        for (std::size_t row = 0; row < visible; ++row) {
            const std::size_t index = first + row;
            const auto& entry = targets[index].target;
            const D2D1_RECT_F rect = target_row_rect(page, row);
            const bool selected = widen(entry.id) == state.edit_id;
            brush->SetColor(color(selected ? lerp_color(kCardBg, kBlue, 0.16f) : kCardBgDark));
            target->FillRoundedRectangle(D2D1::RoundedRect(rect, 6.0f, 6.0f), brush);
            brush->SetColor(color(selected ? kBlue : pal().divider));
            target->DrawRoundedRectangle(D2D1::RoundedRect(rect, 6.0f, 6.0f), brush, 1.0f);
            draw_text(target, brush, small_bold_left, widen(entry.display_name),
                      D2D1::RectF(rect.left + 10.0f, rect.top + 3.0f,
                                  rect.right - 180.0f, rect.top + 20.0f), kText);
            draw_text(target, brush, small_left,
                      widen(entry.ipv4) + L" \u00B7 " + std::to_wstring(entry.timeout.count()) + L" ms",
                      D2D1::RectF(rect.left + 10.0f, rect.top + 20.0f,
                                  rect.right - 180.0f, rect.top + 37.0f), kTextSecondary);
            draw_text(target, brush, small_bold_right, entry.enabled ? L"ENABLED" : L"DISABLED",
                      D2D1::RectF(rect.right - 174.0f, rect.top + 9.0f,
                                  rect.right - 94.0f, rect.top + 25.0f),
                      entry.enabled ? kGreen : kTextMuted);
            draw_button(target, brush, button_format, page.history_buttons[row], L"History", true,
                        hot == DashboardControl::TargetHistory && ui.hot_control_index == index,
                        pressed == DashboardControl::TargetHistory && ui.pressed_control_index == index,
                        kCardBgDark, kBorder, pal().accent_soft);
        }
    }

    draw_button(target, brush, button_format, page.prev_button, L"Prev", page_index > 0,
                hot == DashboardControl::TargetsPrev, pressed == DashboardControl::TargetsPrev,
                kBlue, kBlueHover, kBluePressed);
    draw_button(target, brush, button_format, page.next_button, L"Next", page_index < max_page,
                hot == DashboardControl::TargetsNext, pressed == DashboardControl::TargetsNext,
                kBlue, kBlueHover, kBluePressed);

    draw_card(target, brush, page.form);
    const bool add_mode = state.edit_id.empty();
    draw_text(target, brush, section_format, add_mode ? L"ADD TARGET" : L"EDIT TARGET",
              D2D1::RectF(page.form.left + 24.0f, page.form.top + 12.0f,
                          page.form.right - 24.0f, page.form.top + 30.0f), kTextSecondary);
    draw_text(target, brush, small_right, add_mode ? std::wstring{L"New"} : state.edit_id,
              D2D1::RectF(page.form.left + 24.0f, page.form.top + 14.0f,
                          page.form.right - 24.0f, page.form.top + 30.0f), kTextMuted);
    draw_text(target, brush, small_bold_left, L"DISPLAY NAME",
              D2D1::RectF(page.name_field.left, page.form.top + 44.0f,
                          page.name_field.right, page.form.top + 62.0f), kTextMuted);
    draw_input(target, brush, input_format, page.name_field, state.name, L"e.g. Office gateway",
               state.focus == 1, editable);
    draw_text(target, brush, small_bold_left, L"ADDRESS (IPv4 OR DOMAIN)",
              D2D1::RectF(page.address_field.left, page.form.top + 106.0f,
                          page.address_field.right, page.form.top + 124.0f), kTextMuted);
    draw_input(target, brush, input_format, page.address_field, state.address,
               L"e.g. 8.8.8.8 or example.com", state.focus == 2, editable);
    draw_checkbox(target, brush, small_left, page.enabled_box, L"Enabled", state.enabled, editable,
                  hot == DashboardControl::TargetEnabled);

    // Per-target latency chart color picker (existing targets only).
    const bool color_editable = editable && !add_mode;
    std::optional<std::uint32_t> selected_color;
    if (!add_mode) {
        const auto found = ui.target_colors.find(narrow_utf8(state.edit_id));
        if (found != ui.target_colors.end()) selected_color = found->second;
    }
    draw_text(target, brush, small_bold_left, L"CHART COLOR",
              D2D1::RectF(page.form.left + 22.0f, page.form.top + 204.0f,
                          page.form.right - 22.0f, page.form.top + 222.0f),
              kTextMuted);
    if (add_mode) {
        draw_text(target, brush, small_right, L"Save first to customize",
                  D2D1::RectF(page.color_default_button.left, page.form.top + 204.0f,
                              page.form.right - 22.0f, page.form.top + 222.0f),
                  kTextMuted);
    }
    for (std::size_t i = 0; i < page.color_swatches.size(); ++i) {
        const auto& swatch = page.color_swatches[i];
        const UINT32 swatch_color = live_chart_preset_colors[i];
        const bool selected = selected_color && *selected_color == swatch_color;
        brush->SetColor(color(color_editable ? swatch_color : kDisabledBg));
        target->FillRoundedRectangle(D2D1::RoundedRect(swatch, 5.0f, 5.0f), brush);
        if (selected) {
            brush->SetColor(color(pal().focus_ring));
            target->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(swatch.left - 2.0f, swatch.top - 2.0f,
                                                                        swatch.right + 2.0f, swatch.bottom + 2.0f),
                                                           6.0f, 6.0f),
                                         brush, 2.0f);
        } else {
            brush->SetColor(color(color_editable ? kBorder : kDisabledBorder));
            target->DrawRoundedRectangle(D2D1::RoundedRect(swatch, 5.0f, 5.0f), brush, 1.0f);
        }
    }
    const bool default_selected = !selected_color.has_value();
    draw_button(target, brush, button_format, page.color_default_button, L"Default",
                color_editable, hot == DashboardControl::TargetColorDefault,
                pressed == DashboardControl::TargetColorDefault,
                default_selected ? kBlue : kCardBgDark,
                default_selected ? kBlueHover : kBorder, kBluePressed);

    draw_text(target, brush, wrap_format,
              state.message.empty()
                  ? L"Addresses are validated and duplicates are rejected. Changes apply immediately, even while monitoring runs."
                  : widen(state.message),
              D2D1::RectF(page.form.left + 22.0f, page.form.top + 264.0f,
                          page.form.right - 22.0f, page.save_button.top - 6.0f),
              state.message.empty() ? kTextMuted
                                    : (state.message_error ? pal().danger_text : kGreen));
    draw_button(target, brush, button_format, page.delete_button, L"Delete",
                editable && !add_mode, hot == DashboardControl::TargetsDelete,
                pressed == DashboardControl::TargetsDelete, kRed, kRedHover, kRedPressed);
    draw_button(target, brush, button_format, page.save_button,
                add_mode ? L"Add Target" : L"Save Changes", editable,
                hot == DashboardControl::TargetsSave, pressed == DashboardControl::TargetsSave,
                kBlue, kBlueHover, kBluePressed);
}

void draw_settings_view(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                        IDWriteTextFormat* section_format, IDWriteTextFormat* small_left,
                        IDWriteTextFormat* small_bold_left, IDWriteTextFormat* button_format,
                        IDWriteTextFormat* wrap_format, IDWriteTextFormat* input_format,
                        const SettingsPageLayout& page, const DashboardUiState& ui,
                        const SettingsUiState& state, DashboardControl hot,
                        DashboardControl pressed) {
    const bool editable = settings_are_editable(ui, state);
    std::wstring summary;
    UINT32 summary_color = kTextSecondary;
    if (state.busy) {
        summary = L"Saving and applying settings...";
    } else if (!state.message.empty()) {
        summary = widen(state.message);
        summary_color = state.message_error ? pal().danger_text : kGreen;
    } else if (!ui.host_ready) {
        summary = L"Waiting for monitoring session...";
    } else {
        summary = L"Monitoring, notifications, appearance and chart preferences. Persisted in data/gui-settings.cfg.";
    }
    draw_card(target, brush, page.toolbar);
    draw_text(target, brush, section_format, L"SETTINGS",
              D2D1::RectF(page.toolbar.left + 16.0f, page.toolbar.top + 9.0f,
                          page.toolbar.right - 16.0f, page.toolbar.top + 25.0f), kTextSecondary);
    draw_text(target, brush, small_left, summary,
              D2D1::RectF(page.toolbar.left + 16.0f, page.toolbar.top + 29.0f,
                          page.toolbar.right - 16.0f, page.toolbar.top + 49.0f),
              summary_color);

    draw_card(target, brush, page.card);
    const std::array<const wchar_t*, 4> section_labels{L"Monitoring", L"Notifications", L"Appearance",
                                                     L"Charts"};
    for (std::size_t i = 0; i < page.section_tabs.size(); ++i) {
        draw_range_button(target, brush, button_format, page.section_tabs[i], section_labels[i],
                          state.section == static_cast<SettingsSection>(i),
                          DashboardControl::SettingsSectionTab, hot, pressed);
    }

    const auto draw_section_title = [&](const wchar_t* title) {
        brush->SetColor(color(pal().accent));
        target->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(page.content.left, page.content.top + 2.0f,
                                          page.content.left + 3.0f, page.content.top + 22.0f),
                              1.5f, 1.5f),
            brush);
        draw_text(target, brush, section_format, title,
                  D2D1::RectF(page.content.left + 11.0f, page.content.top, page.content.right,
                              page.content.top + 25.0f),
                  kTextSecondary);
    };

    if (state.section == SettingsSection::Monitoring) {
        draw_section_title(L"MONITORING");
        draw_text(target, brush, small_bold_left, L"PROBE INTERVAL (MS)",
                  D2D1::RectF(page.interval_field.left, page.content.top + 32.0f,
                              page.interval_field.right, page.content.top + 50.0f), kTextMuted);
        draw_input(target, brush, input_format, page.interval_field, state.interval_text, L"1000",
                   state.focus == 1, editable);
        draw_text(target, brush, small_left, L"100 - 60000 ms",
                  D2D1::RectF(page.interval_field.right + 12.0f, page.interval_field.top + 7.0f,
                              page.content.right, page.interval_field.bottom), kTextMuted);
        draw_text(target, brush, small_bold_left, L"PROBE TIMEOUT (MS)",
                  D2D1::RectF(page.timeout_field.left, page.content.top + 102.0f,
                              page.timeout_field.right, page.content.top + 120.0f), kTextMuted);
        draw_input(target, brush, input_format, page.timeout_field, state.timeout_text, L"1000",
                   state.focus == 2, editable);
        draw_text(target, brush, small_left, L"50 - 30000 ms",
                  D2D1::RectF(page.timeout_field.right + 12.0f, page.timeout_field.top + 7.0f,
                              page.content.right, page.timeout_field.bottom), kTextMuted);
        draw_text(target, brush, wrap_format,
                  L"Sound and visual notification controls are in the Notifications section.",
                  D2D1::RectF(page.content.left + 8.0f, page.content.top + 200.0f,
                              page.content.right - 8.0f, page.content.top + 250.0f),
                  kTextMuted);
    } else if (state.section == SettingsSection::Notifications) {
        draw_section_title(L"NOTIFICATION CHANNELS");
        draw_checkbox(target, brush, small_left, page.sound_box, L"Sound alerts", state.sound_enabled,
                      editable, hot == DashboardControl::SettingsSound);
        draw_checkbox(target, brush, small_left, page.visual_box, L"Visual alerts", state.visual_enabled,
                      editable, hot == DashboardControl::SettingsVisual);
        const std::array<const wchar_t*, 5> category_labels{L"Session events", L"Target up / down",
                                                         L"Packet loss", L"Jitter", L"Diagnostics"};
        const std::array<GuiNotificationPreference, 5> preferences{
            state.notifications.session, state.notifications.target_up_down,
            state.notifications.packet_loss, state.notifications.jitter,
            state.notifications.diagnostics};
        for (std::size_t i = 0; i < category_labels.size(); ++i) {
            const float y = page.content.top + 80.0f + static_cast<float>(i) * 40.0f;
            draw_text(target, brush, small_bold_left, category_labels[i],
                      D2D1::RectF(page.content.left + 8.0f, y + 3.0f,
                                  page.content.left + 220.0f, y + 25.0f), kText);
            draw_checkbox(target, brush, small_left, page.notification_sound[i], L"Sound",
                          preferences[i].sound, editable,
                          hot == DashboardControl::SettingsNotificationSound &&
                              ui.hot_control_index == i);
            draw_checkbox(target, brush, small_left, page.notification_visual[i], L"Visual",
                          preferences[i].visual, editable,
                          hot == DashboardControl::SettingsNotificationVisual &&
                              ui.hot_control_index == i);
        }
    } else if (state.section == SettingsSection::Appearance) {
        draw_section_title(L"APPEARANCE");
        draw_text(target, brush, small_bold_left, L"THEME",
                  D2D1::RectF(page.content.left + 8.0f, page.content.top + 28.0f,
                              page.content.right, page.content.top + 42.0f), kTextMuted);
        draw_range_button(target, brush, button_format, page.theme_dark_button, L"Dark",
                          state.theme == GuiTheme::Dark, DashboardControl::SettingsThemeDark, hot,
                          pressed);
        draw_range_button(target, brush, button_format, page.theme_light_button, L"Light",
                          state.theme == GuiTheme::Light, DashboardControl::SettingsThemeLight, hot,
                          pressed);
        draw_text(target, brush, small_bold_left, L"ACCENT",
                  D2D1::RectF(page.content.left + 8.0f, page.content.top + 74.0f,
                              page.content.right, page.content.top + 88.0f), kTextMuted);
        const std::array<const wchar_t*, 3> accent_labels{L"Red", L"Blue", L"Mono"};
        for (std::size_t i = 0; i < accent_labels.size(); ++i) {
            draw_range_button(target, brush, button_format, page.accent_buttons[i], accent_labels[i],
                              state.accent == static_cast<GuiAccent>(i), DashboardControl::SettingsAccent,
                              hot, pressed);
        }
        draw_text(target, brush, small_bold_left, L"INTERFACE DENSITY",
                  D2D1::RectF(page.content.left + 8.0f, page.content.top + 122.0f,
                              page.content.right, page.content.top + 136.0f), kTextMuted);
        const std::array<const wchar_t*, 2> density_labels{L"Comfortable", L"Compact"};
        for (std::size_t i = 0; i < density_labels.size(); ++i) {
            draw_range_button(target, brush, button_format, page.density_buttons[i],
                              density_labels[i], state.density == static_cast<GuiDensity>(i),
                              DashboardControl::SettingsDensity, hot, pressed);
        }
        draw_text(target, brush, small_bold_left, L"SIDEBAR LABELS",
                  D2D1::RectF(page.content.left + 8.0f, page.content.top + 170.0f,
                              page.content.right, page.content.top + 184.0f), kTextMuted);
        const std::array<const wchar_t*, 2> sidebar_labels{L"On hover", L"Always visible"};
        for (std::size_t i = 0; i < sidebar_labels.size(); ++i) {
            draw_range_button(target, brush, button_format, page.sidebar_label_buttons[i],
                              sidebar_labels[i],
                              state.sidebar_labels == static_cast<GuiSidebarLabelBehavior>(i),
                              DashboardControl::SettingsSidebarLabels, hot, pressed);
        }
        draw_checkbox(target, brush, small_left, page.reduced_motion_box, L"Reduce interface motion",
                      state.reduced_motion, editable, hot == DashboardControl::SettingsReducedMotion);
    } else {
        draw_section_title(L"CHARTS");
        draw_text(target, brush, small_bold_left, L"DEFAULT HISTORY RANGE",
                  D2D1::RectF(page.content.left + 8.0f, page.content.top + 28.0f,
                              page.content.right, page.content.top + 42.0f), kTextMuted);
        const std::array<const wchar_t*, 4> range_labels{L"24H", L"7D", L"30D", L"ALL"};
        for (std::size_t i = 0; i < range_labels.size(); ++i) {
            draw_range_button(target, brush, button_format, page.history_range_buttons[i],
                              range_labels[i],
                              state.default_history_range == static_cast<GuiHistoryRange>(i),
                              DashboardControl::SettingsHistoryRange, hot, pressed);
        }
        draw_checkbox(target, brush, small_left, page.chart_grid_box, L"Show chart grid",
                      state.chart_grid, editable, hot == DashboardControl::SettingsChartGrid);
        draw_checkbox(target, brush, small_left, page.chart_legend_box, L"Show chart legends",
                      state.chart_legend, editable, hot == DashboardControl::SettingsChartLegend);
        draw_checkbox(target, brush, small_left, page.chart_disabled_targets_box,
                      L"Show disabled target series", state.chart_disabled_targets, editable,
                      hot == DashboardControl::SettingsChartDisabledTargets);
    }

    const std::wstring note = !state.message.empty()
                                  ? widen(state.message)
                                  : (state.file_warning && !state.file_notice.empty()
                                         ? widen(state.file_notice)
                                         : std::wstring{});
    draw_text(target, brush, wrap_format, note,
              D2D1::RectF(page.save_button.right + 18.0f, page.defaults_button.top,
                          page.card.right - 20.0f, page.card.bottom - 12.0f),
              state.message_error || state.file_warning ? pal().danger_text : kGreen);
    draw_button(target, brush, button_format, page.defaults_button, L"Restore Defaults", editable,
                hot == DashboardControl::SettingsDefaults,
                pressed == DashboardControl::SettingsDefaults, kCardBgDark, kBorder, kBluePressed);
    draw_button(target, brush, button_format, page.save_button, L"Save Settings", editable,
                hot == DashboardControl::SettingsSave,
                pressed == DashboardControl::SettingsSave, kBlue, kBlueHover, kBluePressed);
}

std::wstring history_series_label(const DashboardModel& model, const std::string& target_id) {
    if (model.has_snapshot()) {
        for (const auto& entry : model.snapshot().targets) {
            if (entry.target.id != target_id) continue;
            return widen(entry.target.display_name.empty() ? entry.target.ipv4 : entry.target.display_name);
        }
    }
    return widen(target_id);
}

void draw_history_view(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                       IDWriteTextFormat* section_format, IDWriteTextFormat* small_left,
                       IDWriteTextFormat* small_right, IDWriteTextFormat* small_center,
                       IDWriteTextFormat* small_bold_left,
                       IDWriteTextFormat* button_format, IDWriteTextFormat* center_format,
                       IDWriteTextFormat* wrap_format, const HistoryPageLayout& page,
                       const HistoryQualityUiState& hq, const DashboardModel& model,
                       DashboardControl hot, DashboardControl pressed) {
    const auto& history = hq.history;
    const bool target_filtered = !hq.history_target_id.empty();
    const std::wstring summary =
        target_filtered ? std::wstring(L"Target history") : history_summary_text(hq);
    const UINT32 summary_color =
        history && !history->error.empty() ? pal().danger_text : kTextSecondary;
    const float history_text_right =
        target_filtered ? page.target_filter.left - 8.0f : page.range_buttons[0].left - 12.0f;

    draw_card(target, brush, page.toolbar);
    draw_text(target, brush, section_format, L"HISTORY",
              D2D1::RectF(page.toolbar.left + 16.0f, page.toolbar.top + 8.0f,
                          history_text_right, page.toolbar.top + 25.0f),
              kTextSecondary);
    draw_text(target, brush, small_left, summary,
              D2D1::RectF(page.toolbar.left + 16.0f, page.toolbar.top + 27.0f,
                          history_text_right, page.toolbar.top + 46.0f),
              summary_color);
    if (target_filtered) {
        draw_card(target, brush, page.target_filter, pal().accent_soft,
                  lerp_color(kBorder, pal().accent, 0.45f), 7.0f);
        const D2D1_RECT_F label_rect = D2D1::RectF(page.target_filter.left + 10.0f,
                                                   page.target_filter.top,
                                                   page.target_filter_clear.left - 3.0f,
                                                   page.target_filter.bottom);
        draw_text(target, brush, small_bold_left,
                  L"Target: " + hq.history_target_label, label_rect, kText);
        draw_button(target, brush, button_format, page.target_filter_clear, L"\u00D7", true,
                    hot == DashboardControl::HistoryTargetClear,
                    pressed == DashboardControl::HistoryTargetClear, kCardBgDark, kBorder,
                    pal().accent_soft);
    }
    const std::array<const wchar_t*, 4> range_labels{L"24H", L"7D", L"30D", L"ALL"};
    const std::array<HistoryRangePreset, 4> ranges{
        HistoryRangePreset::Last24Hours, HistoryRangePreset::Last7Days,
        HistoryRangePreset::Last30Days, HistoryRangePreset::All};
    const std::array<DashboardControl, 4> range_controls{
        DashboardControl::HistoryRange24h, DashboardControl::HistoryRange7d,
        DashboardControl::HistoryRange30d, DashboardControl::HistoryRangeAll};
    for (std::size_t i = 0; i < ranges.size(); ++i) {
        draw_range_button(target, brush, button_format, page.range_buttons[i], range_labels[i],
                          hq.history_range == ranges[i], range_controls[i], hot, pressed);
    }

    draw_card(target, brush, page.sessions);
    draw_text(target, brush, section_format, L"MONITORING SESSIONS",
              D2D1::RectF(page.sessions.left + 16.0f, page.sessions.top + 10.0f,
                          page.sessions.right - 80.0f, page.sessions.top + 26.0f),
              kTextSecondary);
    draw_text(target, brush, small_right, L"Newest first",
              D2D1::RectF(page.sessions.right - 90.0f, page.sessions.top + 10.0f,
                          page.sessions.right - 16.0f, page.sessions.top + 26.0f),
              kTextMuted);
    brush->SetColor(color(pal().divider));
    target->DrawLine(D2D1::Point2F(page.sessions.left + 16.0f, page.sessions.top + 33.0f),
                     D2D1::Point2F(page.sessions.right - 16.0f, page.sessions.top + 33.0f), brush, 1.0f);

    const float session_content_top = page.sessions.top + 40.0f;
    const float session_content_bottom = page.sessions.bottom - 44.0f;
    if (!history) {
        draw_text(target, brush, small_left,
                  hq.history_loading ? L"Loading sessions..." : L"No history loaded.",
                  D2D1::RectF(page.sessions.left + 16.0f, session_content_top,
                              page.sessions.right - 16.0f, session_content_top + 20.0f),
                  kTextSecondary);
    } else if (!history->error.empty()) {
        draw_text(target, brush, wrap_format, widen(history->error),
                  D2D1::RectF(page.sessions.left + 16.0f, session_content_top,
                              page.sessions.right - 16.0f, session_content_bottom),
                  pal().danger_text);
    } else if (history->sessions.empty()) {
        draw_empty_state(target, brush, small_bold_left, wrap_format,
                         D2D1::RectF(page.sessions.left + 10.0f, session_content_top + 20.0f,
                                     page.sessions.right - 10.0f, session_content_bottom - 20.0f),
                         L"No monitoring sessions",
                         L"Start monitoring to create stored history for the selected range.");
    } else {
        const std::size_t visible =
            std::min(kHistoryVisibleSessions, history->sessions.size());
        for (std::size_t i = 0; i < visible; ++i) {
            const auto& item = history->sessions[i];
            const float y = session_content_top + static_cast<float>(i) * history_row_height();
            if (y + 34.0f > session_content_bottom + 6.0f) break;
            const UINT32 accent = session_state_color(item.state);
            const std::wstring heading = L"#" + std::to_wstring(item.id) + L"  " +
                                         session_state_text(item.state);
            brush->SetColor(color(accent));
            target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(page.sessions.left + 20.0f, y + 9.0f),
                                              3.0f, 3.0f),
                                brush);
            draw_text(target, brush, small_bold_left, heading,
                      D2D1::RectF(page.sessions.left + 30.0f, y,
                                  page.sessions.right - 16.0f, y + 18.0f),
                      accent);
            const std::wstring end_text =
                item.ended_utc
                    ? format_local_datetime(*item.ended_utc, false)
                    : (item.state == HistorySessionState::Active ? std::wstring(L"in progress")
                                                                 : std::wstring(L"no end recorded"));
            const std::wstring times =
                format_local_datetime(item.started_utc, false) + L" - " + end_text;
            draw_text(target, brush, small_left, times,
                      D2D1::RectF(page.sessions.left + 30.0f, y + 17.0f,
                                  page.sessions.right - 16.0f, y + 35.0f),
                      kTextSecondary);
            if (i + 1 < visible) {
                brush->SetColor(color(pal().divider));
                target->DrawLine(
                    D2D1::Point2F(page.sessions.left + 16.0f, y + history_row_height() - 2.0f),
                    D2D1::Point2F(page.sessions.right - 16.0f, y + history_row_height() - 2.0f),
                    brush, 1.0f);
            }
        }
    }

    const bool prev_enabled = history && !hq.history_loading && history->session_offset > 0;
    const bool next_enabled =
        history && !hq.history_loading && history->sessions_has_more;
    draw_button(target, brush, button_format, page.prev_button, L"Prev", prev_enabled,
                hot == DashboardControl::HistoryPrev, pressed == DashboardControl::HistoryPrev,
                kBlue, kBlueHover, kBluePressed);
    draw_button(target, brush, button_format, page.next_button, L"Next", next_enabled,
                hot == DashboardControl::HistoryNext, pressed == DashboardControl::HistoryNext,
                kBlue, kBlueHover, kBluePressed);

    // Latency chart.
    draw_card(target, brush, page.latency);
    const bool truncated =
        history && history->error.empty() && history->chart.targets_truncated;
    const float caption_width = truncated ? 380.0f : 240.0f;
    draw_text(target, brush, section_format, L"PING LATENCY (AVG PER BUCKET, MS)",
              D2D1::RectF(page.latency.left + 16.0f, page.latency.top + 10.0f,
                          page.latency.right - caption_width, page.latency.top + 26.0f),
              kTextSecondary);
    if (history && !history->error.empty()) {
        draw_text(target, brush, center_format, L"History query failed.",
                  D2D1::RectF(page.latency_plot.left, page.latency_plot.top,
                              page.latency_plot.right, page.latency_plot.bottom),
                  pal().danger_text);
    } else if (!history) {
        draw_text(target, brush, center_format,
                  hq.history_loading ? L"Loading historical latency..." : L"No history loaded.",
                  D2D1::RectF(page.latency_plot.left, page.latency_plot.top,
                              page.latency_plot.right, page.latency_plot.bottom),
                  kTextSecondary);
    } else {
        const auto& chart = history->chart;
        std::wstring caption;
        if (chart.targets_truncated) {
            caption = L"Showing first " + std::to_wstring(history_max_chart_targets) +
                      L" targets only \u00B7 " + std::to_wstring(history->samples_scanned) +
                      L" samples \u00B7 " + std::to_wstring(chart.bucket_start_utc.size()) + L" buckets";
        } else {
            caption = std::to_wstring(history->samples_scanned) + L" samples \u00B7 " +
                      std::to_wstring(chart.bucket_start_utc.size()) + L" buckets";
        }
        draw_text(target, brush, small_right, caption,
                  D2D1::RectF(page.latency.right - caption_width, page.latency.top + 10.0f,
                              page.latency.right - 16.0f, page.latency.top + 26.0f),
                  chart.targets_truncated ? kOrange : kTextMuted);
        double max_latency = 0.0;
        bool has_valid = false;
        for (const auto& series : chart.latency_series) {
            for (const auto& value : series.average_latency_ms) {
                if (value) {
                    has_valid = true;
                    max_latency = std::max(max_latency, *value);
                }
            }
        }
        const float legend_left = page.latency.left + 16.0f;
        const float legend_right = page.latency.right - 16.0f;
        if (g_chart_legend && !chart.latency_series.empty()) {
            const float slot = std::min(140.0f, (legend_right - legend_left) /
                                                     static_cast<float>(chart.latency_series.size()));
            for (std::size_t i = 0; i < chart.latency_series.size(); ++i) {
                const float x = legend_left + static_cast<float>(i) * slot;
                brush->SetColor(color(kSeriesPalette[i % std::size(kSeriesPalette)]));
                target->FillEllipse(
                    D2D1::Ellipse(D2D1::Point2F(x + 4.0f, page.latency.top + 41.0f), 3.5f, 3.5f),
                    brush);
                const std::wstring label =
                    target_filtered && chart.latency_series[i].target_id == hq.history_target_id
                        ? hq.history_target_label
                        : history_series_label(model, chart.latency_series[i].target_id);
                draw_text(target, brush, small_left, label,
                          D2D1::RectF(x + 12.0f, page.latency.top + 32.0f, x + slot - 6.0f,
                                      page.latency.top + 50.0f),
                          kTextSecondary);
            }
        }
        const auto& plot = page.latency_plot;
        const float plot_width = std::max(1.0f, plot.right - plot.left);
        const float plot_height = std::max(1.0f, plot.bottom - plot.top);
        brush->SetColor(color(kCardBgDark));
        target->FillRoundedRectangle(D2D1::RoundedRect(plot, 6.0f, 6.0f), brush);
        if (g_chart_grid) {
            brush->SetColor(color(kGrid, 0.65f));
            for (int i = 0; i <= 4; ++i) {
                const float y = plot.bottom - plot_height * static_cast<float>(i) / 4.0f;
                target->DrawLine(D2D1::Point2F(plot.left, y), D2D1::Point2F(plot.right, y), brush, 1.0f);
            }
            for (int i = 0; i <= 6; ++i) {
                const float x = plot.left + plot_width * static_cast<float>(i) / 6.0f;
                target->DrawLine(D2D1::Point2F(x, plot.top), D2D1::Point2F(x, plot.bottom), brush, 1.0f);
            }
        }
        brush->SetColor(color(kBorder, 0.9f));
        target->DrawRoundedRectangle(D2D1::RoundedRect(plot, 6.0f, 6.0f), brush, 1.0f);
        if (has_valid) {
            const ChartAxis axis = chart_axis(max_latency * 1.1);
            const double y_max = axis.maximum;
            for (int i = 0; i <= 4; ++i) {
                const float y = plot.bottom - plot_height * static_cast<float>(i) / 4.0f;
                draw_text(target, brush, small_right,
                          format_number(y_max * static_cast<double>(i) / 4.0, axis.decimals),
                          D2D1::RectF(page.latency.left + 6.0f, y - 9.0f, plot.left - 10.0f, y + 9.0f),
                          kTextMuted);
            }
            const std::size_t count = chart.bucket_start_utc.size();
            for (std::size_t s = 0; s < chart.latency_series.size(); ++s) {
                const auto& series = chart.latency_series[s];
                const UINT32 series_color = kSeriesPalette[s % std::size(kSeriesPalette)];
                bool have_previous = false;
                float previous_x = 0.0f;
                float previous_y = 0.0f;
                for (std::size_t i = 0; i < series.average_latency_ms.size() && i < count; ++i) {
                    const auto& value = series.average_latency_ms[i];
                    if (!value) {
                        have_previous = false;
                        continue;
                    }
                    const float x = count > 1
                                        ? plot.left + plot_width * static_cast<float>(i) /
                                                          static_cast<float>(count - 1)
                                        : (plot.left + plot.right) * 0.5f;
                    const double clamped = std::clamp(*value, 0.0, y_max);
                    const float y = plot.bottom -
                                    static_cast<float>(clamped / y_max) * plot_height;
                    if (have_previous) {
                        brush->SetColor(color(series_color));
                        target->DrawLine(D2D1::Point2F(previous_x, previous_y),
                                         D2D1::Point2F(x, y), brush, 2.0f);
                    }
                    brush->SetColor(color(series_color));
                    target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, y), 2.0f, 2.0f), brush);
                    previous_x = x;
                    previous_y = y;
                    have_previous = true;
                }
            }
        } else {
            draw_empty_state(target, brush, small_bold_left, wrap_format,
                             D2D1::RectF(plot.left, plot.top, plot.right, plot.bottom),
                             target_filtered ? L"No target latency samples" : L"No historical latency samples",
                             target_filtered
                                 ? L"This target has no successful stored latency samples in the selected range."
                                 : L"Choose another range or run monitoring to collect stored latency data.");
        }
        if (history->from_utc && history->to_utc) {
            for (int i = 0; i <= 4; ++i) {
                const float fraction = static_cast<float>(i) / 4.0f;
                const auto moment = *history->from_utc +
                                    std::chrono::duration_cast<std::chrono::system_clock::duration>(
                                        (*history->to_utc - *history->from_utc) * fraction);
                const std::wstring label = format_local_short(moment);
                if (i == 0) {
                    draw_text(target, brush, small_left, label,
                              D2D1::RectF(plot.left, plot.bottom + 5.0f, plot.left + 100.0f,
                                          plot.bottom + 21.0f),
                              kTextMuted);
                } else if (i == 4) {
                    draw_text(target, brush, small_right, label,
                              D2D1::RectF(plot.right - 100.0f, plot.bottom + 5.0f, plot.right,
                                          plot.bottom + 21.0f),
                              kTextMuted);
                } else {
                    const float x = plot.left + plot_width * fraction;
                    draw_text(target, brush, small_center, label,
                              D2D1::RectF(x - 50.0f, plot.bottom + 5.0f, x + 50.0f, plot.bottom + 21.0f),
                              kTextMuted);
                }
            }
        }
    }

    // Packet-loss chart.
    draw_card(target, brush, page.loss);
    draw_text(target, brush, section_format, L"PACKET LOSS (%)",
              D2D1::RectF(page.loss.left + 16.0f, page.loss.top + 10.0f,
                          page.loss.right - 150.0f, page.loss.top + 26.0f),
              kTextSecondary);
    draw_text(target, brush, small_right,
              target_filtered ? L"Selected target per bucket" : L"Overall per bucket",
              D2D1::RectF(page.loss.right - 190.0f, page.loss.top + 10.0f,
                          page.loss.right - 16.0f, page.loss.top + 26.0f),
              kTextMuted);
    if (history && !history->error.empty()) {
        draw_text(target, brush, center_format, L"History query failed.",
                  D2D1::RectF(page.loss_plot.left, page.loss_plot.top, page.loss_plot.right,
                              page.loss_plot.bottom),
                  pal().danger_text);
    } else if (!history) {
        draw_text(target, brush, center_format,
                  hq.history_loading ? L"Loading packet loss..." : L"No history loaded.",
                  D2D1::RectF(page.loss_plot.left, page.loss_plot.top, page.loss_plot.right,
                              page.loss_plot.bottom),
                  kTextSecondary);
    } else {
        const auto& plot = page.loss_plot;
        const float plot_width = std::max(1.0f, plot.right - plot.left);
        const float plot_height = std::max(1.0f, plot.bottom - plot.top);
        brush->SetColor(color(kCardBgDark));
        target->FillRoundedRectangle(D2D1::RoundedRect(plot, 6.0f, 6.0f), brush);
        brush->SetColor(color(kGrid, 0.65f));
        for (int i = 0; i <= 4; ++i) {
            const float y = plot.bottom - plot_height * static_cast<float>(i) / 4.0f;
            if (g_chart_grid) {
                target->DrawLine(D2D1::Point2F(plot.left, y), D2D1::Point2F(plot.right, y), brush, 1.0f);
            }
            draw_text(target, brush, small_right,
                      std::to_wstring(i * 25),
                      D2D1::RectF(page.loss.left + 6.0f, y - 9.0f, plot.left - 10.0f, y + 9.0f),
                      kTextMuted);
        }
        brush->SetColor(color(kBorder, 0.9f));
        target->DrawRoundedRectangle(D2D1::RoundedRect(plot, 6.0f, 6.0f), brush, 1.0f);
        const auto& chart = history->chart;
        const std::size_t count = chart.packet_loss_percent.size();
        bool any_attempts = false;
        for (auto attempts : chart.attempts) {
            if (attempts > 0) {
                any_attempts = true;
                break;
            }
        }
        if (any_attempts && count > 0) {
            const float slot = plot_width / static_cast<float>(count);
            const float bar_width = std::max(1.0f, slot * 0.68f);
            for (std::size_t i = 0; i < count; ++i) {
                if (i >= chart.attempts.size() || chart.attempts[i] == 0) continue;
                const double loss = std::clamp(chart.packet_loss_percent[i], 0.0, 100.0);
                const float height = static_cast<float>(loss / 100.0) * plot_height;
                const float x = plot.left + static_cast<float>(i) * slot + (slot - bar_width) * 0.5f;
                const float top = plot.bottom - std::max(1.0f, height);
                brush->SetColor(color(loss > 0.0 ? pal().danger_hover : kGreen,
                                      loss > 0.0 ? 0.85f : 0.45f));
                target->FillRectangle(D2D1::RectF(x, top, x + bar_width, plot.bottom), brush);
            }
        } else {
            draw_empty_state(target, brush, small_bold_left, wrap_format,
                             D2D1::RectF(plot.left, plot.top, plot.right, plot.bottom),
                             target_filtered ? L"No target probe history" : L"No historical probes",
                             target_filtered
                                 ? L"This target has no stored probe attempts in the selected range."
                                 : L"Stored probe attempts are required before packet loss can be charted.");
        }
        if (history->from_utc && history->to_utc) {
            for (int i = 0; i <= 4; ++i) {
                const float fraction = static_cast<float>(i) / 4.0f;
                const auto moment = *history->from_utc +
                                    std::chrono::duration_cast<std::chrono::system_clock::duration>(
                                        (*history->to_utc - *history->from_utc) * fraction);
                const std::wstring label = format_local_short(moment);
                if (i == 0) {
                    draw_text(target, brush, small_left, label,
                              D2D1::RectF(plot.left, plot.bottom + 5.0f, plot.left + 100.0f,
                                          plot.bottom + 21.0f),
                              kTextMuted);
                } else if (i == 4) {
                    draw_text(target, brush, small_right, label,
                              D2D1::RectF(plot.right - 100.0f, plot.bottom + 5.0f, plot.right,
                                          plot.bottom + 21.0f),
                              kTextMuted);
                } else {
                    const float x = plot.left + plot_width * fraction;
                    draw_text(target, brush, small_center, label,
                              D2D1::RectF(x - 50.0f, plot.bottom + 5.0f, x + 50.0f, plot.bottom + 21.0f),
                              kTextMuted);
                }
            }
        }
    }
}

std::wstring quality_summary_text(const HistoryQualityUiState& hq) {
    if (!hq.quality) {
        return hq.quality_loading ? L"Analyzing stored history..." : L"Select a period to analyze.";
    }
    const auto& data = *hq.quality;
    if (!data.error.empty()) return L"Quality analysis failed: " + widen(data.error);
    if (!data.result.has_samples) return L"No stored monitoring history with UTC timestamps.";
    std::wstring text = L"Latest sample " +
                        format_local_datetime(data.result.current_end_utc, false) + L" \u00B7 " +
                        std::to_wstring(data.samples_scanned) + L" samples";
    if (hq.quality_loading) text += L" \u00B7 refreshing...";
    return text;
}

void draw_quality_view(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                       IDWriteTextFormat* section_format, IDWriteTextFormat* small_left,
                       IDWriteTextFormat* small_right, IDWriteTextFormat* small_bold_left,
                       IDWriteTextFormat* small_bold_right, IDWriteTextFormat* button_format,
                       IDWriteTextFormat* wrap_format,
                       const QualityPageLayout& page, const HistoryQualityUiState& hq,
                       DashboardControl hot, DashboardControl pressed) {
    const std::wstring summary = quality_summary_text(hq);
    const UINT32 summary_color =
        hq.quality && !hq.quality->error.empty() ? pal().danger_text : kTextSecondary;
    draw_card(target, brush, page.toolbar);
    draw_text(target, brush, section_format, L"INTERNET QUALITY",
              D2D1::RectF(page.toolbar.left + 16.0f, page.toolbar.top + 9.0f,
                          page.toolbar.right - 200.0f, page.toolbar.top + 25.0f),
              kTextSecondary);
    draw_text(target, brush, small_left, summary,
              D2D1::RectF(page.toolbar.left + 16.0f, page.toolbar.top + 29.0f,
                          page.toolbar.right - 200.0f, page.toolbar.top + 49.0f),
              summary_color);
    const std::array<const wchar_t*, 3> range_labels{L"24H", L"7D", L"30D"};
    const std::array<QualityPeriodPreset, 3> ranges{
        QualityPeriodPreset::Last24Hours, QualityPeriodPreset::Last7Days,
        QualityPeriodPreset::Last30Days};
    const std::array<DashboardControl, 3> range_controls{
        DashboardControl::QualityRange24h, DashboardControl::QualityRange7d,
        DashboardControl::QualityRange30d};
    for (std::size_t i = 0; i < ranges.size(); ++i) {
        draw_range_button(target, brush, button_format, page.range_buttons[i], range_labels[i],
                          hq.quality_range == ranges[i], range_controls[i], hot, pressed);
    }

    const bool has_data = hq.quality && hq.quality->error.empty();
    const bool ready = has_data && hq.quality->result.has_samples;
    QualityPresentation presentation;
    if (has_data) presentation = build_quality_presentation(hq.quality->result);

    std::wstring message;
    if (hq.quality && !hq.quality->error.empty()) {
        message = L"Quality analysis failed: " + widen(hq.quality->error);
    } else if (!hq.quality) {
        message = hq.quality_loading ? L"Analyzing stored history..." : L"No quality data loaded.";
    } else if (!hq.quality->result.has_samples) {
        message = L"No stored monitoring history with UTC timestamps was found.";
    }

    draw_card(target, brush, page.comparison);
    draw_text(target, brush, section_format, L"CURRENT VS PREVIOUS",
              D2D1::RectF(page.comparison.left + 16.0f, page.comparison.top + 10.0f,
                          page.comparison.right - 16.0f, page.comparison.top + 26.0f),
              kTextSecondary);
    if (!ready) {
        draw_empty_state(target, brush, small_bold_left, wrap_format,
                         D2D1::RectF(page.comparison.left + 12.0f, page.comparison.top + 34.0f,
                                     page.comparison.right - 12.0f, page.comparison.bottom - 12.0f),
                         L"No comparison available",
                         message.empty() ? L"Stored monitoring history is required for a current-versus-previous comparison."
                                         : message);
    } else {
        const auto& result = hq.quality->result;
        draw_text(target, brush, small_left,
                  L"Current: " + format_local_datetime(result.current_start_utc, false) + L" - " +
                      format_local_datetime(result.current_end_utc, false),
                  D2D1::RectF(page.comparison.left + 16.0f, page.comparison.top + 32.0f,
                              page.comparison.right - 16.0f, page.comparison.top + 50.0f),
                  kTextSecondary);
        draw_text(target, brush, small_left,
                  L"Previous: " + format_local_datetime(result.previous_start_utc, false) + L" - " +
                      format_local_datetime(result.previous_end_utc, false),
                  D2D1::RectF(page.comparison.left + 16.0f, page.comparison.top + 50.0f,
                              page.comparison.right - 16.0f, page.comparison.top + 68.0f),
                  kTextSecondary);
        const float inner_left = page.comparison.left + 16.0f;
        const float inner_right = page.comparison.right - 16.0f;
        const float width = std::max(60.0f, inner_right - inner_left);
        const float c1 = inner_left + width * 0.34f;
        const float c2 = inner_left + width * 0.56f;
        const float c3 = inner_left + width * 0.78f;
        const float header_y = page.comparison.top + 82.0f;
        draw_text(target, brush, small_bold_left, L"METRIC",
                  D2D1::RectF(inner_left, header_y, c1 - 6.0f, header_y + 18.0f), kTextMuted);
        draw_text(target, brush, small_bold_right, L"CURRENT",
                  D2D1::RectF(c1, header_y, c2 - 6.0f, header_y + 18.0f), kTextMuted);
        draw_text(target, brush, small_bold_right, L"PREVIOUS",
                  D2D1::RectF(c2, header_y, c3 - 6.0f, header_y + 18.0f), kTextMuted);
        draw_text(target, brush, small_bold_right, L"CHANGE",
                  D2D1::RectF(c3, header_y, inner_right, header_y + 18.0f), kTextMuted);
        brush->SetColor(color(pal().divider));
        target->DrawLine(D2D1::Point2F(inner_left, header_y + 20.0f),
                         D2D1::Point2F(inner_right, header_y + 20.0f), brush, 1.0f);
        float y = header_y + 26.0f;
        const float rows_bottom = page.comparison.bottom - 36.0f;
        const std::size_t row_count = presentation.comparison.size();
        const float step = row_count > 0
                               ? std::clamp((rows_bottom - y) / static_cast<float>(row_count), 19.0f, 30.0f)
                               : 30.0f;
        for (const auto& row : presentation.comparison) {
            if (y + 16.0f > rows_bottom + 2.0f) break;
            draw_text(target, brush, small_left, widen(row.metric),
                      D2D1::RectF(inner_left, y, c1 - 6.0f, y + 20.0f), kTextSecondary);
            draw_text(target, brush, small_right, widen(row.current),
                      D2D1::RectF(c1, y, c2 - 6.0f, y + 20.0f), kText);
            draw_text(target, brush, small_right, widen(row.previous),
                      D2D1::RectF(c2, y, c3 - 6.0f, y + 20.0f), kTextSecondary);
            draw_text(target, brush, small_bold_right, widen(row.change),
                      D2D1::RectF(c3, y, inner_right, y + 20.0f), kText);
            y += step;
        }
        if (!presentation.recommendation.empty() &&
            y + 14.0f < page.comparison.bottom) {
            draw_text(target, brush, small_left,
                      L"Coverage: " + widen(presentation.coverage_text),
                      D2D1::RectF(inner_left, page.comparison.bottom - 26.0f, inner_right,
                                  page.comparison.bottom - 8.0f),
                      kTextMuted);
        }
    }

    draw_card(target, brush, page.hourly);
    draw_text(target, brush, section_format, L"HOURLY QUALITY (LOCAL TIME)",
              D2D1::RectF(page.hourly.left + 16.0f, page.hourly.top + 10.0f,
                          page.hourly.right - 130.0f, page.hourly.top + 26.0f),
              kTextSecondary);
    draw_text(target, brush, small_right, L"Local hour of day",
              D2D1::RectF(page.hourly.right - 140.0f, page.hourly.top + 10.0f,
                          page.hourly.right - 16.0f, page.hourly.top + 26.0f),
              kTextMuted);
    if (!ready) {
        draw_empty_state(target, brush, small_bold_left, wrap_format,
                         D2D1::RectF(page.hourly.left + 12.0f, page.hourly.top + 34.0f,
                                     page.hourly.right - 12.0f, page.hourly.bottom - 12.0f),
                         L"No hourly quality data",
                         message.empty() ? L"Run monitoring over multiple hours to build a local-time quality profile."
                                         : message);
    } else {
        const float inner_left = page.hourly.left + 16.0f;
        const float inner_right = page.hourly.right - 16.0f;
        const float column_width = (inner_right - inner_left) * 0.5f;
        const float rows_top = page.hourly.top + 38.0f;
        const float available = std::max(12.0f * 16.0f, page.hourly.bottom - 8.0f - rows_top);
        const float step = std::clamp(available / 12.0f, 16.0f, 25.0f);
        for (std::size_t index = 0; index < presentation.hourly.size(); ++index) {
            const auto& cell = presentation.hourly[index];
            const std::size_t column = index / 12;
            const std::size_t row = index % 12;
            const float x0 = inner_left + static_cast<float>(column) * column_width;
            const float x1 = x0 + column_width - 14.0f;
            const float y = rows_top + static_cast<float>(row) * step;
            if (y + 18.0f > page.hourly.bottom - 4.0f) break;
            const std::wstring hour = (cell.hour < 10 ? L"0" : L"") +
                                      std::to_wstring(cell.hour) + L":00";
            draw_text(target, brush, small_bold_left, hour,
                      D2D1::RectF(x0, y, x0 + 48.0f, y + 20.0f), kTextSecondary);
            draw_text(target, brush, small_left, widen(cell.status_text),
                      D2D1::RectF(x0 + 50.0f, y, x0 + 158.0f, y + 20.0f),
                      quality_status_color(cell.status));
            draw_text(target, brush, small_right,
                      widen(cell.loss) + L" / " + widen(cell.latency) + L" ms",
                      D2D1::RectF(x0 + 150.0f, y, x1, y + 20.0f), kTextMuted);
        }
    }

    draw_card(target, brush, page.info);
    draw_text(target, brush, section_format, L"RECURRING POOR PERIODS & RECOMMENDATION",
              D2D1::RectF(page.info.left + 16.0f, page.info.top + 10.0f,
                          page.info.right - 16.0f, page.info.top + 26.0f),
              kTextSecondary);
    const float info_left = page.info.left + 16.0f;
    const float info_right = page.info.right - 16.0f;
    if (ready) {
        const std::wstring recurring = presentation.recurring_poor_hours.empty()
                                           ? L"None"
                                           : join_strings(presentation.recurring_poor_hours);
        const std::wstring poor = presentation.poor_hours.empty()
                                      ? L"None"
                                      : join_strings(presentation.poor_hours);
        draw_text(target, brush, small_bold_left, L"Recurring poor hours: " + recurring,
                  D2D1::RectF(info_left, page.info.top + 31.0f, info_right, page.info.top + 49.0f),
                  presentation.recurring_poor_hours.empty() ? kTextSecondary : pal().danger_text);
        draw_text(target, brush, small_left, L"All poor hours: " + poor,
                  D2D1::RectF(info_left, page.info.top + 49.0f, info_right, page.info.top + 67.0f),
                  presentation.poor_hours.empty() ? kTextSecondary : kOrange);
    }
    const std::wstring recommendation =
        has_data ? widen(presentation.recommendation)
                 : (message.empty() ? std::wstring(L"Waiting for quality analysis...") : message);
    draw_text(target, brush, wrap_format, recommendation,
              D2D1::RectF(info_left, page.info.top + 70.0f, info_right, page.info.bottom - 8.0f),
              (hq.quality && !hq.quality->error.empty()) ? pal().danger_text : kTextSecondary);
}

const wchar_t* dns_filter_label(DnsCatalogFilter filter) noexcept {
    switch (filter) {
    case DnsCatalogFilter::All: return L"All";
    case DnsCatalogFilter::General: return L"General";
    case DnsCatalogFilter::Family: return L"Family";
    case DnsCatalogFilter::Secure: return L"Secure";
    case DnsCatalogFilter::Custom: return L"Custom";
    }
    return L"All";
}

const wchar_t* dns_protocol_filter_label(DnsProtocolFilter filter) noexcept {
    switch (filter) {
    case DnsProtocolFilter::All: return L"All";
    case DnsProtocolFilter::Ipv4: return L"IPv4";
    case DnsProtocolFilter::Ipv6: return L"IPv6";
    }
    return L"All";
}

std::wstring dns_config_summary(const DnsCurrentConfigUi& config) {
    if (!config.ok) {
        return config.error.empty() ? std::wstring(L"Unavailable") : config.error;
    }
    std::wstring text = config.mode;
    if (!config.servers.empty()) text += L" \u00B7 " + config.servers;
    return text;
}

bool dns_has_adapter(const DnsUiState& state) noexcept {
    return !state.selected_adapter_guid.empty();
}

bool dns_selection_ready(const DnsSelectionUi& selection) noexcept {
    return selection.active || selection.automatic;
}

DnsScrollInfo dns_scroll_info_from_layout(const DnsPageLayout& page, const DnsUiState& state) noexcept {
    DnsScrollInfo info;
    info.viewport = page.catalog_viewport;
    info.track = page.catalog_scrollbar_track;
    info.visible_rows = page.visible_catalog_rows;
    const std::size_t total = state.catalog_rows.size();
    info.max_scroll = total > info.visible_rows ? total - info.visible_rows : 0;
    const std::size_t scroll = std::min(state.catalog_scroll, info.max_scroll);
    const float track_height = std::max(1.0f, info.track.bottom - info.track.top);
    float thumb_height = track_height;
    if (total > info.visible_rows && total > 0) {
        thumb_height = std::max(28.0f, track_height * static_cast<float>(info.visible_rows) /
                                                static_cast<float>(total));
    }
    if (info.max_scroll == 0) {
        thumb_height = track_height;
    }
    const float travel = std::max(0.0f, track_height - thumb_height);
    const float fraction =
        info.max_scroll > 0 ? static_cast<float>(scroll) / static_cast<float>(info.max_scroll) : 0.0f;
    info.thumb = D2D1::RectF(info.track.left, info.track.top + travel * fraction, info.track.right,
                              info.track.top + travel * fraction + thumb_height);
    return info;
}

DnsScrollInfo dns_benchmark_scroll_info_from_layout(const DnsPageLayout& page,
                                                        const DnsUiState& state) noexcept {
    DnsScrollInfo info;
    info.viewport = page.benchmark_results_viewport;
    info.track = page.benchmark_results_scrollbar_track;
    info.visible_rows = page.visible_benchmark_result_rows;
    const std::size_t total = state.benchmark.snapshot.targets.size();
    info.max_scroll = total > info.visible_rows ? total - info.visible_rows : 0;
    const std::size_t first = std::min(state.benchmark.result_scroll, info.max_scroll);
    const float track_height = std::max(1.0f, info.track.bottom - info.track.top);
    float thumb_height = track_height;
    if (total > info.visible_rows && total > 0) {
        thumb_height = std::max(24.0f, track_height * static_cast<float>(info.visible_rows) /
                                            static_cast<float>(total));
    }
    const float travel = std::max(0.0f, track_height - thumb_height);
    const float fraction =
        info.max_scroll > 0 ? static_cast<float>(first) / static_cast<float>(info.max_scroll) : 0.0f;
    info.thumb = D2D1::RectF(info.track.left, info.track.top + travel * fraction, info.track.right,
                              info.track.top + travel * fraction + thumb_height);
    return info;
}

void draw_dns_benchmark_view(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                             IDWriteTextFormat* section_format, IDWriteTextFormat* small_left,
                             IDWriteTextFormat* small_right, IDWriteTextFormat* small_bold_left,
                             IDWriteTextFormat* button_format, IDWriteTextFormat* wrap_format,
                             IDWriteTextFormat* input_format, const DnsPageLayout& page,
                             const DnsUiState& state, DashboardControl hot, DashboardControl pressed) {
    const DnsBenchmarkUiState& benchmark = state.benchmark;
    const bool advanced = benchmark.advanced_open;
    const D2D1_RECT_F panel = page.benchmark_panel;
    const float left = panel.left + 16.0f;
    const float right = panel.right - 16.0f;
    const float top = panel.top;
    const bool editable = !benchmark.running && !benchmark.stopping;
    const bool selected_available = benchmark.selected_target_available;
    const bool individual_available =
        benchmark.has_individual_selection && !benchmark.individual_targets.empty();

    draw_card(target, brush, panel, kCardBg, pal().focus_ring, 12.0f);
    draw_text(target, brush, section_format, L"DNS BENCHMARK",
              D2D1::RectF(left, top + 9.0f, page.benchmark_advanced_toggle.left - 12.0f, top + 29.0f),
              kText);
    draw_text(target, brush, small_left,
              L"ICMP Ping and DNS results per literal server \u00B7 no adapter changes",
              D2D1::RectF(left, top + 31.0f, page.benchmark_advanced_toggle.left - 12.0f, top + 47.0f),
              kTextSecondary);
    draw_button(target, brush, button_format, page.benchmark_advanced_toggle,
                advanced ? L"Hide Advanced Diagnostics" : L"Advanced Diagnostics", true,
                hot == DashboardControl::DnsBenchmarkAdvancedToggle,
                pressed == DashboardControl::DnsBenchmarkAdvancedToggle, kCardBgDark, kBorder,
                kBluePressed);
    draw_button(target, brush, button_format, page.benchmark_cancel_button,
                benchmark.stopping ? L"Cancelling..." : L"Cancel run",
                benchmark.running && !benchmark.stopping, hot == DashboardControl::DnsBenchmarkCancel,
                pressed == DashboardControl::DnsBenchmarkCancel, kOrange, pal().warning_soft, kBluePressed);
    draw_button(target, brush, button_format, page.benchmark_close_button, L"Close", true,
                hot == DashboardControl::DnsBenchmarkClose,
                pressed == DashboardControl::DnsBenchmarkClose, kCardBgDark, kBorder, kBluePressed);

    draw_button(target, brush, button_format, page.benchmark_test_all_button, L"Test All DNS",
                editable && benchmark.catalog_available, hot == DashboardControl::DnsBenchmarkTestAll,
                pressed == DashboardControl::DnsBenchmarkTestAll, kBlue, kBlueHover, kBluePressed);
    draw_button(target, brush, button_format, page.benchmark_test_selected_button,
                L"Test Selected DNS", editable && selected_available,
                hot == DashboardControl::DnsBenchmarkTestSelected,
                pressed == DashboardControl::DnsBenchmarkTestSelected, kCardBgDark, kBorder,
                kBluePressed);
    draw_button(target, brush, button_format, page.benchmark_test_individual_button,
                L"Test Individual DNS", editable && individual_available,
                hot == DashboardControl::DnsBenchmarkTestIndividual,
                pressed == DashboardControl::DnsBenchmarkTestIndividual, kCardBgDark, kBorder,
                kBluePressed);

    if (advanced) {
        const float settings_y = top + 86.0f;
        const auto draw_stepper = [&](const D2D1_RECT_F& down, const D2D1_RECT_F& value,
                                      const D2D1_RECT_F& up, std::size_t current, std::size_t minimum,
                                      std::size_t maximum, DashboardControl down_control,
                                      DashboardControl up_control) {
            draw_button(target, brush, button_format, down, L"-", editable && current > minimum,
                        hot == down_control, pressed == down_control, kCardBgDark, kBorder,
                        kBluePressed);
            draw_input(target, brush, input_format, value, std::to_wstring(current), L"", false,
                       editable);
            draw_button(target, brush, button_format, up, L"+", editable && current < maximum,
                        hot == up_control, pressed == up_control, kCardBgDark, kBorder, kBluePressed);
        };
        draw_text(target, brush, small_bold_left, L"DNS queries",
                  D2D1::RectF(left, settings_y + 5.0f, left + 78.0f, settings_y + 24.0f), kTextMuted);
        draw_stepper(page.benchmark_queries_down, page.benchmark_queries_value,
                     page.benchmark_queries_up, benchmark.dns_queries_per_server,
                     dns_benchmark_min_queries_per_server, dns_benchmark_max_queries_per_server,
                     DashboardControl::DnsBenchmarkQueriesDown, DashboardControl::DnsBenchmarkQueriesUp);
        draw_text(target, brush, small_bold_left, L"ICMP probes",
                  D2D1::RectF(left + 192.0f, settings_y + 5.0f, left + 270.0f, settings_y + 24.0f),
                  kTextMuted);
        draw_stepper(page.benchmark_icmp_probes_down, page.benchmark_icmp_probes_value,
                     page.benchmark_icmp_probes_up, benchmark.icmp_probes_per_server,
                     dns_benchmark_min_icmp_probes_per_server,
                     dns_benchmark_max_icmp_probes_per_server,
                     DashboardControl::DnsBenchmarkIcmpProbesDown,
                     DashboardControl::DnsBenchmarkIcmpProbesUp);
        draw_text(target, brush, small_bold_left, L"Concurrency",
                  D2D1::RectF(left + 382.0f, settings_y + 5.0f, left + 456.0f, settings_y + 24.0f),
                  kTextMuted);
        draw_stepper(page.benchmark_concurrency_down, page.benchmark_concurrency_value,
                     page.benchmark_concurrency_up, benchmark.concurrency,
                     dns_benchmark_min_concurrency, dns_benchmark_max_concurrency,
                     DashboardControl::DnsBenchmarkConcurrencyDown,
                     DashboardControl::DnsBenchmarkConcurrencyUp);
        draw_checkbox(target, brush, small_left, page.benchmark_icmp_toggle, L"ICMP (IPv4/6)",
                      benchmark.icmp_enabled, editable, hot == DashboardControl::DnsBenchmarkIcmpToggle);

        draw_text(target, brush, small_bold_left, L"Query hostname",
                  D2D1::RectF(left, top + 124.0f, page.benchmark_query_field.left - 8.0f, top + 140.0f),
                  kTextMuted);
        draw_input(target, brush, input_format, page.benchmark_query_field, benchmark.query_name,
                   L"example.com", editable && benchmark.query_focus, editable);
        draw_checkbox(target, brush, small_left, page.benchmark_udp_toggle, L"UDP/53",
                      benchmark.udp_enabled, editable, hot == DashboardControl::DnsBenchmarkUdpToggle);
        draw_checkbox(target, brush, small_left, page.benchmark_tcp_toggle, L"TCP/53",
                      benchmark.tcp_enabled, editable, hot == DashboardControl::DnsBenchmarkTcpToggle);

        std::wstring context;
        UINT32 context_color = kTextMuted;
        if (!benchmark.error.empty()) {
            context = benchmark.error;
            context_color = pal().danger_text;
        } else if (!benchmark.notice.empty()) {
            context = benchmark.notice;
            context_color = kOrange;
        } else if (benchmark.has_snapshot) {
            context = benchmark.run_description;
            if (benchmark.has_individual_selection && benchmark.scope != DnsBenchmarkScope::Individual) {
                context += L" \u00B7 last individual row: " + benchmark.individual_label;
            }
        } else if (benchmark.has_individual_selection) {
            context = L"Individual row: " + benchmark.individual_label + L" \u00B7 " +
                      std::to_wstring(benchmark.individual_targets.size()) + L" literal servers.";
        } else {
            context = L"All catalog ignores filters. Selected uses literal catalog/static servers.";
        }
        draw_text(target, brush, small_left, context,
                  D2D1::RectF(left, top + 148.0f, right, top + 164.0f), context_color);

        std::wstring progress_text = L"Ready \u00B7 no benchmark has been started.";
        UINT32 progress_color = kTextSecondary;
        if (benchmark.has_snapshot) {
            switch (benchmark.snapshot.status) {
            case DnsBenchmarkStatus::Running: progress_text = L"Running"; progress_color = pal().info; break;
            case DnsBenchmarkStatus::Completed: progress_text = L"Completed"; progress_color = kGreen; break;
            case DnsBenchmarkStatus::Cancelled: progress_text = L"Cancelled \u00B7 partial results retained"; progress_color = kOrange; break;
            case DnsBenchmarkStatus::Failed: progress_text = L"Benchmark failed"; progress_color = pal().danger_text; break;
            case DnsBenchmarkStatus::Idle: break;
            }
            if (benchmark.stopping) {
                progress_text = L"Cancelling \u00B7 waiting for pending queries to stop";
                progress_color = kOrange;
            }
            progress_text += L" \u00B7 " + dns_benchmark_request_progress_text(benchmark.snapshot);
            progress_text += L" \u00B7 " +
                             std::to_wstring(static_cast<unsigned int>(
                                 std::clamp(benchmark.snapshot.progress, 0.0, 1.0) * 100.0)) +
                             L"%";
            if (!benchmark.run_description.empty()) progress_text += L" \u00B7 " + benchmark.run_description;
            if (!benchmark.snapshot.error.empty()) {
                progress_text += L" \u00B7 " + widen(benchmark.snapshot.error);
                progress_color = pal().danger_text;
            }
        }
        draw_text(target, brush, small_bold_left, progress_text,
                  D2D1::RectF(left, top + 164.0f, right, top + 180.0f), progress_color);
    } else {
        std::wstring simple_status;
        UINT32 simple_color = kTextSecondary;
        if (!benchmark.error.empty()) {
            simple_status = benchmark.error;
            simple_color = pal().danger_text;
        } else if (!benchmark.notice.empty()) {
            simple_status = benchmark.notice;
            simple_color = kOrange;
        } else if (benchmark.has_snapshot) {
            switch (benchmark.snapshot.status) {
            case DnsBenchmarkStatus::Running: simple_status = L"Testing servers..."; simple_color = pal().info; break;
            case DnsBenchmarkStatus::Completed: simple_status = L"Benchmark completed"; simple_color = kGreen; break;
            case DnsBenchmarkStatus::Cancelled: simple_status = L"Cancelled \u00B7 partial results retained"; simple_color = kOrange; break;
            case DnsBenchmarkStatus::Failed: simple_status = L"Benchmark failed"; simple_color = pal().danger_text; break;
            case DnsBenchmarkStatus::Idle: break;
            }
            if (benchmark.stopping) {
                simple_status = L"Cancelling...";
                simple_color = kOrange;
            }
            if (!simple_status.empty()) simple_status += L" \u00B7 ";
            simple_status += std::to_wstring(benchmark.snapshot.targets.size()) + L" servers \u00B7 " +
                             std::to_wstring(benchmark.snapshot.completed_requests) + L"/" +
                             std::to_wstring(benchmark.snapshot.expected_requests) + L" requests";
            if (!benchmark.snapshot.error.empty()) {
                simple_status = widen(benchmark.snapshot.error);
                simple_color = pal().danger_text;
            }
        } else if (benchmark.has_individual_selection) {
            simple_status = L"Ready \u00B7 " + benchmark.individual_label + L" (" +
                            std::to_wstring(benchmark.individual_targets.size()) +
                            L" literal servers). Choose a test above.";
        } else {
            simple_status = L"Ready \u00B7 choose a test above to measure ICMP Ping and DNS per server.";
        }
        draw_text(target, brush, small_bold_left, simple_status,
                  D2D1::RectF(left, top + 82.0f, right, top + 98.0f), simple_color);
    }

    brush->SetColor(color(kDisabledBg));
    target->FillRoundedRectangle(D2D1::RoundedRect(page.benchmark_progress, 3.0f, 3.0f), brush);
    const float progress =
        benchmark.has_snapshot ? clamp01(static_cast<float>(benchmark.snapshot.progress)) : 0.0f;
    if (progress > 0.0f) {
        D2D1_RECT_F fill = page.benchmark_progress;
        fill.right = fill.left + (fill.right - fill.left) * progress;
        brush->SetColor(color(benchmark.snapshot.status == DnsBenchmarkStatus::Failed ? kRed : kBlue));
        target->FillRoundedRectangle(D2D1::RoundedRect(fill, 3.0f, 3.0f), brush);
    }

    if (advanced) {
        const DnsBenchmarkComparisonUi comparison = dns_benchmark_comparative_summary(benchmark.snapshot);
        const bool udp_enabled = benchmark.snapshot.plan.udp_enabled;
        const bool tcp_enabled = benchmark.snapshot.plan.tcp_enabled;
        const auto summary_latency = [](bool enabled, const std::optional<double>& value) {
            return enabled ? dns_benchmark_latency_text(value) : std::wstring(L"Disabled");
        };
        const std::wstring comparison_text =
            L"Completed " + std::to_wstring(comparison.completed_targets) + L"/" +
            std::to_wstring(comparison.total_targets) + L" \u00B7 UDP best " +
            summary_latency(udp_enabled, comparison.best_dns_response_ms) + L" \u00B7 UDP avg " +
            summary_latency(udp_enabled, comparison.average_dns_response_ms) + L" \u00B7 TCP best " +
            summary_latency(tcp_enabled, comparison.best_tcp_response_ms) + L" \u00B7 TCP avg " +
            summary_latency(tcp_enabled, comparison.average_tcp_response_ms);
        draw_text(target, brush, small_bold_left, comparison_text,
                  D2D1::RectF(left, top + 192.0f, right, top + 208.0f), kText);
        const std::wstring failure_text =
            dns_benchmark_transport_summary_text(
                L"UDP/53", udp_enabled, comparison.dns_successful_queries,
                comparison.dns_failed_queries, comparison.dns_unsupported_queries,
                comparison.dns_failure_percent) +
            L" \u00B7 " +
            dns_benchmark_transport_summary_text(
                L"TCP/53", tcp_enabled, comparison.tcp_successful_queries,
                comparison.tcp_failed_queries, comparison.tcp_unsupported_queries,
                comparison.tcp_failure_percent);
        draw_text(target, brush, small_left, failure_text,
                  D2D1::RectF(left, top + 209.0f, right, top + 225.0f), kTextSecondary);
    }

    const DnsScrollInfo scroll = dns_benchmark_scroll_info_from_layout(page, state);
    draw_card(target, brush, page.benchmark_results_card, kCardBgDark, kBorder, 8.0f);
    std::wstring results_title;
    if (advanced) {
        results_title = L"PER-TARGET RESULTS \u00B7 UDP/TCP DNS & ICMP (" +
                        std::to_wstring(benchmark.snapshot.targets.size()) + L")";
        if (benchmark.has_snapshot && !benchmark.snapshot.plan.query_name.empty()) {
            results_title += L" \u00B7 query " + widen(benchmark.snapshot.plan.query_name);
        }
    } else {
        results_title = L"SERVER PING RESULTS (" +
                        std::to_wstring(benchmark.snapshot.targets.size()) + L")";
    }
    draw_text(target, brush, small_bold_left, results_title,
              D2D1::RectF(page.benchmark_results_card.left + 10.0f,
                           page.benchmark_results_card.top + 7.0f,
                           page.benchmark_results_prev_button.left - 8.0f,
                           page.benchmark_results_card.top + 25.0f),
              kTextSecondary);
    draw_button(target, brush, button_format, page.benchmark_results_prev_button, L"Prev",
                scroll.max_scroll > 0 && benchmark.result_scroll > 0,
                hot == DashboardControl::DnsBenchmarkResultsPrev,
                pressed == DashboardControl::DnsBenchmarkResultsPrev, kCardBg, kBorder, kBluePressed);
    draw_button(target, brush, button_format, page.benchmark_results_next_button, L"Next",
                scroll.max_scroll > 0 && benchmark.result_scroll < scroll.max_scroll,
                hot == DashboardControl::DnsBenchmarkResultsNext,
                pressed == DashboardControl::DnsBenchmarkResultsNext, kCardBg, kBorder, kBluePressed);

    if (!benchmark.has_snapshot || benchmark.snapshot.targets.empty()) {
        draw_text(target, brush, small_bold_left, L"No benchmark results yet",
                  D2D1::RectF(scroll.viewport.left + 8.0f, scroll.viewport.top + 8.0f,
                              scroll.viewport.right - 8.0f, scroll.viewport.top + 28.0f),
                  kText);
        draw_text(target, brush, wrap_format,
                  L"Opening this panel does not send network tests. Choose Test All DNS, Test Selected DNS, or a catalog row's Test button. Each server's Ping status uses real ICMP echo replies only.",
                  D2D1::RectF(scroll.viewport.left + 8.0f, scroll.viewport.top + 31.0f,
                              scroll.viewport.right - 8.0f, scroll.viewport.bottom - 2.0f),
                  kTextMuted);
    } else {
        const std::size_t first = std::min(benchmark.result_scroll, scroll.max_scroll);
        const std::size_t visible = benchmark.snapshot.targets.size() > first
                                         ? std::min(scroll.visible_rows,
                                                    benchmark.snapshot.targets.size() - first)
                                         : 0;
        for (std::size_t visible_index = 0; visible_index < visible; ++visible_index) {
            const DnsBenchmarkTargetMetrics& metrics = benchmark.snapshot.targets[first + visible_index];
            const D2D1_RECT_F row = page.benchmark_result_rows[visible_index];
            brush->SetColor(color((first + visible_index) % 2 == 0 ? kCardBg : kCardBgDark));
            target->FillRoundedRectangle(D2D1::RoundedRect(row, 5.0f, 5.0f), brush);
            std::wstring label = widen(metrics.target.label.empty() ? metrics.target.server_address
                                                                     : metrics.target.label);
            if (metrics.target.label == metrics.target.server_address) label = L"DNS server";
            const std::wstring address = widen(metrics.target.server_address) + L" \u00B7 " +
                                         (metrics.target.protocol == DnsProtocol::Ipv6 ? L"IPv6" : L"IPv4");
            if (!advanced) {
                const DnsBenchmarkPingStatusUi ping =
                    dns_benchmark_ping_status(metrics, benchmark.snapshot, benchmark.stopping);
                UINT32 ping_color = kTextMuted;
                switch (ping.kind) {
                case DnsBenchmarkPingStatusUi::Kind::Reachable: ping_color = kGreen; break;
                case DnsBenchmarkPingStatusUi::Kind::NoReply:
                case DnsBenchmarkPingStatusUi::Kind::Cancelled: ping_color = kOrange; break;
                case DnsBenchmarkPingStatusUi::Kind::Testing: ping_color = pal().info; break;
                case DnsBenchmarkPingStatusUi::Kind::Disabled:
                case DnsBenchmarkPingStatusUi::Kind::NotTested:
                case DnsBenchmarkPingStatusUi::Kind::Unavailable: ping_color = kTextMuted; break;
                }
                draw_text(target, brush, small_bold_left, label,
                          D2D1::RectF(row.left + 10.0f, row.top + 6.0f, row.left + 200.0f,
                                      row.top + 24.0f),
                          kText);
                draw_text(target, brush, small_left, address,
                          D2D1::RectF(row.left + 206.0f, row.top + 6.0f, row.right - 190.0f,
                                      row.top + 24.0f),
                          kTextSecondary);
                draw_text(target, brush, small_right, L"Ping: " + ping.status,
                          D2D1::RectF(row.right - 182.0f, row.top + 6.0f, row.right - 8.0f,
                                      row.top + 24.0f),
                          ping_color);
                const std::wstring ping_metrics =
                    L"Latest RTT " + ping.latest + L"  \u00B7  Avg RTT " + ping.average +
                    L"  \u00B7  Jitter " + ping.jitter + L"  \u00B7  Loss " + ping.loss;
                draw_text(target, brush, small_left, ping_metrics,
                          D2D1::RectF(row.left + 10.0f, row.top + 29.0f, row.right - 8.0f,
                                      row.top + 47.0f),
                          kTextSecondary);
                continue;
            }
            const DnsBenchmarkTargetStatusUi target_status =
                dns_benchmark_target_status(metrics, benchmark.snapshot, benchmark.stopping);
            UINT32 status_color = kTextMuted;
            switch (target_status.kind) {
            case DnsBenchmarkTargetStatusUi::Kind::Completed: status_color = kGreen; break;
            case DnsBenchmarkTargetStatusUi::Kind::Unsupported: status_color = kOrange; break;
            case DnsBenchmarkTargetStatusUi::Kind::Cancelled: status_color = kOrange; break;
            case DnsBenchmarkTargetStatusUi::Kind::Running: status_color = pal().info; break;
            case DnsBenchmarkTargetStatusUi::Kind::Failed: status_color = pal().danger_text; break;
            case DnsBenchmarkTargetStatusUi::Kind::NotTested: status_color = kTextMuted; break;
            }
            const std::wstring request_progress =
                address + L" \u00B7 " + std::to_wstring(metrics.attempted_requests) +
                L" attempted \u00B7 " + std::to_wstring(metrics.completed_requests) + L"/" +
                std::to_wstring(metrics.expected_requests) + L" requests completed";
            draw_text(target, brush, small_bold_left, label,
                      D2D1::RectF(row.left + 10.0f, row.top + 2.0f, row.left + 190.0f, row.top + 19.0f),
                      kText);
            draw_text(target, brush, small_left, request_progress,
                      D2D1::RectF(row.left + 198.0f, row.top + 2.0f, row.right - 182.0f, row.top + 19.0f),
                      kTextSecondary);
            draw_text(target, brush, small_right, target_status.text,
                      D2D1::RectF(row.right - 176.0f, row.top + 2.0f, row.right - 6.0f, row.top + 19.0f),
                      status_color);
            draw_text(target, brush, small_left,
                      dns_benchmark_dns_metrics_text(metrics.dns, L"UDP/53",
                                                     benchmark.snapshot.plan.udp_enabled),
                      D2D1::RectF(row.left + 10.0f, row.top + 20.0f, row.right - 6.0f, row.top + 36.0f),
                      metrics.dns.failed_queries > 0 ? pal().danger_text : kTextSecondary);
            draw_text(target, brush, small_left,
                      dns_benchmark_dns_metrics_text(metrics.tcp, L"TCP/53",
                                                     benchmark.snapshot.plan.tcp_enabled),
                      D2D1::RectF(row.left + 10.0f, row.top + 37.0f, row.right - 6.0f, row.top + 53.0f),
                      metrics.tcp.failed_queries > 0 ? pal().danger_text : kTextSecondary);
            const bool icmp_attention =
                benchmark.snapshot.plan.icmp_enabled &&
                (metrics.icmp.lost > 0 || metrics.icmp.unsupported > 0 ||
                 metrics.icmp.access_denied > 0 || metrics.icmp.not_sent > 0);
            draw_text(target, brush, small_left,
                      dns_benchmark_icmp_metrics_text(metrics.icmp,
                                                     benchmark.snapshot.plan.icmp_enabled),
                      D2D1::RectF(row.left + 10.0f, row.top + 54.0f, row.right - 6.0f, row.top + 70.0f),
                      icmp_attention ? kOrange : kTextSecondary);
            std::wstring errors;
            if (!metrics.dns.last_error.empty()) {
                errors = L"UDP/53 last error: " + widen(metrics.dns.last_error);
            }
            if (!metrics.tcp.last_error.empty()) {
                if (!errors.empty()) errors += L" \u00B7 ";
                errors += L"TCP/53 last error: " + widen(metrics.tcp.last_error);
            }
            if (!metrics.icmp.last_error.empty()) {
                if (!errors.empty()) errors += L" \u00B7 ";
                errors += L"ICMP last error: " + widen(metrics.icmp.last_error);
            }
            if (!errors.empty()) {
                draw_text(target, brush, small_left, errors,
                          D2D1::RectF(row.left + 10.0f, row.top + 71.0f, row.right - 6.0f, row.bottom - 1.0f),
                          metrics.dns.failed_queries > 0 || metrics.tcp.failed_queries > 0
                              ? pal().danger_text
                              : kOrange);
            }
        }
        brush->SetColor(color(pal().divider));
        target->FillRoundedRectangle(D2D1::RoundedRect(scroll.track, 3.0f, 3.0f), brush);
        brush->SetColor(color(scroll.max_scroll > 0 ? pal().text_muted : pal().border));
        target->FillRoundedRectangle(D2D1::RoundedRect(scroll.thumb, 3.0f, 3.0f), brush);
    }

    if (advanced) {
        std::wstring footer_query = benchmark.query_name.empty() ? L"example.com" : benchmark.query_name;
        if (benchmark.has_snapshot && !benchmark.snapshot.plan.query_name.empty()) {
            footer_query = widen(benchmark.snapshot.plan.query_name);
        }
        draw_text(target, brush, small_left,
                  footer_query +
                      L" query per server \u00B7 1 s per-request timeout \u00B7 no global duration cutoff \u00B7 no system resolver or elevation.",
                  D2D1::RectF(left, panel.bottom - 29.0f, right - 250.0f, panel.bottom - 9.0f),
                  kTextMuted);
        draw_text(target, brush, small_right, L"Blocked/unsupported ICMP is never counted as loss",
                  D2D1::RectF(right - 244.0f, panel.bottom - 29.0f, right, panel.bottom - 9.0f),
                  kTextMuted);
    } else {
        draw_text(target, brush, small_left,
                  L"Green Ping = real ICMP echo reply \u00B7 DNS failures never make Ping red \u00B7 RTT is ICMP time, not DNS time",
                  D2D1::RectF(left, panel.bottom - 29.0f, right - 236.0f, panel.bottom - 9.0f),
                  kTextMuted);
        draw_text(target, brush, small_right, L"Unsupported ICMP = Unavailable, not loss",
                  D2D1::RectF(right - 230.0f, panel.bottom - 29.0f, right, panel.bottom - 9.0f),
                  kTextMuted);
    }
}

void draw_dns_view(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush, IDWriteFactory* factory,
                   IDWriteTextFormat* section_format, IDWriteTextFormat* small_left,
                   IDWriteTextFormat* small_right, IDWriteTextFormat* small_bold_left,
                   IDWriteTextFormat* button_format, IDWriteTextFormat* wrap_format,
                   IDWriteTextFormat* input_format, const DnsPageLayout& page,
                   const DnsUiState& state, DashboardControl hot, DashboardControl pressed,
                   std::size_t hot_index, std::size_t pressed_index) {
    const bool controls_enabled = !state.operation_busy && !state.confirmation.active && !state.form.open &&
                                  !state.benchmark.open;

    // Toolbar: existing DNS operations remain unchanged; Benchmark is a separate entry.
    draw_card(target, brush, page.toolbar);
    draw_text(target, brush, section_format, L"DNS MANAGER",
              D2D1::RectF(page.toolbar.left + 16.0f, page.toolbar.top + 8.0f,
                          page.benchmark_button.left - 12.0f, page.toolbar.top + 25.0f),
              kTextSecondary);
    std::wstring status;
    UINT32 status_color = kTextSecondary;
    if (state.operation_busy) {
        status = state.operation_message.empty() ? L"Working..." : state.operation_message;
        status_color = pal().info;
    } else if (!state.flush_message.empty()) {
        status = state.flush_message;
        status_color = state.flush_error ? pal().danger_text
                                         : (state.flush_success ? kGreen : kTextSecondary);
    } else if (!state.operation_message.empty()) {
        status = state.operation_message;
        status_color = state.operation_error ? pal().danger_text
                                             : (state.operation_success ? kGreen : kTextSecondary);
    } else if (!state.catalog_message.empty()) {
        status = state.catalog_message;
        status_color = state.catalog_message_error ? pal().danger_text : kGreen;
    } else if (state.adapters_loading) {
        status = L"Loading network adapters and current DNS settings...";
    } else if (!state.adapters_error.empty()) {
        status = state.adapters_error;
        status_color = pal().danger_text;
    } else if (!state.initialized) {
        status = L"Open DNS to load the built-in catalog and network adapters.";
    } else {
        status = L"Built-in entries are imported as supplied and are not availability, speed, or security verified.";
    }
    draw_text(target, brush, wrap_format, status,
              D2D1::RectF(page.toolbar.left + 16.0f, page.toolbar.top + 28.0f,
                          page.benchmark_button.left - 12.0f, page.toolbar.bottom - 4.0f),
              status_color);
    draw_button(target, brush, button_format, page.benchmark_button, L"Benchmark",
                controls_enabled && !state.flush_busy, hot == DashboardControl::DnsBenchmarkOpen,
                pressed == DashboardControl::DnsBenchmarkOpen,
                state.benchmark.open ? kBlue : kCardBgDark,
                state.benchmark.open ? kBlueHover : kBorder, kBluePressed);
    if (state.benchmark.open) {
        draw_dns_benchmark_view(target, brush, section_format, small_left, small_right, small_bold_left,
                                button_format, wrap_format, input_format, page, state, hot, pressed);
        return;
    }
    const bool refresh_enabled = controls_enabled && !state.adapters_loading;
    draw_button(target, brush, button_format, page.refresh_button, L"Refresh Adapters", refresh_enabled,
                hot == DashboardControl::DnsRefreshAdapters,
                pressed == DashboardControl::DnsRefreshAdapters, kBlue, kBlueHover, kBluePressed);
    const bool restore_enabled =
        controls_enabled && dns_has_adapter(state) && (state.has_rollback_ipv4 || state.has_rollback_ipv6);
    draw_button(target, brush, button_format, page.restore_button, L"Restore Previous DNS",
                restore_enabled, hot == DashboardControl::DnsRestorePrevious,
                pressed == DashboardControl::DnsRestorePrevious, kCardBgDark, kBorder, kBluePressed);
    draw_button(target, brush, button_format, page.flush_button, L"Flush DNS Cache",
                controls_enabled && !state.flush_busy, hot == DashboardControl::DnsFlush,
                pressed == DashboardControl::DnsFlush, kOrange, pal().warning_soft, kBluePressed);
    draw_button(target, brush, button_format, page.restore_builtins_button, L"Restore Built-ins",
                controls_enabled, hot == DashboardControl::DnsCatalogRestoreBuiltins,
                pressed == DashboardControl::DnsCatalogRestoreBuiltins, kCardBgDark, kBorder,
                kBluePressed);

    // Adapter selection and current DNS configuration.
    draw_card(target, brush, page.adapter_card);
    const float adapter_left = page.adapter_card.left + 14.0f;
    const float adapter_right = page.adapter_card.right - 14.0f;
    draw_text(target, brush, section_format, L"NETWORK ADAPTER",
              D2D1::RectF(adapter_left, page.adapter_card.top + 7.0f, adapter_right,
                          page.adapter_card.top + 23.0f),
              kTextSecondary);
    std::wstring adapter_label = L"Select an adapter";
    std::wstring adapter_status;
    for (const auto& adapter : state.adapters) {
        if (adapter.guid == state.selected_adapter_guid) {
            adapter_label = adapter.name.empty() ? adapter.guid_text : adapter.name;
            adapter_status = adapter.status;
            break;
        }
    }
    if (state.adapters_loading) adapter_label = L"Loading adapters...";
    else if (state.adapters.empty() && !state.adapters_error.empty()) adapter_label = L"No adapters loaded";
    draw_input(target, brush, input_format, page.adapter_selector, adapter_label, L"Select an adapter",
               false, controls_enabled && !state.adapters.empty());
    draw_text(target, brush, small_right, L"\u25BE",
              D2D1::RectF(page.adapter_selector.right - 22.0f, page.adapter_selector.top + 5.0f,
                          page.adapter_selector.right - 8.0f, page.adapter_selector.bottom - 4.0f),
              kTextSecondary);
    std::wstring adapter_meta = adapter_status;
    for (const auto& adapter : state.adapters) {
        if (adapter.guid == state.selected_adapter_guid) {
            if (!adapter.description.empty()) {
                if (!adapter_meta.empty()) adapter_meta += L" \u00B7 ";
                adapter_meta += adapter.description;
            }
            break;
        }
    }
    draw_text(target, brush, small_left,
              adapter_meta.empty() ? L"Stable interface GUID identifies the adapter."
                                    : adapter_meta,
              D2D1::RectF(adapter_left, page.adapter_card.top + 62.0f, adapter_right,
                          page.adapter_card.top + 78.0f),
              kTextSecondary);
    std::wstring guid_text = state.selected_adapter_guid.empty()
                                 ? std::wstring(L"GUID: not selected")
                                 : L"GUID: " + widen(state.selected_adapter_guid);
    draw_text(target, brush, small_left, guid_text,
              D2D1::RectF(adapter_left, page.adapter_card.top + 80.0f, adapter_right,
                          page.adapter_card.top + 94.0f),
              kTextMuted);
    brush->SetColor(color(pal().divider));
    target->DrawLine(D2D1::Point2F(adapter_left, page.adapter_card.top + 100.0f),
                     D2D1::Point2F(adapter_right, page.adapter_card.top + 100.0f), brush, 1.0f);
    const bool reading = state.dns_loading;
    const bool no_adapter = !dns_has_adapter(state);
    const std::wstring current_placeholder =
        no_adapter ? L"Select an adapter to read current DNS settings."
                   : L"Reading current DNS settings...";
    draw_text(target, brush, small_bold_left, L"CURRENT IPv4 DNS",
              D2D1::RectF(adapter_left, page.adapter_card.top + 106.0f, adapter_right,
                          page.adapter_card.top + 120.0f),
              kTextMuted);
    draw_text(target, brush, wrap_format,
              reading || no_adapter ? current_placeholder : dns_config_summary(state.current_ipv4),
              D2D1::RectF(adapter_left, page.adapter_card.top + 122.0f, adapter_right,
                          page.adapter_card.top + 150.0f),
              reading || no_adapter ? kTextSecondary
                                    : (state.current_ipv4.ok ? kText : pal().danger_text));
    draw_text(target, brush, small_bold_left, L"CURRENT IPv6 DNS",
              D2D1::RectF(adapter_left, page.adapter_card.top + 152.0f, adapter_right,
                          page.adapter_card.top + 166.0f),
              kTextMuted);
    draw_text(target, brush, wrap_format,
              reading || no_adapter ? current_placeholder : dns_config_summary(state.current_ipv6),
              D2D1::RectF(adapter_left, page.adapter_card.top + 168.0f, adapter_right,
                          page.adapter_card.top + 202.0f),
              reading || no_adapter ? kTextSecondary
                                    : (state.current_ipv6.ok ? kText : pal().danger_text));

    // Apply selections for each protocol, separately.
    draw_card(target, brush, page.apply_card);
    const float apply_left = page.apply_card.left + 16.0f;
    const float apply_right = page.apply_card.right - 16.0f;
    draw_text(target, brush, section_format, L"APPLY DNS",
              D2D1::RectF(apply_left, page.apply_card.top + 8.0f, apply_right,
                          page.apply_card.top + 24.0f),
              kTextSecondary);
    auto draw_selection_row = [&](float y, const wchar_t* protocol_label,
                                  const DnsSelectionUi& selection, const D2D1_RECT_F& auto_rect,
                                  const D2D1_RECT_F& apply_rect, DashboardControl auto_control,
                                  DashboardControl apply_control, const wchar_t* apply_label) {
        draw_text(target, brush, small_bold_left, protocol_label,
                  D2D1::RectF(apply_left, y, apply_left + 54.0f, y + 16.0f), kTextMuted);
        // The row's button cluster leaves little horizontal room beside the label.
        // Show the selection on its own full-width line under the buttons so the
        // literal server addresses are never the part sacrificed to truncation;
        // only an overlong entry name is ellipsized.
        std::wstring line;
        UINT32 line_color = kTextSecondary;
        if (selection.automatic) {
            line = L"Automatic (DHCP)";
            line_color = kText;
        } else if (selection.active) {
            if (!selection.primary.empty()) line = selection.primary;
            if (!selection.secondary.empty()) {
                if (!line.empty()) line += L" / ";
                line += selection.secondary;
            }
            if (!selection.label.empty()) {
                if (!line.empty()) line += L" \u00B7 ";
                line += selection.label;
            }
            line_color = kText;
        } else {
            line = L"Not selected";
        }
        draw_text_ellipsis(target, brush, factory, small_left, line,
                           D2D1::RectF(apply_left, y + 28.0f, apply_right, y + 44.0f),
                           line_color);
        const bool enabled = controls_enabled && dns_has_adapter(state);
        draw_button(target, brush, button_format, auto_rect, L"Automatic", enabled,
                    hot == auto_control, pressed == auto_control,
                    selection.automatic ? kBlue : kCardBgDark,
                    selection.automatic ? kBlueHover : kBorder, kBluePressed);
        const bool can_apply = enabled && dns_selection_ready(selection);
        draw_button(target, brush, button_format, apply_rect, apply_label, can_apply,
                    hot == apply_control, pressed == apply_control, kBlue, kBlueHover, kBluePressed);
    };
    draw_selection_row(page.apply_card.top + 24.0f, L"IPv4", state.ipv4_selection,
                       page.ipv4_auto_button, page.ipv4_apply_button, DashboardControl::DnsIpv4Automatic,
                       DashboardControl::DnsIpv4Apply, L"Apply IPv4");
    draw_selection_row(page.apply_card.top + 68.0f, L"IPv6", state.ipv6_selection,
                       page.ipv6_auto_button, page.ipv6_apply_button, DashboardControl::DnsIpv6Automatic,
                       DashboardControl::DnsIpv6Apply, L"Apply IPv6");
    const bool both_ready =
        dns_selection_ready(state.ipv4_selection) && dns_selection_ready(state.ipv6_selection);
    draw_button(target, brush, button_format, page.apply_both_button, L"Apply both selected",
                controls_enabled && dns_has_adapter(state) && both_ready,
                hot == DashboardControl::DnsApplyBoth, pressed == DashboardControl::DnsApplyBoth,
                kCardBgDark, kBorder, kBluePressed);
    const std::wstring apply_note =
        state.operation_busy ? std::wstring(L"Working...")
        : !state.operation_message.empty() ? std::wstring(L"See status for outcome.")
                                           : std::wstring(L"Confirmation required.");
    draw_text(target, brush, small_left, apply_note,
              D2D1::RectF(page.apply_both_button.right + 8.0f, page.apply_both_button.top + 4.0f,
                          apply_right, page.apply_both_button.bottom),
              state.operation_busy ? pal().info : kTextMuted);
    const bool has_catalog_selection = !state.selected_catalog_id.empty();
    draw_button(target, brush, button_format, page.add_button, L"Add DNS Entry", controls_enabled,
                hot == DashboardControl::DnsCatalogAdd, pressed == DashboardControl::DnsCatalogAdd,
                kBlue, kBlueHover, kBluePressed);
    draw_button(target, brush, button_format, page.edit_button, L"Edit",
                controls_enabled && has_catalog_selection, hot == DashboardControl::DnsCatalogEdit,
                pressed == DashboardControl::DnsCatalogEdit, kCardBgDark, kBorder, kBluePressed);
    draw_button(target, brush, button_format, page.delete_button, L"Delete",
                controls_enabled && has_catalog_selection, hot == DashboardControl::DnsCatalogDelete,
                pressed == DashboardControl::DnsCatalogDelete, kRed, kRedHover, kRedPressed);

    // Catalog card.
    draw_card(target, brush, page.catalog_card);
    const float catalog_left = page.catalog_card.left + 14.0f;
    const float catalog_right = page.catalog_card.right - 14.0f;
    const float catalog_top = page.catalog_card.top;
    const DnsScrollInfo scroll_info = dns_scroll_info_from_layout(page, state);
    const std::size_t first = std::min(state.catalog_scroll, scroll_info.max_scroll);
    const std::size_t visible = state.catalog_rows.size() > first
                                     ? std::min(scroll_info.visible_rows, state.catalog_rows.size() - first)
                                     : 0;
    draw_text(target, brush, section_format, L"DNS CATALOG",
              D2D1::RectF(catalog_left, catalog_top + 8.0f, catalog_right - 160.0f, catalog_top + 25.0f),
              kTextSecondary);
    const std::wstring count_text = std::to_wstring(state.catalog_rows.size()) + L" entries";
    draw_text(target, brush, small_right, count_text,
              D2D1::RectF(catalog_right - 172.0f, catalog_top + 8.0f, catalog_right - 88.0f,
                          catalog_top + 25.0f),
              kTextMuted);
    draw_button(target, brush, button_format, page.copy_button, L"Copy",
                controls_enabled && has_catalog_selection, hot == DashboardControl::DnsCatalogCopy,
                pressed == DashboardControl::DnsCatalogCopy, kCardBgDark, kBorder, kBluePressed);
    for (std::size_t i = 0; i < page.category_buttons.size(); ++i) {
        const auto filter = static_cast<DnsCatalogFilter>(i);
        const bool selected = state.category_filter == filter;
        draw_button(target, brush, button_format, page.category_buttons[i], dns_filter_label(filter),
                    controls_enabled, false, false, selected ? kBlue : kCardBgDark,
                    selected ? kBlueHover : kBorder, kBluePressed);
    }
    for (std::size_t i = 0; i < page.protocol_buttons.size(); ++i) {
        const auto filter = static_cast<DnsProtocolFilter>(i);
        const bool selected = state.protocol_filter == filter;
        draw_button(target, brush, button_format, page.protocol_buttons[i],
                    dns_protocol_filter_label(filter), controls_enabled, false, false,
                    selected ? kBlue : kCardBgDark, selected ? kBlueHover : kBorder, kBluePressed);
    }
    draw_input(target, brush, input_format, page.search_field, state.search,
               L"Search server name or address", state.search_focus, controls_enabled);
    if (!state.search.empty()) {
        draw_button(target, brush, button_format, page.search_clear, L"Clear", controls_enabled,
                    hot == DashboardControl::DnsSearchClear, pressed == DashboardControl::DnsSearchClear,
                    kCardBgDark, kBorder, kBluePressed);
    }

    if (state.catalog_rows.empty()) {
        draw_empty_state(target, brush, small_bold_left, wrap_format, page.catalog_viewport,
                         L"No DNS entries match",
                         L"Change the filters, search, or add a custom DNS entry.");
    } else {
        for (std::size_t row = 0; row < visible; ++row) {
            const auto& entry = state.catalog_rows[first + row];
            const D2D1_RECT_F rect = page.catalog_rows[row];
            const bool selected = entry.id == state.selected_catalog_id ||
                                  (!state.ipv4_selection.entry_id.empty() &&
                                   entry.id == state.ipv4_selection.entry_id) ||
                                  (!state.ipv6_selection.entry_id.empty() &&
                                   entry.id == state.ipv6_selection.entry_id);
            brush->SetColor(color(selected ? lerp_color(kCardBg, kBlue, 0.16f) : kCardBgDark));
            target->FillRoundedRectangle(D2D1::RoundedRect(rect, 6.0f, 6.0f), brush);
            brush->SetColor(color(selected ? kBlue : pal().divider));
            target->DrawRoundedRectangle(D2D1::RoundedRect(rect, 6.0f, 6.0f), brush, 1.0f);
            draw_text(target, brush, small_bold_left, entry.name,
                      D2D1::RectF(rect.left + 10.0f, rect.top + 4.0f, rect.left + 190.0f,
                                  rect.top + 22.0f),
                      kText);
            std::wstring addresses = entry.primary;
            if (!entry.secondary.empty()) addresses += L" / " + entry.secondary;
            draw_text(target, brush, small_left, addresses,
                      D2D1::RectF(rect.left + 198.0f, rect.top + 4.0f,
                                  page.catalog_test_buttons[row].left - 6.0f, rect.top + 22.0f),
                      kTextSecondary);
            const bool can_test = controls_enabled && !state.flush_busy &&
                                  !dns_benchmark_row_targets(entry).targets.empty();
            draw_button(target, brush, button_format, page.catalog_test_buttons[row], L"Test", can_test,
                        hot == DashboardControl::DnsCatalogTest && hot_index == first + row,
                        pressed == DashboardControl::DnsCatalogTest && pressed_index == first + row,
                        kCardBgDark, kBorder, kBluePressed);
            const bool can_apply = controls_enabled && !state.flush_busy && dns_has_adapter(state);
            draw_button(target, brush, button_format, page.catalog_apply_buttons[row], L"Apply DNS",
                        can_apply,
                        hot == DashboardControl::DnsCatalogApply && hot_index == first + row,
                        pressed == DashboardControl::DnsCatalogApply && pressed_index == first + row,
                        kCardBgDark, kBorder, kBluePressed);
            std::wstring meta = entry.protocol + L" \u00B7 " + entry.category;
            if (entry.built_in) {
                meta += entry.overridden ? L" \u00B7 built-in (edited) \u00B7 unverified"
                                         : L" \u00B7 unverified";
            } else {
                meta += L" \u00B7 custom";
            }
            if (entry.warning) meta += L" \u00B7 PRIVATE / NON-GLOBAL";
            draw_text(target, brush, small_left, meta,
                      D2D1::RectF(rect.left + 10.0f, rect.top + 25.0f,
                                  page.catalog_test_buttons[row].left - 6.0f, rect.bottom - 2.0f),
                      entry.warning ? kOrange : kTextMuted);
        }
        brush->SetColor(color(pal().divider));
        target->FillRoundedRectangle(D2D1::RoundedRect(scroll_info.track, 3.0f, 3.0f), brush);
        brush->SetColor(color(scroll_info.max_scroll > 0 ? pal().text_muted : pal().border));
        target->FillRoundedRectangle(D2D1::RoundedRect(scroll_info.thumb, 3.0f, 3.0f), brush);
    }

    // Adapter dropdown overlay.
    if (state.adapter_dropdown_open) {
        draw_card(target, brush, page.adapter_dropdown, kCardBg, kBorder, 8.0f);
        const std::size_t total = state.adapters.size();
        const std::size_t offset =
            total > 0 ? std::min(state.adapter_dropdown_offset, total - 1) : 0;
        const std::size_t visible_adapters =
            total > offset ? std::min(kDnsAdapterDropdownRows, total - offset) : 0;
        for (std::size_t row = 0; row < visible_adapters; ++row) {
            const auto& adapter = state.adapters[offset + row];
            const D2D1_RECT_F rect = page.adapter_rows[row];
            const bool selected = adapter.guid == state.selected_adapter_guid;
            brush->SetColor(color(selected ? lerp_color(kCardBg, kBlue, 0.16f) : kCardBgDark));
            target->FillRoundedRectangle(D2D1::RoundedRect(rect, 5.0f, 5.0f), brush);
            std::wstring label = adapter.name.empty() ? adapter.guid_text : adapter.name;
            if (!adapter.status.empty()) label += L" \u00B7 " + adapter.status;
            draw_text(target, brush, small_left, label,
                      D2D1::RectF(rect.left + 8.0f, rect.top + 2.0f, rect.right - 6.0f,
                                  rect.bottom - 2.0f),
                      selected ? kText : kTextSecondary);
        }
        draw_button(target, brush, button_format, page.adapter_list_prev, L"Prev",
                    offset > 0, hot == DashboardControl::DnsAdapterListPrev,
                    pressed == DashboardControl::DnsAdapterListPrev, kCardBgDark, kBorder,
                    kBluePressed);
        draw_button(target, brush, button_format, page.adapter_list_next, L"Next",
                    offset + kDnsAdapterDropdownRows < total,
                    hot == DashboardControl::DnsAdapterListNext,
                    pressed == DashboardControl::DnsAdapterListNext, kCardBgDark, kBorder,
                    kBluePressed);
    }

    // Explicit confirmation overlay for DNS changes.
    if (state.confirmation.active) {
        brush->SetColor(D2D1::ColorF(0x000000, 0.45f));
        target->FillRectangle(D2D1::RectF(nav_sidebar_width(), kStatusTop, target->GetSize().width,
                                          target->GetSize().height),
                              brush);
        draw_card(target, brush, page.confirmation_card, kCardBg, pal().focus_ring, 12.0f);
        const float left = page.confirmation_card.left + 20.0f;
        const float right = page.confirmation_card.right - 20.0f;
        draw_text(target, brush, section_format,
                  state.confirmation.restore ? L"CONFIRM DNS RESTORE" : L"CONFIRM DNS CHANGE",
                  D2D1::RectF(left, page.confirmation_card.top + 14.0f, right,
                              page.confirmation_card.top + 34.0f),
                  kTextSecondary);
        const auto& confirm = state.confirmation;
        draw_text(target, brush, small_bold_left, L"Adapter: " + confirm.adapter_name,
                  D2D1::RectF(left, page.confirmation_card.top + 40.0f, right,
                              page.confirmation_card.top + 58.0f),
                  kText);
        if (!confirm.provider.empty()) {
            draw_text(target, brush, small_left, L"Provider: " + confirm.provider,
                      D2D1::RectF(left, page.confirmation_card.top + 62.0f, right,
                                  page.confirmation_card.top + 80.0f),
                      kTextSecondary);
        }
        const float line = confirm.provider.empty() ? 62.0f : 84.0f;
        draw_text(target, brush, small_left, L"Protocol: " + confirm.protocols,
                  D2D1::RectF(left, page.confirmation_card.top + line, right,
                              page.confirmation_card.top + line + 18.0f),
                  kTextSecondary);
        draw_text(target, brush, small_left, L"New DNS: " + confirm.new_servers,
                  D2D1::RectF(left, page.confirmation_card.top + line + 22.0f, right,
                              page.confirmation_card.top + line + 40.0f),
                  kText);
        draw_text(target, brush, small_left, L"Previous DNS: " + confirm.previous_servers,
                  D2D1::RectF(left, page.confirmation_card.top + line + 44.0f, right,
                              page.confirmation_card.top + line + 62.0f),
                  kTextSecondary);
        std::wstring note =
            L"Changes only " + confirm.protocols + L" DNS on this adapter to " +
            confirm.new_servers + L". Other protocols and adapter settings are not changed.";
        UINT32 note_color = kTextMuted;
        if (!confirm.warning.empty()) {
            note += L" " + confirm.warning;
            note_color = kOrange;
        }
        draw_text(target, brush, wrap_format, note,
                  D2D1::RectF(left, page.confirmation_card.top + line + 66.0f, right,
                              page.confirmation_card.bottom - 56.0f),
                  note_color);
        draw_button(target, brush, button_format, page.confirm_cancel_button, L"Cancel", true,
                    hot == DashboardControl::DnsConfirmCancel,
                    pressed == DashboardControl::DnsConfirmCancel, kCardBgDark, kBorder,
                    kBluePressed);
        draw_button(target, brush, button_format, page.confirm_apply_button,
                    state.confirmation.restore ? L"Confirm Restore" : L"Confirm Apply", true,
                    hot == DashboardControl::DnsConfirmApply,
                    pressed == DashboardControl::DnsConfirmApply, kRed, kRedHover, kRedPressed);
    }

    // Custom entry form overlay.
    if (state.form.open) {
        brush->SetColor(D2D1::ColorF(0x000000, 0.45f));
        target->FillRectangle(D2D1::RectF(nav_sidebar_width(), kStatusTop, target->GetSize().width,
                                          target->GetSize().height),
                              brush);
        draw_card(target, brush, page.form_card, kCardBg, pal().focus_ring, 12.0f);
        const float left = page.form_card.left + 20.0f;
        const float right = page.form_card.right - 20.0f;
        draw_text(target, brush, section_format,
                  state.form.editing ? L"EDIT DNS ENTRY" : L"ADD DNS ENTRY",
                  D2D1::RectF(left, page.form_card.top + 14.0f, right, page.form_card.top + 34.0f),
                  kTextSecondary);
        draw_text(target, brush, small_bold_left, L"NAME",
                  D2D1::RectF(left, page.form_name_field.top - 18.0f, right,
                              page.form_name_field.top - 2.0f),
                  kTextMuted);
        draw_input(target, brush, input_format, page.form_name_field, state.form.name,
                   L"e.g. Office DNS", state.form.focus == 1, true);
        draw_text(target, brush, small_bold_left, L"PRIMARY DNS ADDRESS",
                  D2D1::RectF(left, page.form_primary_field.top - 18.0f, right,
                              page.form_primary_field.top - 2.0f),
                  kTextMuted);
        draw_input(target, brush, input_format, page.form_primary_field, state.form.primary,
                   state.form.protocol == DnsProtocol::Ipv6 ? L"e.g. 2001:4860:4860::8888"
                                                             : L"e.g. 1.1.1.1",
                   state.form.focus == 2, true);
        draw_text(target, brush, small_bold_left, L"SECONDARY DNS ADDRESS (OPTIONAL)",
                  D2D1::RectF(left, page.form_secondary_field.top - 18.0f, right,
                              page.form_secondary_field.top - 2.0f),
                  kTextMuted);
        draw_input(target, brush, input_format, page.form_secondary_field, state.form.secondary,
                   L"Leave empty for one address", state.form.focus == 3, true);
        draw_button(target, brush, button_format, page.form_protocol_ipv4, L"IPv4", true,
                    hot == DashboardControl::DnsFormProtocolIpv4,
                    pressed == DashboardControl::DnsFormProtocolIpv4,
                    state.form.protocol == DnsProtocol::Ipv4 ? kBlue : kCardBgDark,
                    state.form.protocol == DnsProtocol::Ipv4 ? kBlueHover : kBorder, kBluePressed);
        draw_button(target, brush, button_format, page.form_protocol_ipv6, L"IPv6", true,
                    hot == DashboardControl::DnsFormProtocolIpv6,
                    pressed == DashboardControl::DnsFormProtocolIpv6,
                    state.form.protocol == DnsProtocol::Ipv6 ? kBlue : kCardBgDark,
                    state.form.protocol == DnsProtocol::Ipv6 ? kBlueHover : kBorder, kBluePressed);
        if (!state.form.error.empty()) {
            draw_text(target, brush, wrap_format, state.form.error,
                      D2D1::RectF(left, page.form_protocol_ipv4.bottom + 8.0f,
                                  page.form_cancel_button.left - 10.0f,
                                  page.form_card.bottom - 56.0f),
                      pal().danger_text);
        }
        draw_button(target, brush, button_format, page.form_cancel_button, L"Cancel", true,
                    hot == DashboardControl::DnsFormCancel, pressed == DashboardControl::DnsFormCancel,
                    kCardBgDark, kBorder, kBluePressed);
        draw_button(target, brush, button_format, page.form_save_button,
                    state.form.editing ? L"Save Changes" : L"Add DNS Entry", true,
                    hot == DashboardControl::DnsFormSave, pressed == DashboardControl::DnsFormSave,
                    kBlue, kBlueHover, kBluePressed);
    }
}

DashboardHit dns_benchmark_hit_test(float x_dip, float y_dip, const DnsPageLayout& page,
                                      const DnsUiState& state) noexcept {
    const auto& benchmark = state.benchmark;
    auto inside = [&](const D2D1_RECT_F& rect) {
        return x_dip >= rect.left && x_dip <= rect.right && y_dip >= rect.top && y_dip <= rect.bottom;
    };
    auto hit = [](DashboardControl control, std::size_t index = 0) {
        return DashboardHit{control, index};
    };
    const bool editable = !benchmark.running && !benchmark.stopping;
    const bool selected_available = benchmark.selected_target_available;
    const bool individual_available =
        benchmark.has_individual_selection && !benchmark.individual_targets.empty();
    if (inside(page.benchmark_advanced_toggle)) {
        return hit(DashboardControl::DnsBenchmarkAdvancedToggle);
    }
    if (editable) {
        if (benchmark.advanced_open) {
            if (benchmark.dns_queries_per_server > dns_benchmark_min_queries_per_server &&
                inside(page.benchmark_queries_down)) {
                return hit(DashboardControl::DnsBenchmarkQueriesDown);
            }
            if (benchmark.dns_queries_per_server < dns_benchmark_max_queries_per_server &&
                inside(page.benchmark_queries_up)) {
                return hit(DashboardControl::DnsBenchmarkQueriesUp);
            }
            if (benchmark.icmp_probes_per_server > dns_benchmark_min_icmp_probes_per_server &&
                inside(page.benchmark_icmp_probes_down)) {
                return hit(DashboardControl::DnsBenchmarkIcmpProbesDown);
            }
            if (benchmark.icmp_probes_per_server < dns_benchmark_max_icmp_probes_per_server &&
                inside(page.benchmark_icmp_probes_up)) {
                return hit(DashboardControl::DnsBenchmarkIcmpProbesUp);
            }
            if (benchmark.concurrency > dns_benchmark_min_concurrency &&
                inside(page.benchmark_concurrency_down)) {
                return hit(DashboardControl::DnsBenchmarkConcurrencyDown);
            }
            if (benchmark.concurrency < dns_benchmark_max_concurrency &&
                inside(page.benchmark_concurrency_up)) {
                return hit(DashboardControl::DnsBenchmarkConcurrencyUp);
            }
            if (inside(page.benchmark_query_field)) return hit(DashboardControl::DnsBenchmarkQueryField);
            if (inside(page.benchmark_udp_toggle)) return hit(DashboardControl::DnsBenchmarkUdpToggle);
            if (inside(page.benchmark_tcp_toggle)) return hit(DashboardControl::DnsBenchmarkTcpToggle);
            if (inside(page.benchmark_icmp_toggle)) return hit(DashboardControl::DnsBenchmarkIcmpToggle);
        }
        if (benchmark.catalog_available && inside(page.benchmark_test_all_button)) {
            return hit(DashboardControl::DnsBenchmarkTestAll);
        }
        if (selected_available && inside(page.benchmark_test_selected_button)) {
            return hit(DashboardControl::DnsBenchmarkTestSelected);
        }
        if (individual_available && inside(page.benchmark_test_individual_button)) {
            return hit(DashboardControl::DnsBenchmarkTestIndividual);
        }
    }
    if (benchmark.running && !benchmark.stopping && inside(page.benchmark_cancel_button)) {
        return hit(DashboardControl::DnsBenchmarkCancel);
    }
    if (inside(page.benchmark_close_button)) return hit(DashboardControl::DnsBenchmarkClose);
    const DnsScrollInfo scroll = dns_benchmark_scroll_info_from_layout(page, state);
    if (scroll.max_scroll > 0) {
        if (benchmark.result_scroll > 0 && inside(page.benchmark_results_prev_button)) {
            return hit(DashboardControl::DnsBenchmarkResultsPrev);
        }
        if (benchmark.result_scroll < scroll.max_scroll && inside(page.benchmark_results_next_button)) {
            return hit(DashboardControl::DnsBenchmarkResultsNext);
        }
        if (inside(scroll.track)) return hit(DashboardControl::DnsBenchmarkResultsScrollbar);
    }
    return DashboardHit{};
}

DashboardHit dns_hit_test(float x_dip, float y_dip, const DnsPageLayout& page,
                          const DnsUiState& state) noexcept {
    auto inside = [&](const D2D1_RECT_F& rect) {
        return x_dip >= rect.left && x_dip <= rect.right && y_dip >= rect.top && y_dip <= rect.bottom;
    };
    auto hit = [](DashboardControl control, std::size_t index = 0) {
        return DashboardHit{control, index};
    };
    if (state.confirmation.active) {
        if (inside(page.confirm_apply_button)) return hit(DashboardControl::DnsConfirmApply);
        if (inside(page.confirm_cancel_button)) return hit(DashboardControl::DnsConfirmCancel);
        return DashboardHit{};
    }
    if (state.benchmark.open) return dns_benchmark_hit_test(x_dip, y_dip, page, state);
    if (state.form.open) {
        if (inside(page.form_name_field)) return hit(DashboardControl::DnsFormName);
        if (inside(page.form_primary_field)) return hit(DashboardControl::DnsFormPrimary);
        if (inside(page.form_secondary_field)) return hit(DashboardControl::DnsFormSecondary);
        if (inside(page.form_protocol_ipv4)) return hit(DashboardControl::DnsFormProtocolIpv4);
        if (inside(page.form_protocol_ipv6)) return hit(DashboardControl::DnsFormProtocolIpv6);
        if (inside(page.form_save_button)) return hit(DashboardControl::DnsFormSave);
        if (inside(page.form_cancel_button)) return hit(DashboardControl::DnsFormCancel);
        return DashboardHit{};
    }
    const bool controls_enabled = !state.operation_busy;
    if (state.adapter_dropdown_open) {
        const std::size_t total = state.adapters.size();
        const std::size_t offset =
            total > 0 ? std::min(state.adapter_dropdown_offset, total - 1) : 0;
        const std::size_t visible =
            total > offset ? std::min(kDnsAdapterDropdownRows, total - offset) : 0;
        for (std::size_t row = 0; row < visible; ++row) {
            if (inside(page.adapter_rows[row])) return hit(DashboardControl::DnsAdapterRow, offset + row);
        }
        if (offset > 0 && inside(page.adapter_list_prev)) return hit(DashboardControl::DnsAdapterListPrev);
        if (offset + kDnsAdapterDropdownRows < total && inside(page.adapter_list_next)) {
            return hit(DashboardControl::DnsAdapterListNext);
        }
    }
    if (!controls_enabled) return DashboardHit{};
    if (!state.flush_busy && inside(page.benchmark_button)) return hit(DashboardControl::DnsBenchmarkOpen);
    if (inside(page.refresh_button) && !state.adapters_loading) return hit(DashboardControl::DnsRefreshAdapters);
    if (inside(page.restore_button) && dns_has_adapter(state) &&
        (state.has_rollback_ipv4 || state.has_rollback_ipv6)) {
        return hit(DashboardControl::DnsRestorePrevious);
    }
    if (inside(page.flush_button) && !state.flush_busy) return hit(DashboardControl::DnsFlush);
    if (inside(page.restore_builtins_button)) return hit(DashboardControl::DnsCatalogRestoreBuiltins);
    if (inside(page.adapter_selector) && !state.adapters.empty()) return hit(DashboardControl::DnsAdapterSelector);
    const std::array<DashboardControl, 5> filters{
        DashboardControl::DnsCatalogFilter, DashboardControl::DnsCatalogFilter,
        DashboardControl::DnsCatalogFilter, DashboardControl::DnsCatalogFilter,
        DashboardControl::DnsCatalogFilter};
    for (std::size_t i = 0; i < filters.size(); ++i) {
        if (inside(page.category_buttons[i])) return hit(DashboardControl::DnsCatalogFilter, i);
    }
    for (std::size_t i = 0; i < 3; ++i) {
        if (inside(page.protocol_buttons[i])) return hit(DashboardControl::DnsProtocolFilter, i);
    }
    if (inside(page.search_field)) return hit(DashboardControl::DnsSearchField);
    if (!state.search.empty() && inside(page.search_clear)) return hit(DashboardControl::DnsSearchClear);
    if (!state.selected_catalog_id.empty() && inside(page.copy_button)) {
        return hit(DashboardControl::DnsCatalogCopy);
    }
    const DnsScrollInfo scroll_info = dns_scroll_info_from_layout(page, state);
    if (scroll_info.max_scroll > 0 && inside(scroll_info.track)) {
        return hit(DashboardControl::DnsCatalogScrollbar);
    }
    const std::size_t first = std::min(state.catalog_scroll, scroll_info.max_scroll);
    const std::size_t visible = state.catalog_rows.size() > first
                                     ? std::min(scroll_info.visible_rows, state.catalog_rows.size() - first)
                                     : 0;
    for (std::size_t row = 0; row < visible; ++row) {
        if (!state.flush_busy && !dns_benchmark_row_targets(state.catalog_rows[first + row]).targets.empty() &&
            inside(page.catalog_test_buttons[row])) {
            return hit(DashboardControl::DnsCatalogTest, first + row);
        }
        if (!state.flush_busy && dns_has_adapter(state) && inside(page.catalog_apply_buttons[row])) {
            return hit(DashboardControl::DnsCatalogApply, first + row);
        }
        if (inside(page.catalog_rows[row])) return hit(DashboardControl::DnsCatalogRow, first + row);
    }
    if (inside(page.add_button)) return hit(DashboardControl::DnsCatalogAdd);
    if (!state.selected_catalog_id.empty() && inside(page.edit_button)) return hit(DashboardControl::DnsCatalogEdit);
    if (!state.selected_catalog_id.empty() && inside(page.delete_button)) return hit(DashboardControl::DnsCatalogDelete);
    const bool adapter_ready = dns_has_adapter(state);
    if (adapter_ready && inside(page.ipv4_auto_button)) return hit(DashboardControl::DnsIpv4Automatic);
    if (adapter_ready && dns_selection_ready(state.ipv4_selection) && inside(page.ipv4_apply_button)) {
        return hit(DashboardControl::DnsIpv4Apply);
    }
    if (adapter_ready && inside(page.ipv6_auto_button)) return hit(DashboardControl::DnsIpv6Automatic);
    if (adapter_ready && dns_selection_ready(state.ipv6_selection) && inside(page.ipv6_apply_button)) {
        return hit(DashboardControl::DnsIpv6Apply);
    }
    if (adapter_ready && dns_selection_ready(state.ipv4_selection) &&
        dns_selection_ready(state.ipv6_selection) && inside(page.apply_both_button)) {
        return hit(DashboardControl::DnsApplyBoth);
    }
    return DashboardHit{};
}

std::vector<DashboardHit> dns_benchmark_focusable_controls(const DnsPageLayout& page,
                                                             const DnsUiState& state) {
    std::vector<DashboardHit> controls;
    auto add = [&](DashboardControl control) { controls.push_back(DashboardHit{control, 0}); };
    const auto& benchmark = state.benchmark;
    const bool editable = !benchmark.running && !benchmark.stopping;
    const bool selected_available = benchmark.selected_target_available;
    const bool individual_available =
        benchmark.has_individual_selection && !benchmark.individual_targets.empty();
    if (editable) {
        if (benchmark.advanced_open) {
            if (benchmark.dns_queries_per_server > dns_benchmark_min_queries_per_server) {
                add(DashboardControl::DnsBenchmarkQueriesDown);
            }
            if (benchmark.dns_queries_per_server < dns_benchmark_max_queries_per_server) {
                add(DashboardControl::DnsBenchmarkQueriesUp);
            }
            if (benchmark.icmp_probes_per_server > dns_benchmark_min_icmp_probes_per_server) {
                add(DashboardControl::DnsBenchmarkIcmpProbesDown);
            }
            if (benchmark.icmp_probes_per_server < dns_benchmark_max_icmp_probes_per_server) {
                add(DashboardControl::DnsBenchmarkIcmpProbesUp);
            }
            if (benchmark.concurrency > dns_benchmark_min_concurrency) {
                add(DashboardControl::DnsBenchmarkConcurrencyDown);
            }
            if (benchmark.concurrency < dns_benchmark_max_concurrency) {
                add(DashboardControl::DnsBenchmarkConcurrencyUp);
            }
            add(DashboardControl::DnsBenchmarkQueryField);
            add(DashboardControl::DnsBenchmarkUdpToggle);
            add(DashboardControl::DnsBenchmarkTcpToggle);
            add(DashboardControl::DnsBenchmarkIcmpToggle);
        }
        if (benchmark.catalog_available) add(DashboardControl::DnsBenchmarkTestAll);
        if (selected_available) add(DashboardControl::DnsBenchmarkTestSelected);
        if (individual_available) add(DashboardControl::DnsBenchmarkTestIndividual);
    }
    if (benchmark.running && !benchmark.stopping) add(DashboardControl::DnsBenchmarkCancel);
    add(DashboardControl::DnsBenchmarkAdvancedToggle);
    add(DashboardControl::DnsBenchmarkClose);
    const DnsScrollInfo scroll = dns_benchmark_scroll_info_from_layout(page, state);
    if (scroll.max_scroll > 0) {
        if (benchmark.result_scroll > 0) add(DashboardControl::DnsBenchmarkResultsPrev);
        if (benchmark.result_scroll < scroll.max_scroll) add(DashboardControl::DnsBenchmarkResultsNext);
        add(DashboardControl::DnsBenchmarkResultsScrollbar);
    }
    return controls;
}

std::vector<DashboardHit> dns_focusable_controls(const DnsPageLayout& page,
                                                 const DnsUiState& state) {
    std::vector<DashboardHit> controls;
    auto add = [&](DashboardControl control, std::size_t index = 0) {
        controls.push_back(DashboardHit{control, index});
    };
    if (state.confirmation.active) {
        add(DashboardControl::DnsConfirmApply);
        add(DashboardControl::DnsConfirmCancel);
        return controls;
    }
    if (state.benchmark.open) return dns_benchmark_focusable_controls(page, state);
    if (state.form.open) {
        add(DashboardControl::DnsFormName);
        add(DashboardControl::DnsFormPrimary);
        add(DashboardControl::DnsFormSecondary);
        add(DashboardControl::DnsFormProtocolIpv4);
        add(DashboardControl::DnsFormProtocolIpv6);
        add(DashboardControl::DnsFormSave);
        add(DashboardControl::DnsFormCancel);
        return controls;
    }
    const bool enabled = !state.operation_busy;
    if (!enabled) return controls;
    if (!state.flush_busy) add(DashboardControl::DnsBenchmarkOpen);
    add(DashboardControl::DnsRefreshAdapters);
    if (dns_has_adapter(state) && (state.has_rollback_ipv4 || state.has_rollback_ipv6)) {
        add(DashboardControl::DnsRestorePrevious);
    }
    if (!state.flush_busy) add(DashboardControl::DnsFlush);
    add(DashboardControl::DnsCatalogRestoreBuiltins);
    if (!state.adapters.empty()) add(DashboardControl::DnsAdapterSelector);
    if (state.adapter_dropdown_open) {
        const std::size_t total = state.adapters.size();
        const std::size_t offset =
            total > 0 ? std::min(state.adapter_dropdown_offset, total - 1) : 0;
        const std::size_t visible =
            total > offset ? std::min(kDnsAdapterDropdownRows, total - offset) : 0;
        for (std::size_t row = 0; row < visible; ++row) {
            add(DashboardControl::DnsAdapterRow, offset + row);
        }
        if (offset > 0) add(DashboardControl::DnsAdapterListPrev);
        if (offset + kDnsAdapterDropdownRows < total) add(DashboardControl::DnsAdapterListNext);
    }
    for (std::size_t i = 0; i < 5; ++i) add(DashboardControl::DnsCatalogFilter, i);
    for (std::size_t i = 0; i < 3; ++i) add(DashboardControl::DnsProtocolFilter, i);
    add(DashboardControl::DnsSearchField);
    if (!state.search.empty()) add(DashboardControl::DnsSearchClear);
    if (!state.selected_catalog_id.empty()) add(DashboardControl::DnsCatalogCopy);
    const DnsScrollInfo scroll_info = dns_scroll_info_from_layout(page, state);
    if (scroll_info.max_scroll > 0) add(DashboardControl::DnsCatalogScrollbar);
    const std::size_t first = std::min(state.catalog_scroll, scroll_info.max_scroll);
    const std::size_t visible = state.catalog_rows.size() > first
                                     ? std::min(scroll_info.visible_rows, state.catalog_rows.size() - first)
                                     : 0;
    for (std::size_t row = 0; row < visible; ++row) {
        add(DashboardControl::DnsCatalogRow, first + row);
        if (!state.flush_busy && !dns_benchmark_row_targets(state.catalog_rows[first + row]).targets.empty()) {
            add(DashboardControl::DnsCatalogTest, first + row);
        }
        if (!state.flush_busy && dns_has_adapter(state)) {
            add(DashboardControl::DnsCatalogApply, first + row);
        }
    }
    add(DashboardControl::DnsCatalogAdd);
    if (!state.selected_catalog_id.empty()) {
        add(DashboardControl::DnsCatalogEdit);
        add(DashboardControl::DnsCatalogDelete);
    }
    const bool adapter_ready = dns_has_adapter(state);
    if (adapter_ready) {
        add(DashboardControl::DnsIpv4Automatic);
        if (dns_selection_ready(state.ipv4_selection)) add(DashboardControl::DnsIpv4Apply);
        add(DashboardControl::DnsIpv6Automatic);
        if (dns_selection_ready(state.ipv6_selection)) add(DashboardControl::DnsIpv6Apply);
        if (dns_selection_ready(state.ipv4_selection) && dns_selection_ready(state.ipv6_selection)) {
            add(DashboardControl::DnsApplyBoth);
        }
    }
    (void)page;
    return controls;
}

std::optional<D2D1_RECT_F> dns_control_focus_rect(DashboardControl control, std::size_t index,
                                                  const DnsPageLayout& page,
                                                  const DnsUiState& state) noexcept {
    const bool benchmark_panel_control = control >= DashboardControl::DnsBenchmarkQueriesDown &&
                                         control <= DashboardControl::DnsBenchmarkResultsScrollbar;
    if (state.benchmark.open && !benchmark_panel_control) return std::nullopt;
    if (!state.benchmark.open && benchmark_panel_control) return std::nullopt;
    const bool benchmark_advanced_control =
        control >= DashboardControl::DnsBenchmarkQueriesDown &&
        control <= DashboardControl::DnsBenchmarkIcmpToggle;
    if (benchmark_advanced_control && !state.benchmark.advanced_open) return std::nullopt;
    switch (control) {
    case DashboardControl::DnsBenchmarkOpen: return page.benchmark_button;
    case DashboardControl::DnsCatalogTest: {
        const DnsScrollInfo scroll = dns_scroll_info_from_layout(page, state);
        const std::size_t first = std::min(state.catalog_scroll, scroll.max_scroll);
        if (index >= first && index - first < scroll.visible_rows &&
            index - first < page.catalog_test_buttons.size()) {
            return page.catalog_test_buttons[index - first];
        }
        return std::nullopt;
    }
    case DashboardControl::DnsCatalogApply: {
        const DnsScrollInfo scroll = dns_scroll_info_from_layout(page, state);
        const std::size_t first = std::min(state.catalog_scroll, scroll.max_scroll);
        if (index >= first && index - first < scroll.visible_rows &&
            index - first < page.catalog_apply_buttons.size()) {
            return page.catalog_apply_buttons[index - first];
        }
        return std::nullopt;
    }
    case DashboardControl::DnsBenchmarkQueriesDown:
        return page.benchmark_queries_down;
    case DashboardControl::DnsBenchmarkQueriesUp:
        return page.benchmark_queries_up;
    case DashboardControl::DnsBenchmarkIcmpProbesDown:
        return page.benchmark_icmp_probes_down;
    case DashboardControl::DnsBenchmarkIcmpProbesUp:
        return page.benchmark_icmp_probes_up;
    case DashboardControl::DnsBenchmarkConcurrencyDown:
        return page.benchmark_concurrency_down;
    case DashboardControl::DnsBenchmarkConcurrencyUp:
        return page.benchmark_concurrency_up;
    case DashboardControl::DnsBenchmarkQueryField:
        return page.benchmark_query_field;
    case DashboardControl::DnsBenchmarkUdpToggle:
        return page.benchmark_udp_toggle;
    case DashboardControl::DnsBenchmarkTcpToggle:
        return page.benchmark_tcp_toggle;
    case DashboardControl::DnsBenchmarkIcmpToggle:
        return page.benchmark_icmp_toggle;
    case DashboardControl::DnsBenchmarkTestAll:
        return page.benchmark_test_all_button;
    case DashboardControl::DnsBenchmarkTestSelected:
        return page.benchmark_test_selected_button;
    case DashboardControl::DnsBenchmarkTestIndividual:
        return page.benchmark_test_individual_button;
    case DashboardControl::DnsBenchmarkAdvancedToggle:
        return page.benchmark_advanced_toggle;
    case DashboardControl::DnsBenchmarkCancel:
        return page.benchmark_cancel_button;
    case DashboardControl::DnsBenchmarkClose:
        return page.benchmark_close_button;
    case DashboardControl::DnsBenchmarkResultsPrev:
        return page.benchmark_results_prev_button;
    case DashboardControl::DnsBenchmarkResultsNext:
        return page.benchmark_results_next_button;
    case DashboardControl::DnsBenchmarkResultsScrollbar:
        return page.benchmark_results_scrollbar_track;
    case DashboardControl::DnsAdapterSelector: return page.adapter_selector;
    case DashboardControl::DnsAdapterRow: {
        const std::size_t total = state.adapters.size();
        const std::size_t offset =
            total > 0 ? std::min(state.adapter_dropdown_offset, total - 1) : 0;
        if (index >= offset && index < offset + kDnsAdapterDropdownRows &&
            index - offset < page.adapter_rows.size()) {
            return page.adapter_rows[index - offset];
        }
        return std::nullopt;
    }
    case DashboardControl::DnsAdapterListPrev: return page.adapter_list_prev;
    case DashboardControl::DnsAdapterListNext: return page.adapter_list_next;
    case DashboardControl::DnsRefreshAdapters: return page.refresh_button;
    case DashboardControl::DnsRestorePrevious: return page.restore_button;
    case DashboardControl::DnsFlush: return page.flush_button;
    case DashboardControl::DnsCatalogFilter:
        return index < page.category_buttons.size()
                   ? std::optional<D2D1_RECT_F>(page.category_buttons[index])
                   : std::nullopt;
    case DashboardControl::DnsProtocolFilter:
        return index < page.protocol_buttons.size()
                   ? std::optional<D2D1_RECT_F>(page.protocol_buttons[index])
                   : std::nullopt;
    case DashboardControl::DnsSearchField: return page.search_field;
    case DashboardControl::DnsSearchClear: return page.search_clear;
    case DashboardControl::DnsCatalogCopy: return page.copy_button;
    case DashboardControl::DnsCatalogScrollbar: return page.catalog_scrollbar_track;
    case DashboardControl::DnsCatalogRow: {
        const DnsScrollInfo scroll_info = dns_scroll_info_from_layout(page, state);
        const std::size_t first = std::min(state.catalog_scroll, scroll_info.max_scroll);
        if (index >= first && index - first < scroll_info.visible_rows) {
            return page.catalog_rows[index - first];
        }
        return std::nullopt;
    }
    case DashboardControl::DnsCatalogAdd: return page.add_button;
    case DashboardControl::DnsCatalogEdit: return page.edit_button;
    case DashboardControl::DnsCatalogDelete: return page.delete_button;
    case DashboardControl::DnsCatalogRestoreBuiltins: return page.restore_builtins_button;
    case DashboardControl::DnsIpv4Automatic: return page.ipv4_auto_button;
    case DashboardControl::DnsIpv4Apply: return page.ipv4_apply_button;
    case DashboardControl::DnsIpv6Automatic: return page.ipv6_auto_button;
    case DashboardControl::DnsIpv6Apply: return page.ipv6_apply_button;
    case DashboardControl::DnsApplyBoth: return page.apply_both_button;
    case DashboardControl::DnsConfirmApply: return page.confirm_apply_button;
    case DashboardControl::DnsConfirmCancel: return page.confirm_cancel_button;
    case DashboardControl::DnsFormName: return page.form_name_field;
    case DashboardControl::DnsFormPrimary: return page.form_primary_field;
    case DashboardControl::DnsFormSecondary: return page.form_secondary_field;
    case DashboardControl::DnsFormProtocolIpv4: return page.form_protocol_ipv4;
    case DashboardControl::DnsFormProtocolIpv6: return page.form_protocol_ipv6;
    case DashboardControl::DnsFormSave: return page.form_save_button;
    case DashboardControl::DnsFormCancel: return page.form_cancel_button;
    default: return std::nullopt;
    }
}

std::optional<D2D1_RECT_F> control_focus_rect(DashboardControl control, std::size_t index,
                                               float width, float height, const DashboardModel& model,
                                               const DashboardUiState& ui,
                                               const HistoryQualityUiState& hq,
                                               const TargetsUiState& targets,
                                               const SettingsUiState& settings) {
    const Layout layout = compute_layout(width, height, model, ui);
    switch (control) {
    case DashboardControl::ToggleMonitoring: return layout.toggle_button;
    case DashboardControl::ViewLive: return layout.nav_live;
    case DashboardControl::ViewHistory: return layout.nav_history;
    case DashboardControl::ViewQuality: return layout.nav_quality;
    case DashboardControl::ViewTargets: return layout.nav_targets;
    case DashboardControl::ViewDns: return layout.nav_dns;
    case DashboardControl::ViewSettings: return layout.nav_settings;
    default: break;
    }
    if (hq.view == DashboardViewMode::Live) {
        if (control == DashboardControl::ConnectionRefresh) {
            if (!ui.closing && !ui.connection.loading) return layout.connection_refresh_button;
            return std::nullopt;
        }
        if (control == DashboardControl::LiveRowToggle) {
            for (const auto& row : layout.live_rows) {
                if (row.target_index == index) return row.toggle;
            }
        }
        if (g_chart_legend && control == DashboardControl::ChartLegend) {
            if (index >= layout.chart_legend_first &&
                index < layout.chart_legend_first + layout.chart_legend_count) {
                return chart_legend_entry_rect(layout.chart_card, layout.chart_legend_columns,
                                               index - layout.chart_legend_first);
            }
        }
        if (g_chart_legend && control == DashboardControl::ChartLegendPrev && layout.chart_legend_page > 0) {
            return layout.chart_legend_prev;
        }
        if (g_chart_legend && control == DashboardControl::ChartLegendNext &&
            layout.chart_legend_page + 1 < layout.chart_legend_page_count) {
            return layout.chart_legend_next;
        }
        return std::nullopt;
    }
    switch (hq.view) {
    case DashboardViewMode::History: {
        const HistoryPageLayout page = compute_history_layout(width, height);
        if (control == DashboardControl::HistoryPrev) return page.prev_button;
        if (control == DashboardControl::HistoryNext) return page.next_button;
        if (control == DashboardControl::HistoryRange24h) return page.range_buttons[0];
        if (control == DashboardControl::HistoryRange7d) return page.range_buttons[1];
        if (control == DashboardControl::HistoryRange30d) return page.range_buttons[2];
        if (control == DashboardControl::HistoryRangeAll) return page.range_buttons[3];
        if (control == DashboardControl::HistoryTargetClear) return page.target_filter_clear;
        break;
    }
    case DashboardViewMode::Quality: {
        const QualityPageLayout page = compute_quality_layout(width, height);
        if (control == DashboardControl::QualityRange24h) return page.range_buttons[0];
        if (control == DashboardControl::QualityRange7d) return page.range_buttons[1];
        if (control == DashboardControl::QualityRange30d) return page.range_buttons[2];
        break;
    }
    case DashboardViewMode::Targets: {
        const TargetsPageLayout page = compute_targets_layout(width, height);
        const std::size_t total = model.has_snapshot() ? model.snapshot().targets.size() : 0;
        const std::size_t max_page = total == 0 ? 0 : (total - 1) / target_page_size;
        const std::size_t page_index = std::min(targets.page, max_page);
        const std::size_t first = page_index * target_page_size;
        if (control == DashboardControl::TargetRow && index >= first && index < total) {
            return target_row_rect(page, index - first);
        }
        if (control == DashboardControl::TargetHistory && index >= first && index < total) {
            return page.history_buttons[index - first];
        }
        if (control == DashboardControl::TargetsPrev) return page.prev_button;
        if (control == DashboardControl::TargetsNext) return page.next_button;
        if (control == DashboardControl::TargetsNew) return page.new_button;
        if (control == DashboardControl::TargetFieldName) return page.name_field;
        if (control == DashboardControl::TargetFieldAddress) return page.address_field;
        if (control == DashboardControl::TargetEnabled) return page.enabled_box;
        if (control == DashboardControl::TargetColorDefault) return page.color_default_button;
        if (control == DashboardControl::TargetColor && index < page.color_swatches.size()) {
            return page.color_swatches[index];
        }
        if (control == DashboardControl::TargetsDelete) return page.delete_button;
        if (control == DashboardControl::TargetsSave) return page.save_button;
        break;
    }
    case DashboardViewMode::Dns: {
        const DnsPageLayout page = compute_dns_layout(width, height, ui.dns.benchmark.advanced_open);
        return dns_control_focus_rect(control, index, page, ui.dns);
    }
    case DashboardViewMode::Settings: {
        const SettingsPageLayout page = compute_settings_layout(width, height, settings.section);
        if (control == DashboardControl::SettingsSectionTab) {
            return index < page.section_tabs.size()
                       ? std::optional<D2D1_RECT_F>(page.section_tabs[index])
                       : std::nullopt;
        }
        if (control == DashboardControl::SettingsFieldInterval) return page.interval_field;
        if (control == DashboardControl::SettingsFieldTimeout) return page.timeout_field;
        if (control == DashboardControl::SettingsSound) {
            return settings.section == SettingsSection::Notifications
                       ? std::optional<D2D1_RECT_F>(page.sound_box)
                       : std::nullopt;
        }
        if (control == DashboardControl::SettingsVisual) {
            return settings.section == SettingsSection::Notifications
                       ? std::optional<D2D1_RECT_F>(page.visual_box)
                       : std::nullopt;
        }
        if (control == DashboardControl::SettingsThemeDark) return page.theme_dark_button;
        if (control == DashboardControl::SettingsThemeLight) return page.theme_light_button;
        if (control == DashboardControl::SettingsNotificationSound && index < page.notification_sound.size()) {
            return page.notification_sound[index];
        }
        if (control == DashboardControl::SettingsNotificationVisual && index < page.notification_visual.size()) {
            return page.notification_visual[index];
        }
        if (control == DashboardControl::SettingsAccent && index < page.accent_buttons.size()) {
            return page.accent_buttons[index];
        }
        if (control == DashboardControl::SettingsDensity && index < page.density_buttons.size()) {
            return page.density_buttons[index];
        }
        if (control == DashboardControl::SettingsSidebarLabels && index < page.sidebar_label_buttons.size()) {
            return page.sidebar_label_buttons[index];
        }
        if (control == DashboardControl::SettingsReducedMotion) return page.reduced_motion_box;
        if (control == DashboardControl::SettingsHistoryRange && index < page.history_range_buttons.size()) {
            return page.history_range_buttons[index];
        }
        if (control == DashboardControl::SettingsChartGrid) return page.chart_grid_box;
        if (control == DashboardControl::SettingsChartLegend) return page.chart_legend_box;
        if (control == DashboardControl::SettingsChartDisabledTargets) return page.chart_disabled_targets_box;
        if (control == DashboardControl::SettingsDefaults) return page.defaults_button;
        if (control == DashboardControl::SettingsSave) return page.save_button;
        break;
    }
    default:
        break;
    }
    (void)settings;
    (void)ui;
    return std::nullopt;
}

DashboardView::~DashboardView() {
    release();
}

HRESULT DashboardView::initialize(IDWriteFactory* factory) noexcept {
    if (!factory) return E_INVALIDARG;
    if (brand_format_) return S_OK;
    release();
    dwrite_factory_ = factory;

    HRESULT hr = create_text_format(factory, 22.0f, DWRITE_FONT_WEIGHT_BOLD,
                                    DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                                    &brand_format_);
    if (SUCCEEDED(hr)) {
        hr = create_text_format(factory, 20.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
                                &status_value_format_);
    }
    if (SUCCEEDED(hr)) {
        hr = create_text_format(factory, 24.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
                                &kpi_value_format_);
    }
    if (SUCCEEDED(hr)) {
        hr = create_text_format(factory, 10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
                                &kpi_label_format_);
    }
    if (SUCCEEDED(hr)) {
        hr = create_text_format(factory, 10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                                &section_format_);
    }
    if (SUCCEEDED(hr)) {
        hr = create_text_format(factory, 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
                                &body_bold_format_);
    }
    if (SUCCEEDED(hr)) {
        hr = create_text_format(factory, 11.5f, DWRITE_FONT_WEIGHT_REGULAR,
                                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
                                &small_left_format_);
    }
    if (SUCCEEDED(hr)) {
        hr = create_text_format(factory, 11.5f, DWRITE_FONT_WEIGHT_REGULAR,
                                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
                                &small_wrap_left_format_, DWRITE_WORD_WRAPPING_WRAP);
    }
    if (SUCCEEDED(hr)) {
        hr = create_text_format(factory, 11.5f, DWRITE_FONT_WEIGHT_REGULAR,
                                DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
                                &small_right_format_);
    }
    if (SUCCEEDED(hr)) {
        hr = create_text_format(factory, 11.5f, DWRITE_FONT_WEIGHT_REGULAR,
                                DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
                                &small_center_format_);
    }
    if (SUCCEEDED(hr)) {
        hr = create_text_format(factory, 10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
                                &small_bold_left_format_);
    }
    if (SUCCEEDED(hr)) {
        hr = create_text_format(factory, 10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
                                &small_bold_right_format_);
    }
    if (SUCCEEDED(hr)) {
        hr = create_text_format(factory, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                                &button_format_);
    }
    if (SUCCEEDED(hr)) {
        hr = create_text_format(factory, 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                                &pill_format_);
    }
    if (SUCCEEDED(hr)) {
        hr = create_text_format(factory, 12.5f, DWRITE_FONT_WEIGHT_REGULAR,
                                DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                                &center_format_);
    }
    if (SUCCEEDED(hr)) {
        hr = create_text_format(factory, 12.5f, DWRITE_FONT_WEIGHT_REGULAR,
                                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                                &input_format_);
    }
    if (SUCCEEDED(hr)) {
        hr = create_text_format(factory, 11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                                &tooltip_format_);
    }
    if (FAILED(hr)) release();
    return hr;
}

void DashboardView::release() noexcept {
    safe_release(input_format_);
    safe_release(tooltip_format_);
    safe_release(center_format_);
    safe_release(pill_format_);
    safe_release(button_format_);
    safe_release(small_bold_right_format_);
    safe_release(small_bold_left_format_);
    safe_release(small_center_format_);
    safe_release(small_right_format_);
    safe_release(small_wrap_left_format_);
    safe_release(small_left_format_);
    safe_release(body_bold_format_);
    safe_release(section_format_);
    safe_release(kpi_label_format_);
    safe_release(kpi_value_format_);
    safe_release(status_value_format_);
    safe_release(brand_format_);
    dwrite_factory_ = nullptr;
}

HRESULT DashboardView::render(GraphicsResources& graphics, const DashboardModel& model,
                              const AlertDiagnosticsModel& alerts, const DashboardUiState& ui,
                              const HistoryQualityUiState& history_quality,
                              const TargetsUiState& targets, const SettingsUiState& settings,
                              DashboardControl hot, DashboardControl pressed,
                              DashboardControl focused, std::size_t focused_index) noexcept {
    ID2D1HwndRenderTarget* target = graphics.target();
    if (!target) return E_UNEXPECTED;
    if (!brand_format_ || !status_value_format_ || !kpi_value_format_ || !kpi_label_format_ ||
        !section_format_ || !body_bold_format_ || !small_left_format_ || !small_wrap_left_format_ ||
        !small_right_format_ || !small_center_format_ || !small_bold_left_format_ ||
        !small_bold_right_format_ || !button_format_ || !pill_format_ || !center_format_ ||
        !input_format_ || !tooltip_format_) {
        return E_UNEXPECTED;
    }

    g_compact_density = ui.density == GuiDensity::Compact;
    g_sidebar_always_visible = ui.sidebar_labels == GuiSidebarLabelBehavior::AlwaysVisible;
    const bool nav_is_hovered = hot == DashboardControl::ViewLive || hot == DashboardControl::ViewHistory ||
                                hot == DashboardControl::ViewQuality || hot == DashboardControl::ViewTargets ||
                                hot == DashboardControl::ViewDns || hot == DashboardControl::ViewSettings;
    const bool nav_is_focused = focused == DashboardControl::ViewLive ||
                                focused == DashboardControl::ViewHistory ||
                                focused == DashboardControl::ViewQuality ||
                                focused == DashboardControl::ViewTargets ||
                                focused == DashboardControl::ViewDns ||
                                focused == DashboardControl::ViewSettings;
    activate_palette(history_quality.theme, ui.accent);
    g_hover_blend = clamp01(ui.hover_blend);
    g_chart_grid = history_quality.chart_grid;
    g_chart_legend = history_quality.chart_legend;
    g_chart_disabled_targets = history_quality.chart_disabled_targets;

    target->BeginDraw();
    HRESULT draw_result = S_OK;
    try {
        target->SetTransform(D2D1::Matrix3x2F::Identity());
        target->Clear(color(pal().bg));
        BrushGuard guard;
        draw_result = target->CreateSolidColorBrush(color(pal().text), &guard.brush);
        if (SUCCEEDED(draw_result) && guard.brush) {
            ID2D1RenderTarget* rt = target;
            ID2D1SolidColorBrush* br = guard.brush;
            const D2D1_SIZE_F size = rt->GetSize();
            const float width = size.width;
            const float height = size.height;
            const Layout layout = compute_layout(width, height, model, ui);
            const DashboardViewMode view = history_quality.view;

            // ---- Navigation rail and content header ----
            br->SetColor(color(pal().header));
            rt->FillRectangle(D2D1::RectF(0.0f, 0.0f, nav_sidebar_width(), height), br);
            br->SetColor(color(pal().bg));
            rt->FillRectangle(D2D1::RectF(nav_sidebar_width(), 0.0f, width, kStatusTop), br);
            br->SetColor(color(pal().divider));
            rt->DrawLine(D2D1::Point2F(nav_sidebar_width() - 0.5f, 0.0f),
                         D2D1::Point2F(nav_sidebar_width() - 0.5f, height), br, 1.0f);
            rt->DrawLine(D2D1::Point2F(nav_sidebar_width(), kStatusTop - 0.5f),
                         D2D1::Point2F(width, kStatusTop - 0.5f), br, 1.0f);

            // Approved No2Rage primary logo badge (black background so the
            // supplied full-color artwork stays intact in both themes).
            const float left = content_left();
            const D2D1_RECT_F logo_badge = D2D1::RectF(left, 5.0f, left + 106.0f, 55.0f);
            br->SetColor(color(0x050506u));
            rt->FillRoundedRectangle(D2D1::RoundedRect(logo_badge, 8.0f, 8.0f), br);
            br->SetColor(color(pal().border, 0.9f));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(logo_badge, 8.0f, 8.0f), br, 1.0f);
            if (ID2D1Bitmap* logo = graphics.brand_logo_bitmap()) {
                const float logo_h = 42.0f;
                const float logo_w = logo_h * 2.01f;
                const float logo_x = logo_badge.left + (106.0f - logo_w) * 0.5f;
                const float logo_y = logo_badge.top + (50.0f - logo_h) * 0.5f;
                rt->DrawBitmap(logo, D2D1::RectF(logo_x, logo_y, logo_x + logo_w, logo_y + logo_h),
                                1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            }
            draw_text(rt, br, brand_format_, L"No2Rage", layout.title, pal().text);
            const wchar_t* subtitle = L"Live Network Dashboard";
            if (view == DashboardViewMode::History) subtitle = L"History & Trends";
            if (view == DashboardViewMode::Quality) subtitle = L"Internet Quality";
            if (view == DashboardViewMode::Targets) subtitle = L"Target Management";
            if (view == DashboardViewMode::Dns) subtitle = L"DNS Manager";
            if (view == DashboardViewMode::Settings) subtitle = L"Settings";
            draw_text(rt, br, small_left_format_, subtitle, layout.subtitle, pal().text_secondary);

            const MonitoringToggleState toggle = monitoring_toggle_state(
                ui.host_ready, ui.host_running, ui.command_pending, ui.closing, ui.host_error);
            {
                const float radius = layout.lamp_radius;
                br->SetColor(color(toggle.lamp_green ? pal().accent : pal().text_muted));
                rt->FillEllipse(D2D1::Ellipse(layout.lamp_center, radius, radius), br);
            }

            draw_nav_item(rt, br, button_format_, layout.nav_live, L"Live", NavIcon::Live,
                          view == DashboardViewMode::Live, hot == DashboardControl::ViewLive,
                          pressed == DashboardControl::ViewLive);
            draw_nav_item(rt, br, button_format_, layout.nav_history, L"History", NavIcon::History,
                          view == DashboardViewMode::History, hot == DashboardControl::ViewHistory,
                          pressed == DashboardControl::ViewHistory);
            draw_nav_item(rt, br, button_format_, layout.nav_quality, L"Quality", NavIcon::Quality,
                          view == DashboardViewMode::Quality, hot == DashboardControl::ViewQuality,
                          pressed == DashboardControl::ViewQuality);
            draw_nav_item(rt, br, button_format_, layout.nav_targets, L"Targets", NavIcon::Targets,
                          view == DashboardViewMode::Targets, hot == DashboardControl::ViewTargets,
                          pressed == DashboardControl::ViewTargets);
            draw_nav_item(rt, br, button_format_, layout.nav_dns, L"DNS", NavIcon::Dns,
                          view == DashboardViewMode::Dns, hot == DashboardControl::ViewDns,
                          pressed == DashboardControl::ViewDns);
            draw_nav_item(rt, br, button_format_, layout.nav_settings, L"Settings", NavIcon::Settings,
                          view == DashboardViewMode::Settings, hot == DashboardControl::ViewSettings,
                          pressed == DashboardControl::ViewSettings);

            draw_button(rt, br, button_format_, layout.toggle_button, toggle.label(), toggle.enabled,
                        hot == DashboardControl::ToggleMonitoring,
                        pressed == DashboardControl::ToggleMonitoring,
                        toggle.active ? pal().danger : pal().accent,
                        toggle.active ? pal().danger_hover : pal().accent_hover,
                        toggle.active ? pal().danger_pressed : pal().accent_pressed);

            // ---- Content: view transition offset and fade ----
            const float slide = std::clamp(ui.view_slide, -24.0f, 24.0f);
            rt->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, slide));
            if (view == DashboardViewMode::Live) {
                draw_kpi_strip(rt, br, kpi_label_format_, kpi_value_format_, small_right_format_, layout,
                               model, ui);
                draw_banner(rt, br, small_left_format_, layout, model, ui);
                draw_targets(rt, br, section_format_, small_left_format_, small_right_format_,
                             small_bold_left_format_, small_bold_right_format_, layout, model, ui, hot,
                             pressed);
                draw_chart(rt, br, section_format_, small_left_format_, small_right_format_,
                           center_format_, layout, model, hot, pressed);
                draw_connection_info(rt, br, graphics, section_format_, small_left_format_,
                                     small_bold_left_format_, small_wrap_left_format_,
                                     button_format_, layout, ui, hot, pressed);
                draw_notifications(rt, br, section_format_, small_left_format_,
                                   small_bold_left_format_, small_wrap_left_format_, layout, alerts, ui);
            } else if (view == DashboardViewMode::History) {
                const HistoryPageLayout page = compute_history_layout(width, height);
                draw_history_view(rt, br, section_format_, small_left_format_, small_right_format_,
                                  small_center_format_, small_bold_left_format_, button_format_,
                                  center_format_, small_wrap_left_format_, page, history_quality, model,
                                  hot, pressed);
            } else if (view == DashboardViewMode::Quality) {
                const QualityPageLayout page = compute_quality_layout(width, height);
                draw_quality_view(rt, br, section_format_, small_left_format_, small_right_format_,
                                  small_bold_left_format_, small_bold_right_format_, button_format_,
                                  small_wrap_left_format_, page, history_quality, hot, pressed);
            } else if (view == DashboardViewMode::Targets) {
                const TargetsPageLayout page = compute_targets_layout(width, height);
                draw_targets_view(rt, br, section_format_, small_left_format_, small_right_format_,
                                  small_bold_left_format_, small_bold_right_format_, button_format_,
                                  small_wrap_left_format_, input_format_, page, model, ui, targets,
                                  hot, pressed);
            } else if (view == DashboardViewMode::Dns) {
                const DnsPageLayout page = compute_dns_layout(width, height, ui.dns.benchmark.advanced_open);
                draw_dns_view(rt, br, dwrite_factory_, section_format_, small_left_format_,
                              small_right_format_, small_bold_left_format_, button_format_,
                              small_wrap_left_format_, input_format_, page, ui.dns, hot, pressed,
                              ui.hot_control_index, ui.pressed_control_index);
            } else {
                const SettingsPageLayout page = compute_settings_layout(width, height, settings.section);
                draw_settings_view(rt, br, section_format_, small_left_format_,
                                   small_bold_left_format_, button_format_, small_wrap_left_format_,
                                   input_format_, page, ui, settings, hot, pressed);
            }
            rt->SetTransform(D2D1::Matrix3x2F::Identity());

            if (focused != DashboardControl::None) {
                const auto rect = control_focus_rect(focused, focused_index, width, height, model, ui,
                                                     history_quality, targets, settings);
                if (rect) {
                    const D2D1_RECT_F shifted =
                        D2D1::RectF(rect->left, rect->top + slide, rect->right, rect->bottom + slide);
                    draw_focus_ring(rt, br, shifted);
                }
            }

            const float fade = clamp01(ui.view_fade);
            if (fade < 0.999f) {
                br->SetColor(color(pal().bg, 1.0f - fade));
                rt->FillRectangle(D2D1::RectF(nav_sidebar_width(), kStatusTop, width, height), br);
            }

            // Floating navigation labels are drawn last, outside the page
            // transform and fade, so they overlay content without affecting
            // the layout or being clipped by the content region.
            const auto draw_hover_label = [&](DashboardControl control, const D2D1_RECT_F& rect,
                                              const wchar_t* label) {
                if (g_sidebar_always_visible || hot == control ||
                    (!nav_is_hovered && nav_is_focused && focused == control)) {
                    draw_nav_hover_label(rt, br, tooltip_format_, rect, label);
                }
            };
            draw_hover_label(DashboardControl::ViewLive, layout.nav_live, L"Live");
            draw_hover_label(DashboardControl::ViewHistory, layout.nav_history, L"History");
            draw_hover_label(DashboardControl::ViewQuality, layout.nav_quality, L"Quality");
            draw_hover_label(DashboardControl::ViewTargets, layout.nav_targets, L"Targets");
            draw_hover_label(DashboardControl::ViewDns, layout.nav_dns, L"DNS");
            draw_hover_label(DashboardControl::ViewSettings, layout.nav_settings, L"Settings");
        }
    } catch (...) {
        draw_result = E_OUTOFMEMORY;
    }
    const HRESULT end_result = target->EndDraw();
    if (SUCCEEDED(end_result) && FAILED(draw_result)) return draw_result;
    return end_result;
}

DashboardHit DashboardView::hit_test(float x_dip, float y_dip, float width_dip, float height_dip,
                                     const DashboardModel& model, const DashboardUiState& ui,
                                     const HistoryQualityUiState& history_quality,
                                     const TargetsUiState& targets,
                                     const SettingsUiState& settings,
                                     DashboardControl current_hot) const noexcept {
    if (history_quality.view == DashboardViewMode::Dns && ui.dns.benchmark.open) {
        return dns_hit_test(x_dip, y_dip, compute_dns_layout(width_dip, height_dip, ui.dns.benchmark.advanced_open), ui.dns);
    }
    const Layout layout = compute_layout(width_dip, height_dip, model, ui);
    auto inside = [&](const D2D1_RECT_F& rect) {
        return x_dip >= rect.left && x_dip <= rect.right && y_dip >= rect.top && y_dip <= rect.bottom;
    };
    auto hit = [](DashboardControl control, std::size_t index = 0) {
        return DashboardHit{control, index};
    };
    if (inside(layout.nav_live)) return hit(DashboardControl::ViewLive);
    if (inside(layout.nav_history)) return hit(DashboardControl::ViewHistory);
    if (inside(layout.nav_quality)) return hit(DashboardControl::ViewQuality);
    if (inside(layout.nav_targets)) return hit(DashboardControl::ViewTargets);
    if (inside(layout.nav_dns)) return hit(DashboardControl::ViewDns);
    if (inside(layout.nav_settings)) return hit(DashboardControl::ViewSettings);
    // A shown floating nav label stays interactive with the pointer so moving
    // from the icon onto the label (or the gap between them) does not flicker.
    const auto keep_label_hover = [&](DashboardControl control, const D2D1_RECT_F& rect,
                                      const wchar_t* label) {
        if (current_hot == control &&
            nav_label_hover_contains(x_dip, y_dip, rect, label, width_dip, height_dip)) {
            return true;
        }
        return false;
    };
    if (keep_label_hover(DashboardControl::ViewLive, layout.nav_live, L"Live")) {
        return hit(DashboardControl::ViewLive);
    }
    if (keep_label_hover(DashboardControl::ViewHistory, layout.nav_history, L"History")) {
        return hit(DashboardControl::ViewHistory);
    }
    if (keep_label_hover(DashboardControl::ViewQuality, layout.nav_quality, L"Quality")) {
        return hit(DashboardControl::ViewQuality);
    }
    if (keep_label_hover(DashboardControl::ViewTargets, layout.nav_targets, L"Targets")) {
        return hit(DashboardControl::ViewTargets);
    }
    if (keep_label_hover(DashboardControl::ViewDns, layout.nav_dns, L"DNS")) {
        return hit(DashboardControl::ViewDns);
    }
    if (keep_label_hover(DashboardControl::ViewSettings, layout.nav_settings, L"Settings")) {
        return hit(DashboardControl::ViewSettings);
    }
    if (inside(layout.toggle_button) &&
        monitoring_toggle_state(ui.host_ready, ui.host_running, ui.command_pending, ui.closing,
                                ui.host_error)
            .enabled) {
        return hit(DashboardControl::ToggleMonitoring);
    }
    if (history_quality.view == DashboardViewMode::Live) {
        if (!ui.closing && !ui.connection.loading && inside(layout.connection_refresh_button)) {
            return hit(DashboardControl::ConnectionRefresh);
        }
        for (const auto& row : layout.live_rows) {
            if (inside(row.toggle)) return hit(DashboardControl::LiveRowToggle, row.target_index);
        }
        if (g_chart_legend && layout.chart_legend_page_count > 1) {
            if (layout.chart_legend_page > 0 && inside(layout.chart_legend_prev)) {
                return hit(DashboardControl::ChartLegendPrev);
            }
            if (layout.chart_legend_page + 1 < layout.chart_legend_page_count &&
                inside(layout.chart_legend_next)) {
                return hit(DashboardControl::ChartLegendNext);
            }
        }
        if (g_chart_legend) {
            for (std::size_t visible = 0; visible < layout.chart_legend_count; ++visible) {
                const auto rect = chart_legend_entry_rect(layout.chart_card, layout.chart_legend_columns,
                                                          visible);
                if (rect && inside(*rect)) {
                    return hit(DashboardControl::ChartLegend, layout.chart_legend_first + visible);
                }
            }
        }
    } else if (history_quality.view == DashboardViewMode::History) {
        const HistoryPageLayout page = compute_history_layout(width_dip, height_dip);
        const auto& current = history_quality.history;
        const bool prev_enabled = current && !history_quality.history_loading &&
                                  current->session_offset > 0;
        const bool next_enabled = current && !history_quality.history_loading &&
                                  current->sessions_has_more;
        if (prev_enabled && inside(page.prev_button)) return hit(DashboardControl::HistoryPrev);
        if (next_enabled && inside(page.next_button)) return hit(DashboardControl::HistoryNext);
        if (!history_quality.history_target_id.empty() && inside(page.target_filter_clear)) {
            return hit(DashboardControl::HistoryTargetClear);
        }
        const std::array<DashboardControl, 4> range_controls{
            DashboardControl::HistoryRange24h, DashboardControl::HistoryRange7d,
            DashboardControl::HistoryRange30d, DashboardControl::HistoryRangeAll};
        for (std::size_t i = 0; i < range_controls.size(); ++i) {
            if (inside(page.range_buttons[i])) return hit(range_controls[i]);
        }
    } else if (history_quality.view == DashboardViewMode::Quality) {
        const QualityPageLayout page = compute_quality_layout(width_dip, height_dip);
        const std::array<DashboardControl, 3> range_controls{
            DashboardControl::QualityRange24h, DashboardControl::QualityRange7d,
            DashboardControl::QualityRange30d};
        for (std::size_t i = 0; i < range_controls.size(); ++i) {
            if (inside(page.range_buttons[i])) return hit(range_controls[i]);
        }
    } else if (history_quality.view == DashboardViewMode::Targets) {
        const TargetsPageLayout page = compute_targets_layout(width_dip, height_dip);
        const bool editable = targets_are_editable(ui, targets);
        const std::size_t total = model.has_snapshot() ? model.snapshot().targets.size() : 0;
        const std::size_t max_page = total == 0 ? 0 : (total - 1) / target_page_size;
        const std::size_t page_index = std::min(targets.page, max_page);
        const std::size_t first = page_index * target_page_size;
        const std::size_t visible = first < total ? std::min(target_page_size, total - first) : 0;
        for (std::size_t row = 0; row < visible; ++row) {
            if (inside(page.history_buttons[row])) return hit(DashboardControl::TargetHistory, first + row);
            if (inside(target_row_rect(page, row))) return hit(DashboardControl::TargetRow, first + row);
        }
        if (page_index > 0 && inside(page.prev_button)) return hit(DashboardControl::TargetsPrev);
        if (page_index < max_page && inside(page.next_button)) return hit(DashboardControl::TargetsNext);
        if (!editable) return DashboardHit{};
        if (inside(page.new_button)) return hit(DashboardControl::TargetsNew);
        if (inside(page.name_field)) return hit(DashboardControl::TargetFieldName);
        if (inside(page.address_field)) return hit(DashboardControl::TargetFieldAddress);
        if (inside(page.enabled_box)) return hit(DashboardControl::TargetEnabled);
        if (!targets.edit_id.empty()) {
            if (inside(page.color_default_button)) return hit(DashboardControl::TargetColorDefault);
            for (std::size_t i = 0; i < page.color_swatches.size(); ++i) {
                if (inside(page.color_swatches[i])) return hit(DashboardControl::TargetColor, i);
            }
            if (inside(page.delete_button)) return hit(DashboardControl::TargetsDelete);
        }
        if (inside(page.save_button)) return hit(DashboardControl::TargetsSave);
    } else if (history_quality.view == DashboardViewMode::Dns) {
        const DnsPageLayout page =
            compute_dns_layout(width_dip, height_dip, ui.dns.benchmark.advanced_open);
        return dns_hit_test(x_dip, y_dip, page, ui.dns);
    } else if (history_quality.view == DashboardViewMode::Settings) {
        const SettingsPageLayout page = compute_settings_layout(width_dip, height_dip, settings.section);
        if (!settings_are_editable(ui, settings)) return DashboardHit{};
        for (std::size_t i = 0; i < page.section_tabs.size(); ++i) {
            if (inside(page.section_tabs[i])) return hit(DashboardControl::SettingsSectionTab, i);
        }
        if (settings.section == SettingsSection::Monitoring) {
            if (inside(page.interval_field)) return hit(DashboardControl::SettingsFieldInterval);
            if (inside(page.timeout_field)) return hit(DashboardControl::SettingsFieldTimeout);
        } else if (settings.section == SettingsSection::Notifications) {
            if (inside(page.sound_box)) return hit(DashboardControl::SettingsSound);
            if (inside(page.visual_box)) return hit(DashboardControl::SettingsVisual);
            for (std::size_t i = 0; i < page.notification_sound.size(); ++i) {
                if (inside(page.notification_sound[i])) {
                    return hit(DashboardControl::SettingsNotificationSound, i);
                }
                if (inside(page.notification_visual[i])) {
                    return hit(DashboardControl::SettingsNotificationVisual, i);
                }
            }
        } else if (settings.section == SettingsSection::Appearance) {
            if (inside(page.theme_dark_button)) return hit(DashboardControl::SettingsThemeDark);
            if (inside(page.theme_light_button)) return hit(DashboardControl::SettingsThemeLight);
            for (std::size_t i = 0; i < page.accent_buttons.size(); ++i) {
                if (inside(page.accent_buttons[i])) return hit(DashboardControl::SettingsAccent, i);
            }
            for (std::size_t i = 0; i < page.density_buttons.size(); ++i) {
                if (inside(page.density_buttons[i])) return hit(DashboardControl::SettingsDensity, i);
            }
            for (std::size_t i = 0; i < page.sidebar_label_buttons.size(); ++i) {
                if (inside(page.sidebar_label_buttons[i])) {
                    return hit(DashboardControl::SettingsSidebarLabels, i);
                }
            }
            if (inside(page.reduced_motion_box)) return hit(DashboardControl::SettingsReducedMotion);
        } else {
            for (std::size_t i = 0; i < page.history_range_buttons.size(); ++i) {
                if (inside(page.history_range_buttons[i])) {
                    return hit(DashboardControl::SettingsHistoryRange, i);
                }
            }
            if (inside(page.chart_grid_box)) return hit(DashboardControl::SettingsChartGrid);
            if (inside(page.chart_legend_box)) return hit(DashboardControl::SettingsChartLegend);
            if (inside(page.chart_disabled_targets_box)) {
                return hit(DashboardControl::SettingsChartDisabledTargets);
            }
        }
        if (inside(page.defaults_button)) return hit(DashboardControl::SettingsDefaults);
        if (inside(page.save_button)) return hit(DashboardControl::SettingsSave);
    }
    return DashboardHit{};
}

std::vector<DashboardHit> DashboardView::focusable_controls(
    float width_dip, float height_dip, const DashboardModel& model, const DashboardUiState& ui,
    const HistoryQualityUiState& history_quality, const TargetsUiState& targets,
    const SettingsUiState& settings) const {
    std::vector<DashboardHit> controls;
    if (history_quality.view == DashboardViewMode::Dns && ui.dns.benchmark.open) {
        return dns_benchmark_focusable_controls(compute_dns_layout(width_dip, height_dip, ui.dns.benchmark.advanced_open), ui.dns);
    }
    auto add = [&](DashboardControl control, std::size_t index = 0) {
        controls.push_back(DashboardHit{control, index});
    };
    const MonitoringToggleState toggle = monitoring_toggle_state(
        ui.host_ready, ui.host_running, ui.command_pending, ui.closing, ui.host_error);
    if (toggle.enabled) add(DashboardControl::ToggleMonitoring);
    add(DashboardControl::ViewLive);
    add(DashboardControl::ViewHistory);
    add(DashboardControl::ViewQuality);
    add(DashboardControl::ViewTargets);
    add(DashboardControl::ViewDns);
    add(DashboardControl::ViewSettings);
    if (history_quality.view == DashboardViewMode::Live) {
        const Layout layout = compute_layout(width_dip, height_dip, model, ui);
        if (!ui.closing && !ui.connection.loading) add(DashboardControl::ConnectionRefresh);
        for (const auto& row : layout.live_rows) {
            add(DashboardControl::LiveRowToggle, row.target_index);
        }
        if (g_chart_legend && layout.chart_legend_page > 0) add(DashboardControl::ChartLegendPrev);
        if (g_chart_legend && layout.chart_legend_page + 1 < layout.chart_legend_page_count) {
            add(DashboardControl::ChartLegendNext);
        }
        if (g_chart_legend) {
            for (std::size_t visible = 0; visible < layout.chart_legend_count; ++visible) {
                add(DashboardControl::ChartLegend, layout.chart_legend_first + visible);
            }
        }
    } else if (history_quality.view == DashboardViewMode::History) {
        add(DashboardControl::HistoryRange24h);
        add(DashboardControl::HistoryRange7d);
        add(DashboardControl::HistoryRange30d);
        add(DashboardControl::HistoryRangeAll);
        if (!history_quality.history_target_id.empty()) add(DashboardControl::HistoryTargetClear);
        const auto& current = history_quality.history;
        if (current && !history_quality.history_loading && current->session_offset > 0) {
            add(DashboardControl::HistoryPrev);
        }
        if (current && !history_quality.history_loading && current->sessions_has_more) {
            add(DashboardControl::HistoryNext);
        }
    } else if (history_quality.view == DashboardViewMode::Quality) {
        add(DashboardControl::QualityRange24h);
        add(DashboardControl::QualityRange7d);
        add(DashboardControl::QualityRange30d);
    } else if (history_quality.view == DashboardViewMode::Targets) {
        const bool editable = targets_are_editable(ui, targets);
        const std::size_t total = model.has_snapshot() ? model.snapshot().targets.size() : 0;
        const std::size_t max_page = total == 0 ? 0 : (total - 1) / target_page_size;
        const std::size_t page_index = std::min(targets.page, max_page);
        const std::size_t first = page_index * target_page_size;
        const std::size_t visible = first < total ? std::min(target_page_size, total - first) : 0;
        if (editable) add(DashboardControl::TargetsNew);
        for (std::size_t row = 0; row < visible; ++row) {
            add(DashboardControl::TargetHistory, first + row);
            add(DashboardControl::TargetRow, first + row);
        }
        if (page_index > 0) add(DashboardControl::TargetsPrev);
        if (page_index < max_page) add(DashboardControl::TargetsNext);
        if (editable) {
            add(DashboardControl::TargetFieldName);
            add(DashboardControl::TargetFieldAddress);
            add(DashboardControl::TargetEnabled);
            if (!targets.edit_id.empty()) {
                for (std::size_t i = 0; i < live_chart_preset_colors.size(); ++i) {
                    add(DashboardControl::TargetColor, i);
                }
                add(DashboardControl::TargetColorDefault);
                add(DashboardControl::TargetsDelete);
            }
            add(DashboardControl::TargetsSave);
        }
    } else if (history_quality.view == DashboardViewMode::Dns) {
        const DnsPageLayout page =
            compute_dns_layout(width_dip, height_dip, ui.dns.benchmark.advanced_open);
        const auto dns_controls = dns_focusable_controls(page, ui.dns);
        for (const auto& control : dns_controls) controls.push_back(control);
    } else if (history_quality.view == DashboardViewMode::Settings) {
        if (settings_are_editable(ui, settings)) {
            for (std::size_t i = 0; i < 4; ++i) add(DashboardControl::SettingsSectionTab, i);
            if (settings.section == SettingsSection::Monitoring) {
                add(DashboardControl::SettingsFieldInterval);
                add(DashboardControl::SettingsFieldTimeout);
            } else if (settings.section == SettingsSection::Notifications) {
                add(DashboardControl::SettingsSound);
                add(DashboardControl::SettingsVisual);
                for (std::size_t i = 0; i < 5; ++i) {
                    add(DashboardControl::SettingsNotificationSound, i);
                    add(DashboardControl::SettingsNotificationVisual, i);
                }
            } else if (settings.section == SettingsSection::Appearance) {
                add(DashboardControl::SettingsThemeDark);
                add(DashboardControl::SettingsThemeLight);
                for (std::size_t i = 0; i < 3; ++i) add(DashboardControl::SettingsAccent, i);
                for (std::size_t i = 0; i < 2; ++i) add(DashboardControl::SettingsDensity, i);
                for (std::size_t i = 0; i < 2; ++i) add(DashboardControl::SettingsSidebarLabels, i);
                add(DashboardControl::SettingsReducedMotion);
            } else {
                for (std::size_t i = 0; i < 4; ++i) add(DashboardControl::SettingsHistoryRange, i);
                add(DashboardControl::SettingsChartGrid);
                add(DashboardControl::SettingsChartLegend);
                add(DashboardControl::SettingsChartDisabledTargets);
            }
            add(DashboardControl::SettingsDefaults);
            add(DashboardControl::SettingsSave);
        }
    }
    return controls;
}

std::size_t DashboardView::normalize_chart_legend_page(
    float width_dip, float height_dip, const DashboardModel& model,
    const DashboardUiState& ui) const noexcept {
    const Layout layout = compute_layout(width_dip, height_dip, model, ui);
    return layout.chart_legend_page;
}

DnsScrollInfo DashboardView::dns_scroll_info(float width_dip, float height_dip,
                                             const DashboardUiState& ui) const noexcept {
    return dns_scroll_info_from_layout(compute_dns_layout(width_dip, height_dip, ui.dns.benchmark.advanced_open), ui.dns);
}

DnsScrollInfo DashboardView::dns_benchmark_scroll_info(
    float width_dip, float height_dip, const DashboardUiState& ui) const noexcept {
    return dns_benchmark_scroll_info_from_layout(compute_dns_layout(width_dip, height_dip, ui.dns.benchmark.advanced_open), ui.dns);
}
}  // namespace mnm::ui::win32
