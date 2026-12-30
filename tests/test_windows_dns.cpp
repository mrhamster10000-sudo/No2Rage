#include "mnm/app/json_lite.hpp"
#include "mnm/infrastructure/windows_dns.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WINVER
#define WINVER 0x0A00
#endif

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

using namespace mnm;

namespace {
std::string current_test;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(current_test + ": " + message);
}

bool contains(std::string_view text, std::string_view needle) {
    return text.find(needle) != std::string_view::npos;
}

std::string wide_to_utf8(const std::wstring& text) {
    if (text.empty()) return {};
    const int length = WideCharToMultiByte(CP_UTF8, 0, text.data(),
                                           static_cast<int>(text.size()), nullptr, 0, nullptr,
                                           nullptr);
    if (length <= 0) throw std::runtime_error("Could not convert a test path to UTF-8.");
    std::string out(static_cast<std::size_t>(length), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(),
                            length, nullptr, nullptr) != length) {
        throw std::runtime_error("Could not convert a test path to UTF-8.");
    }
    return out;
}

std::string read_text(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("Could not open a test response file.");
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

DnsOperationFileIdentity identity_of(const std::filesystem::path& path, bool directory) {
    const DWORD access = directory ? (FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | READ_CONTROL)
                                   : (GENERIC_READ | FILE_READ_ATTRIBUTES);
    const DWORD flags = directory ? (FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT)
                                  : FILE_FLAG_OPEN_REPARSE_POINT;
    HANDLE handle = CreateFileW(path.c_str(), access,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                OPEN_EXISTING, flags, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        throw std::runtime_error("Could not open a test path for identity.");
    }
    BY_HANDLE_FILE_INFORMATION information{};
    const bool ok = GetFileInformationByHandle(handle, &information) != 0;
    CloseHandle(handle);
    if (!ok) throw std::runtime_error("Could not identify a test path.");
    DnsOperationFileIdentity identity;
    identity.volume_serial = information.dwVolumeSerialNumber;
    identity.file_index = (static_cast<std::uint64_t>(information.nFileIndexHigh) << 32) |
                          static_cast<std::uint64_t>(information.nFileIndexLow);
    return identity;
}

void write_bytes(const std::filesystem::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error("Could not create a test request file.");
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.flush();
    if (!out) throw std::runtime_error("Could not write a test request file.");
}

HANDLE create_shared_request(const std::filesystem::path& path, const std::string& text) {
    // Mirrors the runner: a new file held open for writing with FILE_SHARE_READ
    // only, so it cannot be replaced, rewritten or deleted while UAC is pending.
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        throw std::runtime_error("Could not create a shared test request file.");
    }
    DWORD written = 0;
    if (!WriteFile(handle, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) ||
        written != text.size()) {
        CloseHandle(handle);
        throw std::runtime_error("Could not write the shared test request file.");
    }
    return handle;
}

class ScratchOperations {
public:
    explicit ScratchOperations(
        std::filesystem::path relative =
            std::filesystem::path(L"AppData/Local/MOBIN Network Monitor/data/dns-operations")) {
        static std::atomic<unsigned> counter{0};
        std::error_code ec;
        const std::filesystem::path temp = std::filesystem::temp_directory_path(ec);
        if (ec) throw std::runtime_error("Could not locate the temporary directory.");
        const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        base_ = temp / ("mnm-windows-dns-tests-" + std::to_string(++counter) + "-" +
                        std::to_string(ticks));
        // Deliberately exercises the exact LocalAppData operation-directory
        // suffixes that the elevated helper admits for a different-account
        // administrator, but entirely inside the disposable test scratch dir.
        operations_ = base_ / relative;
        std::filesystem::create_directories(operations_, ec);
        if (ec) throw std::runtime_error("Could not create the test operations directory.");
    }

    ~ScratchOperations() {
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
    }

    ScratchOperations(const ScratchOperations&) = delete;
    ScratchOperations& operator=(const ScratchOperations&) = delete;

    const std::filesystem::path& operations() const noexcept { return operations_; }

    std::filesystem::path request_path() const {
        return operations_ / "request-0123456789abcdef0123456789abcdef.json";
    }
    std::filesystem::path response_path() const {
        return operations_ / "response-0123456789abcdef0123456789abcdef.json";
    }

private:
    std::filesystem::path base_;
    std::filesystem::path operations_;
};

struct HelperOutcome {
    bool transport_ok = false;
    bool ok = false;
    int error_code = -1;
    std::string error;
};

