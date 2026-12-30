#pragma once

#include "mnm/app/dns_benchmark.hpp"
#include "mnm/app/dns_catalog.hpp"
#include "mnm/app/dns_types.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <locale>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace mnm::ui::win32 {
inline constexpr std::size_t dns_catalog_page_size = 5;
inline constexpr std::size_t dns_catalog_max_visible_rows = 6;

enum class DnsCatalogFilter { All, General, Family, Secure, Custom };
enum class DnsProtocolFilter { All, Ipv4, Ipv6 };

struct DnsAdapterOptionUi {
    std::string guid;
    std::wstring name;
    std::wstring description;
    std::wstring status;
    std::wstring guid_text;
    bool is_up = false;
};

struct DnsCurrentConfigUi {
    bool ok = false;
    std::wstring mode;
    std::wstring servers;
    std::wstring error;
};

struct DnsSelectionUi {
    bool active = false;
    bool automatic = false;
    std::string entry_id;
    std::wstring label;
    std::wstring primary;
    std::wstring secondary;
    std::wstring warning;
};

struct DnsCatalogRowUi {
    std::string id;
    std::wstring name;
    std::wstring category;
    std::wstring protocol;
    std::wstring primary;
    std::wstring secondary;
    bool built_in = false;
    bool overridden = false;
    bool warning = false;
    std::wstring warning_text;
};

struct DnsConfirmationUi {
    bool active = false;
    bool restore = false;
    std::string adapter_guid;
    std::wstring adapter_name;
    std::wstring protocols;
    std::wstring new_servers;
    std::wstring previous_servers;
    std::wstring warning;
};

struct DnsFormUi {
    bool open = false;
    bool editing = false;
    bool editing_builtin = false;
    std::string edit_id;
    std::wstring name;
    DnsProtocol protocol = DnsProtocol::Ipv4;
    std::wstring primary;
    std::wstring secondary;
    int focus = 0;  // 1 = name, 2 = primary, 3 = secondary
    std::wstring error;
};

inline constexpr std::size_t dns_benchmark_max_visible_results = 6;

enum class DnsBenchmarkDurationPreset { FiveSeconds, TenSeconds, Custom };
enum class DnsBenchmarkScope { All, Selected, Individual };

struct DnsBenchmarkTargetCollectionUi {
    std::vector<DnsBenchmarkTarget> targets;
    std::size_t invalid_addresses = 0;
    std::size_t duplicate_addresses = 0;
    // Unique, valid literal addresses omitted by the UI workload limit.
    std::size_t capped_addresses = 0;
};

struct DnsBenchmarkComparisonUi {
    std::size_t completed_targets = 0;
    std::size_t total_targets = 0;
    std::size_t dns_successful_queries = 0;
    std::size_t dns_failed_queries = 0;
    std::optional<double> best_dns_response_ms;
    std::optional<double> average_dns_response_ms;
    double dns_failure_percent = 0.0;
    std::wstring best_target_label;
};

// Presentation state is a value snapshot. The owning AppWindow is the only
// writer; background benchmark workers only post a wake-up message.
struct DnsBenchmarkUiState {
    bool open = false;
    bool running = false;
    bool stopping = false;
    bool has_snapshot = false;
    bool catalog_available = false;
    bool selected_target_available = false;
    bool has_individual_selection = false;
    bool custom_duration_focus = false;
    bool result_scrollbar_dragging = false;
    float result_scrollbar_drag_offset = 0.0f;
    DnsBenchmarkDurationPreset duration_preset = DnsBenchmarkDurationPreset::TenSeconds;
    std::wstring custom_duration_text = L"10000";
    std::size_t concurrency = dns_benchmark_default_concurrency;
    bool icmp_enabled = true;
    std::wstring individual_label;
    std::vector<DnsBenchmarkTarget> individual_targets;
    DnsBenchmarkScope scope = DnsBenchmarkScope::All;
    std::wstring run_description;
    DnsBenchmarkSnapshot snapshot;
    std::wstring error;
    std::wstring notice;
    std::size_t result_scroll = 0;
};

[[nodiscard]] inline bool dns_benchmark_parse_custom_duration(
    std::wstring_view text, std::chrono::milliseconds& out, std::wstring* error = nullptr) {
    out = std::chrono::milliseconds{0};
    const auto fail = [&](const wchar_t* message) {
        if (error) *error = message;
        return false;
    };
    if (text.empty() || text.size() > 6) {
        return fail(L"Custom duration must be a whole number from 2000 to 60000 ms.");
    }
    std::uint64_t value = 0;
    for (const wchar_t character : text) {
        if (character < L'0' || character > L'9') {
            return fail(L"Custom duration must be a whole number from 2000 to 60000 ms.");
        }
        value = value * 10 + static_cast<std::uint64_t>(character - L'0');
        if (value > static_cast<std::uint64_t>(dns_benchmark_max_duration.count())) {
            return fail(L"Custom duration must be between 2000 and 60000 ms.");
        }
    }
    if (value < static_cast<std::uint64_t>(dns_benchmark_min_duration.count())) {
        return fail(L"Custom duration must be at least 2000 ms.");
    }
    out = std::chrono::milliseconds{static_cast<long long>(value)};
    if (error) error->clear();
    return true;
}

