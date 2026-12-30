#include "mnm/app/dns_address.hpp"
#include "mnm/app/dns_manager.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

using namespace mnm;

namespace {
std::string current_test;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(current_test + ": " + message);
}

bool contains(std::string_view text, std::string_view needle) {
    return text.find(needle) != std::string_view::npos;
}

constexpr char adapter_guid[] = "{12345678-1234-1234-1234-123456789ABC}";
constexpr char lowercase_guid[] = "12345678-1234-1234-1234-123456789abc";

DnsServerConfig automatic(DnsProtocol protocol, std::initializer_list<std::string> servers = {}) {
    DnsServerConfig config;
    config.protocol = protocol;
    config.mode = DnsConfigMode::Automatic;
    config.servers.assign(servers.begin(), servers.end());
    return config;
}

DnsServerConfig static_servers(DnsProtocol protocol, std::initializer_list<std::string> servers) {
    DnsServerConfig config;
    config.protocol = protocol;
    config.mode = DnsConfigMode::Static;
    config.servers.assign(servers.begin(), servers.end());
    return config;
}

DnsProtocolChange change(DnsProtocol protocol, DnsServerConfig desired) {
    DnsProtocolChange result;
    result.protocol = protocol;
    result.desired = std::move(desired);
    return result;
}

DnsApplyPlan apply_plan(std::initializer_list<DnsProtocolChange> changes,
                        std::string guid = adapter_guid) {
    DnsApplyPlan result;
    result.adapter_guid = std::move(guid);
    result.adapter_name = L"Wi-Fi";
    result.changes.assign(changes.begin(), changes.end());
    return result;
}

DnsApiResult successful_api_result() {
    DnsApiResult result;
    result.ok = true;
    return result;
}

DnsApiResult elevation_required_result() {
    DnsApiResult result;
    result.ok = false;
    result.error_code = 5;
    result.elevation_required = true;
    result.error = "Administrator rights are required to change DNS settings.";
    return result;
}

DnsApiResult cancelled_elevation_result() {
    DnsApiResult result;
    result.ok = false;
    result.error_code = 1223;
    result.elevation_required = true;
    result.error = "Elevation was cancelled; DNS settings were not changed.";
    return result;
}

DnsFlushResult successful_flush(std::string output = "Successfully flushed the DNS Resolver Cache.") {
    DnsFlushResult result;
    result.ok = true;
    result.exit_code = 0;
    result.output = std::move(output);
    return result;
}

DnsFlushResult elevation_required_flush() {
    DnsFlushResult result;
    result.ok = false;
    result.elevation_required = true;
    result.exit_code = 1;
    result.output = "The requested operation requires elevation.\r\n";
    result.error = "ipconfig /flushdns failed with exit code 1. The requested operation requires elevation.";
    return result;
}

struct ProtocolKey {
    std::string guid;
    DnsProtocol protocol = DnsProtocol::Ipv4;

    bool operator<(const ProtocolKey& other) const {
        if (guid != other.guid) return guid < other.guid;
        return static_cast<int>(protocol) < static_cast<int>(other.protocol);
    }
};

ProtocolKey protocol_key(const std::string& guid, DnsProtocol protocol) {
    std::string canonical = canonicalize_adapter_guid(guid);
    if (canonical.empty()) canonical = guid;
    return {std::move(canonical), protocol};
}

struct ReadCall {
    std::string guid;
    DnsProtocol protocol = DnsProtocol::Ipv4;
};

struct WriteCall {
    std::string guid;
    DnsServerConfig config;
    bool elevated = false;
};

struct ProtocolState {
    DnsServerConfig config;
    std::vector<std::string> automatic_display_servers;
    std::deque<DnsApiResult> write_results;
    std::deque<DnsApiResult> elevated_write_results;
    bool fail_reads = false;
    bool fail_readback_once = false;
    bool mismatch_readback_once = false;
    bool report_success_without_applying = false;
    std::optional<DnsServerConfig> mismatch_config;
    bool pending_confirmation = false;
    int read_count = 0;
    int direct_write_count = 0;
    int elevated_write_count = 0;
};

class MemoryDnsSystem final : public DnsSystemApi {
public:
    AdapterListResult list_adapters() override {
        AdapterListResult result;
        result.ok = true;
        return result;
    }

    DnsProtocolReadResult read_dns(const std::string& guid_value,
                                   DnsProtocol protocol) override {
        const ProtocolKey key = protocol_key(guid_value, protocol);
        read_calls.push_back({key.guid, protocol});
        ProtocolState& state = state_for(key);
        ++state.read_count;
        DnsProtocolReadResult result;
        result.config.protocol = protocol;
        if (state.pending_confirmation) {
            state.pending_confirmation = false;
            if (state.fail_readback_once) {
                state.fail_readback_once = false;
                result.ok = false;
                result.error_code = 123;
                result.error = "read-back unavailable";
                return result;
            }
            if (state.mismatch_readback_once) {
                state.mismatch_readback_once = false;
                result.ok = true;
                result.config = mismatched_config(state, protocol);
                return result;
            }
            result.config = observed_config(state);
        } else if (state.fail_reads) {
            result.ok = false;
            result.error_code = 5;
            result.error = "read refused";
            return result;
        } else {
            result.config = observed_config(state);
        }
        result.ok = true;
        return result;
    }

    DnsApiResult write_dns(const std::string& guid_value,
                           const DnsServerConfig& config) override {
        const ProtocolKey key = protocol_key(guid_value, config.protocol);
        write_calls.push_back({key.guid, config, false});
        ProtocolState& state = state_for(key);
        ++state.direct_write_count;
        DnsApiResult result = successful_api_result();
        if (!state.write_results.empty()) {
            result = state.write_results.front();
            state.write_results.pop_front();
        }
        if (result.ok) {
            if (!state.report_success_without_applying) state.config = config;
            state.pending_confirmation = true;
        }
        return result;
    }

    DnsApiResult elevated_write(const std::string& guid_value, const DnsServerConfig& config) {
        const ProtocolKey key = protocol_key(guid_value, config.protocol);
        write_calls.push_back({key.guid, config, true});
        ProtocolState& state = state_for(key);
        ++state.elevated_write_count;
        DnsApiResult result = successful_api_result();
        if (!state.elevated_write_results.empty()) {
            result = state.elevated_write_results.front();
            state.elevated_write_results.pop_front();
        }
        if (result.ok) {
            if (!state.report_success_without_applying) state.config = config;
            state.pending_confirmation = true;
        }
        return result;
    }

    void set_config(const std::string& guid, DnsProtocol protocol, DnsServerConfig config) {
        const ProtocolKey key = protocol_key(guid, protocol);
        ProtocolState& state = state_for(key);
        config.protocol = protocol;
        state.config = std::move(config);
    }

    void set_automatic_display_servers(const std::string& guid, DnsProtocol protocol,
                                       std::vector<std::string> servers) {
        state_for(protocol_key(guid, protocol)).automatic_display_servers = std::move(servers);
    }

    void queue_write_result(const std::string& guid, DnsProtocol protocol, DnsApiResult result) {
        state_for(protocol_key(guid, protocol)).write_results.push_back(std::move(result));
    }

    DnsServerConfig current_config(const std::string& guid, DnsProtocol protocol) {
        return state_for(protocol_key(guid, protocol)).config;
    }

    DnsServerConfig observed_config_for(const std::string& guid, DnsProtocol protocol) {
        return observed_config(state_for(protocol_key(guid, protocol)));
    }

    ProtocolState& state_for(const ProtocolKey& key) {
        auto [it, inserted] = states.emplace(key, ProtocolState{});
        if (inserted) it->second.config = automatic(key.protocol);
        return it->second;
    }

    std::vector<ReadCall> read_calls;
    std::vector<WriteCall> write_calls;

private:
    static DnsServerConfig observed_config(const ProtocolState& state) {
        DnsServerConfig config = state.config;
        if (config.mode == DnsConfigMode::Automatic && config.servers.empty() &&
            !state.automatic_display_servers.empty()) {
            config.servers = state.automatic_display_servers;
        }
        return config;
    }

    static DnsServerConfig mismatched_config(const ProtocolState& state, DnsProtocol protocol) {
        if (state.mismatch_config) return *state.mismatch_config;
        if (state.config.mode == DnsConfigMode::Static) return automatic(protocol);
        return static_servers(protocol,
                              {protocol == DnsProtocol::Ipv6 ? "2001:db8::200" : "203.0.113.200"});
    }

    std::map<ProtocolKey, ProtocolState> states;
};

class FakeElevationRunner final : public DnsElevationRunner {
public:
    explicit FakeElevationRunner(MemoryDnsSystem* system) : system_(system) {}