HelperOutcome run_helper(const std::filesystem::path& request, const std::filesystem::path& response,
                         const DnsOperationIdentity* identity) {
    std::string error;
    HelperOutcome outcome;
    outcome.transport_ok = run_elevated_dns_operation(request, response, &error, identity);
    if (!outcome.transport_ok) {
        outcome.error = error;
        return outcome;
    }
    const std::optional<json::Value> root = json::parse(read_text(response));
    if (!root || root->type != json::Value::Type::Object) {
        throw std::runtime_error("The helper response was not valid JSON.");
    }
    const json::Value* ok = root->find("ok");
    const json::Value* code = root->find("errorCode");
    const json::Value* message = root->find("error");
    if (ok && ok->type == json::Value::Type::Bool) outcome.ok = ok->boolean;
    if (code && code->type == json::Value::Type::Number) {
        outcome.error_code = static_cast<int>(code->number);
    }
    if (message && message->type == json::Value::Type::String) outcome.error = message->string;
    return outcome;
}

std::string flush_request_text(const std::filesystem::path& directory) {
    json::Value request = json::make_object();
    json::set(request, "schemaVersion", json::make_number(1));
    json::set(request, "operation", json::make_string("flush_dns"));
    json::set(request, "operationDirectory",
              json::make_string(wide_to_utf8(directory.wstring())));
    return json::stringify(request, 2) + "\n";
}

