#include "mnm/app/connection_info.hpp"
#include "mnm/app/connection_info_controller.hpp"
#include "mnm/core/target.hpp"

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

struct FakeReply {
    int status_code = 200;
    std::string body;
    bool network_error = false;
    bool timed_out = false;
    std::chrono::seconds retry_after{0};
};

class FakeHttpClient final : public HttpClient {
public:
    void enqueue(const std::string& url, FakeReply reply) {
        replies_[url].push_back(std::move(reply));
    }

    void set(const std::string& url, FakeReply reply) {
        replies_[url].clear();
        replies_[url].push_back(std::move(reply));
    }

    HttpGetResponse get(const std::string& url, std::chrono::milliseconds timeout) override {
        requests_.push_back(url);
        timeouts_.push_back(timeout);
        auto it = replies_.find(url);
        if (it == replies_.end() || it->second.empty()) {
            HttpGetResponse missing;
            missing.status_code = 404;
            missing.body = "missing fake reply";
            return missing;
        }
        FakeReply reply = it->second.front();
        if (it->second.size() > 1) it->second.erase(it->second.begin());
        HttpGetResponse response;
        response.status_code = reply.status_code;
        response.body = std::move(reply.body);
        response.network_error = reply.network_error;
        response.timed_out = reply.timed_out;
        response.retry_after = reply.retry_after;
        return response;
    }

    std::vector<std::string> requests_;
    std::vector<std::chrono::milliseconds> timeouts_;

private:
    std::map<std::string, std::vector<FakeReply>> replies_;
};

std::string ipwhois_json(const std::string& ip, const std::string& type,
                         const std::string& country_code, const std::string& country,
                         const std::string& region, const std::string& city,
                         const std::string& isp, const std::string& org) {
    return R"({"ip":")" + ip + R"(","success":true,"type":")" + type +
           R"(","country":")" + country + R"(","country_code":")" + country_code +
           R"(","region":")" + region + R"(","city":")" + city +
           R"(","connection":{"asn":15169,"org":")" + org + R"(","isp":")" + isp +
           R"("},"flag":{"emoji":"ignored"},"unknown":[1,true,null,{"nested":"ok"}]})";
}

std::shared_ptr<FakeHttpClient> make_dual_stack_client() {
    auto client = std::make_shared<FakeHttpClient>();
    client->enqueue("https://api.ipify.org", {200, "203.0.113.10\n"});
    client->enqueue("https://api6.ipify.org", {200, "2001:db8::1\n"});
    client->enqueue("https://ipwho.is/203.0.113.10",
                    {200, ipwhois_json("203.0.113.10", "IPv4", "us", "United States",
                                       "California", "San Jose", "Example ISP",
                                       "Example Org")});
    client->enqueue("https://ipwho.is/2001:db8::1",
                    {200, ipwhois_json("2001:db8::1", "IPv6", "DE", "Germany", "Bavaria",
                                       "Munich", "Example ISP", "Example Org")});
    return client;
}

IpWhoIsProviderConfig test_config(std::chrono::milliseconds* slept = nullptr) {
    IpWhoIsProviderConfig config;
    config.request_timeout = std::chrono::milliseconds{250};
    config.retry_backoff = std::chrono::milliseconds{25};
    config.max_attempts = 2;
    config.sleep = [slept](std::chrono::milliseconds delay) {
        if (slept) *slept += delay;
    };
    return config;
}