    DnsApiResult write_dns_elevated(const std::string& guid_value,
                                    const DnsServerConfig& config) override {
        ++write_calls;
        writes.push_back({guid_value, config});
        DnsApiResult forced = successful_api_result();
        bool was_forced = false;
        if (!write_results.empty()) {
            forced = write_results.front();
            write_results.pop_front();
            was_forced = true;
            if (!forced.ok) return forced;
        }
        if (!system_) {
            DnsApiResult result;
            result.error = "No fake DNS system is available.";
            return result;
        }
        const DnsApiResult applied = system_->elevated_write(guid_value, config);
        if (!applied.ok) return applied;
        return was_forced ? forced : successful_api_result();
    }

    DnsFlushResult flush_dns_elevated() override {
        ++flush_calls;
        return flush_result;
    }

    std::deque<DnsApiResult> write_results;
    DnsFlushResult flush_result;
    int write_calls = 0;
    int flush_calls = 0;
    std::vector<WriteCall> writes;

private:
    MemoryDnsSystem* system_;
};

class FakeFlushRunner final : public DnsFlushRunner {
public:
    DnsFlushResult run_flush() override {
        ++calls;
        return result;
    }

    DnsFlushResult result;
    int calls = 0;
};

class ManualClock {
public:
    std::int64_t value = 1700000000123;
    int calls = 0;

    std::function<std::int64_t()> callback() {
        return [this]() -> std::int64_t {
            ++calls;
            return value;
        };
    }
};

class TempDirectory {
public:
    TempDirectory() {
        static std::atomic<unsigned> counter{0};
        std::error_code ec;
        const std::filesystem::path base = std::filesystem::temp_directory_path(ec);
        if (ec) throw std::runtime_error("Could not locate the test temporary directory.");
        const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = base / ("mnm-dns-manager-tests-" + std::to_string(++counter) + "-" +
                        std::to_string(ticks));
        std::filesystem::create_directories(path_, ec);
        if (ec) throw std::runtime_error("Could not create the test temporary directory.");
    }

    ~TempDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;

    const std::filesystem::path& path() const noexcept { return path_; }
    std::filesystem::path file(std::string name) const { return path_ / std::move(name); }

private:
    std::filesystem::path path_;
};

void write_text(const std::filesystem::path& path, std::string_view text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error("Could not open a test file for writing.");
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.flush();
    if (!out) throw std::runtime_error("Could not write a test file.");
}

std::string read_text(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) throw std::runtime_error("Could not open a test file for reading.");
    const std::streamoff size = in.tellg();
    if (size < 0) throw std::runtime_error("Could not determine a test file size.");
    std::string text(static_cast<std::size_t>(size), '\0');
    in.seekg(0);
    if (!text.empty() && !in.read(text.data(), static_cast<std::streamsize>(text.size()))) {
        throw std::runtime_error("Could not read a test file.");
    }
    return text;
}

DnsRollbackRecord rollback_record(std::string guid, DnsProtocol protocol,
                                  DnsServerConfig previous, std::int64_t timestamp) {
    DnsRollbackRecord record;
    record.adapter_guid = std::move(guid);
    record.adapter_name = L"Wi-Fi";
    record.protocol = protocol;
    record.previous = std::move(previous);
    record.saved_at_utc_ms = timestamp;
    return record;
}

bool same_saved_configuration(const DnsRollbackRecord& left, const DnsRollbackRecord& right);

const DnsProtocolApplyOutcome& outcome(const DnsApplyReport& report, DnsProtocol protocol) {
    for (const DnsProtocolApplyOutcome& candidate : report.outcomes) {
        if (candidate.protocol == protocol) return candidate;
    }
    throw std::runtime_error(current_test + ": missing protocol outcome");
}

void test_guid_validation() {
    check(is_valid_adapter_guid(adapter_guid), "braced uppercase GUID must be valid");
    check(is_valid_adapter_guid(lowercase_guid), "bare lowercase GUID must be valid");
    check(is_valid_adapter_guid("\t  12345678-1234-1234-1234-123456789abc \r\n"),
          "surrounding ASCII whitespace must be accepted");
    check(canonicalize_adapter_guid(lowercase_guid) == adapter_guid,
          "GUID must be canonicalized to uppercase and braced");
    check(canonicalize_adapter_guid(" \t12345678-1234-1234-1234-123456789abc\n") ==
              adapter_guid,
          "canonicalization must trim ASCII whitespace");
    check(!is_valid_adapter_guid(""), "empty GUID must be rejected");
    check(!is_valid_adapter_guid("{12345678-1234-1234-1234-123456789ab}"),
          "short GUID must be rejected");
    check(!is_valid_adapter_guid("12345678-1234-1234-1234-123456789abc}"),
          "unmatched brace must be rejected");
    check(!is_valid_adapter_guid("{12345678-1234-1234-1234-123456789abc"),
          "missing closing brace must be rejected");
    check(!is_valid_adapter_guid("12345678x1234-1234-1234-123456789abc"),
          "wrong GUID separator must be rejected");
    check(!is_valid_adapter_guid("G2345678-1234-1234-1234-123456789abc"),
          "non-hex GUID digit must be rejected");
    check(is_valid_adapter_guid(" {12345678-1234-1234-1234-123456789abc} "),
          "ASCII whitespace around a braced GUID must be trimmed");
    check(!is_valid_adapter_guid("{12345678-1234-1234-1234-123456789abc }"),
          "whitespace inside braces must be rejected");
    check(is_valid_adapter_guid("12345678-1234-1234-1234-123456789abc "),
          "trailing ASCII whitespace around a bare GUID must be trimmed");
}

void test_server_config_validation() {
    std::string error = "stale";
    check(validate_dns_server_config(automatic(DnsProtocol::Ipv4), &error) && error.empty(),
          "empty automatic IPv4 configuration must be valid and clear stale errors");
    check(validate_dns_server_config(automatic(DnsProtocol::Ipv6), &error),
          "empty automatic IPv6 configuration must be valid");
    DnsServerConfig auto_with_servers = automatic(DnsProtocol::Ipv4, {"1.1.1.1"});
    check(!validate_dns_server_config(auto_with_servers, &error) && !error.empty(),
          "automatic apply configuration must reject static servers");
    DnsServerConfig invalid_protocol = automatic(DnsProtocol::Ipv4);
    invalid_protocol.protocol = static_cast<DnsProtocol>(9);
    check(!validate_dns_server_config(invalid_protocol, &error), "invalid protocol must be rejected");
    DnsServerConfig invalid_mode = automatic(DnsProtocol::Ipv4);
    invalid_mode.mode = static_cast<DnsConfigMode>(9);
    check(!validate_dns_server_config(invalid_mode, &error), "invalid mode must be rejected");
    check(validate_dns_server_config(static_servers(DnsProtocol::Ipv4, {"1.1.1.1"}), &error),
          "one IPv4 server must be valid");
    check(validate_dns_server_config(
              static_servers(DnsProtocol::Ipv4, {"1.1.1.1", "8.8.8.8"}), &error),
          "two IPv4 servers must be valid");
    check(validate_dns_server_config(
              static_servers(DnsProtocol::Ipv6, {"2001:4860:4860::8888", "2001:4860:4860::8844"}),
              &error),
          "two IPv6 servers must be valid");
    check(!validate_dns_server_config(
              static_servers(DnsProtocol::Ipv4, {"2001:db8::1"}), &error),
          "IPv6 address in IPv4 configuration must be rejected");
    check(!validate_dns_server_config(
              static_servers(DnsProtocol::Ipv6, {"192.0.2.1"}), &error),
          "IPv4 address in IPv6 configuration must be rejected");
    check(!validate_dns_server_config(static_servers(DnsProtocol::Ipv4, {"999.1.1.1"}), &error),
          "malformed IPv4 address must be rejected");
    check(!validate_dns_server_config(static_servers(DnsProtocol::Ipv4, {}), &error),
          "empty static configuration must be rejected");
    check(!validate_dns_server_config(
              static_servers(DnsProtocol::Ipv4, {"1.1.1.1", "8.8.8.8", "9.9.9.9"}), &error),
          "three static servers must be rejected");
    check(!validate_dns_server_config(
              static_servers(DnsProtocol::Ipv6, {"2001:0db8::1", "2001:db8::1"}), &error),
          "canonically duplicate IPv6 servers must be rejected");
    check(!validate_dns_server_config(static_servers(DnsProtocol::Ipv4, {" 1.1.1.1"}), &error),
          "server whitespace must be rejected");
    check(!validate_dns_server_config(
              static_servers(DnsProtocol::Ipv4, {std::string(65, '1')}), &error),
          "overlong server address must be rejected");
}

