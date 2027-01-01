#pragma once

#include "mnm/app/dns_benchmark.hpp"
#include "mnm/app/dns_catalog.hpp"
#include "mnm/app/dns_manager.hpp"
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
    std::wstring provider;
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
    // Existing dns_* fields aggregate UDP/53 only. TCP/53 has separate fields
    // and is never mixed into the UDP statistics.
    std::size_t dns_successful_queries = 0;
    std::size_t dns_failed_queries = 0;
    std::size_t dns_unsupported_queries = 0;
    std::optional<double> best_dns_response_ms;
    std::optional<double> average_dns_response_ms;
    double dns_failure_percent = 0.0;
    std::wstring best_target_label;
    std::size_t tcp_successful_queries = 0;
    std::size_t tcp_failed_queries = 0;
    std::size_t tcp_unsupported_queries = 0;
    std::optional<double> best_tcp_response_ms;
    std::optional<double> average_tcp_response_ms;
    double tcp_failure_percent = 0.0;
    std::wstring best_tcp_target_label;
};

// Presentation state is a value snapshot. The owning AppWindow is the only
// writer; background benchmark workers only post a wake-up message.
struct DnsBenchmarkUiState {
    bool open = false;
    // Advanced Diagnostics (raw DNS/transport details and technical controls)
    // is optional and collapsed by default.
    bool advanced_open = false;
    bool running = false;
    bool stopping = false;
    bool has_snapshot = false;
    bool catalog_available = false;
    bool selected_target_available = false;
    bool has_individual_selection = false;
    bool result_scrollbar_dragging = false;
    float result_scrollbar_drag_offset = 0.0f;
    // Per-server request counts. Every selected target receives this many DNS
    // queries for each enabled DNS transport and this many ICMP echo probes.
    std::size_t dns_queries_per_server = dns_benchmark_default_queries_per_server;
    std::size_t icmp_probes_per_server = dns_benchmark_default_icmp_probes_per_server;
    std::size_t concurrency = dns_benchmark_default_concurrency;
    bool udp_enabled = true;
    bool tcp_enabled = false;
    bool icmp_enabled = true;
    // ASCII DNS hostname sent in A/AAAA questions. Blank input resolves to the
    // existing example.com default; malformed input is rejected before start.
    std::wstring query_name = L"example.com";
    bool query_focus = false;
    std::wstring individual_label;
    std::vector<DnsBenchmarkTarget> individual_targets;
    DnsBenchmarkScope scope = DnsBenchmarkScope::All;
    std::wstring run_description;
    DnsBenchmarkSnapshot snapshot;
    std::wstring error;
    std::wstring notice;
    std::size_t result_scroll = 0;
};

[[nodiscard]] inline std::size_t dns_benchmark_step_concurrency(std::size_t current,
                                                               bool increase) noexcept {
    current = std::clamp(current, dns_benchmark_min_concurrency, dns_benchmark_max_concurrency);
    if (increase) return std::min(current + 1, dns_benchmark_max_concurrency);
    return current > dns_benchmark_min_concurrency ? current - 1 : dns_benchmark_min_concurrency;
}

[[nodiscard]] inline std::size_t dns_benchmark_step_queries(std::size_t current,
                                                            bool increase) noexcept {
    current = std::clamp(current, dns_benchmark_min_queries_per_server,
                         dns_benchmark_max_queries_per_server);
    if (increase) return std::min(current + 1, dns_benchmark_max_queries_per_server);
    return current > dns_benchmark_min_queries_per_server ? current - 1
                                                          : dns_benchmark_min_queries_per_server;
}

