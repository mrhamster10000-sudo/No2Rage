#include "app_window.hpp"

#include <string>

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show_command) {
    // The embedded manifest declares Per-Monitor V2 awareness; this runtime call
    // covers processes started without the manifest. Failure (for example when
    // awareness is already fixed by the manifest) is harmless.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    mnm::ui::win32::AppWindow window;
    std::wstring error;
    if (!window.create(instance, show_command, error)) {
        MessageBoxW(nullptr, error.c_str(), L"MOBIN Network Monitor", MB_OK | MB_ICONERROR);
        return 1;
    }
    return window.run_message_loop();
}