void test_plan_validation_and_invalid_apply() {
    const DnsApplyPlan reversed =
        apply_plan({change(DnsProtocol::Ipv6, static_servers(DnsProtocol::Ipv6, {"2001:db8::1"})),
                    change(DnsProtocol::Ipv4, automatic(DnsProtocol::Ipv4))});
    std::string error;
    check(validate_dns_apply_plan(reversed, &error) && error.empty(),
          "combined IPv6-then-IPv4 plan must be valid");
    check(reversed.changes[0].protocol == DnsProtocol::Ipv6 &&
              reversed.changes[1].protocol == DnsProtocol::Ipv4,
          "validation must preserve requested change order");
    DnsApplyPlan empty;
    empty.adapter_guid = adapter_guid;
    check(!validate_dns_apply_plan(empty, &error), "empty apply plan must be rejected");
    DnsApplyPlan too_many = reversed;
    too_many.changes.push_back(reversed.changes[0]);
    check(!validate_dns_apply_plan(too_many, &error), "three changes must be rejected");
    DnsApplyPlan duplicate = reversed;
    duplicate.changes = {change(DnsProtocol::Ipv4, automatic(DnsProtocol::Ipv4)),
                         change(DnsProtocol::Ipv4, automatic(DnsProtocol::Ipv4))};
    check(!validate_dns_apply_plan(duplicate, &error), "duplicate protocols must be rejected");
    DnsApplyPlan bad_guid = reversed;
    bad_guid.adapter_guid = "not-a-guid";
    check(!validate_dns_apply_plan(bad_guid, &error), "invalid adapter GUID must be rejected");
    DnsApplyPlan bad_desired = reversed;
    bad_desired.changes[0].desired.protocol = DnsProtocol::Ipv4;
    check(!validate_dns_apply_plan(bad_desired, &error),
          "desired protocol different from requested protocol must be rejected");
    DnsApplyPlan bad_auto = reversed;
    bad_auto.changes[1].desired.servers = {"1.1.1.1"};
    check(!validate_dns_apply_plan(bad_auto, &error),
          "invalid desired automatic configuration must be rejected");

    MemoryDnsSystem system;
    DnsRollbackStore rollback;
    ManualClock clock;
    const DnsApplyReport report =
        apply_dns_plan(system, nullptr, &rollback, bad_guid, false, clock.callback());
    check(!report.ok && !report.error.empty(), "invalid plan apply must fail clearly");
    check(report.outcomes.size() == 2, "invalid plan must report every requested change");
    for (const DnsProtocolApplyOutcome& item : report.outcomes) {
        check(item.status == DnsApplyOutcomeStatus::NotAttempted && !item.confirmed,
              "invalid plan outcomes must be NotAttempted and unconfirmed");
        check(!item.message.empty(), "invalid plan outcome must explain why it was not attempted");
    }
    check(system.read_calls.empty() && system.write_calls.empty(),
          "invalid plan must not read or write DNS");
    check(rollback.empty() && clock.calls == 0,
          "invalid plan must not create rollback records or use the timestamp");
}

void test_ipv4_apply_success() {
    MemoryDnsSystem system;
    system.set_config(adapter_guid, DnsProtocol::Ipv4,
                      static_servers(DnsProtocol::Ipv4, {"192.0.2.1", "1.1.1.1"}));
    DnsRollbackStore rollback;
    FakeElevationRunner elevation(&system);
    ManualClock clock;
    clock.value = 424242;
    const DnsApplyPlan plan =
        apply_plan({change(DnsProtocol::Ipv4, static_servers(DnsProtocol::Ipv4, {"8.8.8.8"}))});
    const DnsApplyReport report =
        apply_dns_plan(system, &elevation, &rollback, plan, true, clock.callback());
    check(report.ok && report.error.empty(), "confirmed IPv4 apply must succeed");
    check(report.outcomes.size() == 1 && report.outcomes[0].status == DnsApplyOutcomeStatus::Applied &&
              report.outcomes[0].confirmed,
          "IPv4 outcome must be Applied and confirmed");
    check(dns_config_matches(report.outcomes[0].previous,
                             static_servers(DnsProtocol::Ipv4, {"192.0.2.1", "1.1.1.1"})),
          "outcome must contain the previous configuration");
    check(dns_config_matches(system.current_config(adapter_guid, DnsProtocol::Ipv4),
                             static_servers(DnsProtocol::Ipv4, {"8.8.8.8"})),
          "IPv4 write must update the mock system");
    check(system.read_calls.size() == 2 && system.write_calls.size() == 1,
          "apply must read before writing and read back once");
    check(rollback.records().size() == 1, "successful apply must retain its rollback record");
    const std::optional<DnsRollbackRecord> saved = rollback.find(lowercase_guid, DnsProtocol::Ipv4);
    check(saved.has_value(), "rollback lookup must canonicalize GUIDs");
    check(saved->adapter_guid == adapter_guid && saved->adapter_name == L"Wi-Fi" &&
              saved->saved_at_utc_ms == 424242,
          "rollback metadata must be preserved");
    check(dns_config_matches(saved->previous,
                             static_servers(DnsProtocol::Ipv4, {"192.0.2.1", "1.1.1.1"})),
          "rollback record must retain the pre-write configuration");
    check(clock.calls == 1 && elevation.write_calls == 0 && !report.elevation_requested,
          "successful direct apply must use one timestamp and no elevation");
}

void test_noop_apply_skips_write_and_elevation() {
    MemoryDnsSystem system;
    system.set_config(adapter_guid, DnsProtocol::Ipv4,
                      static_servers(DnsProtocol::Ipv4, {"8.8.8.8"}));
    DnsRollbackStore rollback;
    FakeElevationRunner elevation(&system);
    ManualClock clock;
    const DnsApplyPlan plan =
        apply_plan({change(DnsProtocol::Ipv4, static_servers(DnsProtocol::Ipv4, {"8.8.8.8"}))});
    const DnsApplyReport report =
        apply_dns_plan(system, &elevation, &rollback, plan, true, clock.callback());
    check(report.ok && outcome(report, DnsProtocol::Ipv4).status == DnsApplyOutcomeStatus::Applied &&
              outcome(report, DnsProtocol::Ipv4).confirmed,
          "matching DNS configuration must report an applied no-op");
    check(system.read_calls.size() == 1 && system.write_calls.empty() &&
              elevation.write_calls == 0 && !report.elevation_requested,
          "matching DNS configuration must not write or request elevation");
    check(rollback.empty() && clock.calls == 0,
          "matching DNS configuration must not create rollback data or use a timestamp");
}

void test_ipv6_automatic_reset() {
    MemoryDnsSystem system;
    system.set_config(adapter_guid, DnsProtocol::Ipv6,
                      static_servers(DnsProtocol::Ipv6, {"2001:db8::53"}));
    system.set_automatic_display_servers(adapter_guid, DnsProtocol::Ipv6, {"2001:db8::1"});
    DnsRollbackStore rollback;
    const DnsApplyPlan plan = apply_plan({change(DnsProtocol::Ipv6, automatic(DnsProtocol::Ipv6))});
    const DnsApplyReport report = apply_dns_plan(system, nullptr, &rollback, plan, false);
    check(report.ok && outcome(report, DnsProtocol::Ipv6).status == DnsApplyOutcomeStatus::Applied &&
              outcome(report, DnsProtocol::Ipv6).confirmed,
          "static-to-automatic IPv6 reset must succeed after confirmation");
    check(system.current_config(adapter_guid, DnsProtocol::Ipv6).mode == DnsConfigMode::Automatic,
          "automatic reset must clear the static mode");
    check(dns_config_matches(system.observed_config_for(adapter_guid, DnsProtocol::Ipv6),
                             automatic(DnsProtocol::Ipv6)),
          "DHCP display addresses must still confirm an automatic configuration");
    check(rollback.records().size() == 1 && rollback.records()[0].previous.mode == DnsConfigMode::Static,
          "automatic reset must save the previous static configuration");
    check(rollback.records()[0].saved_at_utc_ms > 0,
          "the default now_ms callback must use a real UTC timestamp");
}