void test_ip_validation_and_country_codes() {
    check(is_valid_ipv4("0.0.0.0"), "0.0.0.0 must be valid");
    check(is_valid_ipv4("255.255.255.255"), "broadcast IPv4 must be valid");
    check(is_valid_ipv4("203.0.113.10"), "documentation IPv4 must be valid");
    check(!is_valid_ipv4(""), "empty IPv4 must be rejected");
    check(!is_valid_ipv4("256.0.0.1"), "IPv4 octet above 255 must be rejected");
    check(!is_valid_ipv4("01.2.3.4"), "IPv4 leading zero must be rejected");
    check(!is_valid_ipv4("1.2.3"), "three-part IPv4 must be rejected");
    check(!is_valid_ipv4("1.2.3.4.5"), "five-part IPv4 must be rejected");
    check(!is_valid_ipv4("1.2.3.4 "), "IPv4 with trailing space must be rejected");

    check(is_valid_ipv6("2001:db8::1"), "compressed IPv6 must be valid");
    check(is_valid_ipv6("::"), "unspecified IPv6 must be valid");
    check(is_valid_ipv6("::1"), "loopback IPv6 must be valid");
    check(is_valid_ipv6("fe80::1"), "link-local IPv6 must be valid");
    check(is_valid_ipv6("2001:db8:0:0:0:0:2:1"), "full IPv6 must be valid");
    check(is_valid_ipv6("::ffff:192.0.2.128"), "IPv4-mapped IPv6 must be valid");
    check(is_valid_ipv6("1:2:3:4:5:6:192.0.2.1"), "embedded IPv4 IPv6 must be valid");
    check(!is_valid_ipv6("2001:db8::1::2"), "double compression must be rejected");
    check(!is_valid_ipv6("2001:db8:0:0:0:0:0:0:1"), "nine IPv6 groups must be rejected");
    check(!is_valid_ipv6("2001:db8:::1"), "triple colon must be rejected");
    check(!is_valid_ipv6("2001:db8:1"), "too few IPv6 groups must be rejected");
    check(!is_valid_ipv6("2001:db8::g"), "non-hex IPv6 digit must be rejected");
    check(!is_valid_ipv6("2001:db8::1%eth0"), "IPv6 zone IDs must be rejected");
    check(!is_valid_ipv6("::ffff:999.0.2.1"), "bad embedded IPv4 must be rejected");

    check(normalize_country_code(" us ") == "US", "country code must trim and uppercase");
    check(normalize_country_code("de") == "DE", "lowercase country code must uppercase");
    check(normalize_country_code("USA").empty(), "three-letter country code must be rejected");
    check(normalize_country_code("U1").empty(), "non-letter country code must be rejected");
    check(normalize_country_code("").empty(), "empty country code must be rejected");
    check(normalize_country_code("??").empty(), "placeholder country code must be rejected");
}

void test_public_ip_parser() {
    check(parse_public_ip_response(IpFamily::Ipv4, " 203.0.113.9\r\n") ==
              std::optional<std::string>{"203.0.113.9"},
          "plain IPv4 response must be trimmed");
    check(parse_public_ip_response(IpFamily::Ipv6, "2001:db8::5") ==
              std::optional<std::string>{"2001:db8::5"},
          "plain IPv6 response must parse");
    check(!parse_public_ip_response(IpFamily::Ipv4, "2001:db8::5"),
          "IPv6 address must not satisfy IPv4 discovery");
    check(!parse_public_ip_response(IpFamily::Ipv6, "203.0.113.9"),
          "IPv4 address must not satisfy IPv6 discovery");
    check(!parse_public_ip_response(IpFamily::Ipv4, "<html>error</html>"),
          "HTML response must be rejected");
    check(!parse_public_ip_response(IpFamily::Ipv4, ""), "empty response must be rejected");
}

