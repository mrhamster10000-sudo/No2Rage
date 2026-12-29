#include "mnm/app/dns_controller.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace mnm;

namespace {
void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

struct FakeSystem final : public DnsSystemApi {
    std::vector<NetworkAdapter> adapters;
    std::map<std::pair<std::string, int>, DnsServerConfig> configs;
    std::string list_error;
    std::string read_error;
    std::string write_error;
    std::pair<std::string, int> fail_write{};
    bool fail_write_set = false;
    bool fail_readback = false;
    int write_calls = 0;

    AdapterListResult list_adapters() override {
        AdapterListResult result;
        if (!list_error.empty()) {
            result.error = list_error;
            return result;
        }
        result.ok = true;
        result.adapters = adapters;
        return result;
    }

    DnsProtocolReadResult read_dns(const std::string& guid, DnsProtocol protocol) override {
        DnsProtocolReadResult result;
        if (!read_error.empty()) {
            result.error = read_error;
            return result;
        }
        const auto key = std::make_pair(guid, static_cast<int>(protocol));
        const auto found = configs.find(key);
        if (found == configs.end()) {
            result.ok = true;
            result.config.protocol = protocol;
            result.config.mode = DnsConfigMode::Automatic;
            return result;
        }
        result.ok = true;
        result.config = found->second;
        if (fail_readback && result.config.mode == DnsConfigMode::Static &&
            !result.config.servers.empty()) {
            result.config.servers = {"192.0.2.250"};
        }
        return result;
    }

    DnsApiResult write_dns(const std::string& guid, const DnsServerConfig& config) override {
        ++write_calls;
        DnsApiResult result;
        const auto key = std::make_pair(guid, static_cast<int>(config.protocol));
        if (!write_error.empty() && (!fail_write_set || fail_write == key)) {
            result.error = write_error;
            return result;
        }
        result.ok = true;
        configs[key] = config;
        return result;
    }
};

struct FakeElevation final : public DnsElevationRunner {
    bool cancel = false;
    bool fail = false;
    int write_calls = 0;
    int flush_calls = 0;

    DnsApiResult write_dns_elevated(const std::string&, const DnsServerConfig&) override {
        ++write_calls;
        DnsApiResult result;
        if (cancel) {
            result.error = "Elevation was cancelled.";
            return result;
        }
        if (fail) {
            result.error = "Elevated write failed.";
            return result;
        }
        result.ok = true;
        return result;
    }

    DnsFlushResult flush_dns_elevated() override {
        ++flush_calls;
        DnsFlushResult result;
        if (cancel) {
            result.cancelled = true;
            result.error = "Elevation was cancelled.";
            return result;
        }
        if (fail) {
            result.exit_code = 1;
            result.error = "Elevated flush failed.";
            return result;
        }
        result.ok = true;
        result.exit_code = 0;
        result.elevation_used = true;
        return result;
    }
};

struct FakeFlush final : public DnsFlushRunner {
    bool fail = false;
    bool require_elevation = false;
    int calls = 0;

    DnsFlushResult run_flush() override {
        ++calls;
        DnsFlushResult result;
        if (fail) {
            result.exit_code = 1;
            result.output = require_elevation ? "The requested operation requires elevation."
                                              : "ipconfig failed.";
            result.error = require_elevation ? "ipconfig /flushdns requires elevation."
                                             : "ipconfig /flushdns failed with exit code 1.";
            result.elevation_required = require_elevation;
            return result;
        }
        result.ok = true;
        result.exit_code = 0;
        result.output = "Successfully flushed the DNS Resolver Cache.";
        return result;
    }
};

NetworkAdapter make_adapter(const std::string& guid, const wchar_t* name, bool up) {
    NetworkAdapter adapter;
    adapter.guid = guid;
    adapter.name = name;
    adapter.description = L"Fake adapter";
    adapter.status = up ? L"Up" : L"Disconnected";
    adapter.if_index = 4;
    adapter.ipv4_enabled = true;
    adapter.ipv6_enabled = true;
    adapter.is_up = up;
    return adapter;
}

struct Harness {
    std::shared_ptr<FakeSystem> system = std::make_shared<FakeSystem>();
    std::shared_ptr<FakeElevation> elevation = std::make_shared<FakeElevation>();
    std::shared_ptr<FakeFlush> flush = std::make_shared<FakeFlush>();
    std::shared_ptr<DnsRollbackStore> rollback = std::make_shared<DnsRollbackStore>();
    std::atomic<int> notifications{0};
    std::unique_ptr<DnsController> controller;
    std::mutex mutex;
    std::condition_variable cv;
    DnsManagerSnapshot latest;

    explicit Harness(bool with_elevation = true) {
        controller = std::make_unique<DnsController>(
            system, with_elevation ? std::shared_ptr<DnsElevationRunner>(elevation) : nullptr, flush,
            rollback, [this] { on_notify(); },
            [] { return static_cast<std::int64_t>(1000); }, std::filesystem::path{});
        system->adapters.push_back(make_adapter("{AAAAAAAA-0000-0000-0000-000000000001}", L"Wi-Fi", true));
        system->adapters.push_back(make_adapter("{BBBBBBBB-0000-0000-0000-000000000002}", L"Ethernet", false));
    }

    void on_notify() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            ++notifications;
        }
        cv.notify_all();
    }

    DnsManagerSnapshot wait_until(const std::function<bool(const DnsManagerSnapshot&)>& predicate,
                                  const char* message) {
        std::unique_lock<std::mutex> lock(mutex);
        const bool ok = cv.wait_for(lock, std::chrono::seconds(3), [&] {
            latest = controller->snapshot();
            return predicate(latest);
        });
        if (!ok) throw std::runtime_error(message);
        return latest;
    }
};