void test_combined_success_and_order() {
    MemoryDnsSystem system;
    system.set_config(adapter_guid, DnsProtocol::Ipv4, automatic(DnsProtocol::Ipv4));
    system.set_automatic_display_servers(adapter_guid, DnsProtocol::Ipv4, {"192.168.1.1"});
    system.set_config(adapter_guid, DnsProtocol::Ipv6,
                      static_servers(DnsProtocol::Ipv6, {"2001:db8::1"}));
    DnsRollbackStore rollback;
    ManualClock clock;
    const DnsApplyPlan plan = apply_plan(
        {change(DnsProtocol::Ipv6,
                static_servers(DnsProtocol::Ipv6,
                               {"2001:4860:4860::8888", "2001:4860:4860::8844"})),
         change(DnsProtocol::Ipv4, static_servers(DnsProtocol::Ipv4, {"8.8.8.8"}))});
    const DnsApplyReport report =
        apply_dns_plan(system, nullptr, &rollback, plan, false, clock.callback());
    check(report.ok && report.outcomes.size() == 2, "combined apply must succeed");
    check(report.outcomes[0].protocol == DnsProtocol::Ipv6 &&
              report.outcomes[1].protocol == DnsProtocol::Ipv4,
          "combined outcomes must preserve requested order");
    check(report.outcomes[0].status == DnsApplyOutcomeStatus::Applied &&
              report.outcomes[1].status == DnsApplyOutcomeStatus::Applied &&
              report.outcomes[0].confirmed && report.outcomes[1].confirmed,
          "both combined outcomes must be Applied and confirmed");
    check(system.write_calls.size() == 2 &&
              system.write_calls[0].config.protocol == DnsProtocol::Ipv6 &&
              system.write_calls[1].config.protocol == DnsProtocol::Ipv4,
          "combined writes must follow requested order");
    check(rollback.records().size() == 2 && clock.calls == 1,
          "combined apply must persist both previous configurations with one timestamp");
}

void test_partial_failure_and_rollback() {
    MemoryDnsSystem system;
    system.set_config(adapter_guid, DnsProtocol::Ipv4,
                      static_servers(DnsProtocol::Ipv4, {"192.0.2.1"}));
    system.set_config(adapter_guid, DnsProtocol::Ipv6,
                      static_servers(DnsProtocol::Ipv6, {"2001:db8::1"}));
    DnsApiResult refused;
    refused.error_code = 5;
    refused.error = "IPv6 write refused";
    system.queue_write_result(adapter_guid, DnsProtocol::Ipv6, refused);
    DnsRollbackStore rollback;
    ManualClock clock;
    const DnsApplyPlan plan = apply_plan(
        {change(DnsProtocol::Ipv4, static_servers(DnsProtocol::Ipv4, {"1.1.1.1"})),
         change(DnsProtocol::Ipv6, static_servers(DnsProtocol::Ipv6, {"2001:db8::2"}))});
    const DnsApplyReport report =
        apply_dns_plan(system, nullptr, &rollback, plan, false, clock.callback());
    check(!report.ok, "partial apply failure must not report success");
    check(outcome(report, DnsProtocol::Ipv4).status == DnsApplyOutcomeStatus::RolledBack &&
              outcome(report, DnsProtocol::Ipv4).confirmed,
          "previously applied IPv4 must be RolledBack and confirmed");
    check(outcome(report, DnsProtocol::Ipv6).status == DnsApplyOutcomeStatus::Failed &&
              !outcome(report, DnsProtocol::Ipv6).confirmed,
          "failed IPv6 write must be Failed and unconfirmed");
    check(contains(report.error, "IPv4") && contains(report.error, "RolledBack") &&
              contains(report.error, "IPv6") && contains(report.error, "Failed") &&
              contains(report.error, "restored and confirmed"),
          "failure text must include exact protocol outcomes and rollback confirmation");
    check(dns_config_matches(system.current_config(adapter_guid, DnsProtocol::Ipv4),
                             static_servers(DnsProtocol::Ipv4, {"192.0.2.1"})),
          "IPv4 must be restored to its saved previous configuration");
    check(dns_config_matches(system.current_config(adapter_guid, DnsProtocol::Ipv6),
                             static_servers(DnsProtocol::Ipv6, {"2001:db8::1"})),
          "failed IPv6 write must leave the mock IPv6 configuration unchanged");
    check(system.write_calls.size() == 3 && !system.write_calls[2].elevated,
          "rollback must perform one direct write of the previous IPv4 configuration");
    check(rollback.find(adapter_guid, DnsProtocol::Ipv4).has_value() &&
              rollback.find(adapter_guid, DnsProtocol::Ipv6).has_value(),
          "chosen policy retains rollback records even after successful rollback");
}

void test_readback_mismatch_and_failure() {
    {
        MemoryDnsSystem system;
        system.set_config(adapter_guid, DnsProtocol::Ipv4,
                          static_servers(DnsProtocol::Ipv4, {"192.0.2.1"}));
        system.state_for(protocol_key(adapter_guid, DnsProtocol::Ipv4)).mismatch_readback_once = true;
        const DnsApplyReport report = apply_dns_plan(
            system, nullptr, nullptr,
            apply_plan({change(DnsProtocol::Ipv4, static_servers(DnsProtocol::Ipv4, {"1.1.1.1"}))}),
            false);
        check(!report.ok && outcome(report, DnsProtocol::Ipv4).status ==
                                DnsApplyOutcomeStatus::RolledBack,
              "read-back mismatch must be a failure and trigger rollback");
        check(contains(report.error, "Windows did not confirm the requested DNS configuration"),
              "mismatch must produce the honest confirmation error");
        check(dns_config_matches(system.current_config(adapter_guid, DnsProtocol::Ipv4),
                                 static_servers(DnsProtocol::Ipv4, {"192.0.2.1"})),
              "an unconfirmed successful write must be rolled back");
        check(system.write_calls.size() == 2,
              "unconfirmed write must be followed by a rollback write");
    }
    {
        MemoryDnsSystem system;
        system.set_config(adapter_guid, DnsProtocol::Ipv4,
                          static_servers(DnsProtocol::Ipv4, {"192.0.2.1"}));
        system.state_for(protocol_key(adapter_guid, DnsProtocol::Ipv4)).fail_readback_once = true;
        const DnsApplyReport report = apply_dns_plan(
            system, nullptr, nullptr,
            apply_plan({change(DnsProtocol::Ipv4, static_servers(DnsProtocol::Ipv4, {"1.1.1.1"}))}),
            false);
        check(!report.ok && !outcome(report, DnsProtocol::Ipv4).confirmed &&
                  outcome(report, DnsProtocol::Ipv4).status == DnsApplyOutcomeStatus::RolledBack,
              "read-back API failure must never be reported as confirmed success");
        check(contains(report.error, "read-back unavailable"),
              "read-back failure detail must be included in the report");
    }
}

void test_rollback_failure_keeps_record() {
    MemoryDnsSystem system;
    system.set_config(adapter_guid, DnsProtocol::Ipv4,
                      static_servers(DnsProtocol::Ipv4, {"192.0.2.1"}));
    system.set_config(adapter_guid, DnsProtocol::Ipv6,
                      static_servers(DnsProtocol::Ipv6, {"2001:db8::1"}));
    DnsApiResult ipv6_failure;
    ipv6_failure.error_code = 5;
    ipv6_failure.error = "IPv6 write refused";
    system.queue_write_result(adapter_guid, DnsProtocol::Ipv6, ipv6_failure);
    system.queue_write_result(adapter_guid, DnsProtocol::Ipv4, successful_api_result());
    DnsApiResult rollback_failure;
    rollback_failure.error_code = 5;
    rollback_failure.error = "rollback refused";
    system.queue_write_result(adapter_guid, DnsProtocol::Ipv4, rollback_failure);
    DnsRollbackStore rollback;
    const DnsApplyPlan plan = apply_plan(
        {change(DnsProtocol::Ipv4, static_servers(DnsProtocol::Ipv4, {"1.1.1.1"})),
         change(DnsProtocol::Ipv6, static_servers(DnsProtocol::Ipv6, {"2001:db8::2"}))});
    const DnsApplyReport report = apply_dns_plan(system, nullptr, &rollback, plan, false);
    const DnsProtocolApplyOutcome& ipv4 = outcome(report, DnsProtocol::Ipv4);
    check(!report.ok && ipv4.status == DnsApplyOutcomeStatus::RollbackFailed && !ipv4.confirmed,
          "failed rollback must be RollbackFailed and unconfirmed");
    check(contains(report.error, "RollbackFailed") && contains(report.error, "rollback refused") &&
              contains(report.error, "Rollback failed"),
          "rollback failure text must be explicit");
    check(dns_config_matches(system.current_config(adapter_guid, DnsProtocol::Ipv4),
                             static_servers(DnsProtocol::Ipv4, {"1.1.1.1"})),
          "a failed rollback cannot claim that the previous configuration was restored");
    const std::optional<DnsRollbackRecord> saved = rollback.find(adapter_guid, DnsProtocol::Ipv4);
    check(saved.has_value() &&
              dns_config_matches(saved->previous,
                                 static_servers(DnsProtocol::Ipv4, {"192.0.2.1"})),
          "failed rollback must retain the original recovery record");
}