void test_ipwhois_parser() {
    const std::string body =
        R"({"ip":"203.0.113.10","success":true,"type":"IPv4","country":"United States",)"
        R"("country_code":"us","region":"California","city":"San Jose",)"
        R"("connection":{"isp":"Example ISP","org":"Example Org"},"extra":[1,2,{"x":null}]})";
    const GeoLookupResult parsed = parse_ipwhois_response(body);
    check(parsed.ok, "valid ipwho.is response must parse");
    check(parsed.family == IpFamily::Ipv4, "parsed family must be IPv4");
    check(parsed.ip == "203.0.113.10", "parsed IP must match");
    check(parsed.country_code == "US", "parsed country code must normalize");
    check(parsed.country == "United States", "parsed country must match");
    check(parsed.region == "California" && parsed.city == "San Jose",
          "parsed region and city must match");
    check(parsed.isp == "Example ISP" && parsed.org == "Example Org",
          "parsed ISP and organization must match");

    const GeoLookupResult ipv6 = parse_ipwhois_response(ipwhois_json(
        "2001:db8::1", "IPv6", "JP", "Japan", "Tokyo", "Tokyo", "ISP6", "Org6"));
    check(ipv6.ok && ipv6.family == IpFamily::Ipv6, "IPv6 ipwho.is response must parse");

    const GeoLookupResult escaped = parse_ipwhois_response(
        R"({"ip":"203.0.113.11","success":true,"type":"IPv4","country":"C\u00f4te d'Ivoire",)"
        R"("country_code":"ci","region":"","city":"","connection":{}})");
    check(escaped.ok && escaped.country == "C\xC3\xB4te d'Ivoire",
          "JSON unicode escape must decode to UTF-8");
    check(escaped.country_code == "CI", "country code must normalize from escaped body");

    const GeoLookupResult unknown_code = parse_ipwhois_response(
        R"({"ip":"203.0.113.12","success":true,"type":"IPv4","country":"Nowhere",)"
        R"("country_code":"XX","region":"","city":"","connection":{}})");
    check(unknown_code.ok && unknown_code.country_code == "XX",
          "unknown but well-formed country code must be preserved for fallback rendering");

    const GeoLookupResult bad_code = parse_ipwhois_response(
        R"({"ip":"203.0.113.12","success":true,"type":"IPv4","country":"Nowhere",)"
        R"("country_code":"N/A","region":"","city":"","connection":{}})");
    check(bad_code.ok && bad_code.country_code.empty(),
          "malformed country code must normalize to empty for fallback rendering");

    const GeoLookupResult failed = parse_ipwhois_response(
        R"({"success":false,"message":"Invalid IP address"})");
    check(!failed.ok && !failed.rate_limited && failed.error == "Invalid IP address",
          "success:false must surface the provider message");

    const GeoLookupResult limited = parse_ipwhois_response(
        R"({"success":false,"message":"Rate limit exceeded"})");
    check(!limited.ok && limited.rate_limited, "rate limit message must set rate_limited");

    check(!parse_ipwhois_response("{not json").ok, "malformed JSON must be rejected");
    check(!parse_ipwhois_response("").ok, "empty JSON must be rejected");
    check(!parse_ipwhois_response("[]").ok, "array root must be rejected");
    check(!parse_ipwhois_response("{\"ip\":\"203.0.113.10\"}").ok,
          "response missing success must be rejected");
    check(!parse_ipwhois_response(
               R"({"success":true,"type":"IPv9","ip":"203.0.113.10"})").ok,
          "unknown IP version must be rejected");
    check(!parse_ipwhois_response(
               R"({"success":true,"type":"IPv4","ip":"2001:db8::1"})").ok,
          "mismatched type and address must be rejected");
    check(!parse_ipwhois_response(
               R"({"success":true,"type":"IPv4","ip":"203.0.113.10","country":"Bad \q"})").ok,
          "bad string escape must be rejected");
}

void test_provider_dual_stack() {
    auto client = make_dual_stack_client();
    IpWhoIsConnectionProvider provider(client, test_config());
    const ConnectionLookupResult result = provider.lookup();
    check(result.ok, "dual-stack lookup must succeed");
    check(result.ipv4.state == IpInfoState::Ready && result.ipv6.state == IpInfoState::Ready,
          "dual-stack must detect both families");
    check(result.ipv4.ip == "203.0.113.10", "IPv4 address must be stored");
    check(result.ipv6.ip == "2001:db8::1", "IPv6 address must be stored");
    check(result.ipv4.country_code == "US" && result.ipv4.city == "San Jose",
          "IPv4 geo fields must be filled");
    check(result.ipv6.country_code == "DE" && result.ipv6.region == "Bavaria",
          "IPv6 geo fields must be filled");
    check(result.ipv4.isp == "Example ISP" && result.ipv4.org == "Example Org",
          "IPv4 ISP and org must be filled");
    check(result.ipv4.geo_error.empty() && result.ipv6.geo_error.empty(),
          "successful geo lookups must have no geo error");
    check(client->requests_.size() == 4, "dual-stack must make four bounded requests");
    for (const auto timeout : client->timeouts_) {
        check(timeout == std::chrono::milliseconds{250}, "request timeout must be forwarded");
    }
}