[[nodiscard]] inline bool dns_benchmark_duration_ms(
    DnsBenchmarkDurationPreset preset, std::wstring_view custom_text,
    std::chrono::milliseconds& out, std::wstring* error = nullptr) {
    switch (preset) {
    case DnsBenchmarkDurationPreset::FiveSeconds:
        out = std::chrono::milliseconds{5000};
        break;
    case DnsBenchmarkDurationPreset::TenSeconds:
        out = std::chrono::milliseconds{10000};
        break;
    case DnsBenchmarkDurationPreset::Custom:
        return dns_benchmark_parse_custom_duration(custom_text, out, error);
    default:
        out = std::chrono::milliseconds{0};
        if (error) *error = L"Choose a benchmark duration.";
        return false;
    }
    if (error) error->clear();
    return true;
}

[[nodiscard]] inline std::size_t dns_benchmark_step_concurrency(std::size_t current,
                                                               bool increase) noexcept {
    current = std::clamp(current, dns_benchmark_min_concurrency, dns_benchmark_max_concurrency);
    if (increase) return std::min(current + 1, dns_benchmark_max_concurrency);
    return current > dns_benchmark_min_concurrency ? current - 1 : dns_benchmark_min_concurrency;
}

inline void dns_benchmark_append_literal_address(
    DnsBenchmarkTargetCollectionUi& collection, DnsProtocol protocol, std::string_view address,
    std::string_view label,
    std::size_t limit = std::numeric_limits<std::size_t>::max()) {
    const std::string canonical = canonical_dns_address(protocol, address);
    if (canonical.empty()) {
        ++collection.invalid_addresses;
        return;
    }
    const auto duplicate = std::find_if(collection.targets.begin(), collection.targets.end(),
                                        [&](const DnsBenchmarkTarget& target) {
                                            return target.protocol == protocol &&
                                                   target.server_address == canonical;
                                        });
    if (duplicate != collection.targets.end()) {
        ++collection.duplicate_addresses;
        return;
    }
    if (collection.targets.size() >= limit) {
        ++collection.capped_addresses;
        return;
    }
    collection.targets.push_back(
        DnsBenchmarkTarget{canonical, protocol, label.empty() ? canonical : std::string(label)});
}

[[nodiscard]] inline DnsBenchmarkTargetCollectionUi dns_benchmark_entry_targets(
    const DnsCatalogEntry& entry,
    std::size_t limit = std::numeric_limits<std::size_t>::max()) {
    DnsBenchmarkTargetCollectionUi collection;
    dns_benchmark_append_literal_address(collection, entry.protocol, entry.primary, entry.name, limit);
    if (!entry.secondary.empty()) {
        dns_benchmark_append_literal_address(collection, entry.protocol, entry.secondary, entry.name, limit);
    }
    return collection;
}

[[nodiscard]] inline DnsBenchmarkTargetCollectionUi dns_benchmark_catalog_targets(
    const std::vector<DnsCatalogEntry>& entries,
    std::size_t limit = std::numeric_limits<std::size_t>::max()) {
    DnsBenchmarkTargetCollectionUi collection;
    for (const DnsCatalogEntry& entry : entries) {
        dns_benchmark_append_literal_address(collection, entry.protocol, entry.primary, entry.name, limit);
        if (!entry.secondary.empty()) {
            dns_benchmark_append_literal_address(collection, entry.protocol, entry.secondary, entry.name, limit);
        }
    }
    return collection;
}

[[nodiscard]] inline std::string dns_benchmark_ascii(std::wstring_view text) {
    std::string result;
    result.reserve(text.size());
    for (const wchar_t character : text) {
        if (character < 0x20 || character > 0x7e) return {};
        result.push_back(static_cast<char>(character));
    }
    return result;
}

[[nodiscard]] inline DnsBenchmarkTargetCollectionUi dns_benchmark_row_targets(
    const DnsCatalogRowUi& row) {
    DnsBenchmarkTargetCollectionUi collection;
    const DnsProtocol protocol = row.protocol == L"IPv6" ? DnsProtocol::Ipv6 : DnsProtocol::Ipv4;
    const std::string label = dns_benchmark_ascii(row.name);
    dns_benchmark_append_literal_address(collection, protocol, dns_benchmark_ascii(row.primary), label);
    if (!row.secondary.empty()) {
        dns_benchmark_append_literal_address(collection, protocol, dns_benchmark_ascii(row.secondary), label);
    }
    return collection;
}

