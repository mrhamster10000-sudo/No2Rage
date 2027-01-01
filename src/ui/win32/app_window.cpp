#include "app_window.hpp"

#include "resource_ids.h"

#include "mnm/app/connection_info.hpp"
#include "mnm/app/dns_address.hpp"
#include "mnm/app/gui_settings.hpp"
#include "mnm/infrastructure/winhttp_client.hpp"
#include "mnm/infrastructure/windows_dns.hpp"
#include "mnm/infrastructure/windows_dns_query.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <locale>
#include <sstream>
#include <string_view>
#include <system_error>
#include <vector>

namespace mnm::ui::win32 {
namespace {
constexpr wchar_t kWindowClassName[] = L"No2RageGuiWindow";
constexpr wchar_t kWindowTitle[] = L"No2Rage";
constexpr wchar_t kErrorTitle[] = L"No2Rage";
constexpr UINT kDefaultClientWidthDip = 1320;
constexpr UINT kDefaultClientHeightDip = 640;
constexpr UINT kMinimumWidthDip = 1040;
constexpr UINT kMinimumHeightDip = 560;
constexpr UINT kFallbackDpi = 96;
constexpr UINT kMessageSnapshot = WM_APP + 1;
constexpr UINT kMessageHostStatus = WM_APP + 2;
constexpr UINT kMessageShutdownDone = WM_APP + 3;
constexpr UINT kMessageHistoryQuality = WM_APP + 4;
constexpr UINT kMessageHostOperation = WM_APP + 5;
constexpr UINT kMessageConnectionInfo = WM_APP + 6;
constexpr UINT kMessageDns = WM_APP + 7;
constexpr UINT kMessageDnsBenchmark = WM_APP + 8;
constexpr UINT_PTR kAnimationTimerId = 1;
constexpr UINT kAnimationIntervalMs = 16;

std::filesystem::path executable_directory() {
    std::wstring buffer(MAX_PATH, L'\0');
    for (;;) {
        const DWORD length =
            GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0) return {};
        if (length < buffer.size() - 1 || buffer.size() >= 32768) {
            buffer.resize(length);
            break;
        }
        buffer.resize(buffer.size() * 2);
    }
    return std::filesystem::path(buffer).parent_path();
}

std::filesystem::path executable_path() {
    std::wstring buffer(MAX_PATH, L'\0');
    for (;;) {
        const DWORD length =
            GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0) return {};
        if (length < buffer.size() - 1 || buffer.size() >= 32768) {
            buffer.resize(length);
            break;
        }
        buffer.resize(buffer.size() * 2);
    }
    return std::filesystem::path(buffer);
}

std::string load_embedded_text_resource(UINT resource_id) {
    const HRSRC resource = FindResourceW(nullptr, MAKEINTRESOURCEW(resource_id), RT_RCDATA);
    if (!resource) return {};
    const DWORD size = SizeofResource(nullptr, resource);
    if (size == 0) return {};
    const HGLOBAL handle = LoadResource(nullptr, resource);
    if (!handle) return {};
    const void* data = LockResource(handle);
    if (!data) return {};
    const char* bytes = static_cast<const char*>(data);
    return std::string(bytes, bytes + size);
}

std::filesystem::path local_app_data_directory() {
    const DWORD needed = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (needed == 0) return {};
    std::wstring buffer(needed, L'\0');
    const DWORD written = GetEnvironmentVariableW(L"LOCALAPPDATA", buffer.data(), needed);
    if (written == 0 || written >= needed) return {};
    buffer.resize(written);
    return std::filesystem::path(buffer);
}

std::wstring widen_utf8(std::string_view text) {
    if (text.empty()) return {};
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) return {};
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), length);
    return result;
}

std::string narrow_utf8(std::wstring_view text) {
    if (text.empty()) return {};
    const int length =
        WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0) return {};
    std::string result(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), length,
                        nullptr, nullptr);
    return result;
}

std::wstring join_dns_servers(const std::vector<std::string>& servers) {
    std::wstring result;
    for (const auto& server : servers) {
        if (!result.empty()) result += L", ";
        result += widen_utf8(server);
    }
    return result;
}

std::wstring dns_config_display(const DnsServerConfig& config) {
    if (config.mode == DnsConfigMode::Static) return join_dns_servers(config.servers);
    std::wstring result = L"Automatic (DHCP)";
    if (!config.servers.empty()) result += L" \u00B7 " + join_dns_servers(config.servers);
    return result;
}

const wchar_t* dns_protocol_label_w(DnsProtocol protocol) noexcept {
    return protocol == DnsProtocol::Ipv6 ? L"IPv6" : L"IPv4";
}

std::wstring dns_config_summary(const DnsCurrentConfigUi& config) {
    if (!config.ok) {
        return config.error.empty() ? std::wstring(L"Unavailable") : config.error;
    }
    std::wstring text = config.mode;
    if (!config.servers.empty()) text += L" \u00B7 " + config.servers;
    return text;
}

const wchar_t* connection_status_label(ConnectionStatus status) noexcept {
    switch (status) {
    case ConnectionStatus::Pending: return L"Pending";
    case ConnectionStatus::Online: return L"Online";
    case ConnectionStatus::Offline: return L"Offline";
    }
    return L"Pending";
}

std::wstring notification_target_label(const Target& target) {
    if (target.display_name.empty() || target.display_name == target.ipv4) return widen_utf8(target.ipv4);
    return widen_utf8(target.display_name) + L" \u00B7 " + widen_utf8(target.ipv4);
}

std::wstring notification_metric(double value) {
    std::wostringstream out;
    out.imbue(std::locale::classic());
    out << std::fixed << std::setprecision(1) << value;
    return out.str();
}

GuiNotificationPreference& notification_preference_at(GuiNotificationPreferences& preferences,
                                                      std::size_t index) {
    switch (index) {
    case 0: return preferences.session;
    case 1: return preferences.target_up_down;
    case 2: return preferences.packet_loss;
    case 3: return preferences.jitter;
    case 4: return preferences.diagnostics;
    default: return preferences.session;
    }
}

bool parse_milliseconds(const std::wstring& text, std::chrono::milliseconds& out) {
    if (text.empty() || text.size() > 9) return false;
    std::uint64_t value = 0;
    for (const wchar_t c : text) {
        if (c < L'0' || c > L'9') return false;
        value = value * 10 + static_cast<std::uint64_t>(c - L'0');
    }
    out = std::chrono::milliseconds{static_cast<long long>(value)};
    return true;
}

std::wstring format_win32_error(DWORD code) {
    wchar_t* buffer = nullptr;
    const DWORD length = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                            FORMAT_MESSAGE_IGNORE_INSERTS,
                                        nullptr, code, 0, reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    if (length == 0 || !buffer) {
        if (buffer) LocalFree(buffer);
        wchar_t fallback[64];
        std::swprintf(fallback, std::size(fallback), L"Windows error %lu.", static_cast<unsigned long>(code));
        return fallback;
    }
    std::wstring message(buffer, length);
    LocalFree(buffer);
    while (!message.empty() &&
           (message.back() == L'\r' || message.back() == L'\n' || message.back() == L' ')) {
        message.pop_back();
    }
    return message;
}

std::wstring format_graphics_error(HRESULT hr) {
    wchar_t code[32];
    std::swprintf(code, std::size(code), L"0x%08lX", static_cast<unsigned long>(hr));
    if (HRESULT_FACILITY(hr) == FACILITY_WIN32 && HRESULT_CODE(hr) != 0) {
        return std::wstring(L"Graphics error (") + code + L"): " + format_win32_error(HRESULT_CODE(hr));
    }
    return std::wstring(L"Direct2D/DirectWrite could not be initialized or rendered (") + code + L").";
}

UINT client_dpi(HWND window) noexcept {
    const UINT dpi = window && IsWindow(window) ? GetDpiForWindow(window) : GetDpiForSystem();
    return dpi == 0 ? kFallbackDpi : dpi;
}
}

AppWindow::~AppWindow() {
    if (dns_benchmark_session_) dns_benchmark_session_->cancel();
    if (history_controller_) {
        history_controller_->cancel_all();
        history_controller_->stop();
        history_controller_.reset();
    }
    if (hwnd_ && IsWindow(hwnd_)) DestroyWindow(hwnd_);
    hwnd_ = nullptr;
    // Joined after the window is gone so closing never waits on a network
    // timeout in front of the user.
    if (connection_controller_) {
        connection_controller_->stop();
        connection_controller_.reset();
    }
    if (dns_controller_) {
        dns_controller_->stop();
        dns_controller_.reset();
    }
    // The session cancels pending direct sockets/echo handles and joins every
    // worker, so no progress callback can access this window after destruction.
    if (dns_benchmark_session_) {
        dns_benchmark_session_->stop();
        dns_benchmark_session_.reset();
    }
    if (host_) {
        host_->request_shutdown();
        host_.reset();
    }
    view_.release();
    graphics_.release();
    if (class_registered_ && instance_) {
        UnregisterClassW(kWindowClassName, instance_);
        class_registered_ = false;
    }
}

bool AppWindow::create(HINSTANCE instance, int show_command, std::wstring& error) {
    instance_ = instance;
    const HRESULT graphics_result = graphics_.initialize();
    if (FAILED(graphics_result)) {
        error = format_graphics_error(graphics_result);
        return false;
    }
    const HRESULT view_result = view_.initialize(graphics_.dwrite_factory());
    if (FAILED(view_result)) {
        error = format_graphics_error(view_result);
        view_.release();
        graphics_.release();
        return false;
    }

    WNDCLASSEXW window_class{};
    window_class.cbSize = sizeof(window_class);
    window_class.style = CS_HREDRAW | CS_VREDRAW;
    window_class.lpfnWndProc = &AppWindow::window_proc;
    window_class.hInstance = instance_;
    window_class.hIcon = static_cast<HICON>(LoadImageW(
        instance_, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, GetSystemMetrics(SM_CXICON),
        GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR | LR_SHARED));
    window_class.hIconSm = static_cast<HICON>(LoadImageW(
        instance_, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
        GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR | LR_SHARED));
    window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    window_class.hbrBackground = nullptr;
    window_class.lpszClassName = kWindowClassName;
    if (!RegisterClassExW(&window_class)) {
        const DWORD code = GetLastError();
        if (code != ERROR_CLASS_ALREADY_EXISTS) {
            error = L"Cannot register the window class: " + format_win32_error(code);
            view_.release();
            graphics_.release();
            return false;
        }
    } else {
        class_registered_ = true;
    }

    const UINT system_dpi = client_dpi(nullptr);
    const DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
    RECT window_rect{0, 0, static_cast<LONG>(MulDiv(kDefaultClientWidthDip, system_dpi, kFallbackDpi)),
                     static_cast<LONG>(MulDiv(kDefaultClientHeightDip, system_dpi, kFallbackDpi))};
    if (!AdjustWindowRectExForDpi(&window_rect, style, FALSE, 0, system_dpi)) {
        error = L"Cannot calculate the window size: " + format_win32_error(GetLastError());
        view_.release();
        graphics_.release();
        return false;
    }

    const int window_width = window_rect.right - window_rect.left;
    const int window_height = window_rect.bottom - window_rect.top;
    int window_x = CW_USEDEFAULT;
    int window_y = CW_USEDEFAULT;
    RECT work_area{};
    if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &work_area, 0)) {
        const int work_width = work_area.right - work_area.left;
        const int work_height = work_area.bottom - work_area.top;
        window_x = work_area.left + std::max(0, (work_width - window_width) / 2);
        window_y = work_area.top + std::max(0, (work_height - window_height) / 2);
    }

    hwnd_ = CreateWindowExW(0, kWindowClassName, kWindowTitle, style, window_x, window_y, window_width,
                            window_height, nullptr, nullptr, instance_, this);
    if (!hwnd_) {
        error = L"Cannot create the main window: " + format_win32_error(GetLastError());
        view_.release();
        graphics_.release();
        return false;
    }
    if (const HICON big_icon = static_cast<HICON>(LoadImageW(
            instance_, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, GetSystemMetrics(SM_CXICON),
            GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR | LR_SHARED))) {
        SendMessageW(hwnd_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(big_icon));
    }
    if (const HICON small_icon = static_cast<HICON>(LoadImageW(
            instance_, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
            GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR | LR_SHARED))) {
        SendMessageW(hwnd_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(small_icon));
    }

    dpi_ = client_dpi(hwnd_);
    ui_state_.host_ready = false;
    ui_state_.host_running = false;
    ui_state_.command_pending = false;
    ui_state_.closing = false;
    ui_state_.host_error = false;
    ui_state_.host_message_error = false;
    ui_state_.host_message = "Opening monitoring session...";

    BOOL system_animations = TRUE;
    if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &system_animations, 0)) {
        system_animations_enabled_ = system_animations != FALSE;
        animations_enabled_ = system_animations_enabled_;
    }
    if (!animations_enabled_) {
        ui_state_.view_fade = 1.0f;
        ui_state_.view_slide = 0.0f;
        ui_state_.state_pulse = 0.0f;
        ui_state_.hover_blend = 1.0f;
    }

    // Standalone layout: normally store data beside the executable. A per-machine
    // installer marker intentionally overrides that and forces all user data under
    // LocalAppData\No2Rage. Otherwise, if the beside-executable location is not
    // writable, use LocalAppData and tell the user explicitly.
    const std::filesystem::path exe_dir = executable_directory();
    const GuiDataDirectory data_directory =
        resolve_standalone_gui_data_directory(exe_dir, local_app_data_directory());
    if (data_directory.migration_failed) {
        // Never initialize an empty database in place of existing legacy
        // history when the migration could not be completed.
        error = widen_utf8(data_directory.migration_message);
        return false;
    }
    const std::filesystem::path& data_dir = data_directory.path;
    database_path_ = data_dir / L"mnm.db";
    settings_path_ = data_dir / L"gui-settings.cfg";

    const GuiSettingsLoadResult loaded_settings = load_gui_settings(settings_path_);
    applied_settings_ = loaded_settings.settings;
    apply_settings_to_ui(applied_settings_);
    settings_state_.message.clear();
    settings_state_.message_error = false;
    settings_state_.file_warning = !loaded_settings.valid;
    if (!loaded_settings.valid) {
        settings_state_.message = loaded_settings.error +
                                  " Safe defaults are in use; the invalid file was left unchanged.";
        settings_state_.message_error = true;
        settings_state_.file_notice = "Existing settings file is invalid and will not be overwritten until you click Save Settings.";
    } else if (loaded_settings.legacy_version) {
        settings_state_.file_notice = "Loaded version 1 settings with the default dark theme. Save Settings writes version 4.";
    } else if (loaded_settings.exists) {
        settings_state_.file_notice = "Loaded from data/gui-settings.cfg.";
    } else {
        std::string initial_save_error;
        if (save_gui_settings(settings_path_, loaded_settings.settings, initial_save_error)) {
            settings_state_.file_notice = "Created data/gui-settings.cfg with safe defaults.";
        } else {
            settings_state_.file_warning = true;
            settings_state_.file_notice =
                "Safe defaults loaded, but the settings file could not be created: " + initial_save_error;
        }
    }
    if (data_directory.fallback_used && !data_directory.installer_layout) {
        settings_state_.file_warning = true;
        if (!settings_state_.file_notice.empty()) {
            settings_state_.file_notice += " ";
        }
        settings_state_.file_notice = data_directory.warning + " " + settings_state_.file_notice;
        ui_state_.host_message = data_directory.warning;
        SetWindowTextW(hwnd_, L"No2Rage (Fallback data folder)");
        MessageBoxW(hwnd_, widen_utf8(data_directory.warning).c_str(), kErrorTitle,
                    MB_OK | MB_ICONWARNING);
    }

    host_ = std::make_unique<MonitoringHost>(hwnd_, kMessageSnapshot, kMessageHostStatus,
                                             kMessageShutdownDone, kMessageHostOperation,
                                             applied_settings_, database_path_, settings_path_);
    std::string host_error;
    if (!host_->start(host_error)) {
        ui_state_.host_error = true;
        ui_state_.host_message_error = true;
        ui_state_.host_message = host_error;
    }

    // The history controller opens its own read-only SQLite connection on its
    // worker thread. The worker posts a wake-up message after publishing a
    // result; the UI thread only ever touches the prebuilt view data.
    try {
        const HWND window = hwnd_;
        history_controller_ = std::make_unique<HistoryQualityController>(
            database_path_, LocalTimeMapper{},
            [window] { PostMessageW(window, kMessageHistoryQuality, 0, 0); });
    } catch (const std::exception& exception) {
        HistoryViewData failed;
        failed.error = std::string("History worker unavailable: ") + exception.what();
        history_quality_.history = failed;
        QualityViewData quality_failed;
        quality_failed.error = std::string("History worker unavailable: ") + exception.what();
        history_quality_.quality = quality_failed;
    }

    // Public IP / geolocation / ISP lookup for the Live Connection Information
    // card. One background thread performs all HTTPS requests; only a single
    // lookup runs at startup and further lookups happen only when the user
    // clicks Refresh (no polling timer).
    try {
        const HWND window = hwnd_;
        connection_controller_ = std::make_unique<ConnectionInfoController>(
            std::make_unique<IpWhoIsConnectionProvider>(std::make_shared<WinHttpClient>()),
            [window] { PostMessageW(window, kMessageConnectionInfo, 0, 0); });
        request_connection_info(false);
    } catch (const std::exception& exception) {
        ui_state_.connection.loading = false;
        ui_state_.connection.has_result = true;
        ui_state_.connection.result_ok = false;
        ui_state_.connection.result = ConnectionLookupResult{};
        ui_state_.connection.result.error =
            std::string("Connection lookup unavailable: ") + exception.what();
    }

    // Built-in DNS catalog and the DNS manager background worker. No DNS
    // settings are read or changed until the user opens the DNS page, and
    // elevation is never requested at startup.
    try {
        initialize_dns(data_dir);
    } catch (const std::exception& exception) {
        ui_state_.dns.initialized = true;
        ui_state_.dns.catalog_message =
            widen_utf8(std::string("DNS manager unavailable: ") + exception.what());
        ui_state_.dns.catalog_message_error = true;
    }

    ShowWindow(hwnd_, show_command);
    UpdateWindow(hwnd_);
    return true;
}