void test_refresh_requires_explicit_adapter_selection() {
    Harness harness;
    harness.controller->request_refresh();
    const auto snapshot = harness.wait_until(
        [](const DnsManagerSnapshot& state) { return state.adapter.loaded && !state.adapter.loading; },
        "adapter refresh must complete");
    check(snapshot.adapter.adapters.size() == 2, "refresh must list every adapter");
    check(snapshot.adapter.selected_guid.empty(),
          "refresh must not select an adapter without explicit user action");
    check(!snapshot.adapter.current_ipv4 && !snapshot.adapter.current_ipv6,
          "current DNS must not be read without a selected adapter");

    harness.controller->request_select_adapter("{AAAAAAAA-0000-0000-0000-000000000001}");
    const auto selected = harness.wait_until(
        [](const DnsManagerSnapshot& state) {
            return !state.adapter.dns_loading && !state.adapter.selected_guid.empty() &&
                   state.adapter.current_ipv4 && state.adapter.current_ipv6;
        },
        "adapter selection must read current DNS");
    check(selected.adapter.current_ipv4->mode == DnsConfigMode::Automatic,
          "default fake configuration must be automatic");
}

void test_apply_and_rollback_reporting() {
    Harness harness;
    harness.system->configs[std::make_pair(std::string("{AAAAAAAA-0000-0000-0000-000000000001}"), 4)] =
        DnsServerConfig{DnsProtocol::Ipv4, DnsConfigMode::Static, {"8.8.8.8"}};
    harness.system->configs[std::make_pair(std::string("{AAAAAAAA-0000-0000-0000-000000000001}"), 6)] =
        DnsServerConfig{DnsProtocol::Ipv6, DnsConfigMode::Automatic, {}};
    harness.system->write_error = "IPv6 write failed";
    harness.system->fail_write_set = true;
    harness.system->fail_write =
        std::make_pair(std::string("{AAAAAAAA-0000-0000-0000-000000000001}"), 6);

    DnsApplyPlan plan;
    plan.adapter_guid = "{AAAAAAAA-0000-0000-0000-000000000001}";
    DnsProtocolChange ipv4;
    ipv4.protocol = DnsProtocol::Ipv4;
    ipv4.desired = DnsServerConfig{DnsProtocol::Ipv4, DnsConfigMode::Static, {"1.1.1.1"}};
    DnsProtocolChange ipv6;
    ipv6.protocol = DnsProtocol::Ipv6;
    ipv6.desired = DnsServerConfig{DnsProtocol::Ipv6, DnsConfigMode::Static, {"2001:4860:4860::8888"}};
    plan.changes = {ipv4, ipv6};

    harness.controller->request_apply(plan, true);
    const auto snapshot = harness.wait_until(
        [](const DnsManagerSnapshot& state) {
            return !state.operation.busy && state.operation.kind == DnsOperationKind::Apply;
        },
        "apply must complete");
    check(!snapshot.operation.success, "partial failure must not report success");
    check(snapshot.operation.error, "partial failure must set an error state");
    check(!snapshot.operation.last_apply.ok, "report must not be ok");
    check(snapshot.operation.last_apply.outcomes.size() == 2, "two outcomes must be reported");
    check(snapshot.operation.last_apply.outcomes[0].status == DnsApplyOutcomeStatus::RolledBack,
          "IPv4 must be rolled back after IPv6 failure");
    check(snapshot.operation.last_apply.outcomes[1].status == DnsApplyOutcomeStatus::Failed,
          "IPv6 must be reported failed");
    check(snapshot.operation.message.find("IPv4") != std::string::npos,
          "exact per-protocol outcome must appear in the operation message");
    check(harness.system->configs[std::make_pair(plan.adapter_guid, 4)].servers ==
              std::vector<std::string>{"8.8.8.8"},
          "IPv4 previous configuration must be restored");
    check(snapshot.rollback_records.size() >= 1, "rollback information must remain available");
}

void test_flush_states() {
    Harness harness;
    harness.controller->request_flush(true);
    auto snapshot = harness.wait_until(
        [](const DnsManagerSnapshot& state) {
            return !state.operation.busy && state.operation.kind == DnsOperationKind::FlushDns;
        },
        "flush must complete");
    check(snapshot.operation.success && snapshot.operation.last_flush.ok,
          "successful flush must report success");
    check(snapshot.operation.message.find("flushed") != std::string::npos,
          "flush success message must be clear");

    harness.flush->fail = true;
    harness.flush->require_elevation = true;
    harness.controller->request_flush(true);
    snapshot = harness.wait_until(
        [](const DnsManagerSnapshot& state) {
            return !state.operation.busy && state.operation.kind == DnsOperationKind::FlushDns &&
                   state.operation.success;
        },
        "elevated flush path must complete");
    check(harness.elevation->flush_calls == 1, "elevated flush must be attempted once");
    check(snapshot.operation.success && snapshot.operation.last_flush.elevation_used,
          "elevated flush success must be reported honestly");
}

void test_stop_unblocks() {
    Harness harness;
    harness.controller->request_refresh();
    harness.controller->stop();
    check(true, "stop must return without deadlock");
}
}  // namespace

int main() {
    try {
        test_refresh_requires_explicit_adapter_selection();
        test_apply_and_rollback_reporting();
        test_flush_states();
        test_stop_unblocks();
    } catch (const std::exception& exception) {
        std::cerr << "dns controller test failed: " << exception.what() << '\n';
        return 1;
    }
    std::cout << "dns controller tests passed\n";
    return 0;
}