void test_provider_ipv4_only() {
    auto client = std::make_shared<FakeHttpClient>();
    client->enqueue("https://api.ipify.org", {200, "203.0.113.20"});
    FakeReply no_v6;
    no_v6.network_error = true;
    no_v6.status_code = 0;
    client->enqueue("https://api6.ipify.org", no_v6);
    client->enqueue("https://ipwho.is/203.0.113.20",
                    {200, ipwhois_json("203.0.113.20", "IPv4", "GB", "United Kingdom",
                                       "England", "London", "ISP", "Org")});
    IpWhoIsConnectionProvider provider(client, test_config());
    const ConnectionLookupResult result = provider.lookup();
    check(result.ok, "IPv4-only lookup must succeed");
    check(result.ipv4.state == IpInfoState::Ready, "IPv4 must be ready");
    check(result.ipv6.state == IpInfoState::Unavailable, "missing IPv6 must be unavailable");
    check(result.ipv6.ip.empty(), "unavailable IPv6 must not carry an address");
    check(client->requests_.size() == 3, "IPv4-only must not attempt IPv6 geolocation");
}

void test_provider_ipv6_only() {
    auto client = std::make_shared<FakeHttpClient>();
    FakeReply no_v4;
    no_v4.network_error = true;
    no_v4.status_code = 0;
    client->enqueue("https://api.ipify.org", no_v4);
    client->enqueue("https://api6.ipify.org", {200, "2001:db8::20"});
    client->enqueue("https://ipwho.is/2001:db8::20",
                    {200, ipwhois_json("2001:db8::20", "IPv6", "FR", "France",
                                       "Ile-de-France", "Paris", "ISP6", "Org6")});
    IpWhoIsConnectionProvider provider(client, test_config());
    const ConnectionLookupResult result = provider.lookup();
    check(result.ok, "IPv6-only lookup must succeed");
    check(result.ipv4.state == IpInfoState::Unavailable, "missing IPv4 must be unavailable");
    check(result.ipv6.state == IpInfoState::Ready, "IPv6 must be ready");
    check(result.ipv6.city == "Paris", "IPv6 location must be filled");
    check(client->requests_.size() == 3, "IPv6-only must make three requests");
}

void test_provider_malformed_and_partial() {
    {
        auto client = make_dual_stack_client();
        client->set("https://ipwho.is/203.0.113.10", {200, "{broken"});
        IpWhoIsConnectionProvider provider(client, test_config());
        const ConnectionLookupResult result = provider.lookup();
        check(result.ok, "malformed geo body must keep discovered IPs");
        check(result.ipv4.state == IpInfoState::Ready && result.ipv4.ip == "203.0.113.10",
              "discovered IPv4 must still be shown");
        check(!result.ipv4.geo_error.empty(), "malformed geo body must report geo error");
        check(result.ipv4.country_code.empty() && result.ipv4.isp.empty(),
              "malformed geo body must not populate fields");
        check(result.ipv6.state == IpInfoState::Ready && result.ipv6.geo_error.empty(),
              "other family must still resolve independently");
    }
    {
        auto client = std::make_shared<FakeHttpClient>();
        client->enqueue("https://api.ipify.org", {200, "<html>bad</html>"});
        FakeReply no_v6;
        no_v6.network_error = true;
        client->enqueue("https://api6.ipify.org", no_v6);
        IpWhoIsConnectionProvider provider(client, test_config());
        const ConnectionLookupResult result = provider.lookup();
        check(!result.ok && !result.error.empty(),
              "malformed discovery with no usable address must fail loudly");
        check(result.ipv4.state == IpInfoState::Failed, "bad discovery must mark IPv4 failed");
    }
    {
        auto client = make_dual_stack_client();
        client->set("https://ipwho.is/203.0.113.10",
                    {200, R"({"success":false,"message":"Reserved range"})"});
        IpWhoIsConnectionProvider provider(client, test_config());
        const ConnectionLookupResult result = provider.lookup();
        check(result.ok && result.ipv4.geo_error == "Reserved range",
              "provider success:false message must become the family geo error");
    }
}

