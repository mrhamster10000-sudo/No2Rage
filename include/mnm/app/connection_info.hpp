#pragma once

#include "mnm/infrastructure/http_client.hpp"

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace mnm {
enum class IpFamily { Ipv4, Ipv6 };

// Unavailable means no public address of this family was detected on the
// connection (the expected state for IPv4-only or IPv6-only networks).
// Failed means a provider response was unusable. Ready means the public
// address is known; a separate geo lookup may still have failed.
enum class IpInfoState { Unavailable, Ready, Failed };

struct IpConnectionDetails {
    IpFamily family = IpFamily::Ipv4;
    IpInfoState state = IpInfoState::Unavailable;
    std::string ip;
    std::string country_code;
    std::string country;
    std::string region;
    std::string city;
    std::string isp;
    std::string org;
    // Non-empty when the public address was found but the geolocation/ISP
    // request failed. The address itself remains a current provider result.
    std::string geo_error;
    // Populated for Failed discovery or provider-level errors.
    std::string error;
};

struct ConnectionLookupResult {
    bool ok = false;
    IpConnectionDetails ipv4;
    IpConnectionDetails ipv6;
    std::string error;
    std::chrono::seconds retry_after{0};
};

// Parsed ipwho.is body, exposed for focused unit tests.
struct GeoLookupResult {
    bool ok = false;
    bool rate_limited = false;
    std::string error;
    std::string ip;
    IpFamily family = IpFamily::Ipv4;
    std::string country_code;
    std::string country;
    std::string region;
    std::string city;
    std::string isp;
    std::string org;
};

// IPv4 validation is shared with target parsing (mnm/core/target.hpp).
[[nodiscard]] bool is_valid_ipv6(std::string_view text) noexcept;
// Trims surrounding ASCII whitespace, uppercases two ASCII letters, and
// returns an empty string for anything that is not a two-letter code.
[[nodiscard]] std::string normalize_country_code(std::string_view text);

// ipify returns the public address as plain text. The parsed address must be
// valid and belong to the requested family.
[[nodiscard]] std::optional<std::string> parse_public_ip_response(
    IpFamily family, std::string_view body);

// Parses an ipwho.is JSON response. Unknown fields are ignored, missing or
// wrongly typed required fields and malformed JSON are rejected.
[[nodiscard]] GeoLookupResult parse_ipwhois_response(std::string_view body);

// ---- UI-neutral text helpers -----------------------------------------------
// Combines city, region, and country into "City, Region, Country", skipping
// empty parts and case-insensitive duplicates (for example city and country
// both named Singapore). Returns an empty string when nothing is known.
[[nodiscard]] std::wstring connection_location_text(const IpConnectionDetails& details);
// Returns connection.isp when reported, otherwise connection.org, else empty.
[[nodiscard]] std::wstring connection_network_text(const IpConnectionDetails& details);
// Chooses the family whose geolocation/ISP fields feed the single compact
// location row: IPv4 when it carries any location or network data, otherwise
// IPv6, otherwise the first family with a public address. nullptr when no
// public address is available.
[[nodiscard]] const IpConnectionDetails* connection_geo_source(
    const ConnectionLookupResult& result);

// Blocking lookup worker used on a background thread only.
class ConnectionLookupProvider {
public:
    virtual ~ConnectionLookupProvider() = default;
    virtual ConnectionLookupResult lookup() = 0;
};

struct IpWhoIsProviderConfig {
    std::string ipv4_discovery_url = "https://api.ipify.org";
    std::string ipv6_discovery_url = "https://api6.ipify.org";
    std::string geo_base_url = "https://ipwho.is/";
    std::chrono::milliseconds request_timeout{4000};
    std::chrono::milliseconds retry_backoff{300};
    int max_attempts = 2;
    // Tests inject a no-op sleeper so retry tests stay instantaneous.
    std::function<void(std::chrono::milliseconds)> sleep;
};

// Public IPv4/IPv6 discovery uses the keyless ipify family endpoints, then
// each detected address is resolved through the keyless ipwho.is free
// endpoint. Only those two hosts receive requests: no target list, history,
// database content, or local files are ever included.
class IpWhoIsConnectionProvider final : public ConnectionLookupProvider {
public:
    IpWhoIsConnectionProvider(std::shared_ptr<HttpClient> client,
                              IpWhoIsProviderConfig config = {});
    ConnectionLookupResult lookup() override;

private:
    struct FetchOutcome {
        bool ok = false;
        bool network_error = false;
        bool timed_out = false;
        bool rate_limited = false;
        std::string body;
        std::string error;
        std::chrono::seconds retry_after{0};
    };

    // `retry_network_errors` is false for family discovery: a network failure
    // on the IPv6-only host usually means the connection has no IPv6 route,
    // so retrying would only add delay.
    [[nodiscard]] FetchOutcome fetch(const std::string& url, bool retry_network_errors = true);

    std::shared_ptr<HttpClient> client_;
    IpWhoIsProviderConfig config_;
};
}  // namespace mnm
