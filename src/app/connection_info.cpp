#include "mnm/app/connection_info.hpp"

#include "mnm/core/target.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace mnm {
namespace {
constexpr std::size_t kMaxJsonBytes = 256u * 1024u;
constexpr int kMaxJsonDepth = 32;
constexpr std::size_t kMaxErrorMessageBytes = 120;

bool is_ascii_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

std::string trim_ascii(std::string_view text) {
    std::size_t first = 0;
    while (first < text.size() && is_ascii_space(text[first])) ++first;
    std::size_t last = text.size();
    while (last > first && is_ascii_space(text[last - 1])) --last;
    return std::string(text.substr(first, last - first));
}

char lower_ascii_char(char c) noexcept {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

std::string lower_ascii(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) out.push_back(lower_ascii_char(c));
    return out;
}

std::string sanitize_message(std::string_view text) {
    std::string out;
    out.reserve(std::min<std::size_t>(text.size(), kMaxErrorMessageBytes));
    bool previous_space = true;
    for (const char c : text) {
        const unsigned char byte = static_cast<unsigned char>(c);
        if (is_ascii_space(c)) {
            if (!previous_space && out.size() < kMaxErrorMessageBytes) out.push_back(' ');
            previous_space = true;
            continue;
        }
        if (byte < 0x20 || byte == 0x7F) continue;
        if (out.size() >= kMaxErrorMessageBytes) break;
        out.push_back(c);
        previous_space = false;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

bool is_hex_digit(char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

int hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return c - 'A' + 10;
}

void append_utf8(std::string& out, std::uint32_t codepoint) {
    if (codepoint <= 0x7Fu) {
        out.push_back(static_cast<char>(codepoint));
    } else if (codepoint <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (codepoint >> 6)));
        out.push_back(static_cast<char>(0x80u | (codepoint & 0x3Fu)));
    } else if (codepoint <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (codepoint >> 12)));
        out.push_back(static_cast<char>(0x80u | ((codepoint >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (codepoint & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (codepoint >> 18)));
        out.push_back(static_cast<char>(0x80u | ((codepoint >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((codepoint >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (codepoint & 0x3Fu)));
    }
}

struct JsonValue {
    enum class Type { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    bool boolean = false;
    std::string string;
    std::map<std::string, JsonValue, std::less<>> object;
};

class JsonParser final {
public:
    explicit JsonParser(std::string_view input) : input_(input) {}

    bool parse_object(JsonValue& out) {
        if (input_.size() >= 3 && static_cast<unsigned char>(input_[0]) == 0xEF &&
            static_cast<unsigned char>(input_[1]) == 0xBB &&
            static_cast<unsigned char>(input_[2]) == 0xBF) {
            pos_ = 3;
        }
        skip_ws();
        if (pos_ >= input_.size() || input_[pos_] != '{') return false;
        if (!parse_object_body(0, out)) return false;
        skip_ws();
        return pos_ == input_.size() && out.type == JsonValue::Type::Object;
    }

private:
    void skip_ws() noexcept {
        while (pos_ < input_.size() && is_ascii_space(input_[pos_])) ++pos_;
    }

    bool consume(char expected) noexcept {
        if (pos_ >= input_.size() || input_[pos_] != expected) return false;
        ++pos_;
        return true;
    }

    bool consume_literal(std::string_view literal) noexcept {
        if (input_.substr(pos_, literal.size()) != literal) return false;
        pos_ += literal.size();
        return true;
    }

    bool parse_hex_quad(std::uint32_t& value) noexcept {
        if (pos_ + 4 > input_.size()) return false;
        value = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = input_[pos_ + static_cast<std::size_t>(i)];
            if (!is_hex_digit(c)) return false;
            value = (value << 4) | static_cast<std::uint32_t>(hex_value(c));
        }
        pos_ += 4;
        return true;
    }

    bool parse_string(std::string& out) {
        if (pos_ >= input_.size() || input_[pos_] != '"') return false;
        ++pos_;
        out.clear();
        while (pos_ < input_.size()) {
            const char c = input_[pos_++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return false;
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (pos_ >= input_.size()) return false;
            const char escape = input_[pos_++];
            switch (escape) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': {
                std::uint32_t first = 0;
                if (!parse_hex_quad(first)) return false;
                if (first >= 0xD800u && first <= 0xDBFFu) {
                    if (pos_ + 2 > input_.size() || input_[pos_] != '\\' ||
                        input_[pos_ + 1] != 'u') {
                        return false;
                    }
                    pos_ += 2;
                    std::uint32_t second = 0;
                    if (!parse_hex_quad(second) || second < 0xDC00u || second > 0xDFFFu) {
                        return false;
                    }
                    first = 0x10000u + ((first - 0xD800u) << 10) + (second - 0xDC00u);
                } else if (first >= 0xDC00u && first <= 0xDFFFu) {
                    return false;
                }
                append_utf8(out, first);
                break;
            }
            default:
                return false;
            }
        }
        return false;
    }

    bool parse_number(JsonValue& out) {
        const std::size_t start = pos_;
        if (pos_ < input_.size() && input_[pos_] == '-') ++pos_;
        if (pos_ >= input_.size()) return false;
        if (input_[pos_] == '0') {
            ++pos_;
        } else if (input_[pos_] >= '1' && input_[pos_] <= '9') {
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') ++pos_;
        } else {
            return false;
        }
        if (pos_ < input_.size() && input_[pos_] == '.') {
            ++pos_;
            const std::size_t digits = pos_;
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') ++pos_;
            if (pos_ == digits) return false;
        }
        if (pos_ < input_.size() && (input_[pos_] == 'e' || input_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < input_.size() && (input_[pos_] == '+' || input_[pos_] == '-')) ++pos_;
            const std::size_t digits = pos_;
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') ++pos_;
            if (pos_ == digits) return false;
        }
        out = JsonValue{};
        out.type = JsonValue::Type::Number;
        out.string.assign(input_.substr(start, pos_ - start));
        return true;
    }

    bool parse_array(int depth) {
        if (depth > kMaxJsonDepth) return false;
        if (!consume('[')) return false;
        skip_ws();
        if (consume(']')) return true;
        for (;;) {
            JsonValue ignored;
            if (!parse_value(depth + 1, ignored)) return false;
            skip_ws();
            if (consume(']')) return true;
            if (!consume(',')) return false;
            skip_ws();
        }
    }

    bool parse_object_body(int depth, JsonValue& out) {
        if (depth > kMaxJsonDepth) return false;
        if (!consume('{')) return false;
        out = JsonValue{};
        out.type = JsonValue::Type::Object;
        skip_ws();
        if (consume('}')) return true;
        for (;;) {
            std::string key;
            if (!parse_string(key)) return false;
            skip_ws();
            if (!consume(':')) return false;
            skip_ws();
            JsonValue value;
            if (!parse_value(depth + 1, value)) return false;
            out.object.insert_or_assign(std::move(key), std::move(value));
            skip_ws();
            if (consume('}')) return true;
            if (!consume(',')) return false;
            skip_ws();
        }
    }

    bool parse_value(int depth, JsonValue& out) {
        if (depth > kMaxJsonDepth) return false;
        skip_ws();
        if (pos_ >= input_.size()) return false;
        const char c = input_[pos_];
        if (c == '{') return parse_object_body(depth, out);
        if (c == '[') {
            if (!parse_array(depth)) return false;
            out = JsonValue{};
            out.type = JsonValue::Type::Array;
            return true;
        }
        if (c == '"') {
            out = JsonValue{};
            out.type = JsonValue::Type::String;
            return parse_string(out.string);
        }
        if (c == 't') {
            if (!consume_literal("true")) return false;
            out = JsonValue{};
            out.type = JsonValue::Type::Bool;
            out.boolean = true;
            return true;
        }
        if (c == 'f') {
            if (!consume_literal("false")) return false;
            out = JsonValue{};
            out.type = JsonValue::Type::Bool;
            out.boolean = false;
            return true;
        }
        if (c == 'n') {
            if (!consume_literal("null")) return false;
            out = JsonValue{};
            out.type = JsonValue::Type::Null;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) return parse_number(out);
        return false;
    }

    std::string_view input_;
    std::size_t pos_ = 0;
};

const JsonValue* object_member(const JsonValue& object, std::string_view key) {
    if (object.type != JsonValue::Type::Object) return nullptr;
    const auto it = object.object.find(key);
    return it == object.object.end() ? nullptr : &it->second;
}

std::string string_member(const JsonValue& object, std::string_view key) {
    const JsonValue* value = object_member(object, key);
    if (!value || value->type != JsonValue::Type::String) return {};
    return value->string;
}

const JsonValue* object_member_value(const JsonValue& object, std::string_view key) {
    const JsonValue* value = object_member(object, key);
    return value && value->type == JsonValue::Type::Object ? value : nullptr;
}
}  // namespace

bool is_valid_ipv6(std::string_view text) noexcept {
    if (text.empty() || text.size() > 45) return false;
    std::string working(text);
    if (working.find('.') != std::string::npos) {
        const std::size_t colon = working.rfind(':');
        if (colon == std::string::npos) return false;
        const std::string tail = working.substr(colon + 1);
        if (!is_valid_ipv4(tail)) return false;
        working = working.substr(0, colon) + ":0:0";
    }
    std::size_t pos = 0;
    if (working[0] == ':') {
        if (working.size() < 2 || working[1] != ':') return false;
        pos = 2;
    }
    bool seen_double = working.size() >= 2 && working[0] == ':' && working[1] == ':';
    int groups = 0;
    while (pos < working.size()) {
        const std::size_t start = pos;
        while (pos < working.size() && working[pos] != ':') {
            if (!is_hex_digit(working[pos])) return false;
            ++pos;
        }
        const std::size_t length = pos - start;
        if (length == 0 || length > 4) return false;
        ++groups;
        if (groups > 8) return false;
        if (pos == working.size()) break;
        ++pos;  // consume ':'
        if (pos < working.size() && working[pos] == ':') {
            if (seen_double) return false;
            seen_double = true;
            ++pos;
        } else if (pos == working.size()) {
            return false;  // trailing single colon
        }
    }
    return seen_double ? groups < 8 : groups == 8;
}

std::string normalize_country_code(std::string_view text) {
    const std::string trimmed = trim_ascii(text);
    if (trimmed.size() != 2) return {};
    const auto upper = [](char c) {
        return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
    };
    const char first = upper(trimmed[0]);
    const char second = upper(trimmed[1]);
    const auto alpha = [](char c) { return c >= 'A' && c <= 'Z'; };
    if (!alpha(first) || !alpha(second)) return {};
    return std::string{first, second};
}

std::optional<std::string> parse_public_ip_response(IpFamily family,
                                                    std::string_view body) {
    const std::string text = trim_ascii(body);
    if (text.empty() || text.size() > 64) return std::nullopt;
    if (family == IpFamily::Ipv4) {
        if (!is_valid_ipv4(text)) return std::nullopt;
    } else if (!is_valid_ipv6(text)) {
        return std::nullopt;
    }
    return text;
}

GeoLookupResult parse_ipwhois_response(std::string_view body) {
    GeoLookupResult result;
    if (body.size() > kMaxJsonBytes) {
        result.error = "Geolocation response is too large.";
        return result;
    }
    JsonValue root;
    JsonParser parser(body);
    if (!parser.parse_object(root)) {
        result.error = "Invalid response from the geolocation provider.";
        return result;
    }
    const JsonValue* success = object_member(root, "success");
    if (!success || success->type != JsonValue::Type::Bool) {
        result.error = "Geolocation response is missing its status.";
        return result;
    }
    if (!success->boolean) {
        const std::string message = string_member(root, "message");
        result.rate_limited = lower_ascii(message).find("rate limit") != std::string::npos;
        const std::string clean = sanitize_message(message);
        result.error = clean.empty() ? "The geolocation provider could not resolve this address."
                                     : clean;
        return result;
    }

    const std::string type = string_member(root, "type");
    if (type == "IPv4") {
        result.family = IpFamily::Ipv4;
    } else if (type == "IPv6") {
        result.family = IpFamily::Ipv6;
    } else {
        result.error = "Geolocation response has an unknown IP version.";
        return result;
    }
    const std::string ip = string_member(root, "ip");
    const bool ip_ok = result.family == IpFamily::Ipv4 ? is_valid_ipv4(ip) : is_valid_ipv6(ip);
    if (!ip_ok) {
        result.error = "Geolocation response has an invalid IP address.";
        return result;
    }

    result.ip = ip;
    result.country_code = normalize_country_code(string_member(root, "country_code"));
    result.country = string_member(root, "country");
    result.region = string_member(root, "region");
    result.city = string_member(root, "city");
    if (const JsonValue* connection = object_member_value(root, "connection")) {
        result.isp = string_member(*connection, "isp");
        result.org = string_member(*connection, "org");
    }
    result.ok = true;
    return result;
}

namespace {
std::wstring widen_utf8(std::string_view text) {
    if (text.empty()) return {};
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                           nullptr, 0);
    if (length <= 0) return {};
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), length);
    return result;
}
}  // namespace

std::wstring connection_location_text(const IpConnectionDetails& details) {
    std::vector<std::string> parts;
    const auto add = [&parts](const std::string& value) {
        const std::string clean = trim_ascii(value);
        if (clean.empty()) return;
        const std::string folded = lower_ascii(clean);
        for (const auto& existing : parts) {
            if (lower_ascii(existing) == folded) return;
        }
        parts.push_back(clean);
    };
    add(details.city);
    add(details.region);
    add(details.country);
    std::wstring result;
    for (const auto& part : parts) {
        if (!result.empty()) result += L", ";
        result += widen_utf8(part);
    }
    return result;
}

std::wstring connection_network_text(const IpConnectionDetails& details) {
    if (!details.isp.empty()) return widen_utf8(details.isp);
    if (!details.org.empty()) return widen_utf8(details.org);
    return {};
}

const IpConnectionDetails* connection_geo_source(const ConnectionLookupResult& result) {
    const IpConnectionDetails* candidates[2] = {&result.ipv4, &result.ipv6};
    for (const IpConnectionDetails* details : candidates) {
        if (details->state == IpInfoState::Ready &&
            (!connection_location_text(*details).empty() ||
             !connection_network_text(*details).empty())) {
            return details;
        }
    }
    for (const IpConnectionDetails* details : candidates) {
        if (details->state == IpInfoState::Ready && !details->country_code.empty()) return details;
    }
    for (const IpConnectionDetails* details : candidates) {
        if (details->state == IpInfoState::Ready) return details;
    }
    return nullptr;
}

IpWhoIsConnectionProvider::IpWhoIsConnectionProvider(std::shared_ptr<HttpClient> client,
                                                     IpWhoIsProviderConfig config)
    : client_(std::move(client)), config_(std::move(config)) {
    if (!client_) throw std::invalid_argument("connection lookup requires an HTTP client");
    if (config_.request_timeout.count() <= 0) {
        config_.request_timeout = std::chrono::milliseconds{4000};
    }
    if (config_.retry_backoff.count() < 0) config_.retry_backoff = std::chrono::milliseconds{0};
    if (config_.max_attempts < 1) config_.max_attempts = 1;
    if (!config_.sleep) {
        config_.sleep = [](std::chrono::milliseconds delay) {
            if (delay.count() > 0) std::this_thread::sleep_for(delay);
        };
    }
}

IpWhoIsConnectionProvider::FetchOutcome IpWhoIsConnectionProvider::fetch(
    const std::string& url, bool retry_network_errors) {
    FetchOutcome outcome;
    for (int attempt = 0; attempt < config_.max_attempts; ++attempt) {
        HttpGetResponse response = client_->get(url, config_.request_timeout);
        outcome = FetchOutcome{};
        bool retryable = false;
        if (response.network_error) {
            outcome.network_error = true;
            outcome.timed_out = response.timed_out;
            outcome.error = response.timed_out
                                ? "Lookup timed out."
                                : "Could not reach the public IP lookup service.";
            retryable = retry_network_errors && !response.timed_out;
        } else if (response.status_code == 429) {
            outcome.rate_limited = true;
            outcome.retry_after = response.retry_after;
            if (response.retry_after.count() > 0) {
                const long long seconds =
                    std::clamp<long long>(response.retry_after.count(), 1, 86400);
                outcome.error = "Rate limit reached; try again in " +
                                std::to_string(seconds) + " s.";
            } else {
                outcome.error = "Rate limit reached; try again later.";
            }
        } else if (response.status_code >= 200 && response.status_code < 300) {
            outcome.ok = true;
            outcome.body = std::move(response.body);
            return outcome;
        } else if (response.status_code >= 500) {
            outcome.error = "Lookup service temporarily unavailable (HTTP " +
                            std::to_string(response.status_code) + ").";
            retryable = true;
        } else {
            outcome.error = "Lookup service rejected the request (HTTP " +
                            std::to_string(response.status_code) + ").";
        }
        if (!retryable || attempt + 1 >= config_.max_attempts) break;
        config_.sleep(config_.retry_backoff);
    }
    return outcome;
}

ConnectionLookupResult IpWhoIsConnectionProvider::lookup() {
    ConnectionLookupResult result;
    result.ipv4.family = IpFamily::Ipv4;
    result.ipv6.family = IpFamily::Ipv6;

    struct Discovery {
        bool network_failure = false;
        bool timed_out = false;
        bool rate_limited = false;
        std::string error;
        std::chrono::seconds retry_after{0};
    };
    Discovery v4_info;
    Discovery v6_info;

    const auto discover = [&](IpFamily family, const std::string& url,
                              IpConnectionDetails& details, Discovery& info) {
        details = IpConnectionDetails{};
        details.family = family;
        const FetchOutcome response = fetch(url, false);
        if (!response.ok) {
            info.network_failure = response.network_error;
            info.timed_out = response.timed_out;
            info.rate_limited = response.rate_limited;
            info.retry_after = response.retry_after;
            info.error = response.error;
            details.error = response.error;
            details.state = response.network_error ? IpInfoState::Unavailable
                                                   : IpInfoState::Failed;
            return;
        }
        const auto ip = parse_public_ip_response(family, response.body);
        if (!ip) {
            details.error = "Invalid response from the public IP service.";
            info.error = details.error;
            details.state = IpInfoState::Failed;
            return;
        }
        details.state = IpInfoState::Ready;
        details.ip = *ip;
    };

    discover(IpFamily::Ipv4, config_.ipv4_discovery_url, result.ipv4, v4_info);
    discover(IpFamily::Ipv6, config_.ipv6_discovery_url, result.ipv6, v6_info);

    if (result.ipv4.state != IpInfoState::Ready && result.ipv6.state != IpInfoState::Ready) {
        result.ok = false;
        result.ipv4.state = IpInfoState::Failed;
        result.ipv6.state = IpInfoState::Failed;
        if (v4_info.rate_limited || v6_info.rate_limited) {
            result.retry_after = std::max(v4_info.retry_after, v6_info.retry_after);
            const std::string& error = v4_info.rate_limited ? v4_info.error : v6_info.error;
            result.error = error.empty() ? "The public IP lookup service is rate limited."
                                         : error;
        } else if (v4_info.timed_out && v6_info.timed_out) {
            result.error = "Lookup timed out. Check your connection and try again.";
        } else {
            const std::string& error = !v4_info.error.empty() ? v4_info.error : v6_info.error;
            result.error = error.empty()
                               ? "Could not retrieve public IP information. Check your connection and try again."
                               : error;
        }
        result.ipv4.error = result.error;
        result.ipv6.error = result.error;
        return result;
    }

    result.ok = true;
    const auto resolve_geo = [&](IpConnectionDetails& details) {
        if (details.state != IpInfoState::Ready) return;
        const FetchOutcome response = fetch(config_.geo_base_url + details.ip);
        if (!response.ok) {
            details.geo_error = response.error;
            return;
        }
        GeoLookupResult parsed = parse_ipwhois_response(response.body);
        if (!parsed.ok) {
            details.geo_error = parsed.error.empty()
                                    ? "The geolocation provider could not resolve this address."
                                    : parsed.error;
            return;
        }
        if (parsed.family != details.family) {
            details.geo_error = "The geolocation provider returned a different IP version.";
            return;
        }
        if (lower_ascii(parsed.ip) != lower_ascii(details.ip)) {
            details.geo_error = "The geolocation provider returned a different IP address.";
            return;
        }
        details.country_code = std::move(parsed.country_code);
        details.country = std::move(parsed.country);
        details.region = std::move(parsed.region);
        details.city = std::move(parsed.city);
        details.isp = std::move(parsed.isp);
        details.org = std::move(parsed.org);
        details.geo_error.clear();
    };
    resolve_geo(result.ipv4);
    resolve_geo(result.ipv6);
    return result;
}
}  // namespace mnm