void test_provider_timeout_retry_and_rate_limit() {
    {
        auto client = std::make_shared<FakeHttpClient>();
        FakeReply timeout;
        timeout.network_error = true;
        timeout.timed_out = true;
        client->enqueue("https://api.ipify.org", timeout);
        client->enqueue("https://api6.ipify.org", timeout);
        std::chrono::milliseconds slept{0};
        IpWhoIsConnectionProvider provider(client, test_config(&slept));
        const ConnectionLookupResult result = provider.lookup();
        check(!result.ok && result.error.find("timed out") != std::string::npos,
              "timeout must produce a clear timeout error");
        check(client->requests_.size() == 2,
              "timeouts must not be retried and must stay within the attempt budget");
        check(slept.count() == 0, "timed-out requests must not sleep for retry");
    }
    {
        auto client = std::make_shared<FakeHttpClient>();
        client->enqueue("https://api.ipify.org", {503, "unavailable"});
        client->enqueue("https://api.ipify.org", {200, "203.0.113.40"});
        FakeReply no_v6;
        no_v6.network_error = true;
        client->enqueue("https://api6.ipify.org", no_v6);
        client->enqueue("https://ipwho.is/203.0.113.40",
                        {200, ipwhois_json("203.0.113.40", "IPv4", "CA", "Canada",
                                           "Ontario", "Toronto", "ISP", "Org")});
        std::chrono::milliseconds slept{0};
        IpWhoIsConnectionProvider provider(client, test_config(&slept));
        const ConnectionLookupResult result = provider.lookup();
        check(result.ok && result.ipv4.state == IpInfoState::Ready,
              "one transient 5xx retry must recover");
        check(slept == std::chrono::milliseconds{25}, "transient retry must use backoff");
        check(client->requests_.size() == 4, "retry must add exactly one request");
    }
    {
        auto client = std::make_shared<FakeHttpClient>();
        FakeReply limited;
        limited.status_code = 429;
        limited.body = R"({"success":false,"message":"Rate limit exceeded"})";
        limited.retry_after = std::chrono::seconds{90};
        client->enqueue("https://api.ipify.org", limited);
        FakeReply no_v6;
        no_v6.network_error = true;
        client->enqueue("https://api6.ipify.org", no_v6);
        std::chrono::milliseconds slept{0};
        IpWhoIsConnectionProvider provider(client, test_config(&slept));
        const ConnectionLookupResult result = provider.lookup();
        check(!result.ok && result.error.find("Rate limit") != std::string::npos,
              "HTTP 429 must surface a rate-limit error");
        check(result.retry_after == std::chrono::seconds{90},
              "Retry-After seconds must be preserved");
        check(client->requests_.size() == 2 && slept.count() == 0,
              "HTTP 429 must not be retried after backoff");
    }
    {
        auto client = make_dual_stack_client();
        client->set("https://ipwho.is/203.0.113.10", {503, "busy"});
        client->enqueue("https://ipwho.is/203.0.113.10", {503, "busy"});
        std::chrono::milliseconds slept{0};
        IpWhoIsConnectionProvider provider(client, test_config(&slept));
        const ConnectionLookupResult result = provider.lookup();
        check(result.ok && !result.ipv4.geo_error.empty(),
              "exhausted geo retries must leave a geo error, not drop the IP");
        check(slept == std::chrono::milliseconds{25},
              "geo retries must stay bounded to one backoff");
    }
}

class FakeProvider final : public ConnectionLookupProvider {
public:
    ConnectionLookupResult lookup() override {
        std::unique_lock<std::mutex> lock(mutex_);
        ++calls;
        if (block) {
            entered = true;
            cv_.notify_all();
            cv_.wait(lock, [this] { return released || release_count == 0; });
            if (release_count > 0) --release_count;
        }
        ConnectionLookupResult result = next;
        if (queue.size() > 0) {
            next = std::move(queue.front());
            queue.erase(queue.begin());
        }
        return result;
    }

    void set_result(ConnectionLookupResult result) {
        std::lock_guard<std::mutex> lock(mutex_);
        next = std::move(result);
    }

    void queue_result(ConnectionLookupResult result) {
        std::lock_guard<std::mutex> lock(mutex_);
        queue.push_back(std::move(result));
    }

    void block_until_released(int count) {
        std::lock_guard<std::mutex> lock(mutex_);
        block = true;
        release_count = count;
        released = false;
    }

    void wait_entered() {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this] { return entered || calls > 0; });
    }

    void release_all() {
        std::lock_guard<std::mutex> lock(mutex_);
        released = true;
        cv_.notify_all();
    }

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    int calls = 0;
    bool block = false;
    bool entered = false;
    bool released = false;
    int release_count = 0;
    ConnectionLookupResult next;
    std::vector<ConnectionLookupResult> queue;
};

ConnectionLookupResult ready_result(const std::string& ip = "203.0.113.50") {
    ConnectionLookupResult result;
    result.ok = true;
    result.ipv4.family = IpFamily::Ipv4;
    result.ipv4.state = IpInfoState::Ready;
    result.ipv4.ip = ip;
    result.ipv6.family = IpFamily::Ipv6;
    result.ipv6.state = IpInfoState::Unavailable;
    return result;
}