[[nodiscard]] inline DnsBenchmarkComparisonUi dns_benchmark_comparative_summary(
    const DnsBenchmarkSnapshot& snapshot) {
    DnsBenchmarkComparisonUi summary;
    summary.total_targets = snapshot.targets.size();
    long double response_total = 0.0L;
    std::uint64_t response_samples = 0;
    for (const DnsBenchmarkTargetMetrics& target : snapshot.targets) {
        // Partial/cancelled targets are not comparative winners or failures.
        if (!target.completed || target.cancelled) continue;
        ++summary.completed_targets;
        const DnsBenchmarkDnsMetrics& dns = target.dns;
        summary.dns_successful_queries += static_cast<std::size_t>(dns.successful_queries);
        summary.dns_failed_queries += static_cast<std::size_t>(dns.failed_queries);
        if (dns.average_response_ms && dns.successful_queries > 0 &&
            std::isfinite(*dns.average_response_ms) && *dns.average_response_ms >= 0.0) {
            const double average = *dns.average_response_ms;
            response_total += static_cast<long double>(average) *
                              static_cast<long double>(dns.successful_queries);
            response_samples += dns.successful_queries;
            if (!summary.best_dns_response_ms || average < *summary.best_dns_response_ms) {
                summary.best_dns_response_ms = average;
                summary.best_target_label = std::wstring(target.target.label.begin(),
                                                         target.target.label.end());
                if (summary.best_target_label.empty()) {
                    summary.best_target_label.assign(target.target.server_address.begin(),
                                                     target.target.server_address.end());
                }
            }
        }
    }
    if (response_samples > 0) {
        summary.average_dns_response_ms =
            static_cast<double>(response_total / static_cast<long double>(response_samples));
    }
    const std::size_t attempts = summary.dns_successful_queries + summary.dns_failed_queries;
    if (attempts > 0) {
        summary.dns_failure_percent = 100.0 * static_cast<double>(summary.dns_failed_queries) /
                                      static_cast<double>(attempts);
    }
    return summary;
}

[[nodiscard]] inline std::wstring dns_benchmark_number(double value, int precision = 1) {
    // Negative values are the UI's no-sample sentinel, not negative latency.
    if (!std::isfinite(value) || value < 0.0) return L"-";
    std::wostringstream output;
    output.imbue(std::locale::classic());
    output << std::fixed << std::setprecision(precision) << value;
    return output.str();
}

[[nodiscard]] inline std::wstring dns_benchmark_latency_text(const std::optional<double>& value) {
    return value && std::isfinite(*value) && *value >= 0.0
               ? dns_benchmark_number(*value) + L" ms"
               : std::wstring(L"-");
}

[[nodiscard]] inline std::wstring dns_benchmark_dns_metrics_text(
    const DnsBenchmarkDnsMetrics& metrics) {
    std::wstring text = L"DNS: latest " + dns_benchmark_latency_text(metrics.latest_response_ms);
    text += L" · average " + dns_benchmark_latency_text(metrics.average_response_ms);
    text += L" · jitter " + dns_benchmark_latency_text(metrics.jitter_ms);
    text += L" · success " + std::to_wstring(metrics.successful_queries);
    text += L" · failed " + std::to_wstring(metrics.failed_queries);
    text += L" · failure " +
            dns_benchmark_number(metrics.successful_queries + metrics.failed_queries > 0
                                     ? metrics.failure_percent
                                     : -1.0) +
            L"%";
    return text;
}

[[nodiscard]] inline std::wstring dns_benchmark_icmp_metrics_text(
    const DnsBenchmarkIcmpMetrics& metrics, DnsProtocol protocol, bool enabled) {
    const bool unsupported = metrics.unsupported > 0 || protocol == DnsProtocol::Ipv6;
    std::wstring text;
    if (unsupported && (metrics.sent == 0 || protocol == DnsProtocol::Ipv6)) {
        text = protocol == DnsProtocol::Ipv6 ? L"ICMP: Unsupported (IPv6 echo unavailable)"
                                             : L"ICMP: Unsupported";
    } else if (!enabled) {
        return L"ICMP: Disabled · no echo packets were sent · DNS results are independent";
    } else {
        text = L"ICMP:";
    }
    text += L" · sent " + std::to_wstring(metrics.sent);
    text += L" · received " + std::to_wstring(metrics.received);
    text += L" · lost " + std::to_wstring(metrics.lost);
    text += L" · loss " + dns_benchmark_number(metrics.sent > 0 ? metrics.loss_percent : -1.0) + L"%";
    text += L" · avg RTT " + dns_benchmark_latency_text(metrics.average_rtt_ms);
    text += L" · jitter " + dns_benchmark_latency_text(metrics.jitter_ms);
    if (metrics.unsupported > 0) text += L" · unsupported " + std::to_wstring(metrics.unsupported);
    if (metrics.cancelled > 0) text += L" · cancelled " + std::to_wstring(metrics.cancelled);
    return text;
}