void test_elevation_paths() {
    {
        MemoryDnsSystem system;
        system.set_config(adapter_guid, DnsProtocol::Ipv4, automatic(DnsProtocol::Ipv4));
        system.queue_write_result(adapter_guid, DnsProtocol::Ipv4, elevation_required_result());
        FakeElevationRunner elevation(&system);
        const DnsApplyReport report = apply_dns_plan(
            system, &elevation, nullptr,
            apply_plan({change(DnsProtocol::Ipv4, static_servers(DnsProtocol::Ipv4, {"1.1.1.1"}))}),
            false);
        check(!report.ok && outcome(report, DnsProtocol::Ipv4).status == DnsApplyOutcomeStatus::Failed,
              "elevation-required direct failure must fail when elevation is not allowed");
        check(!report.elevation_requested && !report.elevation_cancelled && elevation.write_calls == 0,
              "disallowed elevation must not be requested or called");
        check(contains(report.error, "Administrator rights"), "elevation failure must be clear");
    }
    {
        MemoryDnsSystem system;
        system.set_config(adapter_guid, DnsProtocol::Ipv4, automatic(DnsProtocol::Ipv4));
        system.queue_write_result(adapter_guid, DnsProtocol::Ipv4, elevation_required_result());
        FakeElevationRunner elevation(&system);
        const DnsApplyReport report = apply_dns_plan(
            system, &elevation, nullptr,
            apply_plan({change(DnsProtocol::Ipv4, static_servers(DnsProtocol::Ipv4, {"1.1.1.1"}))}),
            true);
        check(report.ok && report.elevation_requested &&
                  outcome(report, DnsProtocol::Ipv4).confirmed,
              "confirmed elevated write must succeed and report the elevation request");
        check(elevation.write_calls == 1 && system.write_calls.size() == 2 &&
                  system.write_calls[1].elevated,
              "elevated success must perform exactly one helper write and one direct refusal");
    }
    {
        MemoryDnsSystem system;
        system.set_config(adapter_guid, DnsProtocol::Ipv4, automatic(DnsProtocol::Ipv4));
        system.set_config(adapter_guid, DnsProtocol::Ipv6, automatic(DnsProtocol::Ipv6));
        system.queue_write_result(adapter_guid, DnsProtocol::Ipv4, elevation_required_result());
        FakeElevationRunner elevation(&system);
        elevation.write_results.push_back(cancelled_elevation_result());
        const DnsApplyReport report = apply_dns_plan(
            system, &elevation, nullptr,
            apply_plan(
                {change(DnsProtocol::Ipv4, static_servers(DnsProtocol::Ipv4, {"1.1.1.1"})),
                 change(DnsProtocol::Ipv6, static_servers(DnsProtocol::Ipv6, {"2001:db8::1"}))}),
            true);
        check(!report.ok && report.elevation_requested && report.elevation_cancelled,
              "cancelled elevation must never be treated as success");
        check(outcome(report, DnsProtocol::Ipv4).status == DnsApplyOutcomeStatus::Cancelled,
              "cancelled elevated write must have Cancelled outcome");
        check(outcome(report, DnsProtocol::Ipv6).status == DnsApplyOutcomeStatus::NotAttempted,
              "remaining protocols must not be attempted after cancellation");
        check(elevation.write_calls == 1 && system.write_calls.size() == 1,
              "cancellation must stop further writes");
    }
}

void test_restore_previous_dns() {
    {
        MemoryDnsSystem system;
        system.set_config(adapter_guid, DnsProtocol::Ipv4,
                          static_servers(DnsProtocol::Ipv4, {"8.8.8.8"}));
        system.set_config(adapter_guid, DnsProtocol::Ipv6,
                          static_servers(DnsProtocol::Ipv6, {"2001:4860:4860::8888"}));
        system.set_automatic_display_servers(adapter_guid, DnsProtocol::Ipv4, {"192.168.1.1"});
        DnsRollbackStore rollback;
        rollback.put(rollback_record(lowercase_guid, DnsProtocol::Ipv6,
                                     static_servers(DnsProtocol::Ipv6, {"2001:db8::1"}), 20));
        rollback.put(rollback_record(adapter_guid, DnsProtocol::Ipv4,
                                     automatic(DnsProtocol::Ipv4, {"192.168.1.1"}), 10));
        ManualClock clock;
        const DnsApplyReport report =
            restore_previous_dns(system, nullptr, rollback, lowercase_guid, false, clock.callback());
        check(report.ok && report.outcomes.size() == 2 && rollback.empty(),
              "both confirmed restores must succeed and erase their records");
        check(report.outcomes[0].protocol == DnsProtocol::Ipv4 &&
                  report.outcomes[1].protocol == DnsProtocol::Ipv6,
              "restore must use IPv4-then-IPv6 order");
        check(report.outcomes[0].status == DnsApplyOutcomeStatus::Applied &&
                  report.outcomes[1].status == DnsApplyOutcomeStatus::Applied &&
                  report.outcomes[0].confirmed && report.outcomes[1].confirmed,
              "restore outcomes must describe confirmed applied writes");
        check(system.write_calls.size() == 2 &&
                  system.write_calls[0].config.mode == DnsConfigMode::Automatic &&
                  system.write_calls[0].config.servers.empty(),
              "automatic restore must omit display-only DHCP addresses from the write");
        check(system.current_config(adapter_guid, DnsProtocol::Ipv4).mode ==
                  DnsConfigMode::Automatic,
              "automatic previous mode must be restored");
        check(clock.calls == 0, "restore must not create new timestamped rollback records");
    }
    {
        MemoryDnsSystem system;
        system.set_config(adapter_guid, DnsProtocol::Ipv4,
                          static_servers(DnsProtocol::Ipv4, {"8.8.8.8"}));
        system.set_config(adapter_guid, DnsProtocol::Ipv6,
                          static_servers(DnsProtocol::Ipv6, {"2001:4860:4860::8888"}));
        DnsApiResult refused;
        refused.error_code = 5;
        refused.error = "IPv4 restore refused";
        system.queue_write_result(adapter_guid, DnsProtocol::Ipv4, refused);
        DnsRollbackStore rollback;
        rollback.put(rollback_record(adapter_guid, DnsProtocol::Ipv4,
                                     static_servers(DnsProtocol::Ipv4, {"192.0.2.1"}), 10));
        rollback.put(rollback_record(adapter_guid, DnsProtocol::Ipv6,
                                     static_servers(DnsProtocol::Ipv6, {"2001:db8::1"}), 20));
        const DnsApplyReport report =
            restore_previous_dns(system, nullptr, rollback, adapter_guid, false);
        check(!report.ok && outcome(report, DnsProtocol::Ipv4).status == DnsApplyOutcomeStatus::Failed,
              "failed restore must be reported");
        check(outcome(report, DnsProtocol::Ipv6).status == DnsApplyOutcomeStatus::Applied,
              "an independent IPv6 restore should still be attempted after IPv4 failure");
        check(rollback.find(adapter_guid, DnsProtocol::Ipv4).has_value() &&
                  !rollback.find(adapter_guid, DnsProtocol::Ipv6).has_value(),
              "failed restore record must be kept and successful one erased");
    }
    {
        MemoryDnsSystem system;
        DnsRollbackStore rollback;
        const DnsApplyReport report =
            restore_previous_dns(system, nullptr, rollback, adapter_guid, false);
        check(!report.ok && report.error ==
                                "No previous DNS configuration is saved for this adapter.",
              "missing restore records must produce the clear required error");
        check(report.outcomes.empty() && system.read_calls.empty() && system.write_calls.empty(),
              "missing restore records must not access DNS");
    }
    {
        MemoryDnsSystem system;
        system.set_config(adapter_guid, DnsProtocol::Ipv4, automatic(DnsProtocol::Ipv4));
        DnsRollbackStore rollback;
        rollback.put(rollback_record(adapter_guid, DnsProtocol::Ipv4,
                                     static_servers(DnsProtocol::Ipv4, {"192.0.2.1"}), 10));
        system.queue_write_result(adapter_guid, DnsProtocol::Ipv4, elevation_required_result());
        FakeElevationRunner elevation(&system);
        const DnsApplyReport report =
            restore_previous_dns(system, &elevation, rollback, adapter_guid, true);
        check(report.ok && report.elevation_requested && rollback.empty() &&
                  outcome(report, DnsProtocol::Ipv4).confirmed,
              "restore must support a confirmed elevated write");
    }
}