ConnectionLookupResult failed_result(const std::string& error) {
    ConnectionLookupResult result;
    result.ok = false;
    result.error = error;
    result.ipv4.state = IpInfoState::Failed;
    result.ipv6.state = IpInfoState::Failed;
    return result;
}

ConnectionInfoUpdate await_update(ConnectionInfoController& controller) {
    ConnectionInfoUpdate update;
    check(controller.wait_take(update, std::chrono::seconds{5}),
          "controller must publish an update before timeout");
    return update;
}

void test_controller_async_cache_and_refresh() {
    auto provider = std::make_unique<FakeProvider>();
    auto* raw = provider.get();
    raw->set_result(ready_result());
    int notifications = 0;
    auto clock_time = ConnectionInfoController::Clock::time_point{
        std::chrono::seconds{1700000000}};
    ConnectionInfoController controller(
        std::move(provider), [&notifications] { ++notifications; },
        [&clock_time] { return clock_time; });

    const std::uint64_t first_gen = controller.request(false);
    ConnectionInfoUpdate first = await_update(controller);
    check(first.generation == first_gen && !first.from_cache, "first request must hit provider");
    check(first.result.ok && first.result.ipv4.ip == "203.0.113.50",
          "first update must carry provider result");
    check(first.completed_at == clock_time, "completion timestamp must use injected clock");
    check(notifications == 1 && raw->calls == 1, "first request must notify once");

    // Non-forced duplicate request is served from the in-memory cache.
    clock_time += std::chrono::minutes{5};
    const std::uint64_t cached_gen = controller.request(false);
    check(cached_gen > first_gen, "cached request must get a fresh generation");
    ConnectionInfoUpdate cached = await_update(controller);
    check(cached.from_cache && cached.generation == cached_gen,
          "cache hit must be marked from_cache");
    check(cached.result.ipv4.ip == "203.0.113.50" && raw->calls == 1,
          "cache hit must not call the provider");
    check(cached.completed_at == first.completed_at,
          "cache hit must preserve the original last-success timestamp");
    check(notifications == 2, "cache hit must still notify the UI");

    // Manual refresh always bypasses the cache and gets a new timestamp.
    raw->set_result(ready_result("203.0.113.51"));
    clock_time += std::chrono::minutes{1};
    const std::uint64_t forced_gen = controller.request(true);
    ConnectionInfoUpdate forced = await_update(controller);
    check(forced.generation == forced_gen && !forced.from_cache,
          "forced refresh must come from the provider");
    check(forced.result.ipv4.ip == "203.0.113.51" && raw->calls == 2,
          "forced refresh must replace the result");
    check(forced.completed_at == clock_time,
          "forced refresh must update the last-success timestamp");
    check(notifications == 3, "forced refresh must notify the UI");
    controller.stop();
}

void test_controller_failure_not_cached_and_coalesced() {
    auto provider = std::make_unique<FakeProvider>();
    auto* raw = provider.get();
    raw->set_result(failed_result("Lookup timed out."));
    ConnectionInfoController controller(std::move(provider), {}, {});
    const std::uint64_t gen = controller.request(false);
    ConnectionInfoUpdate failed = await_update(controller);
    check(failed.generation == gen && !failed.result.ok,
          "failed lookup must publish its error");
    check(failed.result.error == "Lookup timed out.", "failure error text must pass through");

    raw->set_result(ready_result());
    const std::uint64_t retry_gen = controller.request(false);
    ConnectionInfoUpdate retried = await_update(controller);
    check(retried.generation == retry_gen && retried.result.ok && !retried.from_cache,
          "failed results must not be cached");
    check(raw->calls == 2, "non-forced request after failure must retry provider");
    controller.stop();
}