struct DnsUiState {
    bool initialized = false;

    // Adapter selection and current configuration.
    bool adapters_loading = false;
    bool adapters_loaded = false;
    std::vector<DnsAdapterOptionUi> adapters;
    std::string selected_adapter_guid;
    bool adapter_dropdown_open = false;
    std::size_t adapter_dropdown_offset = 0;
    std::wstring adapters_error;
    bool dns_loading = false;
    DnsCurrentConfigUi current_ipv4;
    DnsCurrentConfigUi current_ipv6;
    bool has_rollback_ipv4 = false;
    bool has_rollback_ipv6 = false;

    // Catalog display (filtered entries, vertically scrollable by the view).
    std::vector<DnsCatalogRowUi> catalog_rows;
    std::size_t catalog_scroll = 0;
    std::size_t catalog_visible_rows = dns_catalog_page_size;
    bool catalog_scrollbar_dragging = false;
    float catalog_scrollbar_drag_offset = 0.0f;
    std::string selected_catalog_id;
    DnsCatalogFilter category_filter = DnsCatalogFilter::All;
    DnsProtocolFilter protocol_filter = DnsProtocolFilter::All;
    std::wstring search;
    bool search_focus = false;

    // Apply selections, kept separately for each protocol.
    DnsSelectionUi ipv4_selection;
    DnsSelectionUi ipv6_selection;

    // Explicit confirmation and custom-entry form overlays.
    DnsConfirmationUi confirmation;
    DnsFormUi form;

    // Operation states shown on the DNS page.
    bool operation_busy = false;
    std::wstring operation_message;
    bool operation_error = false;
    bool operation_success = false;
    bool flush_busy = false;
    std::wstring flush_message;
    bool flush_error = false;
    bool flush_success = false;
    std::wstring catalog_message;
    bool catalog_message_error = false;

    // Dedicated benchmark panel; never changes adapter settings or starts on open.
    DnsBenchmarkUiState benchmark;
};

// Selected means the selected catalog entry and/or static IPv4/IPv6 selections.
// Automatic/DHCP selections are deliberately not turned into resolver tests.
[[nodiscard]] inline DnsBenchmarkTargetCollectionUi dns_benchmark_selected_targets(
    const DnsUiState& state, const std::vector<DnsCatalogEntry>& complete_catalog = {}) {
    DnsBenchmarkTargetCollectionUi collection;
    const auto selected = std::find_if(state.catalog_rows.begin(), state.catalog_rows.end(),
                                       [&](const DnsCatalogRowUi& row) {
                                           return row.id == state.selected_catalog_id;
                                       });
    if (selected != state.catalog_rows.end()) {
        collection = dns_benchmark_row_targets(*selected);
    } else if (!state.selected_catalog_id.empty()) {
        // Filters and search hide rows, but never discard the chosen entry.
        const auto hidden = std::find_if(complete_catalog.begin(), complete_catalog.end(),
                                         [&](const DnsCatalogEntry& entry) {
                                             return entry.id == state.selected_catalog_id;
                                         });
        if (hidden != complete_catalog.end()) collection = dns_benchmark_entry_targets(*hidden);
    }
    const auto append_selection = [&](const DnsSelectionUi& selection, DnsProtocol protocol) {
        if (!selection.active || selection.automatic) return;
        const std::string label = dns_benchmark_ascii(selection.label);
        dns_benchmark_append_literal_address(collection, protocol,
                                             dns_benchmark_ascii(selection.primary), label);
        if (!selection.secondary.empty()) {
            dns_benchmark_append_literal_address(collection, protocol,
                                                 dns_benchmark_ascii(selection.secondary), label);
        }
    };
    append_selection(state.ipv4_selection, DnsProtocol::Ipv4);
    append_selection(state.ipv6_selection, DnsProtocol::Ipv6);
    return collection;
}

inline void dns_benchmark_refresh_selected_target_availability(
    DnsUiState& state, const std::vector<DnsCatalogEntry>& complete_catalog) {
    state.benchmark.selected_target_available =
        !dns_benchmark_selected_targets(state, complete_catalog).targets.empty();
}
}  // namespace mnm::ui::win32