int AppWindow::run_message_loop() noexcept {
    MSG message{};
    for (;;) {
        const BOOL result = GetMessageW(&message, nullptr, 0, 0);
        if (result == -1) return 1;
        if (result == 0) return static_cast<int>(message.wParam);
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

LRESULT CALLBACK AppWindow::window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
        auto* self = create ? static_cast<AppWindow*>(create->lpCreateParams) : nullptr;
        if (!self) return FALSE;
        self->hwnd_ = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return DefWindowProcW(window, message, wparam, lparam);
    }
    auto* self = reinterpret_cast<AppWindow*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (!self) return DefWindowProcW(window, message, wparam, lparam);
    return self->handle_message(message, wparam, lparam);
}

LRESULT AppWindow::handle_message(UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_GETMINMAXINFO: {
        auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
        const UINT dpi = client_dpi(hwnd_);
        info->ptMinTrackSize.x = MulDiv(kMinimumWidthDip, dpi, kFallbackDpi);
        info->ptMinTrackSize.y = MulDiv(kMinimumHeightDip, dpi, kFallbackDpi);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_SIZE:
        if (history_quality_.view == DashboardViewMode::Live) {
            float width_dip = 0.0f;
            float height_dip = 0.0f;
            client_size_dip(width_dip, height_dip);
            if (width_dip > 0.0f && height_dip > 0.0f) {
                const std::size_t page = view_.normalize_chart_legend_page(
                    width_dip, height_dip, model_, ui_state_);
                if (page != ui_state_.chart_legend_page) {
                    ui_state_.chart_legend_page = page;
                    validate_focus();
                }
            }
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    case WM_DPICHANGED:
        if (lparam != 0) {
            on_dpi_changed(HIWORD(wparam), *reinterpret_cast<const RECT*>(lparam));
        }
        return 0;
    case WM_MOUSEMOVE:
        on_mouse_move(lparam);
        return 0;
    case WM_MOUSELEAVE:
        tracking_mouse_ = false;
        if (hot_control_ != DashboardControl::None || pressed_control_ != DashboardControl::None) {
            hot_control_ = DashboardControl::None;
            pressed_control_ = DashboardControl::None;
            pressed_index_ = 0;
            ui_state_.hot_control_index = 0;
            ui_state_.pressed_control_index = 0;
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONDOWN:
        on_left_button_down(lparam);
        return 0;
    case WM_LBUTTONUP:
        on_left_button_up(lparam);
        return 0;
    case WM_MOUSEWHEEL:
        if (history_quality_.view == DashboardViewMode::Dns &&
            !ui_state_.dns.confirmation.active && !ui_state_.dns.form.open) {
            POINT point{static_cast<short>(LOWORD(lparam)), static_cast<short>(HIWORD(lparam))};
            ScreenToClient(hwnd_, &point);
            const float dpi = static_cast<float>(dpi_ == 0 ? kFallbackDpi : dpi_);
            const float x_dip = static_cast<float>(point.x) * 96.0f / dpi;
            const float y_dip = static_cast<float>(point.y) * 96.0f / dpi;
            const long wheel_delta = static_cast<short>(HIWORD(wparam));
            if (ui_state_.dns.benchmark.open) {
                if (dns_benchmark_point_in_scroll_area(x_dip, y_dip)) {
                    scroll_dns_benchmark(wheel_delta);
                }
            } else if (dns_catalog_point_in_scroll_area(x_dip, y_dip)) {
                scroll_dns_catalog(wheel_delta);
            }
        }
        return 0;
    case WM_CAPTURECHANGED:
        ui_state_.dns.catalog_scrollbar_dragging = false;
        ui_state_.dns.catalog_scrollbar_drag_offset = 0.0f;
        ui_state_.dns.benchmark.result_scrollbar_dragging = false;
        ui_state_.dns.benchmark.result_scrollbar_drag_offset = 0.0f;
        if (pressed_control_ != DashboardControl::None) {
            pressed_control_ = DashboardControl::None;
            pressed_index_ = 0;
            ui_state_.pressed_control_index = 0;
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    case WM_CHAR:
        on_char(wparam);
        return 0;
    case WM_KEYDOWN:
        on_key_down(wparam);
        return 0;
    case WM_TIMER:
        on_timer(wparam);
        return 0;
    case WM_PAINT:
        on_paint();
        return 0;
    case kMessageSnapshot:
        on_snapshot_message();
        return 0;
    case kMessageHostStatus:
        on_host_status_message();
        return 0;
    case kMessageShutdownDone:
        on_shutdown_done();
        return 0;
    case kMessageHistoryQuality:
        on_history_quality_message();
        return 0;
    case kMessageHostOperation:
        on_host_operation_message();
        return 0;
    case kMessageConnectionInfo:
        on_connection_info_message();
        return 0;
    case kMessageDns:
        on_dns_message();
        return 0;
    case kMessageDnsBenchmark:
        on_dns_benchmark_message();
        return 0;
    case WM_CLOSE:
        if (closing_) return 0;
        cancel_dns_benchmark();
        closing_ = true;
        ui_state_.closing = true;
        hot_control_ = DashboardControl::None;
        pressed_control_ = DashboardControl::None;
        pressed_index_ = 0;
        ui_state_.hot_control_index = 0;
        ui_state_.pressed_control_index = 0;
        focused_control_ = DashboardControl::None;
        focused_index_ = 0;
        stop_animation_timer();
        if (history_controller_) history_controller_->cancel_all();
        history_quality_.history_loading = false;
        history_quality_.quality_loading = false;
        if (GetCapture() == hwnd_) ReleaseCapture();
        if (host_) {
            host_->request_shutdown();
        } else {
            PostMessageW(hwnd_, kMessageShutdownDone, 0, 0);
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    case WM_DESTROY:
        stop_animation_timer();
        if (dns_benchmark_session_) dns_benchmark_session_->cancel();
        if (GetCapture() == hwnd_) ReleaseCapture();
        graphics_.release_device_resources();
        if (host_) host_->request_shutdown();
        PostQuitMessage(0);
        return 0;
    case WM_NCDESTROY: {
        HWND window = hwnd_;
        graphics_.release_device_resources();
        if (window) SetWindowLongPtrW(window, GWLP_USERDATA, 0);
        hwnd_ = nullptr;
        return DefWindowProcW(window, message, wparam, lparam);
    }
    default:
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    }
}

void AppWindow::on_dpi_changed(UINT new_dpi, const RECT& suggested) noexcept {
    dpi_ = new_dpi == 0 ? kFallbackDpi : new_dpi;
    // The suggested rectangle is already scaled by Windows for the new monitor.
    graphics_.release_device_resources();
    const int width = suggested.right - suggested.left;
    const int height = suggested.bottom - suggested.top;
    if (width > 0 && height > 0) {
        SetWindowPos(hwnd_, nullptr, suggested.left, suggested.top, width, height,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::on_paint() noexcept {
    PAINTSTRUCT paint{};
    BeginPaint(hwnd_, &paint);
    RECT client{};
    GetClientRect(hwnd_, &client);
    const UINT width = static_cast<UINT>(std::max<LONG>(0, client.right - client.left));
    const UINT height = static_cast<UINT>(std::max<LONG>(0, client.bottom - client.top));

    HRESULT failure = S_OK;
    bool recreate = false;
    if (width > 0 && height > 0) {
        HRESULT hr = graphics_.ensure_render_target(hwnd_, width, height, dpi_);
        if (hr == D2DERR_RECREATE_TARGET) {
            graphics_.release_device_resources();
            recreate = true;
        } else if (FAILED(hr)) {
            failure = hr;
        } else {
            hr = view_.render(graphics_, model_, alerts_model_, ui_state_, history_quality_,
                              targets_state_, settings_state_, hot_control_, pressed_control_,
                              focused_control_, focused_index_);
            if (hr == D2DERR_RECREATE_TARGET) {
                graphics_.release_device_resources();
                recreate = true;
            } else if (FAILED(hr)) {
                failure = hr;
            }
        }
    }
    EndPaint(hwnd_, &paint);

    if (recreate) {
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    if (FAILED(failure) && !graphics_error_reported_) {
        graphics_error_reported_ = true;
        const std::wstring message = format_graphics_error(failure);
        MessageBoxW(hwnd_, message.c_str(), kErrorTitle, MB_OK | MB_ICONERROR);
        PostMessageW(hwnd_, WM_CLOSE, 0, 0);
    }
}

void AppWindow::on_snapshot_message() {
    if (!host_) return;
    const MonitoringHostUpdate update = host_->take_pending_update();
    bool changed = false;
    if (update.snapshot) {
        if (model_.apply(*update.snapshot)) changed = true;
        if (alerts_model_.apply_snapshot(*update.snapshot)) changed = true;
        const std::size_t notification_count = ui_state_.notifications.size();
        record_snapshot_notifications(*update.snapshot);
        record_diagnostic_notifications();
        if (ui_state_.notifications.size() != notification_count) changed = true;
    }
    const auto now = std::chrono::system_clock::now();
    for (const auto& notice : update.alerts) {
        // The sound channel is enforced by AlertEngine; the visual channel is
        // the Live alert feed owned by this window.
        GuiNotificationCategory category = GuiNotificationCategory::TargetUpDown;
        if (notice.alert.type == AlertType::PacketLoss) {
            category = GuiNotificationCategory::PacketLoss;
        } else if (notice.alert.type == AlertType::AverageJitter) {
            category = GuiNotificationCategory::Jitter;
        }
        if (!should_display_notification(category)) continue;
        if (alerts_model_.record_alert(notice, now)) changed = true;
    }
    if (alerts_model_.add_dropped_alerts(update.dropped_alerts)) changed = true;
    if (model_.has_snapshot()) {
        const std::size_t total = model_.snapshot().targets.size();
        const std::size_t max_page = total == 0 ? 0 : (total - 1) / target_page_size;
        if (targets_state_.page > max_page) targets_state_.page = max_page;
        std::vector<Target> live_targets;
        live_targets.reserve(model_.snapshot().targets.size());
        for (const auto& entry : model_.snapshot().targets) live_targets.push_back(entry.target);
        std::size_t expanded_before = ui_state_.live_rows.expanded_ids().size();
        ui_state_.live_rows.prune(live_targets);
        if (ui_state_.live_rows.expanded_ids().size() != expanded_before) changed = true;
        float width_dip = 0.0f;
        float height_dip = 0.0f;
        client_size_dip(width_dip, height_dip);
        if (width_dip > 0.0f && height_dip > 0.0f) {
            const std::size_t page =
                view_.normalize_chart_legend_page(width_dip, height_dip, model_, ui_state_);
            if (page != ui_state_.chart_legend_page) {
                ui_state_.chart_legend_page = page;
                changed = true;
            }
        }
        if (!targets_state_.busy && !targets_state_.edit_id.empty()) {
            bool still_exists = false;
            for (const auto& entry : model_.snapshot().targets) {
                if (widen_utf8(entry.target.id) == targets_state_.edit_id) {
                    still_exists = true;
                    break;
                }
            }
            if (!still_exists) {
                reset_target_form();
                changed = true;
            }
        }
    }
    update_live_state_pulse();
    validate_focus();
    if (changed && hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::on_host_status_message() {
    if (!host_) return;
    const MonitoringHostStatus status = host_->status();
    if (status.error && !status.message.empty() && ui_state_.host_message != status.message) {
        push_notification(NotificationKind::Monitoring,
                          status.phase == HostPhase::Error ? NotificationSeverity::Critical
                                                            : NotificationSeverity::Warning,
                          L"Monitoring service",
                          widen_utf8(status.message));
    }
    ui_state_.host_ready = status.session_ready;
    ui_state_.host_running = status.monitoring_running;
    // A failed Start/Stop command keeps the ready session usable and shows a
    // red banner; only a host/session startup failure locks the controls.
    ui_state_.host_error = status.phase == HostPhase::Error;
    ui_state_.host_message_error = status.error;
    history_quality_.current_session_id = status.session_id;
    if (!status.message.empty()) ui_state_.host_message = status.message;
    if (status.phase == HostPhase::Ready || status.phase == HostPhase::Error) {
        ui_state_.command_pending = false;
    }
    if (status.phase == HostPhase::Stopped) {
        ui_state_.command_pending = true;
    }
    if (status.monitoring_running) targets_state_.focus = 0;
    update_live_state_pulse();
    validate_focus();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::push_notification(NotificationKind kind, NotificationSeverity severity,
                                  std::wstring title, std::wstring detail) {
    GuiNotificationCategory category = GuiNotificationCategory::Session;
    switch (kind) {
    case NotificationKind::Monitoring: category = GuiNotificationCategory::Session; break;
    case NotificationKind::Target: category = GuiNotificationCategory::TargetUpDown; break;
    case NotificationKind::Alert: category = GuiNotificationCategory::PacketLoss; break;
    case NotificationKind::Diagnostic: category = GuiNotificationCategory::Diagnostics; break;
    }
    const GuiNotificationPreference preference = notification_preference(category);
    if (settings_state_.sound_enabled && preference.sound) (void)notification_sound_.play();
    if (!settings_state_.visual_enabled || !preference.visual) return;
    NotificationUi item;
    item.kind = kind;
    item.severity = severity;
    item.title = std::move(title);
    item.detail = std::move(detail);
    item.observed_at = std::chrono::system_clock::now();
    ui_state_.notifications.insert(ui_state_.notifications.begin(), std::move(item));
    constexpr std::size_t kMaxObservedNotifications = 80;
    if (ui_state_.notifications.size() > kMaxObservedNotifications) {
        ui_state_.notifications.resize(kMaxObservedNotifications);
    }
}

void AppWindow::record_diagnostic_notifications() {
    std::map<std::string, int, std::less<>> current_states;
    const auto record = [&](const DiagnosticFinding& finding) {
        const std::string key = std::string(diagnostic_category_name(finding.category)) + ":" +
                                finding.scope_id;
        const int state = static_cast<int>(finding.state) * 16 +
                          static_cast<int>(finding.severity) * 4 + static_cast<int>(finding.basis);
        current_states[key] = state;
        const auto previous = last_diagnostic_states_.find(key);
        if (previous != last_diagnostic_states_.end() && previous->second == state) return;
        NotificationSeverity severity = NotificationSeverity::Info;
        if (finding.state == DiagnosticState::Cleared) {
            severity = NotificationSeverity::Success;
        } else if (finding.severity == DiagnosticSeverity::Critical) {
            severity = NotificationSeverity::Critical;
        } else if (finding.severity == DiagnosticSeverity::Warning) {
            severity = NotificationSeverity::Warning;
        }
        const std::wstring label = finding.target_label.empty()
                                       ? widen_utf8(diagnostic_category_name(finding.category))
                                       : widen_utf8(finding.target_label);
        const std::wstring title = label +
                                   (finding.state == DiagnosticState::Cleared ? L" \u00B7 cleared"
                                                                              : L" \u00B7 diagnostic");
        push_notification(NotificationKind::Diagnostic, severity, title,
                          widen_utf8(finding.explanation));
    };
    for (const auto& finding : alerts_model_.active_diagnostics()) record(finding);
    for (const auto& finding : alerts_model_.cleared_diagnostics()) record(finding);
    last_diagnostic_states_ = std::move(current_states);
}

void AppWindow::record_snapshot_notifications(const MonitoringSnapshot& snapshot) {
    const int run_state = static_cast<int>(snapshot.state);
    if (last_notification_run_state_ != run_state) {
        if (snapshot.state == MonitoringRunState::Running) {
            push_notification(NotificationKind::Monitoring, NotificationSeverity::Success,
                              L"Monitoring started",
                              L"Probe interval " + std::to_wstring(snapshot.interval.count()) + L" ms");
        } else if (last_notification_run_state_ != -1) {
            push_notification(NotificationKind::Monitoring, NotificationSeverity::Info,
                              L"Monitoring stopped",
                              std::to_wstring(snapshot.cycles_completed) + L" cycles completed");
        }
        last_notification_run_state_ = run_state;
    }

    std::map<std::string, int, std::less<>> current_states;
    for (const auto& entry : snapshot.targets) {
        const int state = entry.target.enabled ? static_cast<int>(entry.status) : 3;
        current_states[entry.target.id] = state;
        const auto previous = last_target_notification_states_.find(entry.target.id);
        if (previous == last_target_notification_states_.end() || previous->second == state) continue;

        NotificationSeverity severity = NotificationSeverity::Info;
        if (!entry.target.enabled) {
            severity = NotificationSeverity::Info;
        } else if (entry.status == ConnectionStatus::Online) {
            severity = NotificationSeverity::Success;
        } else if (entry.status == ConnectionStatus::Offline) {
            severity = NotificationSeverity::Warning;
        }
        std::wstring detail = entry.target.enabled ? connection_status_label(entry.status)
                                                     : std::wstring(L"Disabled");
        detail += L" \u00B7 Loss " + notification_metric(entry.statistics.packet_loss_percent) + L"%";
        detail += L" \u00B7 Jitter " +
                  (entry.statistics.average_jitter
                       ? notification_metric(std::chrono::duration<double, std::milli>(
                                                 *entry.statistics.average_jitter).count()) + L" ms"
                       : std::wstring(L"-"));
        push_notification(NotificationKind::Target, severity, notification_target_label(entry.target),
                          std::move(detail));
    }
    last_target_notification_states_ = std::move(current_states);
}

void AppWindow::on_host_operation_message() {
    if (!host_) return;
    auto results = host_->take_operation_results();
    bool changed = false;
    for (auto& result : results) {
        if (active_operation_id_ == 0 || result.request_id != active_operation_id_) continue;
        active_operation_id_ = 0;
        changed = true;
        switch (result.kind) {
        case HostOperationKind::AddTarget:
        case HostOperationKind::EditTarget:
        case HostOperationKind::RemoveTarget: {
            targets_state_.busy = false;
            targets_state_.message = result.message;
            targets_state_.message_error = !result.success;
            if (result.success) {
                targets_state_.focus = 0;
                if (result.kind == HostOperationKind::AddTarget ||
                    result.kind == HostOperationKind::RemoveTarget) {
                    reset_target_form();
                }
            }
            break;
        }
        case HostOperationKind::ApplySettings:
            settings_state_.busy = false;
            settings_state_.focus = 0;
            settings_state_.message = result.message;
            settings_state_.message_error = !result.success;
            if (result.success) {
                applied_settings_ = pending_settings_;
                apply_settings_to_ui(applied_settings_);
                settings_state_.file_warning = false;
                settings_state_.file_notice = "Saved to data/gui-settings.cfg.";
            } else {
                // Restore every previewed preference, not only the theme.
                apply_settings_to_ui(applied_settings_);
            }
            break;
        case HostOperationKind::SetTargetColors:
            targets_state_.busy = false;
            targets_state_.message = result.message;
            targets_state_.message_error = !result.success;
            if (result.success) {
                applied_settings_.target_colors = pending_target_colors_;
            } else {
                // Roll back the optimistic chart color change.
                ui_state_.target_colors = applied_settings_.target_colors;
                model_.set_chart_colors(applied_settings_.target_colors);
            }
            break;
        }
    }
    validate_focus();
    if (changed && hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::on_char(WPARAM wparam) {
    if (closing_) return;
    const wchar_t ch = static_cast<wchar_t>(wparam);
    auto* field = static_cast<std::wstring*>(nullptr);
    std::size_t max_length = 0;
    bool address_field = false;
    bool numeric_field = false;
    if (history_quality_.view == DashboardViewMode::Targets && targets_mutable()) {
        if (targets_state_.focus == 1) {
            field = &targets_state_.name;
            max_length = 128;
        } else if (targets_state_.focus == 2) {
            field = &targets_state_.address;
            max_length = 253;
            address_field = true;
        }
        if (!field) return;
    } else if (history_quality_.view == DashboardViewMode::Settings && settings_mutable()) {
        if (settings_state_.focus == 1) {
            field = &settings_state_.interval_text;
            max_length = 9;
            numeric_field = true;
        } else if (settings_state_.focus == 2) {
            field = &settings_state_.timeout_text;
            max_length = 9;
            numeric_field = true;
        }
        if (!field) return;
    } else if (history_quality_.view == DashboardViewMode::Dns) {
        auto& dns = ui_state_.dns;
        if (dns.benchmark.open) {
            if (!dns.benchmark.query_focus || dns.benchmark.running || dns.benchmark.stopping) {
                return;
            }
            field = &dns.benchmark.query_name;
            max_length = 253;
            address_field = true;
        } else if (dns.form.open) {
            if (dns.form.focus == 1) {
                field = &dns.form.name;
                max_length = 80;
            } else if (dns.form.focus == 2) {
                field = &dns.form.primary;
                max_length = 64;
                address_field = true;
            } else if (dns.form.focus == 3) {
                field = &dns.form.secondary;
                max_length = 64;
                address_field = true;
            } else {
                return;
            }
        } else if (dns.search_focus) {
            field = &dns.search;
            max_length = 128;
        } else {
            return;
        }
    } else {
        return;
    }

    bool edited = false;
    if (ch == L'\b') {
        if (!field->empty()) {
            field->pop_back();
            edited = true;
        }
    } else if (ch >= 0x20 && ch <= 0x7E) {
        if (numeric_field) {
            if (ch >= L'0' && ch <= L'9' && field->size() < max_length) {
                field->push_back(ch);
                edited = true;
            }
        } else {
            const bool allowed = ch != L' ' || (!address_field && !field->empty());
            if (allowed && field->size() < max_length) {
                field->push_back(ch);
                edited = true;
            }
        }
    }
    if (!edited) return;
    if (history_quality_.view == DashboardViewMode::Targets) {
        targets_state_.message.clear();
        targets_state_.message_error = false;
    } else if (history_quality_.view == DashboardViewMode::Settings) {
        settings_state_.message.clear();
        settings_state_.message_error = false;
    } else {
        auto& dns = ui_state_.dns;
        if (dns.benchmark.open) {
            dns.benchmark.error.clear();
            dns.benchmark.notice.clear();
        } else {
            dns.form.error.clear();
            dns.catalog_message.clear();
            dns.catalog_message_error = false;
            if (!dns.form.open) {
                dns.catalog_scroll = 0;
                rebuild_dns_catalog_view();
            }
        }
    }
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::client_size_dip(float& width_dip, float& height_dip) const noexcept {
    width_dip = 0.0f;
    height_dip = 0.0f;
    if (!hwnd_) return;
    RECT client{};
    if (!GetClientRect(hwnd_, &client)) return;
    const float dpi = static_cast<float>(dpi_ == 0 ? kFallbackDpi : dpi_);
    width_dip = static_cast<float>(client.right - client.left) * 96.0f / dpi;
    height_dip = static_cast<float>(client.bottom - client.top) * 96.0f / dpi;
}

void AppWindow::move_focus(bool reverse) {
    float width_dip = 0.0f;
    float height_dip = 0.0f;
    client_size_dip(width_dip, height_dip);
    const std::vector<DashboardHit> controls = view_.focusable_controls(
        width_dip, height_dip, model_, ui_state_, history_quality_, targets_state_, settings_state_);
    // Moving with Tab always leaves a text field's caret behind.
    targets_state_.focus = 0;
    settings_state_.focus = 0;
    ui_state_.dns.form.focus = 0;
    ui_state_.dns.search_focus = false;
    ui_state_.dns.benchmark.query_focus = false;
    if (controls.empty()) {
        focused_control_ = DashboardControl::None;
        focused_index_ = 0;
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    std::size_t current = controls.size();
    for (std::size_t i = 0; i < controls.size(); ++i) {
        if (controls[i].control == focused_control_ && controls[i].index == focused_index_) {
            current = i;
            break;
        }
    }
    std::size_t next = 0;
    if (current == controls.size()) {
        next = reverse ? controls.size() - 1 : 0;
    } else if (reverse) {
        next = current == 0 ? controls.size() - 1 : current - 1;
    } else {
        next = (current + 1) % controls.size();
    }
    focused_control_ = controls[next].control;
    focused_index_ = controls[next].index;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::validate_focus() {
    if (focused_control_ == DashboardControl::None || !hwnd_) return;
    float width_dip = 0.0f;
    float height_dip = 0.0f;
    client_size_dip(width_dip, height_dip);
    const std::vector<DashboardHit> controls = view_.focusable_controls(
        width_dip, height_dip, model_, ui_state_, history_quality_, targets_state_, settings_state_);
    for (const auto& control : controls) {
        if (control.control == focused_control_ && control.index == focused_index_) return;
    }
    focused_control_ = DashboardControl::None;
    focused_index_ = 0;
}

void AppWindow::on_key_down(WPARAM wparam) {
    if (closing_) return;
    const UINT key = static_cast<UINT>(wparam);
    if (key == VK_TAB) {
        const bool reverse = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        move_focus(reverse);
        return;
    }
    if (key == VK_ESCAPE) {
        bool changed = focused_control_ != DashboardControl::None;
        focused_control_ = DashboardControl::None;
        focused_index_ = 0;
        if (targets_state_.focus != 0) {
            targets_state_.focus = 0;
            changed = true;
        }
        if (settings_state_.focus != 0) {
            settings_state_.focus = 0;
            changed = true;
        }
        auto& dns = ui_state_.dns;
        if (dns.benchmark.open) {
            if (dns.benchmark.running ||
                (dns_benchmark_session_ && dns_benchmark_session_->running())) {
                cancel_dns_benchmark();
            } else {
                close_dns_benchmark();
            }
            return;
        }
        if (dns.confirmation.active) {
            cancel_dns_confirmation();
            changed = true;
        } else if (dns.form.open) {
            dns.form = DnsFormUi{};
            changed = true;
        } else if (dns.adapter_dropdown_open) {
            dns.adapter_dropdown_open = false;
            changed = true;
        }
        if (dns.form.focus != 0) {
            dns.form.focus = 0;
            changed = true;
        }
        if (dns.search_focus) {
            dns.search_focus = false;
            changed = true;
        }
        if (changed && hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    if (history_quality_.view == DashboardViewMode::Dns && ui_state_.dns.benchmark.open) {
        auto& benchmark = ui_state_.dns.benchmark;
        const bool result_focus =
            focused_control_ == DashboardControl::DnsBenchmarkResultsPrev ||
            focused_control_ == DashboardControl::DnsBenchmarkResultsNext ||
            focused_control_ == DashboardControl::DnsBenchmarkResultsScrollbar;
        if (key == VK_PRIOR || key == VK_NEXT ||
            (result_focus && (key == VK_UP || key == VK_DOWN || key == VK_HOME || key == VK_END))) {
            float width_dip = 0.0f;
            float height_dip = 0.0f;
            client_size_dip(width_dip, height_dip);
            const DnsScrollInfo info = view_.dns_benchmark_scroll_info(width_dip, height_dip, ui_state_);
            const std::size_t page = std::max<std::size_t>(1, info.visible_rows);
            std::size_t next = benchmark.result_scroll;
            if (key == VK_PRIOR) next = next > page ? next - page : 0;
            if (key == VK_NEXT) next = std::min(info.max_scroll, next + page);
            if (key == VK_UP) next = next > 0 ? next - 1 : 0;
            if (key == VK_DOWN) next = std::min(info.max_scroll, next + 1);
            if (key == VK_HOME) next = 0;
            if (key == VK_END) next = info.max_scroll;
            benchmark.result_scroll = next;
            if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
    }
    if (key != VK_RETURN && key != VK_SPACE) return;
    // While typing in a text field, Space belongs to the field and Enter is
    // ignored here (buttons are activated by leaving the field with Tab).
    const bool editing_text =
        (history_quality_.view == DashboardViewMode::Targets && targets_state_.focus != 0) ||
        (history_quality_.view == DashboardViewMode::Settings && settings_state_.focus != 0) ||
        (history_quality_.view == DashboardViewMode::Dns &&
         (ui_state_.dns.search_focus || ui_state_.dns.form.focus != 0 ||
          ui_state_.dns.benchmark.query_focus));
    if (editing_text) return;
    if (focused_control_ == DashboardControl::None) return;
    validate_focus();
    if (focused_control_ == DashboardControl::None) return;

    const DashboardControl control = focused_control_;
    const std::size_t index = focused_index_;
    if (control == DashboardControl::ToggleMonitoring) {
        request_toggle_monitoring();
    } else {
        activate_control(control, index);
    }
    validate_focus();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::request_start_stop(bool start) {
    if (!host_ || closing_) return;
    targets_state_.focus = 0;
    settings_state_.focus = 0;
    ui_state_.command_pending = true;
    if (start) {
        host_->request_start();
    } else {
        host_->request_stop();
    }
}

void AppWindow::request_toggle_monitoring() {
    if (!host_ || closing_) return;
    const MonitoringToggleState toggle = monitoring_toggle_state(
        ui_state_.host_ready, ui_state_.host_running, ui_state_.command_pending, closing_,
        ui_state_.host_error);
    if (!toggle.enabled) return;
    request_start_stop(toggle.action == MonitoringToggleAction::Start);
}

void AppWindow::on_timer(WPARAM wparam) {
    if (wparam == kAnimationTimerId) {
        tick_animation();
        return;
    }
}

int AppWindow::live_state_key() const noexcept {
    if (ui_state_.host_error) return 4;
    if (!ui_state_.host_ready) return 0;
    if (model_.run_state() == MonitoringRunState::Running) return 2;
    return 3;
}

void AppWindow::update_live_state_pulse() {
    const int key = live_state_key();
    if (last_live_state_ != -1 && key != last_live_state_ && animations_enabled_) {
        ui_state_.state_pulse = 1.0f;
        start_animation_timer();
    }
    last_live_state_ = key;
}

void AppWindow::start_animation_timer() {
    if (!animations_enabled_ || animation_timer_active_ || !hwnd_) return;
    last_animation_tick_ = GetTickCount64();
    if (SetTimer(hwnd_, kAnimationTimerId, kAnimationIntervalMs, nullptr) != 0) {
        animation_timer_active_ = true;
    }
}

void AppWindow::stop_animation_timer() {
    if (animation_timer_active_ && hwnd_) KillTimer(hwnd_, kAnimationTimerId);
    animation_timer_active_ = false;
    last_animation_tick_ = 0;
}

void AppWindow::tick_animation() {
    if (!animations_enabled_) {
        ui_state_.view_fade = 1.0f;
        ui_state_.view_slide = 0.0f;
        ui_state_.state_pulse = 0.0f;
        ui_state_.hover_blend = 1.0f;
        stop_animation_timer();
        return;
    }
    const std::uint64_t now = GetTickCount64();
    const float dt = last_animation_tick_ == 0 || now <= last_animation_tick_
                         ? 16.0f
                         : static_cast<float>(std::min<std::uint64_t>(now - last_animation_tick_, 50));
    last_animation_tick_ = now;
    // Exponential ease-out per property; each value converges to its resting
    // target and the timer is released as soon as everything has settled.
    auto ease = [dt](float value, float target, float tau_ms) {
        const float factor = std::exp(-dt / tau_ms);
        return target + (value - target) * factor;
    };
    ui_state_.view_fade = ease(ui_state_.view_fade, 1.0f, 42.0f);
    ui_state_.view_slide = ease(ui_state_.view_slide, 0.0f, 48.0f);
    ui_state_.state_pulse = ease(ui_state_.state_pulse, 0.0f, 90.0f);
    ui_state_.hover_blend = ease(ui_state_.hover_blend, 1.0f, 32.0f);
    const bool settled = ui_state_.view_fade >= 0.995f && std::fabs(ui_state_.view_slide) <= 0.08f &&
                         ui_state_.state_pulse <= 0.01f && ui_state_.hover_blend >= 0.99f;
    if (settled) {
        ui_state_.view_fade = 1.0f;
        ui_state_.view_slide = 0.0f;
        ui_state_.state_pulse = 0.0f;
        ui_state_.hover_blend = 1.0f;
        stop_animation_timer();
    }
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::trigger_view_transition(int direction) {
    focused_control_ = DashboardControl::None;
    focused_index_ = 0;
    targets_state_.focus = 0;
    settings_state_.focus = 0;
    if (!animations_enabled_) return;
    ui_state_.view_fade = 0.0f;
    ui_state_.view_slide = direction >= 0 ? 10.0f : -10.0f;
    start_animation_timer();
}

void AppWindow::request_connection_info(bool force_refresh) {
    if (closing_) return;
    auto& state = ui_state_.connection;
    if (!connection_controller_) {
        state.loading = false;
        return;
    }
    state.loading = true;
    try {
        connection_generation_ = connection_controller_->request(force_refresh);
    } catch (const std::exception& exception) {
        state.loading = false;
        state.has_result = true;
        state.result_ok = false;
        state.result = ConnectionLookupResult{};
        state.result.error = std::string("Connection lookup unavailable: ") + exception.what();
    }
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::on_connection_info_message() {
    if (closing_ || !connection_controller_) return;
    bool changed = false;
    if (auto update = connection_controller_->try_take()) {
        if (update->generation == connection_generation_) {
            auto& state = ui_state_.connection;
            state.loading = false;
            state.has_result = true;
            state.result_ok = update->result.ok;
            state.result = std::move(update->result);
            if (state.result_ok) {
                state.has_last_success = true;
                state.last_success = update->completed_at;
            }
            changed = true;
        }
    }
    if (changed) {
        validate_focus();
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void AppWindow::initialize_dns(const std::filesystem::path& data_directory) {
    dns_catalog_path_ = data_directory / L"dns-catalog.json";
    dns_rollback_path_ = data_directory / L"dns-rollback.json";
    ui_state_.dns = DnsUiState{};
    ui_state_.dns.initialized = true;

    std::string seed = load_embedded_text_resource(IDR_DNS_CATALOG_SEED);
    if (seed.empty()) {
        const std::filesystem::path candidates[] = {
            executable_directory() / L"mobin-dns-catalog-seed.json",
            std::filesystem::path(L"mobin-dns-catalog-seed.json")};
        for (const auto& candidate : candidates) {
            std::ifstream input(candidate, std::ios::binary);
            if (!input) continue;
            std::string bytes((std::istreambuf_iterator<char>(input)),
                              std::istreambuf_iterator<char>());
            if (!bytes.empty()) {
                seed = std::move(bytes);
                break;
            }
        }
    }
    std::string seed_error;
    if (seed.empty() || !dns_catalog_.import_seed(seed, &seed_error)) {
        ui_state_.dns.catalog_message =
            widen_utf8(seed_error.empty()
                           ? std::string("Built-in DNS catalog resource is missing.")
                           : std::string("Built-in DNS catalog could not be loaded: ") + seed_error);
        ui_state_.dns.catalog_message_error = true;
    }

    std::string state_error;
    if (!dns_catalog_.load_state(dns_catalog_path_, &state_error)) {
        ui_state_.dns.catalog_message =
            widen_utf8(std::string("DNS catalog user state could not be loaded: ") + state_error);
        ui_state_.dns.catalog_message_error = true;
    }
    rebuild_dns_catalog_view();

    dns_rollback_store_ = std::make_shared<DnsRollbackStore>();
    auto system = std::make_shared<WindowsDnsSystemApi>();
    auto elevation =
        std::make_shared<WindowsDnsElevationRunner>(data_directory, executable_path());
    auto flush = std::make_shared<WindowsDnsFlushRunner>();
    const HWND window = hwnd_;
    dns_controller_ = std::make_unique<DnsController>(
        system, elevation, flush, dns_rollback_store_,
        [window] { PostMessageW(window, kMessageDns, 0, 0); }, std::function<std::int64_t()>{},
        dns_rollback_path_);
    initialize_dns_benchmark();
}

void AppWindow::initialize_dns_benchmark() {
    try {
        auto dns_client = std::make_shared<WindowsDnsQueryClient>();
        auto tcp_client = std::make_shared<WindowsTcpDnsQueryClient>();
        auto icmp_client = std::make_shared<WindowsIcmpEchoClient>();
        const HWND window = hwnd_;
        dns_benchmark_session_ = std::make_unique<DnsBenchmarkSession>(
            std::move(dns_client), std::move(icmp_client),
            [this, window] {
                // Coalesce wake-ups while a high-rate local server is responding.
                // The UI always takes the newest complete snapshot on delivery.
                bool expected = false;
                if (!dns_benchmark_notify_pending_.compare_exchange_strong(
                        expected, true, std::memory_order_acq_rel)) {
                    return;
                }
                if (!PostMessageW(window, kMessageDnsBenchmark, 0, 0)) {
                    dns_benchmark_notify_pending_.store(false, std::memory_order_release);
                }
            },
            std::shared_ptr<DnsBenchmarkClock>{}, std::move(tcp_client));
    } catch (const std::exception& exception) {
        ui_state_.dns.benchmark.error =
            widen_utf8(std::string("DNS benchmark unavailable: ") + exception.what());
    } catch (...) {
        ui_state_.dns.benchmark.error = L"DNS benchmark unavailable: the Windows clients could not be created.";
    }
}

void AppWindow::on_dns_benchmark_message() {
    dns_benchmark_notify_pending_.store(false, std::memory_order_release);
    if (closing_ || !dns_benchmark_session_) return;
    auto& benchmark = ui_state_.dns.benchmark;
    const bool was_running = benchmark.running;
    benchmark.snapshot = dns_benchmark_session_->snapshot();
    benchmark.has_snapshot = benchmark.snapshot.status != DnsBenchmarkStatus::Idle;
    benchmark.running = dns_benchmark_session_->running();
    benchmark.stopping = benchmark.running && benchmark.stopping;
    if (!benchmark.running) benchmark.stopping = false;
    float width_dip = 0.0f;
    float height_dip = 0.0f;
    client_size_dip(width_dip, height_dip);
    if (width_dip > 0.0f && height_dip > 0.0f) {
        const DnsScrollInfo info = view_.dns_benchmark_scroll_info(width_dip, height_dip, ui_state_);
        benchmark.result_scroll = std::min(benchmark.result_scroll, info.max_scroll);
    }
    if (was_running && !benchmark.running && focused_control_ == DashboardControl::DnsBenchmarkCancel) {
        focused_control_ = benchmark.catalog_available ? DashboardControl::DnsBenchmarkTestAll
                                                       : DashboardControl::DnsBenchmarkClose;
        focused_index_ = 0;
    }
    validate_focus();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::open_dns_benchmark() {
    auto& dns = ui_state_.dns;
    if (closing_ || dns.operation_busy || dns.flush_busy || dns.confirmation.active || dns.form.open) {
        return;
    }
    dns.benchmark.open = true;
    dns.benchmark.advanced_open = false;
    dns.benchmark.query_focus = false;
    dns.adapter_dropdown_open = false;
    dns.search_focus = false;
    dns.form.focus = 0;
    focused_control_ = dns.benchmark.catalog_available
                           ? DashboardControl::DnsBenchmarkTestAll
                           : DashboardControl::DnsBenchmarkAdvancedToggle;
    focused_index_ = 0;
    hot_control_ = DashboardControl::None;
    pressed_control_ = DashboardControl::None;
    pressed_index_ = 0;
    ui_state_.hot_control_index = 0;
    ui_state_.pressed_control_index = 0;
    validate_focus();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::begin_dns_benchmark(DnsBenchmarkScope scope, std::size_t filtered_index) {
    auto& dns = ui_state_.dns;
    auto& benchmark = dns.benchmark;
    if (closing_ || dns.operation_busy || dns.flush_busy || dns.confirmation.active || dns.form.open) {
        return;
    }
    if (dns_benchmark_session_ && dns_benchmark_session_->running()) return;
    benchmark.open = true;
    dns.adapter_dropdown_open = false;
    dns.search_focus = false;
    dns.form.focus = 0;
    benchmark.has_snapshot = false;
    benchmark.snapshot = DnsBenchmarkSnapshot{};
    benchmark.result_scroll = 0;
    benchmark.error.clear();
    benchmark.notice.clear();
    benchmark.stopping = false;
    benchmark.query_focus = false;
    benchmark.scope = scope;

    const std::optional<std::string> query_name =
        dns_benchmark_query_name_from_text(benchmark.query_name);
    if (!query_name) {
        benchmark.error =
            L"Query hostname must be a valid ASCII DNS hostname, for example example.com.";
        benchmark.query_focus = true;
        focused_control_ = DashboardControl::DnsBenchmarkQueryField;
        focused_index_ = 0;
        validate_focus();
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    benchmark.query_name = widen_utf8(*query_name);

    if (scope == DnsBenchmarkScope::Individual) {
        if (filtered_index >= dns_filtered_entries_.size()) {
            benchmark.error = L"That DNS catalog row is no longer available.";
            focused_control_ = DashboardControl::DnsBenchmarkClose;
            focused_index_ = 0;
            if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
        const DnsCatalogEntry& entry = dns_filtered_entries_[filtered_index];
        benchmark.individual_label = widen_utf8(entry.name);
        const DnsBenchmarkTargetCollectionUi individual = dns_benchmark_entry_targets(entry);
        benchmark.individual_targets = individual.targets;
        benchmark.has_individual_selection = true;
    }

    benchmark.dns_queries_per_server = std::clamp(
        benchmark.dns_queries_per_server, dns_benchmark_min_queries_per_server,
        dns_benchmark_max_queries_per_server);
    benchmark.icmp_probes_per_server = std::clamp(
        benchmark.icmp_probes_per_server, dns_benchmark_min_icmp_probes_per_server,
        dns_benchmark_max_icmp_probes_per_server);
    benchmark.concurrency = std::clamp(benchmark.concurrency, dns_benchmark_min_concurrency,
                                      dns_benchmark_max_concurrency);

    DnsBenchmarkTargetCollectionUi targets;
    if (scope == DnsBenchmarkScope::All) {
        // All means the complete visible catalog, not the current search/filter.
        targets = dns_benchmark_catalog_targets(dns_catalog_.visible_entries());
        benchmark.run_description = L"All catalog DNS";
    } else if (scope == DnsBenchmarkScope::Selected) {
        targets = dns_benchmark_selected_targets(dns, dns_catalog_.visible_entries());
        benchmark.run_description = L"Selected DNS";
    } else {
        targets.targets = benchmark.individual_targets;
        benchmark.run_description = L"Individual: " + benchmark.individual_label;
    }
    if (!dns_benchmark_session_) {
        benchmark.error = benchmark.error.empty()
                              ? L"The DNS benchmark session is unavailable."
                              : benchmark.error;
        focused_control_ = DashboardControl::DnsBenchmarkClose;
        focused_index_ = 0;
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    if (targets.targets.empty()) {
        if (scope == DnsBenchmarkScope::Selected) {
            benchmark.error =
                L"No literal DNS server is selected. Choose a catalog entry or static server address; Automatic (DHCP) is not used.";
        } else if (scope == DnsBenchmarkScope::Individual) {
            benchmark.error = L"This catalog row has no valid literal DNS addresses.";
        } else {
            benchmark.error = L"The catalog has no valid literal DNS addresses.";
        }
        focused_control_ = DashboardControl::DnsBenchmarkClose;
        focused_index_ = 0;
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    std::wstring transport_description;
    if (benchmark.udp_enabled) transport_description = L"UDP/53";
    if (benchmark.tcp_enabled) {
        if (!transport_description.empty()) transport_description += L"+";
        transport_description += L"TCP/53";
    }
    if (!transport_description.empty()) benchmark.run_description += L" · " + transport_description;
    benchmark.run_description += L" · " + std::to_wstring(targets.targets.size()) + L" servers";
    benchmark.run_description += L" · " + std::to_wstring(benchmark.dns_queries_per_server) +
                                 L" DNS queries/server";
    benchmark.run_description += L" · query " + widen_utf8(*query_name);
    if (benchmark.icmp_enabled) {
        benchmark.run_description += L" · " + std::to_wstring(benchmark.icmp_probes_per_server) +
                                     L" ICMP probes/server";
    }
    if (targets.capped_addresses > 0) {
        benchmark.notice = L"First " + std::to_wstring(targets.targets.size()) + L" of " +
                           std::to_wstring(targets.targets.size() + targets.capped_addresses) +
                           L" valid literal servers; " + std::to_wstring(targets.capped_addresses) +
                           L" omitted by the explicit caller workload limit.";
    }
    if (targets.invalid_addresses > 0) {
        if (!benchmark.notice.empty()) benchmark.notice += L" ";
        benchmark.notice += L"Invalid addresses skipped: " + std::to_wstring(targets.invalid_addresses) + L".";
    }
    if (targets.duplicate_addresses > 0) {
        if (!benchmark.notice.empty()) benchmark.notice += L" ";
        benchmark.notice += L"Duplicate addresses merged: " + std::to_wstring(targets.duplicate_addresses) + L".";
    }

    DnsBenchmarkPlan plan;
    plan.targets = std::move(targets.targets);
    plan.dns_queries_per_server = benchmark.dns_queries_per_server;
    plan.icmp_probes_per_server = benchmark.icmp_probes_per_server;
    plan.query_timeout = dns_benchmark_default_query_timeout;
    plan.concurrency = benchmark.concurrency;
    plan.udp_enabled = benchmark.udp_enabled;
    plan.tcp_enabled = benchmark.tcp_enabled;
    plan.icmp_enabled = benchmark.icmp_enabled;
    plan.query_name = *query_name;
    std::string start_error;
    if (!dns_benchmark_session_->start(std::move(plan), &start_error)) {
        benchmark.error = widen_utf8(start_error);
        benchmark.running = false;
        benchmark.stopping = false;
        focused_control_ = DashboardControl::DnsBenchmarkClose;
        focused_index_ = 0;
    } else {
        benchmark.running = true;
        benchmark.snapshot = dns_benchmark_session_->snapshot();
        benchmark.has_snapshot = true;
        focused_control_ = DashboardControl::DnsBenchmarkCancel;
        focused_index_ = 0;
    }
    validate_focus();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::cancel_dns_benchmark() {
    if (!dns_benchmark_session_) return;
    auto& benchmark = ui_state_.dns.benchmark;
    const bool was_running = dns_benchmark_session_->running();
    dns_benchmark_session_->cancel();
    benchmark.snapshot = dns_benchmark_session_->snapshot();
    benchmark.has_snapshot = benchmark.snapshot.status != DnsBenchmarkStatus::Idle;
    benchmark.running = dns_benchmark_session_->running();
    benchmark.stopping = benchmark.running && was_running;
    if (benchmark.open) {
        focused_control_ = DashboardControl::DnsBenchmarkClose;
        focused_index_ = 0;
    }
    validate_focus();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::close_dns_benchmark() {
    auto& benchmark = ui_state_.dns.benchmark;
    if (!benchmark.open) return;
    if (dns_benchmark_session_ && dns_benchmark_session_->running()) {
        dns_benchmark_session_->stop();
        benchmark.snapshot = dns_benchmark_session_->snapshot();
        benchmark.has_snapshot = benchmark.snapshot.status != DnsBenchmarkStatus::Idle;
    }
    benchmark.running = false;
    benchmark.stopping = false;
    benchmark.open = false;
    benchmark.advanced_open = false;
    benchmark.query_focus = false;
    benchmark.result_scrollbar_dragging = false;
    benchmark.result_scrollbar_drag_offset = 0.0f;
    if (GetCapture() == hwnd_) ReleaseCapture();
    hot_control_ = DashboardControl::None;
    pressed_control_ = DashboardControl::None;
    pressed_index_ = 0;
    ui_state_.hot_control_index = 0;
    ui_state_.pressed_control_index = 0;
    focused_control_ = DashboardControl::DnsBenchmarkOpen;
    focused_index_ = 0;
    validate_focus();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::request_dns_load(bool force_refresh) {
    if (!dns_controller_ || closing_) return;
    auto& dns = ui_state_.dns;
    if (!force_refresh && (dns_requested_once_ || dns.adapters_loading)) return;
    dns_requested_once_ = true;
    dns.adapters_loading = true;
    dns.adapters_error.clear();
    dns_controller_->request_refresh();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::on_dns_message() {
    if (!dns_controller_ || closing_) return;
    sync_dns_snapshot(dns_controller_->snapshot());
    validate_focus();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::rebuild_dns_catalog_view() {
    auto& dns = ui_state_.dns;
    dns.benchmark.catalog_available =
        !dns_benchmark_catalog_targets(dns_catalog_.visible_entries(), 1).targets.empty();
    DnsCatalog::CategoryFilter category = DnsCatalog::CategoryFilter::All;
    switch (dns.category_filter) {
    case DnsCatalogFilter::All: category = DnsCatalog::CategoryFilter::All; break;
    case DnsCatalogFilter::General: category = DnsCatalog::CategoryFilter::General; break;
    case DnsCatalogFilter::Family: category = DnsCatalog::CategoryFilter::Family; break;
    case DnsCatalogFilter::Secure: category = DnsCatalog::CategoryFilter::Secure; break;
    case DnsCatalogFilter::Custom: category = DnsCatalog::CategoryFilter::Custom; break;
    }
    DnsCatalog::ProtocolFilter protocol = DnsCatalog::ProtocolFilter::All;
    switch (dns.protocol_filter) {
    case DnsProtocolFilter::All: protocol = DnsCatalog::ProtocolFilter::All; break;
    case DnsProtocolFilter::Ipv4: protocol = DnsCatalog::ProtocolFilter::Ipv4; break;
    case DnsProtocolFilter::Ipv6: protocol = DnsCatalog::ProtocolFilter::Ipv6; break;
    }
    dns_filtered_entries_ =
        dns_catalog_.filtered_entries(category, protocol, narrow_utf8(dns.search));
    dns.catalog_rows.clear();
    dns.catalog_rows.reserve(dns_filtered_entries_.size());
    for (const auto& entry : dns_filtered_entries_) {
        DnsCatalogRowUi row;
        row.id = entry.id;
        row.name = widen_utf8(entry.name);
        row.category = widen_utf8(dns_category_name(entry.category));
        row.protocol = widen_utf8(dns_protocol_name(entry.protocol));
        row.primary = widen_utf8(entry.primary);
        row.secondary = widen_utf8(entry.secondary);
        row.built_in = entry.built_in;
        row.overridden = entry.built_in && dns_catalog_.has_builtin_override(entry.id);
        row.warning = dns_catalog_.has_non_global_address(entry);
        row.warning_text = widen_utf8(dns_catalog_.address_warning(entry));
        dns.catalog_rows.push_back(std::move(row));
    }
    const std::size_t total = dns.catalog_rows.size();
    float width_dip = 0.0f;
    float height_dip = 0.0f;
    client_size_dip(width_dip, height_dip);
    if (width_dip > 0.0f && height_dip > 0.0f) {
        const DnsScrollInfo info = view_.dns_scroll_info(width_dip, height_dip, ui_state_);
        dns.catalog_visible_rows = std::max<std::size_t>(1, info.visible_rows);
        dns.catalog_scroll = std::min(dns.catalog_scroll, info.max_scroll);
    } else {
        dns.catalog_visible_rows = dns_catalog_page_size;
        const std::size_t max_scroll =
            total > dns.catalog_visible_rows ? total - dns.catalog_visible_rows : 0;
        dns.catalog_scroll = std::min(dns.catalog_scroll, max_scroll);
    }
    bool selected_visible = false;
    std::size_t selected_index = 0;
    for (std::size_t i = 0; i < dns.catalog_rows.size(); ++i) {
        if (dns.catalog_rows[i].id == dns.selected_catalog_id) {
            selected_visible = true;
            selected_index = i;
            break;
        }
    }
    const bool selected_exists =
        !dns.selected_catalog_id.empty() && dns_catalog_.find(dns.selected_catalog_id).has_value();
    if (!selected_visible && !selected_exists) {
        dns.selected_catalog_id.clear();
    } else if (selected_visible) {
        if (selected_index < dns.catalog_scroll) {
            dns.catalog_scroll = selected_index;
        } else if (selected_index >= dns.catalog_scroll + dns.catalog_visible_rows) {
            dns.catalog_scroll = selected_index - dns.catalog_visible_rows + 1;
        }
    }
    dns_benchmark_refresh_selected_target_availability(dns, dns_catalog_.visible_entries());
}

void AppWindow::sync_dns_snapshot(const DnsManagerSnapshot& snapshot) {
    auto& dns = ui_state_.dns;
    dns.adapters_loading = snapshot.adapter.loading;
    dns.adapters_loaded = snapshot.adapter.loaded;
    if (!snapshot.adapter.rollback_error.empty()) {
        dns.adapters_error = widen_utf8(snapshot.adapter.rollback_error);
        if (!snapshot.adapter.error.empty()) {
            dns.adapters_error += L" " + widen_utf8(snapshot.adapter.error);
        }
    } else {
        dns.adapters_error = widen_utf8(snapshot.adapter.error);
    }
    dns.selected_adapter_guid = snapshot.adapter.selected_guid;
    dns.adapters.clear();
    dns.adapters.reserve(snapshot.adapter.adapters.size());
    for (const auto& adapter : snapshot.adapter.adapters) {
        DnsAdapterOptionUi option;
        option.guid = adapter.guid;
        option.name = adapter.name;
        option.description = adapter.description;
        option.status = adapter.status;
        option.guid_text = widen_utf8(adapter.guid);
        option.is_up = adapter.is_up;
        dns.adapters.push_back(std::move(option));
    }
    dns.dns_loading = snapshot.adapter.dns_loading;
    auto apply_current = [](DnsCurrentConfigUi& target, const std::optional<DnsServerConfig>& config,
                            const std::string& error) {
        if (config) {
            target.ok = true;
            target.mode = widen_utf8(dns_config_mode_name(config->mode));
            target.servers = join_dns_servers(config->servers);
            target.error.clear();
        } else {
            target.ok = false;
            target.mode.clear();
            target.servers.clear();
            target.error = error.empty() ? std::wstring(L"Unavailable") : widen_utf8(error);
        }
    };
    apply_current(dns.current_ipv4, snapshot.adapter.current_ipv4, snapshot.adapter.ipv4_error);
    apply_current(dns.current_ipv6, snapshot.adapter.current_ipv6, snapshot.adapter.ipv6_error);
    bool has_ipv4_rollback = false;
    bool has_ipv6_rollback = false;
    for (const auto& record : snapshot.rollback_records) {
        if (record.adapter_guid != dns.selected_adapter_guid) continue;
        if (record.protocol == DnsProtocol::Ipv4) has_ipv4_rollback = true;
        if (record.protocol == DnsProtocol::Ipv6) has_ipv6_rollback = true;
    }
    dns.has_rollback_ipv4 = has_ipv4_rollback;
    dns.has_rollback_ipv6 = has_ipv6_rollback;

    const auto& operation = snapshot.operation;
    const bool flush_operation = operation.kind == DnsOperationKind::FlushDns;
    const bool operation_active = operation.busy && operation.kind != DnsOperationKind::None &&
                                 !flush_operation;
    dns.operation_busy = operation_active;
    dns.flush_busy = flush_operation && operation.busy;
    if (flush_operation) {
        dns.flush_message = widen_utf8(operation.message);
        dns.flush_error = !operation.busy && operation.error;
        dns.flush_success = !operation.busy && operation.success;
    } else if (operation.kind != DnsOperationKind::None) {
        dns.operation_message = widen_utf8(operation.message);
        dns.operation_error = !operation.busy && operation.error;
        dns.operation_success = !operation.busy && operation.success;
    }
}

void AppWindow::select_dns_catalog_entry(std::size_t filtered_index) {
    auto& dns = ui_state_.dns;
    if (filtered_index >= dns_filtered_entries_.size()) return;
    const DnsCatalogEntry& entry = dns_filtered_entries_[filtered_index];
    dns.selected_catalog_id = entry.id;
    DnsSelectionUi& selection =
        entry.protocol == DnsProtocol::Ipv4 ? dns.ipv4_selection : dns.ipv6_selection;
    selection.active = true;
    selection.automatic = false;
    selection.entry_id = entry.id;
    selection.label = widen_utf8(entry.name);
    selection.primary = widen_utf8(entry.primary);
    selection.secondary = widen_utf8(entry.secondary);
    selection.warning = dns_catalog_.has_non_global_address(entry)
                            ? widen_utf8(dns_catalog_.address_warning(entry))
                            : std::wstring();
    dns.catalog_message.clear();
    dns.catalog_message_error = false;
    dns.operation_message.clear();
    dns.operation_error = false;
    dns.operation_success = false;
    dns_benchmark_refresh_selected_target_availability(dns, dns_catalog_.visible_entries());
}

void AppWindow::set_dns_automatic(DnsProtocol protocol) {
    auto& dns = ui_state_.dns;
    DnsSelectionUi& selection =
        protocol == DnsProtocol::Ipv4 ? dns.ipv4_selection : dns.ipv6_selection;
    selection.active = false;
    selection.automatic = true;
    selection.entry_id.clear();
    selection.label = L"Automatic (DHCP)";
    selection.primary.clear();
    selection.secondary.clear();
    selection.warning.clear();
    dns.operation_message.clear();
    dns.operation_error = false;
    dns.operation_success = false;
    dns_benchmark_refresh_selected_target_availability(dns, dns_catalog_.visible_entries());
}

void AppWindow::begin_dns_apply(bool ipv4, bool ipv6) {
    auto& dns = ui_state_.dns;
    if (dns.selected_adapter_guid.empty()) {
        dns.operation_message = L"Select a network adapter first.";
        dns.operation_error = true;
        dns.operation_success = false;
        return;
    }
    DnsApplyPlan plan;
    plan.adapter_guid = dns.selected_adapter_guid;
    plan.adapter_name = widen_utf8(dns.selected_adapter_guid);
    for (const auto& adapter : dns.adapters) {
        if (adapter.guid == dns.selected_adapter_guid) {
            plan.adapter_name = adapter.name;
            break;
        }
    }
    auto add_change = [&](DnsProtocol protocol, const DnsSelectionUi& selection) -> bool {
        if (!selection.active && !selection.automatic) return true;
        DnsServerConfig config;
        config.protocol = protocol;
        if (selection.automatic) {
            config.mode = DnsConfigMode::Automatic;
        } else {
            config.mode = DnsConfigMode::Static;
            if (!selection.primary.empty()) config.servers.push_back(narrow_utf8(selection.primary));
            if (!selection.secondary.empty()) config.servers.push_back(narrow_utf8(selection.secondary));
        }
        std::string validation_error;
        if (!validate_dns_server_config(config, &validation_error)) {
            dns.operation_message = L"Invalid DNS selection: " + widen_utf8(validation_error);
            dns.operation_error = true;
            dns.operation_success = false;
            return false;
        }
        plan.changes.push_back(DnsProtocolChange{protocol, std::move(config)});
        return true;
    };
    if (ipv4 && !add_change(DnsProtocol::Ipv4, dns.ipv4_selection)) return;
    if (ipv6 && !add_change(DnsProtocol::Ipv6, dns.ipv6_selection)) return;
    if (plan.changes.empty()) {
        if (dns.operation_error) return;
        dns.operation_message = L"Select an IPv4 or IPv6 DNS server first.";
        dns.operation_error = true;
        dns.operation_success = false;
        return;
    }

    dns_pending_plan_ = plan;
    dns_pending_restore_ = false;
    DnsConfirmationUi confirmation;
    confirmation.active = true;
    confirmation.restore = false;
    confirmation.adapter_guid = plan.adapter_guid;
    confirmation.adapter_name = plan.adapter_name;
    std::wstring provider;
    std::wstring protocols;
    std::wstring new_servers;
    std::wstring previous_servers;
    std::wstring warning;
    for (const auto& change : plan.changes) {
        if (!protocols.empty()) protocols += L" + ";
        protocols += dns_protocol_label_w(change.protocol);
        if (!new_servers.empty()) new_servers += L"; ";
        if (change.desired.mode == DnsConfigMode::Automatic) {
            new_servers += L"Automatic (DHCP)";
        } else {
            new_servers += join_dns_servers(change.desired.servers);
        }
        const DnsCurrentConfigUi& current =
            change.protocol == DnsProtocol::Ipv4 ? dns.current_ipv4 : dns.current_ipv6;
        if (!previous_servers.empty()) previous_servers += L"; ";
        previous_servers += std::wstring(dns_protocol_label_w(change.protocol)) + L": ";
        if (dns.dns_loading) {
            previous_servers += L"reading...";
        } else if (current.ok) {
            previous_servers += current.mode;
            if (!current.servers.empty()) previous_servers += L" (" + current.servers + L")";
        } else {
            previous_servers += L"not available";
        }
        const DnsSelectionUi& selection =
            change.protocol == DnsProtocol::Ipv4 ? dns.ipv4_selection : dns.ipv6_selection;
        if (change.desired.mode == DnsConfigMode::Static && !selection.label.empty() &&
            provider.find(selection.label) == std::wstring::npos) {
            if (!provider.empty()) provider += L" + ";
            provider += selection.label;
        }
        if (!selection.warning.empty()) {
            if (!warning.empty()) warning += L" ";
            warning += selection.warning;
        }
        if (change.desired.mode == DnsConfigMode::Static) {
            for (const auto& server : change.desired.servers) {
                const std::string address_warning = dns_address_warning_text(change.protocol, server);
                if (!address_warning.empty()) {
                    const std::wstring text = widen_utf8(address_warning);
                    if (warning.find(text) == std::wstring::npos) {
                        if (!warning.empty()) warning += L" ";
                        warning += text;
                    }
                }
            }
        }
    }
    confirmation.provider = provider;
    confirmation.protocols = protocols;
    confirmation.new_servers = new_servers;
    confirmation.previous_servers = previous_servers;
    confirmation.warning = warning;
    if (!is_process_elevated()) {
        if (!confirmation.warning.empty()) confirmation.warning += L" ";
        confirmation.warning +=
            L"Windows requires administrator rights to change adapter DNS. If this account is a standard user, Windows may ask for an administrator account's credentials.";
        if (plan.changes.size() > 1) {
            confirmation.warning +=
                L" A combined IPv4 and IPv6 operation may show one Windows prompt per protocol.";
        }
    }
    dns.confirmation = std::move(confirmation);
    dns.operation_message.clear();
    dns.operation_error = false;
    dns.operation_success = false;
}

void AppWindow::begin_dns_restore_previous() {
    auto& dns = ui_state_.dns;
    if (dns.selected_adapter_guid.empty()) {
        dns.operation_message = L"Select a network adapter first.";
        dns.operation_error = true;
        dns.operation_success = false;
        return;
    }
    if (!dns.has_rollback_ipv4 && !dns.has_rollback_ipv6) {
        dns.operation_message = L"No previous DNS configuration is saved for this adapter.";
        dns.operation_error = true;
        dns.operation_success = false;
        return;
    }
    DnsConfirmationUi confirmation;
    confirmation.active = true;
    confirmation.restore = true;
    confirmation.adapter_guid = dns.selected_adapter_guid;
    confirmation.adapter_name = widen_utf8(dns.selected_adapter_guid);
    for (const auto& adapter : dns.adapters) {
        if (adapter.guid == dns.selected_adapter_guid) {
            confirmation.adapter_name = adapter.name;
            break;
        }
    }
    if (dns.has_rollback_ipv4 && dns.has_rollback_ipv6) {
        confirmation.protocols = L"IPv4 + IPv6";
    } else if (dns.has_rollback_ipv4) {
        confirmation.protocols = L"IPv4";
    } else {
        confirmation.protocols = L"IPv6";
    }
    confirmation.new_servers = L"Saved previous DNS configuration";
    confirmation.previous_servers =
        std::wstring(L"IPv4: ") + dns_config_summary(dns.current_ipv4) + L"; IPv6: " +
        dns_config_summary(dns.current_ipv6);
    confirmation.warning =
        L"This restores only the saved protocol(s) on the selected adapter. Monitoring is not affected.";
    if (!is_process_elevated()) {
        confirmation.warning +=
            L" Windows may require administrator credentials if this is a standard-user account.";
    }
    dns.confirmation = std::move(confirmation);
    dns_pending_restore_ = true;
    dns.operation_message.clear();
    dns.operation_error = false;
    dns.operation_success = false;
}

void AppWindow::confirm_dns_change() {
    auto& dns = ui_state_.dns;
    if (!dns.confirmation.active) return;
    const bool restore = dns.confirmation.restore;
    const std::string adapter_guid = dns.confirmation.adapter_guid;
    dns.confirmation.active = false;
    if (!dns_controller_) {
        dns.operation_message = L"The DNS manager is unavailable.";
        dns.operation_error = true;
        dns.operation_success = false;
        return;
    }
    dns.operation_busy = true;
    dns.operation_error = false;
    dns.operation_success = false;
    if (restore) {
        dns.operation_message = L"Restoring the previous DNS configuration...";
        dns_controller_->request_restore_previous(adapter_guid, true);
    } else {
        dns.operation_message = L"Applying DNS settings...";
        dns_controller_->request_apply(dns_pending_plan_, true);
    }
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::cancel_dns_confirmation() {
    auto& dns = ui_state_.dns;
    if (!dns.confirmation.active) return;
    dns.confirmation.active = false;
    dns_pending_restore_ = false;
    dns.operation_message = L"DNS change cancelled.";
    dns.operation_error = false;
    dns.operation_success = false;
}

void AppWindow::begin_dns_form(bool editing) {
    auto& dns = ui_state_.dns;
    if (editing) {
        const std::string id = dns.selected_catalog_id;
        std::optional<DnsCatalogEntry> entry;
        if (!id.empty()) entry = dns_catalog_.find(id);
        if (!entry) {
            dns.catalog_message = L"Select a DNS entry to edit.";
            dns.catalog_message_error = true;
            return;
        }
        DnsFormUi form;
        form.open = true;
        form.editing = true;
        form.editing_builtin = entry->built_in;
        form.edit_id = entry->id;
        form.name = widen_utf8(entry->name);
        form.protocol = entry->protocol;
        form.primary = widen_utf8(entry->primary);
        form.secondary = widen_utf8(entry->secondary);
        form.focus = 1;
        dns.form = std::move(form);
    } else {
        dns.form = DnsFormUi{};
        dns.form.open = true;
        dns.form.editing = false;
        dns.form.focus = 1;
    }
    dns.catalog_message.clear();
    dns.catalog_message_error = false;
    dns.operation_message.clear();
    dns.operation_error = false;
    dns.operation_success = false;
}

void AppWindow::save_dns_form() {
    auto& dns = ui_state_.dns;
    DnsFormUi& form = dns.form;
    DnsCustomEntryInput input;
    input.name = narrow_utf8(form.name);
    input.protocol = form.protocol;
    input.primary = narrow_utf8(form.primary);
    input.secondary = narrow_utf8(form.secondary);
    std::string error;
    bool ok = false;
    std::string edited_id = form.edit_id;
    if (form.editing) {
        if (form.editing_builtin) {
            ok = dns_catalog_.edit_builtin(form.edit_id, input, &error);
        } else {
            ok = dns_catalog_.edit_custom(form.edit_id, input, &error);
        }
    } else {
        std::string new_id;
        ok = dns_catalog_.add_custom(input, &new_id, &error);
        edited_id = new_id;
    }
    if (!ok) {
        form.error = widen_utf8(error);
        return;
    }
    const bool was_editing = form.editing;
    const bool was_builtin = form.editing_builtin;
    form = DnsFormUi{};
    std::string save_error;
    const bool saved = dns_catalog_.save_state(dns_catalog_path_, &save_error);
    rebuild_dns_catalog_view();
    if (was_editing && !edited_id.empty()) {
        if (const auto entry = dns_catalog_.find(edited_id)) {
            const std::wstring label = widen_utf8(entry->name);
            const std::wstring primary = widen_utf8(entry->primary);
            const std::wstring secondary = widen_utf8(entry->secondary);
            const std::wstring warning = dns_catalog_.has_non_global_address(*entry)
                                              ? widen_utf8(dns_catalog_.address_warning(*entry))
                                              : std::wstring();
            auto update_selection = [&](DnsSelectionUi& selection) {
                if (selection.entry_id != edited_id) return;
                selection.label = label;
                selection.primary = primary;
                selection.secondary = secondary;
                selection.warning = warning;
            };
            update_selection(dns.ipv4_selection);
            update_selection(dns.ipv6_selection);
        }
    }
    dns.catalog_message = was_editing
                             ? (was_builtin
                                    ? L"Built-in DNS entry updated. Restore built-ins to undo built-in edits."
                                    : L"Custom DNS entry updated.")
                             : L"Custom DNS entry added.";
    dns.catalog_message_error = !saved;
    if (!saved) {
        dns.catalog_message += L" Catalog file could not be saved: " + widen_utf8(save_error);
    }
}

void AppWindow::delete_dns_catalog_entry() {
    auto& dns = ui_state_.dns;
    const std::string id = dns.selected_catalog_id;
    if (id.empty()) return;
    const std::optional<DnsCatalogEntry> entry = dns_catalog_.find(id);
    if (!entry) {
        dns.selected_catalog_id.clear();
        return;
    }
    const bool built_in = entry->built_in;
    const bool removed = built_in ? dns_catalog_.remove_builtin(id) : dns_catalog_.delete_custom(id);
    if (!removed) return;
    if (dns.ipv4_selection.entry_id == id) dns.ipv4_selection = DnsSelectionUi{};
    if (dns.ipv6_selection.entry_id == id) dns.ipv6_selection = DnsSelectionUi{};
    dns.selected_catalog_id.clear();
    std::string save_error;
    const bool saved = dns_catalog_.save_state(dns_catalog_path_, &save_error);
    rebuild_dns_catalog_view();
    dns.catalog_message = built_in
                             ? L"Built-in DNS entry removed. Use Restore built-ins to bring it back."
                             : L"Custom DNS entry deleted.";
    dns.catalog_message_error = !saved;
    if (!saved) {
        dns.catalog_message += L" Catalog file could not be saved: " + widen_utf8(save_error);
    }
}

void AppWindow::restore_dns_builtins() {
    auto& dns = ui_state_.dns;
    dns_catalog_.restore_builtins();
    std::string save_error;
    const bool saved = dns_catalog_.save_state(dns_catalog_path_, &save_error);
    rebuild_dns_catalog_view();
    dns.catalog_message =
        L"Built-in DNS catalog defaults restored (including edited entries). Custom entries were kept.";
    dns.catalog_message_error = !saved;
    if (!saved) {
        dns.catalog_message += L" Catalog file could not be saved: " + widen_utf8(save_error);
    }
}

void AppWindow::request_dns_flush() {
    auto& dns = ui_state_.dns;
    if (!dns_controller_) {
        dns.flush_message = L"The DNS manager is unavailable.";
        dns.flush_error = true;
        dns.flush_success = false;
        return;
    }
    dns.flush_busy = true;
    dns.flush_message = is_process_elevated()
                            ? L"Flushing the DNS cache..."
                            : L"Flushing the DNS cache. Windows may require administrator credentials.";
    dns.flush_error = false;
    dns.flush_success = false;
    dns.operation_message.clear();
    dns.operation_error = false;
    dns.operation_success = false;
    dns_controller_->request_flush(true);
}

void AppWindow::copy_dns_selection() {
    auto& dns = ui_state_.dns;
    const auto selected = dns_catalog_.find(dns.selected_catalog_id);
    if (!selected) return;
    std::wstring text = widen_utf8(selected->primary);
    if (!selected->secondary.empty()) text += L", " + widen_utf8(selected->secondary);
    bool copied = false;
    if (OpenClipboard(hwnd_)) {
        if (EmptyClipboard()) {
            const std::size_t bytes = (text.size() + 1) * sizeof(wchar_t);
            HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
            if (memory) {
                auto* destination = static_cast<wchar_t*>(GlobalLock(memory));
                if (destination) {
                    std::copy(text.begin(), text.end(), destination);
                    destination[text.size()] = L'\0';
                    GlobalUnlock(memory);
                    if (SetClipboardData(CF_UNICODETEXT, memory)) {
                        copied = true;
                    } else {
                        GlobalFree(memory);
                    }
                } else {
                    GlobalFree(memory);
                }
            }
        }
        CloseClipboard();
    }
    dns.catalog_message_error = !copied;
    dns.catalog_message =
        copied ? L"DNS address copied to the clipboard." : L"The Windows clipboard is unavailable.";
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::scroll_dns_catalog(long wheel_delta) {
    if (history_quality_.view != DashboardViewMode::Dns || ui_state_.dns.benchmark.open) return;
    auto& dns = ui_state_.dns;
    float width_dip = 0.0f;
    float height_dip = 0.0f;
    client_size_dip(width_dip, height_dip);
    if (width_dip <= 0.0f || height_dip <= 0.0f) return;
    const DnsScrollInfo info = view_.dns_scroll_info(width_dip, height_dip, ui_state_);
    if (info.max_scroll == 0) return;
    long steps = wheel_delta / WHEEL_DELTA;
    if (steps == 0) steps = wheel_delta > 0 ? 1 : -1;
    const long rows = steps * 3;
    const long long requested = static_cast<long long>(dns.catalog_scroll) - rows;
    dns.catalog_scroll = static_cast<std::size_t>(
        std::clamp<long long>(requested, 0, static_cast<long long>(info.max_scroll)));
    dns.search_focus = false;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::set_dns_catalog_scrollbar_from_y(float y_dip) {
    auto& dns = ui_state_.dns;
    float width_dip = 0.0f;
    float height_dip = 0.0f;
    client_size_dip(width_dip, height_dip);
    if (width_dip <= 0.0f || height_dip <= 0.0f) return;
    const DnsScrollInfo info = view_.dns_scroll_info(width_dip, height_dip, ui_state_);
    if (info.max_scroll == 0) return;
    const float track_height = info.track.bottom - info.track.top;
    const float thumb_height = info.thumb.bottom - info.thumb.top;
    const float travel = track_height - thumb_height;
    if (travel <= 0.0f) return;
    const float thumb_top = y_dip - dns.catalog_scrollbar_drag_offset;
    const float fraction = std::clamp((thumb_top - info.track.top) / travel, 0.0f, 1.0f);
    dns.catalog_scroll = static_cast<std::size_t>(
        fraction * static_cast<float>(info.max_scroll) + 0.5f);
    dns.search_focus = false;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::scroll_dns_benchmark(long wheel_delta) {
    if (history_quality_.view != DashboardViewMode::Dns || !ui_state_.dns.benchmark.open) return;
    auto& benchmark = ui_state_.dns.benchmark;
    float width_dip = 0.0f;
    float height_dip = 0.0f;
    client_size_dip(width_dip, height_dip);
    if (width_dip <= 0.0f || height_dip <= 0.0f) return;
    const DnsScrollInfo info = view_.dns_benchmark_scroll_info(width_dip, height_dip, ui_state_);
    if (info.max_scroll == 0) return;
    long steps = wheel_delta / WHEEL_DELTA;
    if (steps == 0) steps = wheel_delta > 0 ? 1 : -1;
    const long rows = steps * 3;
    const long long requested = static_cast<long long>(benchmark.result_scroll) - rows;
    benchmark.result_scroll = static_cast<std::size_t>(
        std::clamp<long long>(requested, 0, static_cast<long long>(info.max_scroll)));
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::set_dns_benchmark_scrollbar_from_y(float y_dip) {
    auto& benchmark = ui_state_.dns.benchmark;
    float width_dip = 0.0f;
    float height_dip = 0.0f;
    client_size_dip(width_dip, height_dip);
    if (width_dip <= 0.0f || height_dip <= 0.0f) return;
    const DnsScrollInfo info = view_.dns_benchmark_scroll_info(width_dip, height_dip, ui_state_);
    if (info.max_scroll == 0) return;
    const float track_height = info.track.bottom - info.track.top;
    const float thumb_height = info.thumb.bottom - info.thumb.top;
    const float travel = track_height - thumb_height;
    if (travel <= 0.0f) return;
    const float thumb_top = y_dip - benchmark.result_scrollbar_drag_offset;
    const float fraction = std::clamp((thumb_top - info.track.top) / travel, 0.0f, 1.0f);
    benchmark.result_scroll = static_cast<std::size_t>(
        fraction * static_cast<float>(info.max_scroll) + 0.5f);
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

bool AppWindow::dns_benchmark_point_in_scroll_area(float x_dip, float y_dip) const noexcept {
    if (history_quality_.view != DashboardViewMode::Dns || !ui_state_.dns.benchmark.open ||
        ui_state_.dns.confirmation.active || ui_state_.dns.form.open) {
        return false;
    }
    float width_dip = 0.0f;
    float height_dip = 0.0f;
    client_size_dip(width_dip, height_dip);
    if (width_dip <= 0.0f || height_dip <= 0.0f) return false;
    const DnsScrollInfo info = view_.dns_benchmark_scroll_info(width_dip, height_dip, ui_state_);
    const auto inside = [&](const D2D1_RECT_F& rect) {
        return x_dip >= rect.left && x_dip <= rect.right && y_dip >= rect.top && y_dip <= rect.bottom;
    };
    return inside(info.viewport) || inside(info.track);
}

bool AppWindow::dns_catalog_point_in_scroll_area(float x_dip, float y_dip) const noexcept {
    if (history_quality_.view != DashboardViewMode::Dns || ui_state_.dns.benchmark.open) return false;
    if (ui_state_.dns.confirmation.active || ui_state_.dns.form.open) return false;
    float width_dip = 0.0f;
    float height_dip = 0.0f;
    client_size_dip(width_dip, height_dip);
    if (width_dip <= 0.0f || height_dip <= 0.0f) return false;
    const DnsScrollInfo info = view_.dns_scroll_info(width_dip, height_dip, ui_state_);
    const auto inside = [&](const D2D1_RECT_F& rect) {
        return x_dip >= rect.left && x_dip <= rect.right && y_dip >= rect.top && y_dip <= rect.bottom;
    };
    return inside(info.viewport) || inside(info.track);
}

void AppWindow::on_history_quality_message() {
    if (closing_) return;
    bool changed = false;
    if (auto history = history_controller_ ? history_controller_->try_take_history()
                                           : std::nullopt) {
        if (history->generation == history_generation_) {
            history_quality_.history = std::move(*history);
            history_quality_.history_loading = false;
            changed = true;
        }
    }
    if (auto quality = history_controller_ ? history_controller_->try_take_quality()
                                           : std::nullopt) {
        if (quality->generation == quality_generation_) {
            history_quality_.quality = std::move(*quality);
            history_quality_.quality_loading = false;
            changed = true;
        }
    }
    if (changed && hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::request_history(std::size_t offset) {
    history_quality_.history_offset = offset;
    history_quality_.history.reset();
    history_quality_.history_loading = false;
    if (!history_controller_) return;
    history_quality_.history_loading = true;
    try {
        history_generation_ = history_controller_->request_history(
            history_quality_.history_range, offset, history_quality_.current_session_id,
            history_quality_.history_target_id);
    } catch (const std::exception& exception) {
        HistoryViewData failed;
        failed.error = exception.what();
        history_quality_.history = failed;
        history_quality_.history_loading = false;
    }
}

void AppWindow::request_quality() {
    history_quality_.quality.reset();
    history_quality_.quality_loading = false;
    if (!history_controller_) return;
    history_quality_.quality_loading = true;
    try {
        quality_generation_ = history_controller_->request_quality(history_quality_.quality_range);
    } catch (const std::exception& exception) {
        QualityViewData failed;
        failed.error = exception.what();
        history_quality_.quality = failed;
        history_quality_.quality_loading = false;
    }
}

void AppWindow::leave_history_quality_views() {
    if (history_controller_) history_controller_->cancel_all();
    history_quality_.history_loading = false;
    history_quality_.quality_loading = false;
}

void AppWindow::select_target(std::size_t index) {
    if (closing_ || targets_state_.busy || !model_.has_snapshot()) return;
    const auto& targets = model_.snapshot().targets;
    if (index >= targets.size()) return;
    const Target& target = targets[index].target;
    targets_state_.edit_id = widen_utf8(target.id);
    targets_state_.name = widen_utf8(target.display_name);
    targets_state_.address = widen_utf8(target.ipv4);
    targets_state_.enabled = target.enabled;
    targets_state_.focus = 0;
    targets_state_.message.clear();
    targets_state_.message_error = false;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::reset_target_form() {
    targets_state_.edit_id.clear();
    targets_state_.name.clear();
    targets_state_.address.clear();
    targets_state_.enabled = true;
    targets_state_.focus = 0;
}

bool AppWindow::targets_mutable() const noexcept {
    return ui_state_.host_ready && !ui_state_.command_pending && !ui_state_.host_error && !closing_ &&
           !targets_state_.busy && active_operation_id_ == 0;
}

bool AppWindow::settings_mutable() const noexcept {
    return ui_state_.host_ready && !ui_state_.host_error && !closing_ && !settings_state_.busy &&
           active_operation_id_ == 0;
}

void AppWindow::apply_settings_to_ui(const GuiSettings& settings) {
    settings_state_.interval_text = std::to_wstring(settings.interval.count());
    settings_state_.timeout_text = std::to_wstring(settings.timeout.count());
    settings_state_.sound_enabled = settings.sound_enabled;
    settings_state_.visual_enabled = settings.visual_enabled;
    settings_state_.theme = settings.theme;
    settings_state_.notifications = settings.notifications;
    settings_state_.accent = settings.accent;
    settings_state_.density = settings.density;
    settings_state_.sidebar_labels = settings.sidebar_labels;
    settings_state_.reduced_motion = settings.reduced_motion;
    settings_state_.default_history_range = settings.default_history_range;
    settings_state_.chart_grid = settings.chart_grid;
    settings_state_.chart_legend = settings.chart_legend;
    settings_state_.chart_disabled_targets = settings.chart_disabled_targets;
    history_quality_.theme = settings.theme;
    history_quality_.chart_grid = settings.chart_grid;
    history_quality_.chart_legend = settings.chart_legend;
    history_quality_.chart_disabled_targets = settings.chart_disabled_targets;
    ui_state_.accent = settings.accent;
    ui_state_.density = settings.density;
    ui_state_.sidebar_labels = settings.sidebar_labels;
    ui_state_.reduced_motion = settings.reduced_motion;
    ui_state_.show_disabled_target_series = settings.chart_disabled_targets;
    ui_state_.target_colors = settings.target_colors;
    model_.set_chart_colors(settings.target_colors);
    model_.set_series_visibility(settings.series_visibility);
    if (host_) host_->configure_notification_sound(settings.sound_enabled, settings.notifications);
    const auto to_history_range = [](GuiHistoryRange range) {
        switch (range) {
        case GuiHistoryRange::Last24Hours: return HistoryRangePreset::Last24Hours;
        case GuiHistoryRange::Last7Days: return HistoryRangePreset::Last7Days;
        case GuiHistoryRange::Last30Days: return HistoryRangePreset::Last30Days;
        case GuiHistoryRange::All: return HistoryRangePreset::All;
        }
        return HistoryRangePreset::Last7Days;
    };
    history_quality_.history_range = to_history_range(settings.default_history_range);
    apply_effective_motion();
}

void AppWindow::preview_appearance_settings() {
    history_quality_.theme = settings_state_.theme;
    history_quality_.chart_grid = settings_state_.chart_grid;
    history_quality_.chart_legend = settings_state_.chart_legend;
    history_quality_.chart_disabled_targets = settings_state_.chart_disabled_targets;
    ui_state_.accent = settings_state_.accent;
    ui_state_.density = settings_state_.density;
    ui_state_.sidebar_labels = settings_state_.sidebar_labels;
    ui_state_.reduced_motion = settings_state_.reduced_motion;
    ui_state_.show_disabled_target_series = settings_state_.chart_disabled_targets;
    if (host_) {
        host_->configure_notification_sound(settings_state_.sound_enabled,
                                            settings_state_.notifications);
    }
    apply_effective_motion();
}

void AppWindow::apply_effective_motion() {
    animations_enabled_ = system_animations_enabled_ && !settings_state_.reduced_motion;
    if (!animations_enabled_) {
        stop_animation_timer();
        ui_state_.view_fade = 1.0f;
        ui_state_.view_slide = 0.0f;
        ui_state_.state_pulse = 0.0f;
        ui_state_.hover_blend = 1.0f;
    }
}

GuiNotificationPreference AppWindow::notification_preference(
    GuiNotificationCategory category) const noexcept {
    const auto& preferences = settings_state_.notifications;
    switch (category) {
    case GuiNotificationCategory::Session: return preferences.session;
    case GuiNotificationCategory::TargetUpDown: return preferences.target_up_down;
    case GuiNotificationCategory::PacketLoss: return preferences.packet_loss;
    case GuiNotificationCategory::Jitter: return preferences.jitter;
    case GuiNotificationCategory::Diagnostics: return preferences.diagnostics;
    }
    return preferences.session;
}

bool AppWindow::should_display_notification(GuiNotificationCategory category) const noexcept {
    return settings_state_.visual_enabled && notification_preference(category).visual;
}

void AppWindow::send_target_save() {
    if (!targets_mutable() || !host_) return;
    const std::string name = narrow_utf8(targets_state_.name);
    const std::string address = narrow_utf8(targets_state_.address);
    targets_state_.focus = 0;
    targets_state_.message.clear();
    targets_state_.message_error = false;
    targets_state_.busy = true;
    if (targets_state_.edit_id.empty()) {
        active_operation_id_ = host_->request_add_target(name, address, targets_state_.enabled);
    } else {
        active_operation_id_ = host_->request_edit_target(
            narrow_utf8(targets_state_.edit_id), name, address, targets_state_.enabled);
    }
    if (active_operation_id_ == 0) {
        targets_state_.busy = false;
        targets_state_.message = "Monitoring host is shutting down.";
        targets_state_.message_error = true;
    }
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::send_target_delete() {
    if (!targets_mutable() || !host_ || targets_state_.edit_id.empty()) return;
    targets_state_.focus = 0;
    targets_state_.message.clear();
    targets_state_.message_error = false;
    targets_state_.busy = true;
    active_operation_id_ = host_->request_remove_target(narrow_utf8(targets_state_.edit_id));
    if (active_operation_id_ == 0) {
        targets_state_.busy = false;
        targets_state_.message = "Monitoring host is shutting down.";
        targets_state_.message_error = true;
    }
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::apply_target_color(bool use_default, std::uint32_t color) {
    if (!targets_mutable() || !host_ || targets_state_.edit_id.empty()) return;
    const std::string target_id = narrow_utf8(targets_state_.edit_id);
    auto colors = ui_state_.target_colors;
    if (use_default) {
        colors.erase(target_id);
    } else {
        colors[target_id] = color & 0xFFFFFFu;
    }
    if (colors == ui_state_.target_colors) return;
    pending_target_colors_ = colors;
    ui_state_.target_colors = colors;
    model_.set_chart_colors(colors);
    targets_state_.focus = 0;
    targets_state_.message.clear();
    targets_state_.message_error = false;
    targets_state_.busy = true;
    active_operation_id_ = host_->request_set_target_colors(std::move(colors));
    if (active_operation_id_ == 0) {
        targets_state_.busy = false;
        ui_state_.target_colors = applied_settings_.target_colors;
        model_.set_chart_colors(applied_settings_.target_colors);
        targets_state_.message = "Monitoring host is shutting down.";
        targets_state_.message_error = true;
    }
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::send_settings_save() {
    if (!settings_mutable() || !host_) return;
    std::chrono::milliseconds interval;
    std::chrono::milliseconds timeout;
    if (!parse_milliseconds(settings_state_.interval_text, interval) ||
        !parse_milliseconds(settings_state_.timeout_text, timeout)) {
        settings_state_.message = "Probe interval and timeout must be whole numbers of milliseconds.";
        settings_state_.message_error = true;
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    GuiSettings candidate = applied_settings_;
    candidate.interval = interval;
    candidate.timeout = timeout;
    candidate.sound_enabled = settings_state_.sound_enabled;
    candidate.visual_enabled = settings_state_.visual_enabled;
    candidate.theme = settings_state_.theme;
    candidate.target_colors = ui_state_.target_colors;
    candidate.notifications = settings_state_.notifications;
    candidate.accent = settings_state_.accent;
    candidate.density = settings_state_.density;
    candidate.sidebar_labels = settings_state_.sidebar_labels;
    candidate.reduced_motion = settings_state_.reduced_motion;
    candidate.default_history_range = settings_state_.default_history_range;
    candidate.chart_grid = settings_state_.chart_grid;
    candidate.chart_legend = settings_state_.chart_legend;
    candidate.chart_disabled_targets = settings_state_.chart_disabled_targets;
    candidate.series_visibility = model_.series_visibility();
    std::string validation_error;
    if (!validate_gui_settings(candidate, validation_error)) {
        settings_state_.message = validation_error;
        settings_state_.message_error = true;
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    pending_settings_ = candidate;
    settings_state_.focus = 0;
    settings_state_.message.clear();
    settings_state_.message_error = false;
    settings_state_.busy = true;
    active_operation_id_ = host_->request_apply_settings(candidate);
    if (active_operation_id_ == 0) {
        settings_state_.busy = false;
        apply_settings_to_ui(applied_settings_);
        settings_state_.message = "Monitoring host is shutting down.";
        settings_state_.message_error = true;
    }
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::activate_control(DashboardControl control, std::size_t index) {
    const bool benchmark_panel_control = control >= DashboardControl::DnsBenchmarkQueriesDown &&
                                         control <= DashboardControl::DnsBenchmarkResultsScrollbar;
    if (ui_state_.dns.benchmark.open && !benchmark_panel_control) return;
    if (!ui_state_.dns.benchmark.open && benchmark_panel_control) return;
    if (control != DashboardControl::DnsBenchmarkQueryField) {
        ui_state_.dns.benchmark.query_focus = false;
    }
    if (ui_state_.dns.adapter_dropdown_open && control != DashboardControl::DnsAdapterSelector &&
        control != DashboardControl::DnsAdapterRow && control != DashboardControl::DnsAdapterListPrev &&
        control != DashboardControl::DnsAdapterListNext) {
        ui_state_.dns.adapter_dropdown_open = false;
    }
    auto enter_view = [this](DashboardViewMode next) {
        if (history_quality_.view == next) {
            targets_state_.focus = 0;
            settings_state_.focus = 0;
            return;
        }
        const int direction = static_cast<int>(next) > static_cast<int>(history_quality_.view) ? 1 : -1;
        history_quality_.view = next;
        trigger_view_transition(direction);
    };
    switch (control) {
    case DashboardControl::ViewLive:
        leave_history_quality_views();
        enter_view(DashboardViewMode::Live);
        break;
    case DashboardControl::ViewHistory:
        enter_view(DashboardViewMode::History);
        request_history(0);
        break;
    case DashboardControl::ViewQuality:
        enter_view(DashboardViewMode::Quality);
        request_quality();
        break;
    case DashboardControl::ViewTargets:
        leave_history_quality_views();
        enter_view(DashboardViewMode::Targets);
        break;
    case DashboardControl::ViewDns:
        leave_history_quality_views();
        enter_view(DashboardViewMode::Dns);
        request_dns_load(false);
        break;
    case DashboardControl::ViewSettings:
        leave_history_quality_views();
        enter_view(DashboardViewMode::Settings);
        break;
    case DashboardControl::HistoryRange24h:
        history_quality_.history_range = HistoryRangePreset::Last24Hours;
        request_history(0);
        break;
    case DashboardControl::HistoryRange7d:
        history_quality_.history_range = HistoryRangePreset::Last7Days;
        request_history(0);
        break;
    case DashboardControl::HistoryRange30d:
        history_quality_.history_range = HistoryRangePreset::Last30Days;
        request_history(0);
        break;
    case DashboardControl::HistoryRangeAll:
        history_quality_.history_range = HistoryRangePreset::All;
        request_history(0);
        break;
    case DashboardControl::HistoryTargetClear:
        history_quality_.history_target_id.clear();
        history_quality_.history_target_label.clear();
        request_history(0);
        break;
    case DashboardControl::HistoryPrev: {
        const std::size_t offset = history_quality_.history_offset;
        request_history(offset > history_session_page_size ? offset - history_session_page_size : 0);
        break;
    }
    case DashboardControl::HistoryNext:
        request_history(history_quality_.history_offset + history_session_page_size);
        break;
    case DashboardControl::QualityRange24h:
        history_quality_.quality_range = QualityPeriodPreset::Last24Hours;
        request_quality();
        break;
    case DashboardControl::QualityRange7d:
        history_quality_.quality_range = QualityPeriodPreset::Last7Days;
        request_quality();
        break;
    case DashboardControl::QualityRange30d:
        history_quality_.quality_range = QualityPeriodPreset::Last30Days;
        request_quality();
        break;
    case DashboardControl::LiveRowToggle:
        if (model_.has_snapshot() && index < model_.snapshot().targets.size()) {
            ui_state_.live_rows.toggle(model_.snapshot().targets[index].target.id);
        }
        break;
    case DashboardControl::ChartLegend: {
        const auto& histories = model_.ping_histories();
        if (index < histories.size()) model_.toggle_series_visibility(histories[index].target_id);
        break;
    }
    case DashboardControl::ConnectionRefresh:
        request_connection_info(true);
        break;
    case DashboardControl::ChartLegendPrev:
    case DashboardControl::ChartLegendNext: {
        float width_dip = 0.0f;
        float height_dip = 0.0f;
        client_size_dip(width_dip, height_dip);
        const std::size_t current =
            view_.normalize_chart_legend_page(width_dip, height_dip, model_, ui_state_);
        if (control == DashboardControl::ChartLegendPrev) {
            ui_state_.chart_legend_page = current > 0 ? current - 1 : 0;
        } else {
            ui_state_.chart_legend_page = current + 1;
        }
        break;
    }
    case DashboardControl::TargetColorDefault:
        apply_target_color(true, 0);
        break;
    case DashboardControl::TargetColor:
        if (index < live_chart_preset_colors.size()) {
            apply_target_color(false, live_chart_preset_colors[index]);
        }
        break;
    case DashboardControl::TargetHistory: {
        if (!model_.has_snapshot()) break;
        const auto& targets = model_.snapshot().targets;
        if (index >= targets.size()) break;
        const Target& target = targets[index].target;
        history_quality_.history_target_id = target.id;
        history_quality_.history_target_label = notification_target_label(target);
        targets_state_.focus = 0;
        leave_history_quality_views();
        enter_view(DashboardViewMode::History);
        request_history(0);
        break;
    }
    case DashboardControl::TargetRow:
        select_target(index);
        break;
    case DashboardControl::TargetsPrev:
        if (targets_state_.busy) break;
        if (targets_state_.page > 0) --targets_state_.page;
        targets_state_.focus = 0;
        targets_state_.message.clear();
        targets_state_.message_error = false;
        break;
    case DashboardControl::TargetsNext:
        if (targets_state_.busy || !model_.has_snapshot()) break;
        {
            const std::size_t total = model_.snapshot().targets.size();
            const std::size_t max_page = total == 0 ? 0 : (total - 1) / target_page_size;
            if (targets_state_.page < max_page) ++targets_state_.page;
        }
        targets_state_.focus = 0;
        targets_state_.message.clear();
        targets_state_.message_error = false;
        break;
    case DashboardControl::TargetsNew:
        if (!targets_mutable()) break;
        reset_target_form();
        targets_state_.message.clear();
        targets_state_.message_error = false;
        break;
    case DashboardControl::TargetsSave:
        send_target_save();
        break;
    case DashboardControl::TargetsDelete:
        send_target_delete();
        break;
    case DashboardControl::TargetFieldName:
        if (targets_mutable()) targets_state_.focus = 1;
        break;
    case DashboardControl::TargetFieldAddress:
        if (targets_mutable()) targets_state_.focus = 2;
        break;
    case DashboardControl::TargetEnabled:
        if (!targets_mutable()) break;
        targets_state_.enabled = !targets_state_.enabled;
        targets_state_.message.clear();
        targets_state_.message_error = false;
        break;
    case DashboardControl::SettingsFieldInterval:
        if (settings_mutable()) settings_state_.focus = 1;
        break;
    case DashboardControl::SettingsFieldTimeout:
        if (settings_mutable()) settings_state_.focus = 2;
        break;
    case DashboardControl::SettingsSound:
        if (!settings_mutable()) break;
        settings_state_.sound_enabled = !settings_state_.sound_enabled;
        preview_appearance_settings();
        settings_state_.message.clear();
        settings_state_.message_error = false;
        break;
    case DashboardControl::SettingsVisual:
        if (!settings_mutable()) break;
        settings_state_.visual_enabled = !settings_state_.visual_enabled;
        preview_appearance_settings();
        settings_state_.message.clear();
        settings_state_.message_error = false;
        break;
    case DashboardControl::SettingsThemeDark:
    case DashboardControl::SettingsThemeLight: {
        if (!settings_mutable()) break;
        const GuiTheme theme =
            control == DashboardControl::SettingsThemeLight ? GuiTheme::Light : GuiTheme::Dark;
        if (settings_state_.theme != theme) {
            settings_state_.theme = theme;
            preview_appearance_settings();
        }
        settings_state_.message.clear();
        settings_state_.message_error = false;
        break;
    }
    case DashboardControl::SettingsSectionTab:
        if (index < 4) {
            settings_state_.section = static_cast<SettingsSection>(index);
            settings_state_.focus = 0;
        }
        break;
    case DashboardControl::SettingsNotificationSound:
        if (index < 5 && settings_mutable()) {
            auto& preference = notification_preference_at(settings_state_.notifications, index);
            preference.sound = !preference.sound;
            preview_appearance_settings();
        }
        break;
    case DashboardControl::SettingsNotificationVisual:
        if (index < 5 && settings_mutable()) {
            auto& preference = notification_preference_at(settings_state_.notifications, index);
            preference.visual = !preference.visual;
            preview_appearance_settings();
        }
        break;
    case DashboardControl::SettingsAccent:
        if (index < 3 && settings_mutable()) {
            settings_state_.accent = static_cast<GuiAccent>(index);
            preview_appearance_settings();
        }
        break;
    case DashboardControl::SettingsDensity:
        if (index < 2 && settings_mutable()) {
            settings_state_.density = static_cast<GuiDensity>(index);
            preview_appearance_settings();
        }
        break;
    case DashboardControl::SettingsSidebarLabels:
        if (index < 2 && settings_mutable()) {
            settings_state_.sidebar_labels = static_cast<GuiSidebarLabelBehavior>(index);
            preview_appearance_settings();
        }
        break;
    case DashboardControl::SettingsReducedMotion:
        if (settings_mutable()) {
            settings_state_.reduced_motion = !settings_state_.reduced_motion;
            preview_appearance_settings();
        }
        break;
    case DashboardControl::SettingsHistoryRange:
        if (index < 4 && settings_mutable()) {
            settings_state_.default_history_range = static_cast<GuiHistoryRange>(index);
            const auto to_history_range = [](GuiHistoryRange range) {
                switch (range) {
                case GuiHistoryRange::Last24Hours: return HistoryRangePreset::Last24Hours;
                case GuiHistoryRange::Last7Days: return HistoryRangePreset::Last7Days;
                case GuiHistoryRange::Last30Days: return HistoryRangePreset::Last30Days;
                case GuiHistoryRange::All: return HistoryRangePreset::All;
                }
                return HistoryRangePreset::Last7Days;
            };
            history_quality_.history_range = to_history_range(settings_state_.default_history_range);
            history_quality_.history_offset = 0;
            if (history_quality_.view == DashboardViewMode::History) request_history(0);
        }
        break;
    case DashboardControl::SettingsChartGrid:
        if (settings_mutable()) {
            settings_state_.chart_grid = !settings_state_.chart_grid;
            preview_appearance_settings();
        }
        break;
    case DashboardControl::SettingsChartLegend:
        if (settings_mutable()) {
            settings_state_.chart_legend = !settings_state_.chart_legend;
            preview_appearance_settings();
        }
        break;
    case DashboardControl::SettingsChartDisabledTargets:
        if (settings_mutable()) {
            settings_state_.chart_disabled_targets = !settings_state_.chart_disabled_targets;
            preview_appearance_settings();
        }
        break;
    case DashboardControl::SettingsDefaults: {
        if (!settings_mutable()) break;
        GuiSettings defaults = default_gui_settings();
        defaults.target_colors = applied_settings_.target_colors;
        apply_settings_to_ui(defaults);
        settings_state_.focus = 0;
        settings_state_.message = "Defaults loaded. Click Save Settings to apply and persist them.";
        settings_state_.message_error = false;
        break;
    }
    case DashboardControl::SettingsSave:
        send_settings_save();
        break;
    case DashboardControl::DnsRefreshAdapters:
        request_dns_load(true);
        break;
    case DashboardControl::DnsRestorePrevious:
        begin_dns_restore_previous();
        break;
    case DashboardControl::DnsFlush:
        request_dns_flush();
        break;
    case DashboardControl::DnsBenchmarkOpen:
        open_dns_benchmark();
        break;
    case DashboardControl::DnsCatalogTest:
        begin_dns_benchmark(DnsBenchmarkScope::Individual, index);
        break;
    case DashboardControl::DnsCatalogApply: {
        if (index >= dns_filtered_entries_.size()) break;
        const DnsProtocol protocol = dns_filtered_entries_[index].protocol;
        select_dns_catalog_entry(index);
        begin_dns_apply(protocol == DnsProtocol::Ipv4, protocol == DnsProtocol::Ipv6);
        break;
    }
    case DashboardControl::DnsBenchmarkQueriesDown:
        if (!ui_state_.dns.benchmark.running) {
            ui_state_.dns.benchmark.dns_queries_per_server =
                dns_benchmark_step_queries(ui_state_.dns.benchmark.dns_queries_per_server, false);
            ui_state_.dns.benchmark.error.clear();
        }
        break;
    case DashboardControl::DnsBenchmarkQueriesUp:
        if (!ui_state_.dns.benchmark.running) {
            ui_state_.dns.benchmark.dns_queries_per_server =
                dns_benchmark_step_queries(ui_state_.dns.benchmark.dns_queries_per_server, true);
            ui_state_.dns.benchmark.error.clear();
        }
        break;
    case DashboardControl::DnsBenchmarkIcmpProbesDown:
        if (!ui_state_.dns.benchmark.running) {
            ui_state_.dns.benchmark.icmp_probes_per_server =
                dns_benchmark_step_icmp_probes(ui_state_.dns.benchmark.icmp_probes_per_server, false);
            ui_state_.dns.benchmark.error.clear();
        }
        break;
    case DashboardControl::DnsBenchmarkIcmpProbesUp:
        if (!ui_state_.dns.benchmark.running) {
            ui_state_.dns.benchmark.icmp_probes_per_server =
                dns_benchmark_step_icmp_probes(ui_state_.dns.benchmark.icmp_probes_per_server, true);
            ui_state_.dns.benchmark.error.clear();
        }
        break;
    case DashboardControl::DnsBenchmarkConcurrencyDown:
        if (!ui_state_.dns.benchmark.running) {
            ui_state_.dns.benchmark.concurrency =
                dns_benchmark_step_concurrency(ui_state_.dns.benchmark.concurrency, false);
        }
        break;
    case DashboardControl::DnsBenchmarkConcurrencyUp:
        if (!ui_state_.dns.benchmark.running) {
            ui_state_.dns.benchmark.concurrency =
                dns_benchmark_step_concurrency(ui_state_.dns.benchmark.concurrency, true);
        }
        break;
    case DashboardControl::DnsBenchmarkQueryField:
        if (!ui_state_.dns.benchmark.running && !ui_state_.dns.benchmark.stopping) {
            ui_state_.dns.benchmark.query_focus = true;
            focused_control_ = DashboardControl::DnsBenchmarkQueryField;
            focused_index_ = 0;
        }
        break;
    case DashboardControl::DnsBenchmarkUdpToggle:
        if (!ui_state_.dns.benchmark.running) {
            ui_state_.dns.benchmark.udp_enabled = !ui_state_.dns.benchmark.udp_enabled;
            ui_state_.dns.benchmark.error.clear();
        }
        break;
    case DashboardControl::DnsBenchmarkTcpToggle:
        if (!ui_state_.dns.benchmark.running) {
            ui_state_.dns.benchmark.tcp_enabled = !ui_state_.dns.benchmark.tcp_enabled;
            ui_state_.dns.benchmark.error.clear();
        }
        break;
    case DashboardControl::DnsBenchmarkIcmpToggle:
        if (!ui_state_.dns.benchmark.running) {
            ui_state_.dns.benchmark.icmp_enabled = !ui_state_.dns.benchmark.icmp_enabled;
        }
        break;
    case DashboardControl::DnsBenchmarkTestAll:
        begin_dns_benchmark(DnsBenchmarkScope::All);
        break;
    case DashboardControl::DnsBenchmarkTestSelected:
        begin_dns_benchmark(DnsBenchmarkScope::Selected);
        break;
    case DashboardControl::DnsBenchmarkTestIndividual:
        begin_dns_benchmark(DnsBenchmarkScope::Individual);
        break;
    case DashboardControl::DnsBenchmarkAdvancedToggle: {
        auto& benchmark = ui_state_.dns.benchmark;
        benchmark.advanced_open = !benchmark.advanced_open;
        if (!benchmark.advanced_open) benchmark.query_focus = false;
        float width_dip = 0.0f;
        float height_dip = 0.0f;
        client_size_dip(width_dip, height_dip);
        if (width_dip > 0.0f && height_dip > 0.0f) {
            const DnsScrollInfo info =
                view_.dns_benchmark_scroll_info(width_dip, height_dip, ui_state_);
            benchmark.result_scroll = std::min(benchmark.result_scroll, info.max_scroll);
        }
        break;
    }
    case DashboardControl::DnsBenchmarkCancel:
        cancel_dns_benchmark();
        break;
    case DashboardControl::DnsBenchmarkClose:
        close_dns_benchmark();
        break;
    case DashboardControl::DnsBenchmarkResultsPrev:
    case DashboardControl::DnsBenchmarkResultsNext: {
        float width_dip = 0.0f;
        float height_dip = 0.0f;
        client_size_dip(width_dip, height_dip);
        const DnsScrollInfo info = view_.dns_benchmark_scroll_info(width_dip, height_dip, ui_state_);
        const std::size_t page = std::max<std::size_t>(1, info.visible_rows);
        std::size_t& scroll = ui_state_.dns.benchmark.result_scroll;
        if (control == DashboardControl::DnsBenchmarkResultsPrev) {
            scroll = scroll > page ? scroll - page : 0;
        } else {
            scroll = std::min(info.max_scroll, scroll + page);
        }
        break;
    }
    case DashboardControl::DnsBenchmarkResultsScrollbar:
        // Mouse-down/drag handles the result scroll position.
        break;
    case DashboardControl::DnsAdapterSelector:
        if (!ui_state_.dns.operation_busy && !ui_state_.dns.adapters.empty()) {
            ui_state_.dns.adapter_dropdown_open = !ui_state_.dns.adapter_dropdown_open;
            if (ui_state_.dns.adapter_dropdown_open) {
                // Keep the selected adapter visible when the list opens.
                const std::size_t total = ui_state_.dns.adapters.size();
                for (std::size_t i = 0; i < total; ++i) {
                    if (ui_state_.dns.adapters[i].guid == ui_state_.dns.selected_adapter_guid) {
                        const std::size_t page = i / 6;
                        ui_state_.dns.adapter_dropdown_offset =
                            std::min(page * 6, total > 0 ? total - 1 : 0);
                        break;
                    }
                }
            }
        }
        break;
    case DashboardControl::DnsAdapterRow:
        if (index < ui_state_.dns.adapters.size() && dns_controller_) {
            const std::string guid = ui_state_.dns.adapters[index].guid;
            ui_state_.dns.adapter_dropdown_open = false;
            ui_state_.dns.selected_adapter_guid = guid;
            ui_state_.dns.dns_loading = true;
            ui_state_.dns.adapters_error.clear();
            dns_controller_->request_select_adapter(guid);
        }
        break;
    case DashboardControl::DnsAdapterListPrev:
        if (ui_state_.dns.adapter_dropdown_offset >= 6) {
            ui_state_.dns.adapter_dropdown_offset -= 6;
        } else {
            ui_state_.dns.adapter_dropdown_offset = 0;
        }
        break;
    case DashboardControl::DnsAdapterListNext: {
        const std::size_t total = ui_state_.dns.adapters.size();
        if (total > ui_state_.dns.adapter_dropdown_offset + 6) {
            ui_state_.dns.adapter_dropdown_offset += 6;
        }
        break;
    }
    case DashboardControl::DnsCatalogFilter:
        if (index <= static_cast<std::size_t>(DnsCatalogFilter::Custom)) {
            ui_state_.dns.category_filter = static_cast<DnsCatalogFilter>(index);
            ui_state_.dns.catalog_scroll = 0;
            ui_state_.dns.search_focus = false;
            rebuild_dns_catalog_view();
        }
        break;
    case DashboardControl::DnsProtocolFilter:
        if (index <= static_cast<std::size_t>(DnsProtocolFilter::Ipv6)) {
            ui_state_.dns.protocol_filter = static_cast<DnsProtocolFilter>(index);
            ui_state_.dns.catalog_scroll = 0;
            ui_state_.dns.search_focus = false;
            rebuild_dns_catalog_view();
        }
        break;
    case DashboardControl::DnsSearchField:
        ui_state_.dns.search_focus = true;
        ui_state_.dns.form.focus = 0;
        break;
    case DashboardControl::DnsSearchClear:
        ui_state_.dns.search.clear();
        ui_state_.dns.catalog_scroll = 0;
        ui_state_.dns.search_focus = true;
        rebuild_dns_catalog_view();
        break;
    case DashboardControl::DnsCatalogRow:
        select_dns_catalog_entry(index);
        break;
    case DashboardControl::DnsCatalogCopy:
        copy_dns_selection();
        break;
    case DashboardControl::DnsCatalogScrollbar:
        // Mouse-down/drag handles the scroll position.
        break;
    case DashboardControl::DnsCatalogAdd:
        begin_dns_form(false);
        break;
    case DashboardControl::DnsCatalogEdit:
        begin_dns_form(true);
        break;
    case DashboardControl::DnsCatalogDelete:
        delete_dns_catalog_entry();
        break;
    case DashboardControl::DnsCatalogRestoreBuiltins:
        restore_dns_builtins();
        break;
    case DashboardControl::DnsIpv4Automatic:
        set_dns_automatic(DnsProtocol::Ipv4);
        break;
    case DashboardControl::DnsIpv4Apply:
        begin_dns_apply(true, false);
        break;
    case DashboardControl::DnsIpv6Automatic:
        set_dns_automatic(DnsProtocol::Ipv6);
        break;
    case DashboardControl::DnsIpv6Apply:
        begin_dns_apply(false, true);
        break;
    case DashboardControl::DnsApplyBoth:
        begin_dns_apply(true, true);
        break;
    case DashboardControl::DnsConfirmApply:
        confirm_dns_change();
        break;
    case DashboardControl::DnsConfirmCancel:
        cancel_dns_confirmation();
        break;
    case DashboardControl::DnsFormName:
        ui_state_.dns.form.focus = 1;
        break;
    case DashboardControl::DnsFormPrimary:
        ui_state_.dns.form.focus = 2;
        break;
    case DashboardControl::DnsFormSecondary:
        ui_state_.dns.form.focus = 3;
        break;
    case DashboardControl::DnsFormProtocolIpv4:
        if (ui_state_.dns.form.editing_builtin) {
            ui_state_.dns.form.error = L"The IP version of a built-in entry cannot be changed.";
            break;
        }
        ui_state_.dns.form.protocol = DnsProtocol::Ipv4;
        ui_state_.dns.form.error.clear();
        break;
    case DashboardControl::DnsFormProtocolIpv6:
        if (ui_state_.dns.form.editing_builtin) {
            ui_state_.dns.form.error = L"The IP version of a built-in entry cannot be changed.";
            break;
        }
        ui_state_.dns.form.protocol = DnsProtocol::Ipv6;
        ui_state_.dns.form.error.clear();
        break;
    case DashboardControl::DnsFormSave:
        save_dns_form();
        break;
    case DashboardControl::DnsFormCancel:
        ui_state_.dns.form = DnsFormUi{};
        break;
    default:
        break;
    }
}

void AppWindow::on_shutdown_done() {
    shutdown_done_ = true;
    stop_animation_timer();
    if (history_controller_) {
        history_controller_->cancel_all();
        history_controller_->stop();
    }
    if (hwnd_ && IsWindow(hwnd_)) DestroyWindow(hwnd_);
}

DashboardHit AppWindow::control_at(LPARAM lparam) const noexcept {
    if (!hwnd_) return {};
    const float dpi = static_cast<float>(dpi_ == 0 ? kFallbackDpi : dpi_);
    const float pixel_x = static_cast<float>(static_cast<short>(LOWORD(lparam)));
    const float pixel_y = static_cast<float>(static_cast<short>(HIWORD(lparam)));
    RECT client{};
    if (!GetClientRect(hwnd_, &client)) return {};
    const float width_dip = static_cast<float>(client.right - client.left) * 96.0f / dpi;
    const float height_dip = static_cast<float>(client.bottom - client.top) * 96.0f / dpi;
    return view_.hit_test(pixel_x * 96.0f / dpi, pixel_y * 96.0f / dpi, width_dip, height_dip,
                          model_, ui_state_, history_quality_, targets_state_, settings_state_,
                          hot_control_);
}

void AppWindow::update_hover(DashboardControl control, std::size_t index) {
    if (control == hot_control_ && index == ui_state_.hot_control_index) return;
    hot_control_ = control;
    ui_state_.hot_control_index = index;
    if (animations_enabled_ && control != DashboardControl::None) {
        // Fade the hover state in on the newly hovered control.
        ui_state_.hover_blend = 0.0f;
        start_animation_timer();
    } else if (!animations_enabled_) {
        ui_state_.hover_blend = 1.0f;
    }
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::on_mouse_move(LPARAM lparam) {
    if (ui_state_.dns.benchmark.result_scrollbar_dragging) {
        const float dpi = static_cast<float>(dpi_ == 0 ? kFallbackDpi : dpi_);
        const float y_dip = static_cast<float>(static_cast<short>(HIWORD(lparam))) * 96.0f / dpi;
        set_dns_benchmark_scrollbar_from_y(y_dip);
        return;
    }
    if (ui_state_.dns.catalog_scrollbar_dragging) {
        const float dpi = static_cast<float>(dpi_ == 0 ? kFallbackDpi : dpi_);
        const float y_dip = static_cast<float>(static_cast<short>(HIWORD(lparam))) * 96.0f / dpi;
        set_dns_catalog_scrollbar_from_y(y_dip);
        return;
    }
    if (!tracking_mouse_ && hwnd_) {
        POINT cursor{};
        RECT client{};
        if (GetCursorPos(&cursor) && ScreenToClient(hwnd_, &cursor) && GetClientRect(hwnd_, &client) &&
            cursor.x >= client.left && cursor.x < client.right && cursor.y >= client.top &&
            cursor.y < client.bottom) {
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd_, 0};
            tracking_mouse_ = TrackMouseEvent(&track) != FALSE;
        }
    }
    const DashboardHit hit = control_at(lparam);
    if (pressed_control_ != DashboardControl::None &&
        (hit.control != pressed_control_ || hit.index != pressed_index_)) {
        pressed_control_ = DashboardControl::None;
        pressed_index_ = 0;
        ui_state_.pressed_control_index = 0;
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
    }
    update_hover(hit.control, hit.index);
}

void AppWindow::on_left_button_down(LPARAM lparam) {
    if (closing_ || !hwnd_) return;
    const DashboardHit hit = control_at(lparam);
    if (ui_state_.dns.adapter_dropdown_open &&
        hit.control != DashboardControl::DnsAdapterSelector &&
        hit.control != DashboardControl::DnsAdapterRow &&
        hit.control != DashboardControl::DnsAdapterListPrev &&
        hit.control != DashboardControl::DnsAdapterListNext) {
        ui_state_.dns.adapter_dropdown_open = false;
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
    if (hit.control == DashboardControl::DnsBenchmarkResultsScrollbar) {
        float width_dip = 0.0f;
        float height_dip = 0.0f;
        client_size_dip(width_dip, height_dip);
        const float dpi = static_cast<float>(dpi_ == 0 ? kFallbackDpi : dpi_);
        const float y_dip = static_cast<float>(static_cast<short>(HIWORD(lparam))) * 96.0f / dpi;
        if (width_dip > 0.0f && height_dip > 0.0f) {
            const DnsScrollInfo info = view_.dns_benchmark_scroll_info(width_dip, height_dip, ui_state_);
            if (y_dip >= info.thumb.top && y_dip <= info.thumb.bottom) {
                ui_state_.dns.benchmark.result_scrollbar_drag_offset = y_dip - info.thumb.top;
            } else {
                ui_state_.dns.benchmark.result_scrollbar_drag_offset =
                    (info.thumb.bottom - info.thumb.top) * 0.5f;
            }
            ui_state_.dns.benchmark.result_scrollbar_dragging = true;
            set_dns_benchmark_scrollbar_from_y(y_dip);
        }
        pressed_control_ = hit.control;
        pressed_index_ = 0;
        ui_state_.pressed_control_index = 0;
        hot_control_ = hit.control;
        ui_state_.hot_control_index = 0;
        focused_control_ = hit.control;
        focused_index_ = 0;
        SetCapture(hwnd_);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    if (hit.control == DashboardControl::DnsCatalogScrollbar) {
        float width_dip = 0.0f;
        float height_dip = 0.0f;
        client_size_dip(width_dip, height_dip);
        const float dpi = static_cast<float>(dpi_ == 0 ? kFallbackDpi : dpi_);
        const float y_dip = static_cast<float>(static_cast<short>(HIWORD(lparam))) * 96.0f / dpi;
        if (width_dip > 0.0f && height_dip > 0.0f) {
            const DnsScrollInfo info = view_.dns_scroll_info(width_dip, height_dip, ui_state_);
            if (y_dip >= info.thumb.top && y_dip <= info.thumb.bottom) {
                ui_state_.dns.catalog_scrollbar_drag_offset = y_dip - info.thumb.top;
            } else {
                ui_state_.dns.catalog_scrollbar_drag_offset = (info.thumb.bottom - info.thumb.top) * 0.5f;
            }
            ui_state_.dns.catalog_scrollbar_dragging = true;
            set_dns_catalog_scrollbar_from_y(y_dip);
        }
        pressed_control_ = hit.control;
        pressed_index_ = 0;
        ui_state_.pressed_control_index = 0;
        hot_control_ = hit.control;
        ui_state_.hot_control_index = 0;
        focused_control_ = DashboardControl::None;
        focused_index_ = 0;
        SetCapture(hwnd_);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    if (hit.control == DashboardControl::None) return;
    pressed_control_ = hit.control;
    pressed_index_ = hit.index;
    ui_state_.pressed_control_index = hit.index;
    hot_control_ = hit.control;
    ui_state_.hot_control_index = hit.index;
    focused_control_ = DashboardControl::None;
    focused_index_ = 0;
    SetCapture(hwnd_);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::on_left_button_up(LPARAM lparam) {
    if (pressed_control_ == DashboardControl::None) return;
    const DashboardControl pressed = pressed_control_;
    const std::size_t pressed_index = pressed_index_;
    pressed_control_ = DashboardControl::None;
    pressed_index_ = 0;
    ui_state_.pressed_control_index = 0;
    ui_state_.dns.catalog_scrollbar_dragging = false;
    ui_state_.dns.catalog_scrollbar_drag_offset = 0.0f;
    ui_state_.dns.benchmark.result_scrollbar_dragging = false;
    ui_state_.dns.benchmark.result_scrollbar_drag_offset = 0.0f;
    if (GetCapture() == hwnd_) ReleaseCapture();
    const DashboardHit released_over = control_at(lparam);
    update_hover(released_over.control, released_over.index);
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
    if (released_over.control != pressed || released_over.index != pressed_index || closing_) return;

    if (pressed == DashboardControl::ToggleMonitoring) {
        request_toggle_monitoring();
    } else {
        activate_control(pressed, pressed_index);
    }
    validate_focus();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}
}