void test_controller_latest_wins() {
    auto provider = std::make_unique<FakeProvider>();
    auto* raw = provider.get();
    raw->block_until_released(1);
    raw->set_result(ready_result("203.0.113.60"));
    raw->queue_result(ready_result("203.0.113.61"));
    ConnectionInfoController controller(std::move(provider), {}, {});
    const std::uint64_t first_gen = controller.request(false);
    raw->wait_entered();

    const std::uint64_t coalesced = controller.request(false);
    check(coalesced == first_gen, "in-flight non-forced request must coalesce");
    const std::uint64_t second_gen = controller.request(true);
    check(second_gen > first_gen, "forced request must supersede in-flight work");

    raw->release_all();
    ConnectionInfoUpdate update;
    check(controller.wait_take(update, std::chrono::seconds{5}),
          "superseding request must eventually publish");
    check(update.generation == second_gen && update.result.ipv4.ip == "203.0.113.61",
          "only the latest generation may be published");
    check(controller.try_take() == std::nullopt, "stale result must never be queued");
    check(controller.stale_results_dropped() >= 1, "superseded result must be counted as stale");
    check(raw->calls == 2, "coalesced request must not add provider work");
    controller.stop();
}

void test_controller_stop_unblocks_waiter() {
    auto provider = std::make_unique<FakeProvider>();
    ConnectionInfoController controller(std::move(provider), {}, {});
    controller.stop();
    ConnectionInfoUpdate update;
    check(!controller.wait_take(update, std::chrono::milliseconds{50}),
          "wait_take after stop must return false");
    bool threw = false;
    try {
        (void)controller.request(false);
    } catch (const std::logic_error&) {
        threw = true;
    }
    check(threw, "request after stop must throw std::logic_error");
}
void test_presentation_helpers() {
    IpConnectionDetails details;
    details.city = "San Jose";
    details.region = "California";
    details.country = "United States";
    check(connection_location_text(details) == L"San Jose, California, United States",
          "location text must join city, region, and country");

    details.city = "Singapore";
    details.region = "Singapore";
    details.country = "Singapore";
    check(connection_location_text(details) == L"Singapore",
          "case-insensitive duplicate location parts must be collapsed");

    details.city.clear();
    details.region = "  Bavaria  ";
    details.country = "Germany";
    check(connection_location_text(details) == L"Bavaria, Germany",
          "empty city must be skipped and whitespace trimmed");

    details = IpConnectionDetails{};
    check(connection_location_text(details).empty(), "no geo fields must yield empty location");
    check(connection_network_text(details).empty(), "no ISP/org fields must yield empty network");

    details.org = "Example Org";
    check(connection_network_text(details) == L"Example Org",
          "network text must fall back to organization");
    details.isp = "Example ISP";
    check(connection_network_text(details) == L"Example ISP",
          "network text must prefer the ISP name");

    ConnectionLookupResult result;
    result.ipv4.family = IpFamily::Ipv4;
    result.ipv4.state = IpInfoState::Unavailable;
    result.ipv6.family = IpFamily::Ipv6;
    result.ipv6.state = IpInfoState::Ready;
    result.ipv6.ip = "2001:db8::1";
    result.ipv6.city = "Paris";
    result.ipv6.country = "France";
    result.ipv6.country_code = "FR";
    result.ipv6.isp = "ISP6";
    const IpConnectionDetails* source = connection_geo_source(result);
    check(source == &result.ipv6, "geo source must fall back to IPv6 when IPv4 is unavailable");

    result.ipv4.state = IpInfoState::Ready;
    result.ipv4.ip = "203.0.113.10";
    result.ipv4.city = "San Jose";
    result.ipv4.isp = "Example ISP";
    source = connection_geo_source(result);
    check(source == &result.ipv4, "geo source must prefer IPv4 when both families have data");

    result = ConnectionLookupResult{};
    result.ipv4.state = IpInfoState::Failed;
    result.ipv6.state = IpInfoState::Unavailable;
    check(connection_geo_source(result) == nullptr,
          "geo source must be null when no family has a public address");
}
}  // namespace

int main() {
    try {
        test_ip_validation_and_country_codes();
        test_public_ip_parser();
        test_ipwhois_parser();
        test_provider_dual_stack();
        test_provider_ipv4_only();
        test_provider_ipv6_only();
        test_provider_malformed_and_partial();
        test_provider_timeout_retry_and_rate_limit();
        test_controller_async_cache_and_refresh();
        test_controller_failure_not_cached_and_coalesced();
        test_controller_latest_wins();
        test_controller_stop_unblocks_waiter();
        test_presentation_helpers();
    } catch (const std::exception& exception) {
        std::cerr << "connection info test failed: " << exception.what() << '\n';
        return 1;
    }
    std::cout << "connection info tests passed\n";
    return 0;
}
