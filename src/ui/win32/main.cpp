#include "app_window.hpp"

#include <objbase.h>

#include <string>

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show_command) {
    // The embedded manifest declares Per-Monitor V2 awareness; this runtime call
    // covers processes started without the manifest. Failure (for example when
    // awareness is already fixed by the manifest) is harmless.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // WIC (used to decode the bundled flag PNGs) requires COM on the UI thread.
    // Failure only disables flag artwork; the dashboard still runs.
    const HRESULT com_result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    int exit_code = 1;
    {
        mnm::ui::win32::AppWindow window;
        std::wstring error;
        if (window.create(instance, show_command, error)) {
            exit_code = window.run_message_loop();
        } else {
            MessageBoxW(nullptr, error.c_str(), L"MOBIN Network Monitor", MB_OK | MB_ICONERROR);
        }
    }

    if (SUCCEEDED(com_result)) CoUninitialize();
    return exit_code;
}