[[nodiscard]] inline std::size_t dns_benchmark_step_icmp_probes(std::size_t current,
                                                                bool increase) noexcept {
    current = std::clamp(current, dns_benchmark_min_icmp_probes_per_server,
                         dns_benchmark_max_icmp_probes_per_server);
    if (increase) return std::min(current + 1, dns_benchmark_max_icmp_probes_per_server);
    return current > dns_benchmark_min_icmp_probes_per_server
               ? current - 1
               : dns_benchmark_min_icmp_probes_per_server;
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

[[nodiscard]] inline std::optional<std::string> dns_benchmark_query_name_from_text(
    std::wstring_view text) {
    if (text.empty()) return std::string("example.com");
    std::string ascii;
    ascii.reserve(text.size());
    for (const wchar_t character : text) {
        if (character < 0x20 || character > 0x7e) return std::nullopt;
        ascii.push_back(static_cast<char>(character));
    }
    if (!is_valid_dns_query_name(ascii)) return std::nullopt;
    return ascii;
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
    long double tcp_response_total = 0.0L;
    std::uint64_t tcp_response_samples = 0;
    const auto target_label = [](const DnsBenchmarkTarget& target) {
        std::wstring label(target.label.begin(), target.label.end());
        if (label.empty()) label.assign(target.server_address.begin(), target.server_address.end());
        return label;
    };
    const auto accumulate = [&](const DnsBenchmarkDnsMetrics& metrics, std::size_t& successful,
                                std::size_t& failed, std::size_t& unsupported,
                                std::optional<double>& best, std::wstring& best_label,
                                long double& total, std::uint64_t& samples,
                                const std::wstring& label) {
        successful += static_cast<std::size_t>(metrics.successful_queries);
        failed += static_cast<std::size_t>(metrics.failed_queries);
        unsupported += static_cast<std::size_t>(metrics.unsupported_queries);
        if (metrics.average_response_ms && metrics.successful_queries > 0 &&
            std::isfinite(*metrics.average_response_ms) && *metrics.average_response_ms >= 0.0) {
            const double average = *metrics.average_response_ms;
            total += static_cast<long double>(average) *
                     static_cast<long double>(metrics.successful_queries);
            samples += metrics.successful_queries;
            if (!best || average < *best) {
                best = average;
                best_label = label;
            }
        }
    };
    for (const DnsBenchmarkTargetMetrics& target : snapshot.targets) {
        // Partial/cancelled targets are not comparative winners or failures.
        if (!target.completed || target.cancelled) continue;
        ++summary.completed_targets;
        const std::wstring label = target_label(target.target);
        accumulate(target.dns, summary.dns_successful_queries, summary.dns_failed_queries,
                   summary.dns_unsupported_queries, summary.best_dns_response_ms,
                   summary.best_target_label, response_total, response_samples, label);
        accumulate(target.tcp, summary.tcp_successful_queries, summary.tcp_failed_queries,
                   summary.tcp_unsupported_queries, summary.best_tcp_response_ms,
                   summary.best_tcp_target_label, tcp_response_total, tcp_response_samples, label);
    }
    if (response_samples > 0) {
        summary.average_dns_response_ms =
            static_cast<double>(response_total / static_cast<long double>(response_samples));
    }
    if (tcp_response_samples > 0) {
        summary.average_tcp_response_ms =
            static_cast<double>(tcp_response_total / static_cast<long double>(tcp_response_samples));
    }
    const std::size_t attempts = summary.dns_successful_queries + summary.dns_failed_queries;
    if (attempts > 0) {
        summary.dns_failure_percent = 100.0 * static_cast<double>(summary.dns_failed_queries) /
                                      static_cast<double>(attempts);
    }
    const std::size_t tcp_attempts = summary.tcp_successful_queries + summary.tcp_failed_queries;
    if (tcp_attempts > 0) {
        summary.tcp_failure_percent = 100.0 * static_cast<double>(summary.tcp_failed_queries) /
                                      static_cast<double>(tcp_attempts);
    }
    return summary;
}

[[nodiscard]] inline std::wstring dns_benchmark_number(double value, int precision = 1) {
    // Negative values are the UI's no-sample sentinel, not negative latency.
    if (!std::isfinite(value) || value < 0.0) return L"N/A";
    std::wostringstream output;
    output.imbue(std::locale::classic());
    output << std::fixed << std::setprecision(precision) << value;
    return output.str();
}

[[nodiscard]] inline std::wstring dns_benchmark_latency_text(const std::optional<double>& value) {
    return value && std::isfinite(*value) && *value >= 0.0
               ? dns_benchmark_number(*value) + L" ms"
               : std::wstring(L"N/A");
}

[[nodiscard]] inline std::wstring dns_benchmark_percent_text(bool available, double value) {
    return available ? dns_benchmark_number(value) + L"%" : std::wstring(L"N/A");
}

[[nodiscard]] inline std::wstring dns_benchmark_transport_summary_text(
    std::wstring_view transport, bool enabled, std::size_t successful, std::size_t failed,
    std::size_t unsupported, double failure_percent) {
    std::wstring text(transport);
    if (!enabled) return text + L": Disabled";
    if (successful + failed == 0) {
        return text + (unsupported > 0 ? L": Unsupported" : L": Not tested");
    }
    text += L": success " + std::to_wstring(successful);
    text += L" · failed " + std::to_wstring(failed);
    text += L" · loss " + dns_benchmark_percent_text(true, failure_percent);
    if (unsupported > 0) text += L" · unsupported " + std::to_wstring(unsupported);
    return text;
}

[[nodiscard]] inline std::wstring dns_benchmark_dns_metrics_text(
    const DnsBenchmarkDnsMetrics& metrics, std::wstring_view transport = L"UDP/53",
    bool enabled = true) {
    const std::wstring prefix(transport);
    if (!enabled) {
        return prefix + L": Disabled · no queries were sent";
    }
    const bool attempted = metrics.successful_queries + metrics.failed_queries +
                               metrics.cancelled_queries >
                           0;
    if (!attempted) {
        if (metrics.unsupported_queries > 0) {
            return prefix + L": Unsupported · no queries were sent";
        }
        return prefix + L": Not tested · no queries were sent";
    }
    // The first/repeated split and its cache caveat come first so DirectWrite
    // trimming on narrow layouts cannot hide what repeated samples measure.
    std::wstring text = prefix + L": success " + std::to_wstring(metrics.successful_queries);
    text += L" · first " + dns_benchmark_latency_text(metrics.first_response_ms);
    if (metrics.subsequent_successful_queries > 0) {
        text += L" · repeat avg " +
                dns_benchmark_latency_text(metrics.subsequent_average_response_ms) +
                L" · repeat median " +
                dns_benchmark_latency_text(metrics.subsequent_median_response_ms) +
                L" (potentially cache-affected)";
    }
    text += L" · timeout " + std::to_wstring(metrics.timeouts);
    text += L" · errors " + std::to_wstring(metrics.errors);
    text += L" · loss " +
            dns_benchmark_percent_text(metrics.successful_queries + metrics.failed_queries > 0,
                                       metrics.failure_percent);
    const auto append_count = [&](std::uint64_t count, const wchar_t* label) {
        if (count > 0) text += L" · " + std::wstring(label) + L" " + std::to_wstring(count);
    };
    append_count(metrics.nodata_responses, L"NODATA");
    append_count(metrics.nxdomain_responses, L"NXDOMAIN");
    append_count(metrics.servfail_responses, L"SERVFAIL");
    append_count(metrics.refused_responses, L"REFUSED");
    append_count(metrics.truncated_responses, L"truncated");
    append_count(metrics.other_rcode_responses, L"other-rcode");
    append_count(metrics.malformed_responses, L"malformed");
    append_count(metrics.transport_errors, L"transport");
    text += L" · min " + dns_benchmark_latency_text(metrics.min_response_ms);
    text += L" · avg " + dns_benchmark_latency_text(metrics.average_response_ms);
    text += L" · max " + dns_benchmark_latency_text(metrics.max_response_ms);
    text += L" · jitter " + dns_benchmark_latency_text(metrics.jitter_ms);
    if (metrics.unsupported_queries > 0) {
        text += L" · unsupported " + std::to_wstring(metrics.unsupported_queries);
    }
    if (metrics.cancelled_queries > 0) {
        text += L" · cancelled " + std::to_wstring(metrics.cancelled_queries);
    }
    return text;
}

[[nodiscard]] inline std::wstring dns_benchmark_request_progress_text(
    const DnsBenchmarkSnapshot& snapshot) {
    std::wstring text = L"requests " + std::to_wstring(snapshot.completed_requests) + L"/" +
                        std::to_wstring(snapshot.expected_requests) + L" completed · " +
                        std::to_wstring(snapshot.attempted_requests) + L" attempted";
    const double elapsed_seconds =
        static_cast<double>(std::max<std::int64_t>(0, snapshot.elapsed.count())) / 1000.0;
    text += L" · " + dns_benchmark_number(elapsed_seconds) + L" s";
    return text;
}

// True only when every planned request for this target reached a definitive
// Unsupported outcome with no success, failure, sent probe or cancellation.
[[nodiscard]] inline bool dns_benchmark_target_all_unsupported(
    const DnsBenchmarkTargetMetrics& metrics, const DnsBenchmarkPlan& plan) noexcept {
    bool any_expected = false;
    if (plan.udp_enabled) {
        any_expected = true;
        if (metrics.dns.unsupported_queries != plan.dns_queries_per_server) return false;
        if (metrics.dns.successful_queries != 0 || metrics.dns.failed_queries != 0 ||
            metrics.dns.cancelled_queries != 0) {
            return false;
        }
    }
    if (plan.tcp_enabled) {
        any_expected = true;
        if (metrics.tcp.unsupported_queries != plan.dns_queries_per_server) return false;
        if (metrics.tcp.successful_queries != 0 || metrics.tcp.failed_queries != 0 ||
            metrics.tcp.cancelled_queries != 0) {
            return false;
        }
    }
    if (plan.icmp_enabled) {
        any_expected = true;
        if (metrics.icmp.unsupported != plan.icmp_probes_per_server) return false;
        if (metrics.icmp.sent != 0 || metrics.icmp.received != 0 || metrics.icmp.lost != 0 ||
            metrics.icmp.access_denied != 0 || metrics.icmp.not_sent != 0 ||
            metrics.icmp.cancelled != 0) {
            return false;
        }
    }
    return any_expected;
}

struct DnsBenchmarkTargetStatusUi {
    enum class Kind { Completed, Unsupported, Cancelled, NotTested, Running, Failed };
    std::wstring text;
    Kind kind = Kind::NotTested;
};

[[nodiscard]] inline DnsBenchmarkTargetStatusUi dns_benchmark_target_status(
    const DnsBenchmarkTargetMetrics& metrics, const DnsBenchmarkSnapshot& snapshot,
    bool stopping) {
    const std::wstring counts =
        std::to_wstring(metrics.completed_requests) + L"/" +
        std::to_wstring(metrics.expected_requests);
    if (stopping) return {L"Cancelling", DnsBenchmarkTargetStatusUi::Kind::Cancelled};
    if (metrics.cancelled && !metrics.completed) {
        return {L"Cancelled · " + counts, DnsBenchmarkTargetStatusUi::Kind::Cancelled};
    }
    if (metrics.completed && metrics.cancelled) {
        return {L"Completed · cancelled sample", DnsBenchmarkTargetStatusUi::Kind::Completed};
    }
    if (metrics.completed) {
        if (dns_benchmark_target_all_unsupported(metrics, snapshot.plan)) {
            return {L"Unsupported", DnsBenchmarkTargetStatusUi::Kind::Unsupported};
        }
        return {L"Completed", DnsBenchmarkTargetStatusUi::Kind::Completed};
    }
    switch (snapshot.status) {
    case DnsBenchmarkStatus::Running:
        return {L"Testing " + counts, DnsBenchmarkTargetStatusUi::Kind::Running};
    case DnsBenchmarkStatus::Failed:
        if (metrics.attempted_requests > 0) {
            return {L"Incomplete · " + counts, DnsBenchmarkTargetStatusUi::Kind::Failed};
        }
        break;
    case DnsBenchmarkStatus::Completed:
    case DnsBenchmarkStatus::Cancelled:
    case DnsBenchmarkStatus::Idle:
        break;
    }
    return {L"Not tested", DnsBenchmarkTargetStatusUi::Kind::NotTested};
}

[[nodiscard]] inline std::wstring dns_benchmark_icmp_metrics_text(
    const DnsBenchmarkIcmpMetrics& metrics, bool enabled) {
    if (!enabled) {
        return L"ICMP: Disabled · no echo probes were sent · DNS results are independent";
    }
    const bool any_outcome = metrics.sent + metrics.received + metrics.lost +
                                 metrics.access_denied + metrics.not_sent +
                                 metrics.unsupported + metrics.cancelled >
                             0;
    std::wstring text;
    if (metrics.sent == 0) {
        if (metrics.unsupported > 0) {
            text = L"ICMP: Unsupported";
        } else if (metrics.access_denied > 0) {
            text = L"ICMP: Access denied";
        } else if (metrics.not_sent > 0) {
            text = L"ICMP: Not sent";
        } else if (metrics.cancelled > 0) {
            text = L"ICMP: Cancelled";
        } else {
            text = L"ICMP: Not tested";
        }
    } else if (metrics.received == 0 && metrics.lost > 0) {
        text = L"ICMP: No replies";
    } else {
        text = L"ICMP:";
    }
    if (!any_outcome) return text + L" · no echo probes were sent";
    text += L" · sent " + std::to_wstring(metrics.sent);
    text += L" · received " + std::to_wstring(metrics.received);
    text += L" · lost " + std::to_wstring(metrics.lost);
    if (metrics.lost > 0) {
        text += L" (timeouts " + std::to_wstring(metrics.timeouts) + L" · unreachable " +
                std::to_wstring(metrics.network_unreachable) + L" · errors " +
                std::to_wstring(metrics.errors) + L")";
    }
    text += L" · loss " +
            dns_benchmark_percent_text(metrics.sent > 0, metrics.loss_percent);
    text += L" · min RTT " + dns_benchmark_latency_text(metrics.min_rtt_ms);
    text += L" · avg RTT " + dns_benchmark_latency_text(metrics.average_rtt_ms);
    text += L" · max RTT " + dns_benchmark_latency_text(metrics.max_rtt_ms);
    text += L" · jitter " + dns_benchmark_latency_text(metrics.jitter_ms);
    if (metrics.access_denied > 0) {
        text += L" · access denied " + std::to_wstring(metrics.access_denied);
    }
    if (metrics.not_sent > 0) text += L" · not sent " + std::to_wstring(metrics.not_sent);
    if (metrics.unsupported > 0) text += L" · unsupported " + std::to_wstring(metrics.unsupported);
    if (metrics.cancelled > 0) text += L" · cancelled " + std::to_wstring(metrics.cancelled);
    return text;
}

// Simplified per-server Ping presentation. Only real successful ICMP echo
// replies can produce the green reachable state; DNS query outcomes are
// intentionally ignored here so a DNS failure can never make Ping red.
struct DnsBenchmarkPingStatusUi {
    enum class Kind { Disabled, NotTested, Testing, Reachable, NoReply, Unavailable, Cancelled };
    Kind kind = Kind::NotTested;
    std::wstring status;
    std::wstring latest;
    std::wstring average;
    std::wstring jitter;
    std::wstring loss;
    bool green = false;
};

[[nodiscard]] inline DnsBenchmarkPingStatusUi dns_benchmark_ping_status(
    const DnsBenchmarkTargetMetrics& metrics, const DnsBenchmarkSnapshot& snapshot,
    bool stopping) {
    const DnsBenchmarkIcmpMetrics& icmp = metrics.icmp;
    DnsBenchmarkPingStatusUi ui;
    ui.latest = dns_benchmark_latency_text(icmp.latest_rtt_ms);
    ui.average = dns_benchmark_latency_text(icmp.average_rtt_ms);
    ui.jitter = dns_benchmark_latency_text(icmp.jitter_ms);
    ui.loss = icmp.sent > 0 ? dns_benchmark_percent_text(true, icmp.loss_percent)
                            : std::wstring(L"N/A");
    if (!snapshot.plan.icmp_enabled) {
        ui.kind = DnsBenchmarkPingStatusUi::Kind::Disabled;
        ui.status = L"Disabled";
        ui.latest = ui.average = ui.jitter = ui.loss = L"N/A";
        return ui;
    }
    if (icmp.sent > 0 && icmp.received > 0) {
        ui.kind = DnsBenchmarkPingStatusUi::Kind::Reachable;
        ui.green = true;
        ui.status = icmp.lost > 0
                        ? L"Reachable (" + std::to_wstring(icmp.received) + L"/" +
                              std::to_wstring(icmp.sent) + L" replies)"
                        : std::wstring(L"Reachable");
        return ui;
    }
    if (icmp.sent > 0 && icmp.received == 0) {
        ui.kind = DnsBenchmarkPingStatusUi::Kind::NoReply;
        ui.status = L"No reply";
        return ui;
    }
    if (icmp.unsupported > 0 || icmp.access_denied > 0 || icmp.not_sent > 0) {
        ui.kind = DnsBenchmarkPingStatusUi::Kind::Unavailable;
        ui.status = L"Unavailable";
        return ui;
    }
    if (stopping || icmp.cancelled > 0 || metrics.cancelled) {
        ui.kind = DnsBenchmarkPingStatusUi::Kind::Cancelled;
        ui.status = L"Cancelled";
        return ui;
    }
    if (snapshot.status == DnsBenchmarkStatus::Running) {
        ui.kind = DnsBenchmarkPingStatusUi::Kind::Testing;
        ui.status = L"Testing...";
        return ui;
    }
    ui.kind = DnsBenchmarkPingStatusUi::Kind::NotTested;
    ui.status = L"Not tested";
    return ui;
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