void test_restore_noop_and_cancellation() {
    // Both saved configurations already match: no write, no elevation, and the
    // records are still retired as successfully restored.
    {
        MemoryDnsSystem system;
        system.set_config(adapter_guid, DnsProtocol::Ipv4, automatic(DnsProtocol::Ipv4));
        system.set_automatic_display_servers(adapter_guid, DnsProtocol::Ipv4, {"192.168.1.1"});
        system.set_config(adapter_guid, DnsProtocol::Ipv6,
                          static_servers(DnsProtocol::Ipv6, {"2001:db8::1", "2001:db8::2"}));
        DnsRollbackStore rollback;
        rollback.put(rollback_record(adapter_guid, DnsProtocol::Ipv4,
                                     automatic(DnsProtocol::Ipv4, {"10.0.0.1"}), 10));
        rollback.put(rollback_record(adapter_guid, DnsProtocol::Ipv6,
                                     static_servers(DnsProtocol::Ipv6,
                                                    {"2001:db8::2", "2001:0DB8::1"}),
                                     20));
        FakeElevationRunner elevation(&system);
        const DnsApplyReport report =
            restore_previous_dns(system, &elevation, rollback, adapter_guid, true);
        check(report.ok && report.outcomes.size() == 2 && rollback.empty(),
              "matching restore must succeed without writes and erase its records");
        check(system.write_calls.empty() && elevation.write_calls == 0 &&
                  !report.elevation_requested && !report.elevation_cancelled,
              "matching restore must not write or request elevation");
        check(outcome(report, DnsProtocol::Ipv4).confirmed &&
                  outcome(report, DnsProtocol::Ipv6).confirmed &&
                  contains(outcome(report, DnsProtocol::Ipv4).message, "already active") &&
                  contains(outcome(report, DnsProtocol::Ipv4).message,
                           "no write or elevation was required") &&
                  contains(outcome(report, DnsProtocol::Ipv6).message, "already active"),
              "matching restore must report honest confirmed no-op outcomes");
    }
    // One protocol already matches: only the differing protocol is written.
    {
        MemoryDnsSystem system;
        system.set_config(adapter_guid, DnsProtocol::Ipv4, automatic(DnsProtocol::Ipv4));
        system.set_config(adapter_guid, DnsProtocol::Ipv6,
                          static_servers(DnsProtocol::Ipv6, {"2001:4860:4860::8888"}));
        DnsRollbackStore rollback;
        rollback.put(rollback_record(adapter_guid, DnsProtocol::Ipv4,
                                     automatic(DnsProtocol::Ipv4), 10));
        rollback.put(rollback_record(adapter_guid, DnsProtocol::Ipv6,
                                     static_servers(DnsProtocol::Ipv6, {"2001:db8::1"}), 20));
        const DnsApplyReport report =
            restore_previous_dns(system, nullptr, rollback, adapter_guid, false);
        check(report.ok && rollback.empty() && system.write_calls.size() == 1 &&
                  system.write_calls[0].config.protocol == DnsProtocol::Ipv6,
              "only the non-matching protocol may be written during restore");
        check(contains(outcome(report, DnsProtocol::Ipv4).message, "already active") &&
                  contains(outcome(report, DnsProtocol::Ipv6).message, "restored and confirmed"),
              "mixed restore must report one no-op and one confirmed write");
    }
    // An unreadable current configuration must fall back to a real write, not
    // be mistaken for an already-active configuration.
    {
        MemoryDnsSystem system;
        system.set_config(adapter_guid, DnsProtocol::Ipv4,
                          static_servers(DnsProtocol::Ipv4, {"192.0.2.1"}));
        system.state_for(protocol_key(adapter_guid, DnsProtocol::Ipv4)).fail_reads = true;
        DnsRollbackStore rollback;
        rollback.put(rollback_record(adapter_guid, DnsProtocol::Ipv4,
                                     static_servers(DnsProtocol::Ipv4, {"192.0.2.1"}), 10));
        const DnsApplyReport report =
            restore_previous_dns(system, nullptr, rollback, adapter_guid, false);
        check(report.ok && system.write_calls.size() == 1 && rollback.empty(),
              "failed pre-restore read must still use the normal write-and-confirm path");
        check(!contains(outcome(report, DnsProtocol::Ipv4).message, "already active") &&
                  contains(outcome(report, DnsProtocol::Ipv4).message, "restored and confirmed"),
              "failed pre-restore read must not be reported as a no-op");
    }
    // A no-op restore still removes its durable bound rollback record.
    {
        TempDirectory directory;
        const std::filesystem::path file = directory.file("rollback.json");
        MemoryDnsSystem system;
        system.set_config(adapter_guid, DnsProtocol::Ipv4, automatic(DnsProtocol::Ipv4));
        DnsRollbackStore original;
        original.put(rollback_record(adapter_guid, DnsProtocol::Ipv4,
                                     automatic(DnsProtocol::Ipv4), 10));
        std::string error;
        check(original.save(file, &error), "rollback fixture must save");
        DnsRollbackStore loaded;
        check(loaded.load(file, &error), "rollback fixture must load");
        const DnsApplyReport report =
            restore_previous_dns(system, nullptr, loaded, adapter_guid, false);
        DnsRollbackStore reloaded;
        check(report.ok && loaded.empty() && system.write_calls.empty(),
              "bound no-op restore must succeed without writes");
        check(reloaded.load(file, &error) && reloaded.empty(),
              "no-op restore must durably remove its bound rollback record");
    }
    // Cancelling an elevated restore stops all later protocols, including any
    // that could otherwise have been satisfied without a write.
    {
        MemoryDnsSystem system;
        system.set_config(adapter_guid, DnsProtocol::Ipv4,
                          static_servers(DnsProtocol::Ipv4, {"8.8.8.8"}));
        system.set_config(adapter_guid, DnsProtocol::Ipv6,
                          static_servers(DnsProtocol::Ipv6, {"2001:4860:4860::8888"}));
        system.queue_write_result(adapter_guid, DnsProtocol::Ipv4, elevation_required_result());
        FakeElevationRunner elevation(&system);
        elevation.write_results.push_back(cancelled_elevation_result());
        DnsRollbackStore rollback;
        rollback.put(rollback_record(adapter_guid, DnsProtocol::Ipv4,
                                     static_servers(DnsProtocol::Ipv4, {"192.0.2.1"}), 10));
        rollback.put(rollback_record(adapter_guid, DnsProtocol::Ipv6,
                                     static_servers(DnsProtocol::Ipv6, {"2001:db8::1"}), 20));
        const DnsApplyReport report =
            restore_previous_dns(system, &elevation, rollback, adapter_guid, true);
        check(!report.ok && report.elevation_requested && report.elevation_cancelled,
              "cancelled restore must fail honestly and flag cancellation");
        check(outcome(report, DnsProtocol::Ipv4).status == DnsApplyOutcomeStatus::Cancelled &&
                  outcome(report, DnsProtocol::Ipv6).status ==
                      DnsApplyOutcomeStatus::NotAttempted &&
                  !outcome(report, DnsProtocol::Ipv6).confirmed,
              "cancelled restore must not attempt the remaining protocol");
        check(outcome(report, DnsProtocol::Ipv6).message ==
                  "Not attempted because the earlier elevated DNS restore was cancelled.",
              "skipped restore outcome must explain the earlier cancellation");
        check(system.write_calls.size() == 1 && elevation.write_calls == 1 &&
                  system.read_calls.size() == 1,
              "cancellation must not read or write later protocols");
        check(rollback.find(adapter_guid, DnsProtocol::Ipv4).has_value() &&
                  rollback.find(adapter_guid, DnsProtocol::Ipv6).has_value(),
              "cancelled and skipped restore records must be retained");
    }
}