void remove_if_exists(const std::filesystem::path& path) {
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

void test_identity_round_trip() {
    const DnsOperationIdentity identity{{0x1234abcdu, 0x1122334455667788ull},
                                        {0xdeadbeefu, 0x99aabbccddeeff00ull}};
    const std::string token = encode_dns_operation_identity(identity);
    check(token == "v1-1234abcd1122334455667788-deadbeef99aabbccddeeff00",
          "identity token must use the documented fixed v1 layout");
    check(token.size() == 52, "identity token must be 52 characters");
    DnsOperationIdentity parsed;
    check(parse_dns_operation_identity(token, parsed) && parsed == identity,
          "encoded identity must round-trip exactly");
    std::string bad = token;
    bad[0] = 'V';
    check(!parse_dns_operation_identity(bad, parsed), "uppercase version prefix must be rejected");
    bad = token;
    bad[27] = '_';
    check(!parse_dns_operation_identity(bad, parsed), "separator must be a hyphen");
    bad = token;
    bad[10] = 'g';
    check(!parse_dns_operation_identity(bad, parsed), "non-hex digits must be rejected");
    check(!parse_dns_operation_identity(token.substr(0, token.size() - 1), parsed),
          "short identities must be rejected");
    check(!parse_dns_operation_identity(token + "0", parsed), "long identities must be rejected");
    check(!parse_dns_operation_identity("", parsed), "empty identities must be rejected");
}

void run_helper_identity_cases() {
    if (is_process_elevated()) {
        std::cout << "Skipping helper transport checks because this test process is elevated.\n";
        return;
    }
    ScratchOperations scratch;
    const std::filesystem::path request = scratch.request_path();
    const std::filesystem::path response = scratch.response_path();
    const std::string request_text = flush_request_text(scratch.operations());
    write_bytes(request, request_text);
    const DnsOperationIdentity identity{identity_of(request, false),
                                         identity_of(scratch.operations(), true)};
    const std::string token = encode_dns_operation_identity(identity);
    DnsOperationIdentity reparsed;
    check(parse_dns_operation_identity(token, reparsed) && reparsed == identity,
          "file and directory identities must survive token encoding");

    // Flush requests now accept and preserve operationDirectory: a valid
    // request must parse and reach the elevation check in the test process.
    HelperOutcome outcome = run_helper(request, response, &identity);
    check(outcome.transport_ok && !outcome.ok &&
              outcome.error == "The DNS operation helper must be elevated." &&
              outcome.error_code == 5,
          "flush schema with operationDirectory must parse and reach the elevation check");
    remove_if_exists(response);

    // A null identity must be refused before any operation.
    outcome = run_helper(request, response, nullptr);
    check(outcome.transport_ok && !outcome.ok &&
              contains(outcome.error, "missing a valid request identity") &&
              outcome.error_code == 87,
          "helper must reject a request without a caller identity");
    remove_if_exists(response);

    // A token for another file must be refused even though the path is valid.
    DnsOperationIdentity wrong_file = identity;
    wrong_file.request.file_index ^= 1ull;
    outcome = run_helper(request, response, &wrong_file);
    check(outcome.transport_ok && !outcome.ok &&
              contains(outcome.error, "does not match the request that was approved") &&
              outcome.error_code == 5,
          "helper must reject a token whose request identity differs");
    remove_if_exists(response);

    // A token for another directory must be refused too.
    DnsOperationIdentity wrong_directory = identity;
    wrong_directory.directory.file_index ^= 1ull;
    outcome = run_helper(request, response, &wrong_directory);
    check(outcome.transport_ok && !outcome.ok &&
              contains(outcome.error, "operation directory could not be verified") &&
              outcome.error_code == 5,
          "helper must reject a token whose operation directory identity differs");
    remove_if_exists(response);

    // A malformed JSON body with a valid identity must still be a schema error.
    const std::filesystem::path bad_request =
        scratch.operations() / "request-ffffffffffffffffffffffffffffffff.json";
    const std::filesystem::path bad_response =
        scratch.operations() / "response-ffffffffffffffffffffffffffffffff.json";
    json::Value unexpected_request = json::make_object();
    json::set(unexpected_request, "schemaVersion", json::make_number(1));
    json::set(unexpected_request, "operation", json::make_string("flush_dns"));
    json::set(unexpected_request, "operationDirectory",
              json::make_string(wide_to_utf8(scratch.operations().wstring())));
    json::set(unexpected_request, "unexpected", json::make_bool(true));
    write_bytes(bad_request, json::stringify(unexpected_request, 2) + "\n");
    const DnsOperationIdentity bad_identity{identity_of(bad_request, false),
                                            identity_of(scratch.operations(), true)};
    outcome = run_helper(bad_request, bad_response, &bad_identity);
    check(outcome.transport_ok && !outcome.ok &&
              contains(outcome.error, "Invalid elevated DNS request"),
          "unexpected flush request fields must still be rejected");
    remove_if_exists(bad_response);
    remove_if_exists(bad_request);

    // While the caller keeps its share-restricted handle open across the UAC
    // wait, replacement is blocked and the helper can still read and verify it.
    remove_if_exists(request);
    HANDLE guard = create_shared_request(request, request_text);
    HANDLE replacement = CreateFileW(request.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                     nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    check(replacement == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION,
          "retained request handle must block a replacement writer during UAC");
    const bool deleted = DeleteFileW(request.c_str()) != 0;
    check(!deleted && GetLastError() == ERROR_SHARING_VIOLATION,
          "retained request handle must block deletion during UAC");
    DnsOperationIdentity guarded_identity{identity_of(request, false),
                                          identity_of(scratch.operations(), true)};
    outcome = run_helper(request, response, &guarded_identity);
    CloseHandle(guard);
    check(outcome.transport_ok && !outcome.ok &&
              outcome.error == "The DNS operation helper must be elevated.",
          "helper must still read a guarded request while the caller holds it open");
    remove_if_exists(response);
}

void run_operation_suffix_cases() {
    if (is_process_elevated()) {
        std::cout << "Skipping helper suffix checks because this test process is elevated.\n";
        return;
    }
    auto check_suffix = [](const std::filesystem::path& relative, bool admitted) {
        ScratchOperations scratch(relative);
        const std::filesystem::path request = scratch.request_path();
        const std::filesystem::path response = scratch.response_path();
        write_bytes(request, flush_request_text(scratch.operations()));
        const DnsOperationIdentity identity{identity_of(request, false),
                                             identity_of(scratch.operations(), true)};
        const HelperOutcome outcome = run_helper(request, response, &identity);
        if (admitted) {
            check(outcome.transport_ok && !outcome.ok &&
                      outcome.error == "The DNS operation helper must be elevated." &&
                      outcome.error_code == 5,
                  "the new No2Rage suffix must reach the elevation check");
        } else {
            check(!outcome.transport_ok &&
                      contains(outcome.error, "Invalid elevated DNS response path"),
                  "an arbitrary operation-directory suffix must be rejected");
        }
        remove_if_exists(response);
    };
    check_suffix(std::filesystem::path(L"AppData/Local/No2Rage/dns-operations"), true);
    check_suffix(std::filesystem::path(L"AppData/Local/MOBIN Network Monitor/data/dns-operations"),
                 true);
    check_suffix(std::filesystem::path(L"AppData/Local/OtherApp/dns-operations"), false);
    check_suffix(std::filesystem::path(L"AppData/Local/No2Rage/other"), false);
}
}  // namespace

int main() {
    const std::pair<const char*, void (*)()> tests[] = {
        {"identity_round_trip", test_identity_round_trip},
        {"helper_identity_cases", run_helper_identity_cases},
        {"operation_suffix_cases", run_operation_suffix_cases},
    };
    int failures = 0;
    for (const auto& [name, function] : tests) {
        current_test = name;
        try {
            function();
        } catch (const std::exception& exception) {
            ++failures;
            std::cerr << "windows dns test failed [" << name << "]: " << exception.what() << '\n';
        } catch (...) {
            ++failures;
            std::cerr << "windows dns test failed [" << name << "]: unknown exception\n";
        }
    }
    if (failures != 0) {
        std::cerr << failures << " Windows DNS tests failed\n";
        return 1;
    }
    std::cout << "Windows DNS tests passed\n";
    return 0;
}
