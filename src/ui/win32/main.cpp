#include "app_window.hpp"

#include "mnm/infrastructure/windows_dns.hpp"

#include <objbase.h>
#include <shellapi.h>

#include <filesystem>
#include <optional>
#include <string>

namespace {
bool parse_dns_operation_arguments(PWSTR command_line, std::filesystem::path& request,
                                   std::filesystem::path& response,
                                   std::optional<mnm::DnsOperationIdentity>& identity) {
    if (!command_line) return false;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(command_line, &argc);
    if (!argv) return false;
    bool found = false;
    // wWinMain's command line excludes the executable name, so the marker can
    // be argv[0]; scan from zero to support both forms.
    for (int i = 0; i + 3 < argc; ++i) {
        if (std::wstring(argv[i]) == L"--dns-operation") {
            request = std::filesystem::path(argv[i + 1]);
            response = std::filesystem::path(argv[i + 2]);
            const std::wstring wide_token(argv[i + 3]);
            std::string token;
            token.reserve(wide_token.size());
            bool ascii = true;
            for (const wchar_t character : wide_token) {
                if (character > 0x7f) {
                    ascii = false;
                    break;
                }
                token.push_back(static_cast<char>(character));
            }
            mnm::DnsOperationIdentity parsed_identity;
            if (ascii && mnm::parse_dns_operation_identity(token, parsed_identity)) {
                identity = parsed_identity;
            }
            found = !request.empty() && !response.empty();
            break;
        }
    }
    LocalFree(argv);
    return found;
}
}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR command_line, int show_command) {
    // Narrowly scoped elevated helper mode. It performs exactly one validated
    // DNS operation (or ipconfig /flushdns), writes the response file, and
    // exits without creating a window, database, or monitoring session. It is
    // only launched after the user explicitly confirms a DNS change and UAC
    // consent is granted.
    std::filesystem::path dns_request;
    std::filesystem::path dns_response;
    std::optional<mnm::DnsOperationIdentity> dns_identity;
    if (parse_dns_operation_arguments(command_line, dns_request, dns_response, dns_identity)) {
        std::string error;
        const bool wrote_response = mnm::run_elevated_dns_operation(
            dns_request, dns_response, &error,
            dns_identity ? &*dns_identity : nullptr);
        (void)error;
        return wrote_response ? 0 : 2;
    }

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
            MessageBoxW(nullptr, error.c_str(), L"No2Rage", MB_OK | MB_ICONERROR);
        }
    }

    if (SUCCEEDED(com_result)) CoUninitialize();
    return exit_code;
}