void test_rollback_noop_without_write() {
    MemoryDnsSystem system;
    system.set_config(adapter_guid, DnsProtocol::Ipv4, automatic(DnsProtocol::Ipv4));
    system.set_config(adapter_guid, DnsProtocol::Ipv6, automatic(DnsProtocol::Ipv6));
    // The write call reports success without changing Windows DNS; the
    // read-back fails confirmation while the previous automatic DNS remains
    // active, so rollback must detect the no-op.
    system.state_for(protocol_key(adapter_guid, DnsProtocol::Ipv4))
        .report_success_without_applying = true;
    FakeElevationRunner elevation(&system);
    DnsRollbackStore rollback;
    const DnsApplyPlan plan = apply_plan(
        {change(DnsProtocol::Ipv4, static_servers(DnsProtocol::Ipv4, {"1.1.1.1"})),
         change(DnsProtocol::Ipv6, static_servers(DnsProtocol::Ipv6, {"2001:db8::1"}))});
    const DnsApplyReport report =
        apply_dns_plan(system, &elevation, &rollback, plan, true);
    check(!report.ok &&
              outcome(report, DnsProtocol::Ipv4).status == DnsApplyOutcomeStatus::RolledBack &&
              !outcome(report, DnsProtocol::Ipv4).confirmed,
          "unchanged rollback must be reported as RolledBack without confirmed success");
    check(contains(outcome(report, DnsProtocol::Ipv4).message,
                   "already active; no rollback write or elevation was required."),
          "no-op rollback must explain that no write or elevation was needed");
    check(outcome(report, DnsProtocol::Ipv6).status == DnsApplyOutcomeStatus::NotAttempted,
          "later protocols remain NotAttempted after an apply failure");
    check(system.write_calls.size() == 1 && elevation.write_calls == 0 &&
              !report.elevation_requested,
          "no-op rollback must not issue another direct or elevated write");
    check(rollback.find(adapter_guid, DnsProtocol::Ipv4).has_value(),
          "rollback records remain available as recovery points after an apply failure");
}

void test_rollback_store_persistence() {
    TempDirectory directory;
    const std::filesystem::path path = directory.path() / "nested" / "rollback.json";
    DnsRollbackStore store;
    std::string error;
    check(store.load(path, &error) && store.empty() && error.empty(),
          "missing rollback file must load successfully as empty");
    DnsRollbackRecord ipv4 =
        rollback_record(lowercase_guid, DnsProtocol::Ipv4,
                        static_servers(DnsProtocol::Ipv4, {"192.0.2.1", "1.1.1.1"}), 11);
    ipv4.adapter_name = L"Wi-Fi \u0627\u0644\u0645\u0635\u0631\u064a";
    DnsRollbackRecord ipv6 =
        rollback_record(adapter_guid, DnsProtocol::Ipv6,
                        automatic(DnsProtocol::Ipv6, {"2001:db8::1", "2001:db8::2"}), 22);
    store.put(ipv4);
    store.put(ipv6);
    check(store.save(path, &error) && error.empty(), "rollback store must save and create parents");

    DnsRollbackStore loaded;
    check(loaded.load(path, &error) && loaded.records().size() == 2,
          "rollback store must round-trip save/load");
    const std::optional<DnsRollbackRecord> loaded_v4 =
        loaded.find("  12345678-1234-1234-1234-123456789ABC\t", DnsProtocol::Ipv4);
    check(loaded_v4.has_value() && loaded_v4->adapter_name == ipv4.adapter_name &&
              loaded_v4->saved_at_utc_ms == 11,
          "round-trip must preserve UTF-8 adapter name and timestamp");
    check(dns_config_matches(loaded_v4->previous, ipv4.previous),
          "round-trip must preserve previous static addresses");
    const std::optional<DnsRollbackRecord> loaded_v6 = loaded.find(adapter_guid, DnsProtocol::Ipv6);
    check(loaded_v6.has_value() && loaded_v6->previous.servers == ipv6.previous.servers,
          "round-trip must preserve automatic DHCP display addresses");
    ipv4.previous = static_servers(DnsProtocol::Ipv4, {"203.0.113.53"});
    ipv4.saved_at_utc_ms = 33;
    loaded.put(ipv4);
    check(loaded.records().size() == 2 && loaded.find(adapter_guid, DnsProtocol::Ipv4)->saved_at_utc_ms == 33,
          "put must replace the same canonical GUID and protocol");
    loaded.erase(lowercase_guid, DnsProtocol::Ipv4);
    check(loaded.records().size() == 1 && !loaded.find(adapter_guid, DnsProtocol::Ipv4),
          "erase must remove the canonical GUID/protocol record");
    check(loaded.save(path, &error), "updated rollback store must save");
    DnsRollbackStore reloaded;
    check(reloaded.load(path, &error) && reloaded.records().size() == 1 &&
              reloaded.find(adapter_guid, DnsProtocol::Ipv6).has_value(),
          "erase must be durable across save/load");

    write_text(path, "{broken");
    const std::vector<DnsRollbackRecord> unchanged = reloaded.records();
    check(!reloaded.load(path, &error) && !error.empty(), "malformed JSON load must fail");
    check(reloaded.records().size() == unchanged.size() &&
              same_saved_configuration(reloaded.records()[0], unchanged[0]),
          "malformed load must leave the existing store unchanged");
    check(read_text(path) == "{broken", "malformed load must not overwrite the file");
    write_text(path, R"({"schemaVersion":2,"records":[]})");
    check(!reloaded.load(path, &error), "unsupported schema version must be rejected");
    write_text(path, R"({"schemaVersion":1,"records":[{}]})");
    check(!reloaded.load(path, &error), "malformed rollback records must be rejected");
    DnsRollbackStore missing;
    missing.put(ipv6);
    const std::filesystem::path absent = directory.file("missing.json");
    check(missing.load(absent, &error) && missing.empty(),
          "a missing file must load as an empty replacement store");
}

bool same_saved_configuration(const DnsRollbackRecord& left, const DnsRollbackRecord& right) {
    return left.adapter_guid == right.adapter_guid && left.adapter_name == right.adapter_name &&
           left.protocol == right.protocol && left.saved_at_utc_ms == right.saved_at_utc_ms &&
           left.previous.protocol == right.previous.protocol &&
           left.previous.mode == right.previous.mode && left.previous.servers == right.previous.servers;
}

void test_bound_rollback_persistence_and_failure() {
    TempDirectory directory;
    const std::filesystem::path blocked_path = directory.file("blocked.json");
    DnsRollbackStore blocked;
    std::string error;
    check(blocked.load(blocked_path, &error), "missing bound rollback path must load");
    std::error_code ec;
    std::filesystem::create_directories(blocked_path, ec);
    check(!ec, "test must create a directory at the blocked rollback file path");
    MemoryDnsSystem system;
    system.set_config(adapter_guid, DnsProtocol::Ipv4,
                      static_servers(DnsProtocol::Ipv4, {"192.0.2.1"}));
    const DnsApplyPlan plan =
        apply_plan({change(DnsProtocol::Ipv4, static_servers(DnsProtocol::Ipv4, {"1.1.1.1"}))});
    const DnsApplyReport failed = apply_dns_plan(system, nullptr, &blocked, plan, false);
    check(!failed.ok && contains(failed.error, "Could not save") && system.write_calls.empty(),
          "rollback save failure must report an error and prevent every DNS write");
    check(blocked.empty(), "failed pre-write rollback save must not change the in-memory store");

    const std::filesystem::path durable_path = directory.file("durable.json");
    DnsRollbackStore durable;
    check(durable.load(durable_path, &error), "durable path must load before apply");
    const DnsApplyReport succeeded = apply_dns_plan(system, nullptr, &durable, plan, false);
    check(succeeded.ok, "apply with a writable bound rollback file must succeed");
    DnsRollbackStore disk;
    check(disk.load(durable_path, &error) && disk.records().size() == 1,
          "apply must durably save rollback data before reporting success");
    check(dns_config_matches(disk.records()[0].previous,
                             static_servers(DnsProtocol::Ipv4, {"192.0.2.1"})),
          "durable rollback file must contain the original configuration");
}

void test_read_failure_has_no_writes() {
    MemoryDnsSystem system;
    system.set_config(adapter_guid, DnsProtocol::Ipv4, automatic(DnsProtocol::Ipv4));
    system.set_config(adapter_guid, DnsProtocol::Ipv6, automatic(DnsProtocol::Ipv6));
    system.state_for(protocol_key(adapter_guid, DnsProtocol::Ipv4)).fail_reads = true;
    DnsRollbackStore rollback;
    rollback.put(rollback_record(adapter_guid, DnsProtocol::Ipv6,
                                 static_servers(DnsProtocol::Ipv6, {"2001:db8::1"}), 99));
    const DnsApplyReport report = apply_dns_plan(
        system, nullptr, &rollback,
        apply_plan({change(DnsProtocol::Ipv6, static_servers(DnsProtocol::Ipv6, {"2001:db8::2"})),
                    change(DnsProtocol::Ipv4, static_servers(DnsProtocol::Ipv4, {"1.1.1.1"}))}),
        false);
    check(!report.ok && report.outcomes.size() == 2, "read failure must fail the whole plan");
    for (const DnsProtocolApplyOutcome& item : report.outcomes) {
        check(item.status == DnsApplyOutcomeStatus::NotAttempted && !item.confirmed,
              "read failure must leave every outcome NotAttempted");
    }
    check(contains(report.error,
                   "Could not read the current IPv4 DNS configuration for this adapter: read refused"),
          "read failure must use the clear per-protocol message");
    check(system.write_calls.empty() && rollback.records().size() == 1 &&
              rollback.records()[0].saved_at_utc_ms == 99,
          "read failure must not write DNS or change existing rollback records");
}

void test_parse_flush_process_result() {
    const DnsFlushResult success = parse_flush_process_result(0, false, "Success\r\n");
    check(success.ok && success.exit_code == 0 && success.output == "Success\r\n" &&
              success.error.empty() && !success.elevation_required,
          "exit zero must preserve output and report honest success");
    const std::string elevation_output =
        "The requested operation requires elevation.\r\nMore details";
    const DnsFlushResult elevation = parse_flush_process_result(1, false, elevation_output);
    check(!elevation.ok && elevation.exit_code == 1 && elevation.output == elevation_output,
          "failed flush must preserve exit code and raw output");
    check(elevation.elevation_required && contains(elevation.error,
                                                    "ipconfig /flushdns failed with exit code 1."),
          "requires-elevation output must be detected and reported honestly");
    const DnsFlushResult access_denied = parse_flush_process_result(1, false, "Access is denied.");
    check(access_denied.elevation_required, "access-denied output must require elevation");
    const DnsFlushResult code_five = parse_flush_process_result(5, false, "");
    check(!code_five.ok && code_five.elevation_required &&
              code_five.error == "ipconfig /flushdns failed with exit code 5.",
          "exit code five must require elevation");
    const DnsFlushResult timeout = parse_flush_process_result(123, true, "partial output");
    check(!timeout.ok && timeout.timed_out && timeout.exit_code == 123 &&
              timeout.output == "partial output" && timeout.error == "ipconfig /flushdns timed out.",
          "timeout must preserve process details and return the exact timeout error");
    const std::string long_output(400, 'a');
    const DnsFlushResult truncated = parse_flush_process_result(1, false, long_output);
    check(truncated.output == long_output &&
              truncated.error == "ipconfig /flushdns failed with exit code 1. " +
                                    std::string(300, 'a'),
          "error text must sanitize and trim captured output to 300 characters");
    const DnsFlushResult sanitized = parse_flush_process_result(1, false, "bad\r\nmessage");
    check(!contains(sanitized.error, "\r") && !contains(sanitized.error, "\n") &&
              contains(sanitized.error, "bad message") && sanitized.output == "bad\r\nmessage",
          "error output must be single-line while raw process output is preserved");
}

void test_execute_flush_dns() {
    {
        FakeFlushRunner direct;
        direct.result = successful_flush("direct ok");
        FakeElevationRunner elevation(nullptr);
        elevation.flush_result = successful_flush("elevated ok");
        const DnsFlushResult result = execute_flush_dns(direct, &elevation, true);
        check(result.ok && result.output == "direct ok" && !result.elevation_used &&
                  elevation.flush_calls == 0,
              "direct flush success must not request elevation");
    }
    {
        FakeFlushRunner direct;
        direct.result = elevation_required_flush();
        FakeElevationRunner elevation(nullptr);
        elevation.flush_result = successful_flush();
        const DnsFlushResult result = execute_flush_dns(direct, &elevation, false);
        check(!result.ok && result.elevation_required && !result.elevation_used &&
                  elevation.flush_calls == 0,
              "disallowed flush elevation must return the direct honest failure");
    }
    {
        FakeFlushRunner direct;
        direct.result = elevation_required_flush();
        FakeElevationRunner elevation(nullptr);
        elevation.flush_result = successful_flush("elevated ok");
        const DnsFlushResult result = execute_flush_dns(direct, &elevation, true);
        check(result.ok && result.output == "elevated ok" && result.elevation_used &&
                  elevation.flush_calls == 1 && direct.calls == 1,
              "allowed elevated flush success must mark elevation_used");
    }
    {
        FakeFlushRunner direct;
        direct.result = elevation_required_flush();
        FakeElevationRunner elevation(nullptr);
        DnsFlushResult cancelled;
        cancelled.cancelled = true;
        cancelled.error = "Elevation was cancelled; the DNS cache was not flushed.";
        elevation.flush_result = cancelled;
        const DnsFlushResult result = execute_flush_dns(direct, &elevation, true);
        check(!result.ok && result.cancelled && result.elevation_used &&
                  contains(result.error, "cancelled"),
              "elevated flush cancellation must remain cancelled and fail honestly");
    }
    {
        FakeFlushRunner direct;
        direct.result.ok = false;
        direct.result.exit_code = 1;
        direct.result.error = "ordinary direct failure";
        FakeElevationRunner elevation(nullptr);
        elevation.flush_result = successful_flush();
        const DnsFlushResult result = execute_flush_dns(direct, &elevation, true);
        check(!result.ok && result.error == "ordinary direct failure" && elevation.flush_calls == 0,
              "ordinary flush failure must not request elevation without an elevation signal");
    }
}

void test_dns_config_matches() {
    check(dns_config_matches(automatic(DnsProtocol::Ipv4, {"192.168.1.1"}),
                             automatic(DnsProtocol::Ipv4, {"10.0.0.1"})),
          "automatic configurations match regardless of displayed DHCP servers");
    check(!dns_config_matches(automatic(DnsProtocol::Ipv4), automatic(DnsProtocol::Ipv6)),
          "automatic configurations of different protocols must not match");
    check(dns_config_matches(static_servers(DnsProtocol::Ipv4, {"1.1.1.1", "8.8.8.8"}),
                             static_servers(DnsProtocol::Ipv4, {"8.8.8.8", "1.1.1.1"})),
          "static IPv4 matching must be order-insensitive");
    check(dns_config_matches(static_servers(DnsProtocol::Ipv6, {"2001:0DB8::1"}),
                             static_servers(DnsProtocol::Ipv6, {"2001:db8::1"})),
          "static IPv6 matching must use canonical addresses");
    check(!dns_config_matches(static_servers(DnsProtocol::Ipv4, {"1.1.1.1"}),
                              static_servers(DnsProtocol::Ipv4, {"8.8.8.8"})),
          "different static addresses must not match");
    check(!dns_config_matches(static_servers(DnsProtocol::Ipv4, {"1.1.1.1"}),
                              static_servers(DnsProtocol::Ipv4, {"1.1.1.1", "8.8.8.8"})),
          "different static server counts must not match");
    check(!dns_config_matches(automatic(DnsProtocol::Ipv4),
                              static_servers(DnsProtocol::Ipv4, {"1.1.1.1"})),
          "automatic and static configurations must not match");
}
}  // namespace

int main() {
    const std::vector<std::pair<const char*, void (*)()>> tests = {
        {"guid_validation", test_guid_validation},
        {"server_config_validation", test_server_config_validation},
        {"plan_validation_and_invalid_apply", test_plan_validation_and_invalid_apply},
        {"ipv4_apply_success", test_ipv4_apply_success},
        {"noop_apply_skips_write_and_elevation", test_noop_apply_skips_write_and_elevation},
        {"ipv6_automatic_reset", test_ipv6_automatic_reset},
        {"combined_success_and_order", test_combined_success_and_order},
        {"partial_failure_and_rollback", test_partial_failure_and_rollback},
        {"readback_mismatch_and_failure", test_readback_mismatch_and_failure},
        {"rollback_failure_keeps_record", test_rollback_failure_keeps_record},
        {"elevation_paths", test_elevation_paths},
        {"restore_previous_dns", test_restore_previous_dns},
        {"restore_noop_and_cancellation", test_restore_noop_and_cancellation},
        {"rollback_noop_without_write", test_rollback_noop_without_write},
        {"rollback_store_persistence", test_rollback_store_persistence},
        {"bound_rollback_persistence_and_failure", test_bound_rollback_persistence_and_failure},
        {"read_failure_has_no_writes", test_read_failure_has_no_writes},
        {"parse_flush_process_result", test_parse_flush_process_result},
        {"execute_flush_dns", test_execute_flush_dns},
        {"dns_config_matches", test_dns_config_matches},
    };
    int failures = 0;
    for (const auto& [name, function] : tests) {
        current_test = name;
        try {
            function();
        } catch (const std::exception& exception) {
            ++failures;
            std::cerr << "dns manager test failed [" << name << "]: " << exception.what() << '\n';
        } catch (...) {
            ++failures;
            std::cerr << "dns manager test failed [" << name << "]: unknown exception\n";
        }
    }
    if (failures != 0) {
        std::cerr << failures << " of " << tests.size() << " DNS manager tests failed\n";
        return 1;
    }
    std::cout << "DNS manager tests passed (" << tests.size() << ")\n";
    return 0;
}
