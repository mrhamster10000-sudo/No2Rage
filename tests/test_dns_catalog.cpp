// Standalone test executable for the DNS address helpers, the JSON helpers and
// the DNS catalog. No network access, no Windows DNS/registry changes and no
// GUI. Returns 0 when every check passes and 1 after printing the first failure.
#include <cstdint>  // required by mnm/app/dns_catalog.hpp

#include "mnm/app/dns_address.hpp"
#include "mnm/app/dns_catalog.hpp"
#include "mnm/app/json_lite.hpp"
#include "../src/ui/win32/dns_view_state.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace mnm {
namespace fs = std::filesystem;

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

namespace {
std::atomic<int> scratch_sequence{0};

// Scratch directory for the persistence tests. Created inside the system
// temporary directory when one is available, otherwise beside the working
// directory; always removed on scope exit.
struct ScratchDir {
    fs::path path;

    ScratchDir() {
        std::error_code ec;
        fs::path base = fs::temp_directory_path(ec);
        if (ec || base.empty()) base = fs::path(".");
        const std::string name =
            "mnm-dns-catalog-tests-" + std::to_string(scratch_sequence.fetch_add(1)) + "-" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        path = base / name;
        const bool created = fs::create_directory(path, ec);
        check(created && !ec, "cannot create the scratch directory for the DNS catalog tests");
    }

    ~ScratchDir() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

void write_bytes(const fs::path& file, std::string_view content) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    check(static_cast<bool>(out), "cannot open a test file for writing");
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    check(static_cast<bool>(out), "cannot write a test file");
}

std::string read_bytes(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    check(static_cast<bool>(in), "cannot open a test file for reading");
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    check(size >= 0, "cannot size a test file");
    in.seekg(0, std::ios::beg);
    std::string result(static_cast<std::size_t>(size), '\0');
    if (!result.empty()) {
        in.read(result.data(), static_cast<std::streamsize>(result.size()));
        check(static_cast<bool>(in), "cannot read a test file");
    }
    return result;
}

bool contains(std::string_view haystack, std::string_view needle) {
    return haystack.find(needle) != std::string_view::npos;
}

// Builds a byte string from lowercase hex so non-ASCII seed names can be
// asserted byte for byte without depending on this source file's encoding.
std::string hex_bytes(std::string_view hex) {
    check(hex.size() % 2 == 0, "hex helper expects an even number of digits");
    std::string out;
    out.reserve(hex.size() / 2);
    auto value = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        const int high = value(hex[i]);
        const int low = value(hex[i + 1]);
        check(high >= 0 && low >= 0, "hex helper received a non-hex digit");
        out.push_back(static_cast<char>((high << 4) | low));
    }
    return out;
}

fs::path locate_seed_file() {
    std::error_code ec;
    std::vector<fs::path> candidates;
    candidates.push_back(fs::path(__FILE__).parent_path() / ".." / "mobin-dns-catalog-seed.json");
    candidates.push_back(fs::path("mobin-dns-catalog-seed.json"));
    candidates.push_back(fs::path("..") / "mobin-dns-catalog-seed.json");
    candidates.push_back(fs::path("..") / ".." / "mobin-dns-catalog-seed.json");
    candidates.push_back(fs::path("..") / ".." / ".." / "mobin-dns-catalog-seed.json");
    candidates.push_back(fs::path("..") / ".." / ".." / ".." / "mobin-dns-catalog-seed.json");
    for (const fs::path& candidate : candidates) {
        if (fs::is_regular_file(candidate, ec) && !ec) return candidate;
    }
    throw std::runtime_error("cannot locate mobin-dns-catalog-seed.json next to the sources");
}

const DnsCatalogEntry* find_by_id(const std::vector<DnsCatalogEntry>& entries, std::string_view id) {
    for (const DnsCatalogEntry& entry : entries) {
        if (entry.id == id) return &entry;
    }
    return nullptr;
}

// ---- json_lite -------------------------------------------------------------
void test_json_lite() {
    std::string error;
    const std::optional<json::Value> root =
        json::parse("{\"a\":1,\"b\":[true,false,null,\"x\"],\"c\":{\"d\":-2.5e2}}", &error);
    check(root.has_value() && error.empty(), "valid JSON must parse without an error");
    check(root->type == json::Value::Type::Object, "root must be an object");
    check(root->number_or("a", -1.0) == 1.0, "number member mismatch");
    const json::Value* array = root->find("b");
    check(array != nullptr && array->type == json::Value::Type::Array && array->array.size() == 4,
          "array member mismatch");
    check(array->array[0].type == json::Value::Type::Bool && array->array[0].boolean,
          "boolean member mismatch");
    check(array->array[2].type == json::Value::Type::Null, "null member mismatch");
    check(array->array[3].type == json::Value::Type::String && array->array[3].string == "x",
          "string member mismatch");
    const json::Value* nested = root->find("c");
    check(nested != nullptr && nested->number_or("d", 0.0) == -250.0, "nested number mismatch");
    check(root->string_or("missing", "fallback") == "fallback", "string_or fallback mismatch");
    check(root->bool_or("missing", true), "bool_or fallback mismatch");
    check(!root->has("missing") && root->has("a"), "has() mismatch");

    // An optional UTF-8 BOM is accepted.
    const std::string with_bom = "\xEF\xBB\xBF{\"a\":1}";
    check(json::parse(with_bom, &error).has_value(), "a UTF-8 BOM must be skipped");

    // Strictness: trailing garbage, empty input and malformed numbers are rejected.
    check(!json::parse("{} trailing", &error).has_value() && !error.empty(),
          "trailing garbage must be rejected");
    check(!json::parse("", &error).has_value() && !error.empty(), "empty input must be rejected");
    check(!json::parse("   ", &error).has_value() && !error.empty(),
          "whitespace-only input must be rejected");
    check(!json::parse("nan", &error).has_value(), "nan must be rejected");
    check(!json::parse("inf", &error).has_value(), "inf must be rejected");
    check(!json::parse("1e999", &error).has_value(), "non-finite numbers must be rejected");
    check(!json::parse("01", &error).has_value(), "leading zeroes must be rejected");
    check(!json::parse("+1", &error).has_value(), "a leading plus must be rejected");
    check(!json::parse(".5", &error).has_value(), "a leading dot must be rejected");
    check(!json::parse("1.", &error).has_value(), "a trailing dot must be rejected");
    check(!json::parse("1e", &error).has_value(), "an empty exponent must be rejected");
    check(!json::parse("[1,]", &error).has_value(), "a trailing comma must be rejected");
    check(!json::parse("{\"a\":1,}", &error).has_value(), "a trailing comma must be rejected");
    check(!json::parse("{\"a\":}", &error).has_value(), "a missing value must be rejected");
    check(!json::parse("'x'", &error).has_value(), "single quotes must be rejected");
    check(!json::parse("nul", &error).has_value(), "a truncated literal must be rejected");

    // Strings: escapes, surrogate pairs and rejected control characters.
    const std::optional<json::Value> escaped =
        json::parse("{\"s\":\"a\\\"b\\\\c\\/d\\b\\f\\n\\r\\t\\u0041\\ud83d\\ude00\"}", &error);
    check(escaped.has_value(), "valid escapes must parse");
    const json::Value* escaped_value = escaped->find("s");
    check(escaped_value != nullptr && escaped_value->string == "a\"b\\c/d\b\f\n\r\tA\xF0\x9F\x98\x80",
          "escape decoding mismatch");
    check(!json::parse("{\"s\":\"\x01\"}", &error).has_value(),
          "a raw control character in a string must be rejected");
    check(!json::parse("{\"s\":\"\\ud83d\"}", &error).has_value(),
          "an unpaired high surrogate must be rejected");
    check(!json::parse("{\"s\":\"\\ude00\"}", &error).has_value(),
          "an unpaired low surrogate must be rejected");
    check(!json::parse("{\"s\":\"\\ud83d\\u0041\"}", &error).has_value(),
          "a high surrogate must be followed by a low surrogate");
    check(!json::parse("{\"s\":\"\\q\"}", &error).has_value(), "an unknown escape must be rejected");
    check(!json::parse("{\"s\":\"\\u00\"}", &error).has_value(), "a short \\u escape must be rejected");

    // Duplicate keys keep the first value.
    const std::optional<json::Value> duplicate = json::parse("{\"a\":1,\"a\":2}", &error);
    check(duplicate.has_value() && duplicate->number_or("a", -1.0) == 1.0,
          "duplicate keys must keep the first value");
    check(!json::parse("{\"a\":1,\"a\":}", &error).has_value(),
          "a duplicate key must not hide a malformed value");

    // Nesting depth is limited to 32 containers.
    std::string deep_ok(32, '[');
    deep_ok += std::string(32, ']');
    check(json::parse(deep_ok, &error).has_value(), "32 nested containers must be accepted");
    std::string deep_too_much(33, '[');
    deep_too_much += std::string(33, ']');
    check(!json::parse(deep_too_much, &error).has_value(), "33 nested containers must be rejected");

    // Input size is limited to 4 MiB.
    const std::string too_large = std::string(4u * 1024u * 1024u + 1u, ' ');
    check(!json::parse(too_large, &error).has_value() && !error.empty(),
          "input larger than 4 MiB must be rejected");

    // Writer: compact, pretty, escaping and round-trip.
    json::Value object = json::make_object();
    json::set(object, "name", json::make_string(std::string("a\"b\\c\n\x01") + "\xD9\x87"));
    json::set(object, "count", json::make_number(84.0));
    json::set(object, "ratio", json::make_number(0.5));
    json::set(object, "flag", json::make_bool(true));
    json::set(object, "nothing", json::make_null());
    json::Value array_value = json::make_array();
    array_value.array.push_back(json::make_number(1.0));
    array_value.array.push_back(json::make_string("two"));
    json::set(object, "items", std::move(array_value));

    const std::string compact = json::stringify(object);
    check(compact.find(' ') == std::string::npos && compact.find('\n') == std::string::npos,
          "compact output must not contain spaces or newlines");
    check(contains(compact, "\"count\":84") && contains(compact, "\"ratio\":0.5"),
          "numbers must be written in a compact readable form");
    check(contains(compact, "\"nothing\":null"), "null must be written as null");
    const std::optional<json::Value> reparsed = json::parse(compact, &error);
    check(reparsed.has_value(), "compact output must parse again");
    const json::Value* name = reparsed->find("name");
    check(name != nullptr && name->string == "a\"b\\c\n\x01\xD9\x87", "string escaping must round-trip");

    const std::string pretty = json::stringify(object, 2);
    check(contains(pretty, "\n  \"name\": "), "pretty output must indent members");
    const std::optional<json::Value> reparsed_pretty = json::parse(pretty, &error);
    check(reparsed_pretty.has_value(), "pretty output must parse again");
    check(json::stringify(json::make_array(), 2) == "[]", "empty arrays stay compact");
    check(json::stringify(json::make_object(), 2) == "{}", "empty objects stay compact");
    check(json::stringify(json::make_number(0.0)) == "0", "zero must be written as 0");

    json::Value target = json::make_object();
    json::set(target, "k", json::make_number(1.0));
    json::set(target, "k", json::make_number(2.0));
    check(target.object.size() == 1 && target.number_or("k", -1.0) == 2.0,
          "set() must replace an existing key");
    json::Value scalar = json::make_number(3.0);
    json::set(scalar, "k", json::make_number(4.0));
    check(scalar.type == json::Value::Type::Object && scalar.number_or("k", -1.0) == 4.0,
          "set() must turn a non-object into an object");
}

// ---- dns_address -----------------------------------------------------------
void test_dns_address_validation() {
    // IPv4
    for (const char* valid : {"0.0.0.0", "1.1.1.1", "255.255.255.255", "192.168.0.1", "10.0.0.1",
                              "100.64.0.1", "127.0.0.1", "169.254.1.1", "192.0.2.1", "198.18.0.1",
                              "224.0.0.1", "240.0.0.1"}) {
        check(is_valid_dns_address(DnsProtocol::Ipv4, valid), "valid IPv4 address was rejected");
    }
    for (const char* invalid : {"", "1.1.1", "1.1.1.1.1", "256.1.1.1", "01.1.1.1", "1.1.1.01",
                                "1.1.1.1 ", " 1.1.1.1", "1.1.1.1\n", "1.1.1.-1", "1..1.1", "a.b.c.d",
                                "1.1.1.1:53", "1.1.1.1/24", "1.1.1.+1", "1.1.1.256", "1.1.1.",
                                ".1.1.1", "1.1.1.1 ", "1.1.1.1\t"}) {
        check(!is_valid_dns_address(DnsProtocol::Ipv4, invalid), "invalid IPv4 address was accepted");
    }

    // IPv6
    for (const char* valid : {"::", "::1", "2001:db8::1", "2001:0db8:0000:0000:0000:0000:0000:0001",
                              "2001:DB8::1", "fe80::1", "fc00::1", "ff02::1", "::ffff:192.0.2.1",
                              "1:2:3:4:5:6:7:8", "1:2:3:4:5:6:7::", "2001:67c:28a4::",
                              "2620:0:ccc::2", "2002:d596:2a92:1:71:53::"}) {
        check(is_valid_dns_address(DnsProtocol::Ipv6, valid), "valid IPv6 address was rejected");
    }
    for (const char* invalid : {"", ":1", "1:", "1:::2", "2001::db8::1", "12345::1",
                                "1:2:3:4:5:6:7:8:9", "1:2:3:4:5:6:7:8::", "::1:2:3:4:5:6:7:8",
                                "1.2.3.4", "192.0.2.1", "2001:db8::1%eth0", "2001:db8::1%1", " ::1",
                                "::1 ", "gggg::1", "1:2:3:4:5:6:7:8:", "::ffff:256.1.1.1",
                                "::ffff:192.0.2.1:2", "1::2::3", "2001:db8::1::"}) {
        check(!is_valid_dns_address(DnsProtocol::Ipv6, invalid), "invalid IPv6 address was accepted");
    }
}

void test_dns_address_canonical() {
    check(canonical_dns_address(DnsProtocol::Ipv4, "1.1.1.1") == "1.1.1.1",
          "canonical IPv4 mismatch");
    check(canonical_dns_address(DnsProtocol::Ipv4, "01.1.1.1").empty(),
          "invalid IPv4 must not canonicalize");
    check(canonical_dns_address(DnsProtocol::Ipv4, "1.1.1.1 ").empty(),
          "IPv4 with whitespace must not canonicalize");
    check(canonical_dns_address(DnsProtocol::Ipv6, "2001:0db8:0:0:0:0:0:1") == "2001:db8::1",
          "RFC 5952 compression mismatch");
    check(canonical_dns_address(DnsProtocol::Ipv6, "2001:0DB8:0000:0000:0000:0000:0000:0001") ==
              "2001:db8::1",
          "uppercase IPv6 must canonicalize to lowercase");
    check(canonical_dns_address(DnsProtocol::Ipv6, "::ffff:192.0.2.1") == "::ffff:c000:201",
          "embedded IPv4 must canonicalize to pure hex");
    check(canonical_dns_address(DnsProtocol::Ipv6, "0:0:0:0:0:0:0:0") == "::",
          "all-zero IPv6 must canonicalize to ::");
    check(canonical_dns_address(DnsProtocol::Ipv6, "::1") == "::1", "::1 must stay ::1");
    check(canonical_dns_address(DnsProtocol::Ipv6, "1:0:0:1:0:0:1:1") == "1::1:0:0:1:1",
          "the leftmost longest zero run must be compressed");
    check(canonical_dns_address(DnsProtocol::Ipv6, "1:2:3:4:5:6:7:8") == "1:2:3:4:5:6:7:8",
          "full IPv6 must stay full");
    check(canonical_dns_address(DnsProtocol::Ipv6, "2001:::1").empty(),
          "invalid IPv6 must not canonicalize");
    check(canonical_dns_address(DnsProtocol::Ipv6, "2001:db8::1%eth0").empty(),
          "zone identifiers must not canonicalize");
    check(canonical_dns_address(DnsProtocol::Ipv6, " 2001:db8::1").empty(),
          "IPv6 with leading whitespace must not canonicalize");
}

void test_dns_address_classification() {
    const DnsAddressAssessment global_v4 = assess_dns_address(DnsProtocol::Ipv4, "1.1.1.1");
    check(global_v4.classification == DnsAddressClass::Global && global_v4.is_global &&
              global_v4.is_publicly_routable && !global_v4.is_private && !global_v4.is_loopback &&
              !global_v4.is_link_local && global_v4.warning.empty(),
          "1.1.1.1 must be global without a warning");
    check(dns_address_warning_text(DnsProtocol::Ipv4, "1.1.1.1").empty(),
          "global addresses must not warn");

    const DnsAddressAssessment private_v4 = assess_dns_address(DnsProtocol::Ipv4, "10.0.0.1");
    check(private_v4.classification == DnsAddressClass::Private && private_v4.is_private &&
              !private_v4.is_global && !private_v4.is_publicly_routable &&
              private_v4.warning == "Private address; may not be publicly reachable.",
          "10.0.0.1 must be private with a clear warning");
    check(assess_dns_address(DnsProtocol::Ipv4, "172.16.0.1").is_private &&
              assess_dns_address(DnsProtocol::Ipv4, "172.31.255.255").is_private &&
              !assess_dns_address(DnsProtocol::Ipv4, "172.32.0.1").is_private,
          "172.16.0.0/12 must be private");
    check(assess_dns_address(DnsProtocol::Ipv4, "192.168.1.1").is_private &&
              assess_dns_address(DnsProtocol::Ipv4, "100.64.0.1").is_private &&
              !assess_dns_address(DnsProtocol::Ipv4, "100.128.0.1").is_private,
          "192.168.0.0/16 and 100.64.0.0/10 must be private");

    const DnsAddressAssessment loopback = assess_dns_address(DnsProtocol::Ipv4, "127.0.0.1");
    check(loopback.classification == DnsAddressClass::Loopback && loopback.is_loopback &&
              !loopback.is_global && loopback.warning == "Loopback address; not a public DNS server.",
          "127.0.0.1 must be loopback");

    const DnsAddressAssessment link_local = assess_dns_address(DnsProtocol::Ipv4, "169.254.1.1");
    check(link_local.classification == DnsAddressClass::LinkLocal && link_local.is_link_local &&
              !link_local.is_global && link_local.warning == "Link-local address; not publicly reachable.",
          "169.254.1.1 must be link-local");

    const DnsAddressAssessment documentation = assess_dns_address(DnsProtocol::Ipv4, "192.0.2.1");
    check(documentation.classification == DnsAddressClass::Documentation && !documentation.is_global &&
              documentation.warning ==
                  "Documentation/reserved address; do not assume it is publicly reachable.",
          "192.0.2.1 must be documentation");
    check(assess_dns_address(DnsProtocol::Ipv4, "198.51.100.1").classification ==
                  DnsAddressClass::Documentation &&
              assess_dns_address(DnsProtocol::Ipv4, "203.0.113.1").classification ==
                  DnsAddressClass::Documentation,
          "TEST-NET ranges must be documentation");
    check(!assess_dns_address(DnsProtocol::Ipv4, "198.18.0.1").is_global &&
              assess_dns_address(DnsProtocol::Ipv4, "198.18.0.1").classification ==
                  DnsAddressClass::Reserved &&
              assess_dns_address(DnsProtocol::Ipv4, "198.20.0.1").is_global,
          "198.18.0.0/15 must be reserved for benchmarking");
    check(!assess_dns_address(DnsProtocol::Ipv4, "192.0.0.1").is_global,
          "192.0.0.0/24 must not be global");

    const DnsAddressAssessment multicast = assess_dns_address(DnsProtocol::Ipv4, "224.0.0.1");
    check(multicast.classification == DnsAddressClass::Multicast && !multicast.is_global &&
              multicast.warning == "Multicast address; not a valid unicast DNS server.",
          "224.0.0.1 must be multicast");
    check(!assess_dns_address(DnsProtocol::Ipv4, "240.0.0.1").is_global &&
              !assess_dns_address(DnsProtocol::Ipv4, "255.255.255.255").is_global,
          "240.0.0.0/4 must be reserved");

    const DnsAddressAssessment unspecified = assess_dns_address(DnsProtocol::Ipv4, "0.0.0.0");
    check(unspecified.classification == DnsAddressClass::Unspecified && !unspecified.is_global &&
              unspecified.warning ==
                  "Unspecified/reserved address; do not assume it is publicly reachable.",
          "0.0.0.0 must be unspecified");
    check(assess_dns_address(DnsProtocol::Ipv4, "0.1.2.3").classification == DnsAddressClass::Reserved,
          "0.0.0.0/8 must be reserved");

    const DnsAddressAssessment invalid_v4 = assess_dns_address(DnsProtocol::Ipv4, "999.1.1.1");
    check(invalid_v4.classification == DnsAddressClass::Unknown && !invalid_v4.is_global &&
              !invalid_v4.is_publicly_routable && invalid_v4.warning == "Invalid DNS server address.",
          "an invalid IPv4 address must classify as unknown");

    // IPv6
    check(assess_dns_address(DnsProtocol::Ipv6, "2606:4700:4700::1111").is_global &&
              assess_dns_address(DnsProtocol::Ipv6, "2001:4860:4860::8888").is_global,
          "global IPv6 addresses must be global");
    check(assess_dns_address(DnsProtocol::Ipv6, "::").classification == DnsAddressClass::Unspecified &&
              !assess_dns_address(DnsProtocol::Ipv6, "::").is_global,
          ":: must be unspecified");
    check(assess_dns_address(DnsProtocol::Ipv6, "::1").classification == DnsAddressClass::Loopback &&
              assess_dns_address(DnsProtocol::Ipv6, "::1").is_loopback,
          "::1 must be loopback");
    check(assess_dns_address(DnsProtocol::Ipv6, "fe80::1").classification == DnsAddressClass::LinkLocal &&
              assess_dns_address(DnsProtocol::Ipv6, "fe80::1").is_link_local,
          "fe80::1 must be link-local");
    check(assess_dns_address(DnsProtocol::Ipv6, "fc00::1").classification == DnsAddressClass::Private &&
              assess_dns_address(DnsProtocol::Ipv6, "fd00::1").is_private,
          "fc00::/7 must be private");
    check(assess_dns_address(DnsProtocol::Ipv6, "ff02::1").classification == DnsAddressClass::Multicast,
          "ff02::1 must be multicast");
    check(assess_dns_address(DnsProtocol::Ipv6, "2001:db8::1").classification ==
                  DnsAddressClass::Documentation &&
              !assess_dns_address(DnsProtocol::Ipv6, "2001:db8::1").is_global,
          "2001:db8::/32 must be documentation");
    const DnsAddressAssessment six_to_four =
        assess_dns_address(DnsProtocol::Ipv6, "2002:d596:2a92:1:71:53::");
    check(!six_to_four.is_global && !six_to_four.is_publicly_routable &&
              !six_to_four.warning.empty(),
          "2002::/16 must be non-global");
    check(!assess_dns_address(DnsProtocol::Ipv6, "2001::1").is_global,
          "2001::/32 must be non-global");
    check(!assess_dns_address(DnsProtocol::Ipv6, "100::1").is_global, "100::/64 must be reserved");
    check(!assess_dns_address(DnsProtocol::Ipv6, "64:ff9b::1").is_global, "64:ff9b::/96 must be non-global");
    const DnsAddressAssessment invalid_v6 = assess_dns_address(DnsProtocol::Ipv6, "2001:::1");
    check(invalid_v6.classification == DnsAddressClass::Unknown && !invalid_v6.is_global &&
              invalid_v6.warning == "Invalid DNS server address.",
          "an invalid IPv6 address must classify as unknown");
}

void test_dns_config_matches() {
    const DnsServerConfig automatic_v4{DnsProtocol::Ipv4, DnsConfigMode::Automatic, {}};
    const DnsServerConfig automatic_v4_with_servers{DnsProtocol::Ipv4, DnsConfigMode::Automatic,
                                                   {"1.1.1.1", "8.8.8.8"}};
    const DnsServerConfig automatic_v6{DnsProtocol::Ipv6, DnsConfigMode::Automatic, {"2001:db8::1"}};
    check(dns_config_matches(automatic_v4, automatic_v4_with_servers),
          "automatic configurations must match regardless of the server list");
    check(!dns_config_matches(automatic_v4, automatic_v6),
          "automatic configurations of different protocols must not match");

    const DnsServerConfig static_ab{DnsProtocol::Ipv4, DnsConfigMode::Static, {"1.1.1.1", "1.0.0.1"}};
    const DnsServerConfig static_ba{DnsProtocol::Ipv4, DnsConfigMode::Static, {"1.0.0.1", "1.1.1.1"}};
    const DnsServerConfig static_a{DnsProtocol::Ipv4, DnsConfigMode::Static, {"1.1.1.1"}};
    check(dns_config_matches(static_ab, static_ba),
          "static configurations must match order-insensitively");
    check(!dns_config_matches(static_ab, static_a), "different server counts must not match");
    check(dns_config_matches(static_a, static_a), "an identical static configuration must match");
    check(!dns_config_matches(automatic_v4, static_a),
          "automatic and static configurations must not match");
    check(!dns_config_matches(static_a, automatic_v4),
          "automatic and static configurations must not match");

    const DnsServerConfig static_v6_long{DnsProtocol::Ipv6, DnsConfigMode::Static,
                                         {"2001:0db8:0:0:0:0:0:1"}};
    const DnsServerConfig static_v6_short{DnsProtocol::Ipv6, DnsConfigMode::Static, {"2001:db8::1"}};
    check(dns_config_matches(static_v6_long, static_v6_short),
          "static IPv6 configurations must match canonically");

    const DnsServerConfig static_invalid{DnsProtocol::Ipv4, DnsConfigMode::Static, {"999.1.1.1"}};
    const DnsServerConfig static_invalid_dup{DnsProtocol::Ipv4, DnsConfigMode::Static,
                                             {"999.1.1.1", "999.1.1.1"}};
    check(!dns_config_matches(static_invalid, static_invalid_dup),
          "invalid static configurations must not match");
    const DnsServerConfig static_empty{DnsProtocol::Ipv4, DnsConfigMode::Static, {}};
    check(!dns_config_matches(static_empty, static_empty), "an empty static list must not match");
    const DnsServerConfig static_three{DnsProtocol::Ipv4, DnsConfigMode::Static,
                                       {"1.1.1.1", "1.0.0.1", "8.8.8.8"}};
    check(!dns_config_matches(static_three, static_three),
          "a static list with three servers must not match");
    const DnsServerConfig static_wrong_family{DnsProtocol::Ipv6, DnsConfigMode::Static, {"1.1.1.1"}};
    check(!dns_config_matches(static_wrong_family, static_wrong_family),
          "a static address of the wrong protocol must not match");
    const DnsServerConfig static_v6_vs_v4{DnsProtocol::Ipv6, DnsConfigMode::Static,
                                          {"2001:db8::1"}};
    check(!dns_config_matches(static_a, static_v6_vs_v4),
          "IPv4 and IPv6 static configurations must not match");
}

// ---- dns catalog seed ------------------------------------------------------
DnsCatalog import_real_seed() {
    const fs::path seed_path = locate_seed_file();
    const std::string text = read_bytes(seed_path);
    DnsCatalog catalog;
    std::string error = "stale";
    check(catalog.import_seed(text, &error) && error.empty(), "the supplied seed must import cleanly");
    return catalog;
}

void test_seed_import() {
    const DnsCatalog catalog = import_real_seed();
    const DnsCatalogSeed& seed = catalog.seed();
    check(seed.schema_version == 1, "seed schemaVersion must be 1");
    check(!seed.catalog_name.empty(), "seed catalog name must be preserved");
    check(seed.groups.size() == 3, "seed groups must be preserved");
    check(seed.groups[0].id == "default" && seed.groups[0].label == "General" &&
              seed.groups[1].id == "family" && seed.groups[1].label == "Family" &&
              seed.groups[2].id == "secure" && seed.groups[2].label == "Secure",
          "seed group ids and labels must be preserved");

    check(dns_category_from_seed_id("default") == DnsCategory::General &&
              dns_category_from_seed_id("family") == DnsCategory::Family &&
              dns_category_from_seed_id("secure") == DnsCategory::Secure &&
              !dns_category_from_seed_id("custom").has_value() &&
              !dns_category_from_seed_id("Default").has_value(),
          "seed category mapping mismatch");
    check(std::string(dns_category_name(DnsCategory::General)) == "General" &&
              std::string(dns_category_name(DnsCategory::Family)) == "Family" &&
              std::string(dns_category_name(DnsCategory::Secure)) == "Secure" &&
              std::string(dns_category_name(DnsCategory::Custom)) == "Custom",
          "category display names mismatch");

    // All 84 supplied entries are preserved, in import order.
    check(catalog.builtin_entries().size() == 84, "the seed must contain exactly 84 entries");
    const std::vector<DnsCatalogEntry> visible = catalog.visible_entries();
    check(visible.size() == 84, "no entry may be dropped during import");

    // Category and protocol counts.
    using CategoryFilter = DnsCatalog::CategoryFilter;
    using ProtocolFilter = DnsCatalog::ProtocolFilter;
    check(catalog.filtered_entries(CategoryFilter::All, ProtocolFilter::All, "").size() == 84,
          "the All filter must return every entry");
    check(catalog.filtered_entries(CategoryFilter::General, ProtocolFilter::All, "").size() == 62,
          "General must contain 62 entries");
    check(catalog.filtered_entries(CategoryFilter::Family, ProtocolFilter::All, "").size() == 14,
          "Family must contain 14 entries");
    check(catalog.filtered_entries(CategoryFilter::Secure, ProtocolFilter::All, "").size() == 8,
          "Secure must contain 8 entries");
    check(catalog.filtered_entries(CategoryFilter::Custom, ProtocolFilter::All, "").empty(),
          "the Custom filter must be empty before any custom entry is added");
    check(catalog.filtered_entries(CategoryFilter::All, ProtocolFilter::Ipv4, "").size() == 62,
          "IPv4 must contain 62 entries");
    check(catalog.filtered_entries(CategoryFilter::All, ProtocolFilter::Ipv6, "").size() == 22,
          "IPv6 must contain 22 entries");
    check(catalog.filtered_entries(CategoryFilter::General, ProtocolFilter::Ipv4, "").size() == 49,
          "General IPv4 must contain 49 entries");
    check(catalog.filtered_entries(CategoryFilter::General, ProtocolFilter::Ipv6, "").size() == 13,
          "General IPv6 must contain 13 entries");
    check(catalog.filtered_entries(CategoryFilter::Family, ProtocolFilter::Ipv4, "").size() == 8,
          "Family IPv4 must contain 8 entries");
    check(catalog.filtered_entries(CategoryFilter::Family, ProtocolFilter::Ipv6, "").size() == 6,
          "Family IPv6 must contain 6 entries");
    check(catalog.filtered_entries(CategoryFilter::Secure, ProtocolFilter::Ipv4, "").size() == 5,
          "Secure IPv4 must contain 5 entries");
    check(catalog.filtered_entries(CategoryFilter::Secure, ProtocolFilter::Ipv6, "").size() == 3,
          "Secure IPv6 must contain 3 entries");

    // Entries with a null secondary address keep an empty secondary.
    std::size_t empty_secondary = 0;
    for (const DnsCatalogEntry& entry : catalog.builtin_entries()) {
        if (entry.secondary.empty()) ++empty_secondary;
    }
    check(empty_secondary == 5, "five seed entries have no secondary address");
    const DnsCatalogEntry* puntcat = find_by_id(catalog.builtin_entries(), "v4-default-657c9ff406");
    check(puntcat != nullptr && puntcat->name == "ES - puntCAT" && puntcat->secondary.empty(),
          "a null secondary address must be imported as an empty string");

    // Every imported entry is built in and explicitly unverified.
    for (const DnsCatalogEntry& entry : catalog.builtin_entries()) {
        check(entry.built_in, "every imported entry must be marked built in");
        check(!entry.availability_verified && !entry.speed_verified && !entry.security_verified,
              "imported entries must not be marked verified");
        check(!entry.id.empty() && !entry.name.empty() && !entry.primary.empty(),
              "imported entries must keep id, name and primary address");
        check(!entry.source_flag.empty(), "sourceFlag must be preserved");
        check(!entry.source_occurrences.empty(), "sourceOccurrences must be preserved");
        check(!entry.address_metadata.empty(), "addressAssessment must be preserved");
        check(entry.category != DnsCategory::Custom, "seed entries cannot be custom entries");
    }

    // Spot checks for preserved fields.
    const DnsCatalogEntry* cloudflare = find_by_id(catalog.builtin_entries(), "v4-default-ea21a4ae3e");
    check(cloudflare != nullptr, "AU - Cloudflare must be imported");
    check(cloudflare->name == "AU - Cloudflare" && cloudflare->category == DnsCategory::General &&
              cloudflare->protocol == DnsProtocol::Ipv4 && cloudflare->primary == "1.1.1.1" &&
              cloudflare->secondary == "1.0.0.1" && cloudflare->source_flag == "True",
          "AU - Cloudflare fields must be preserved");
    check(cloudflare->source_occurrences.size() == 2 &&
              cloudflare->source_occurrences[0].file == "DnsJumper.ini" &&
              cloudflare->source_occurrences[0].section == "Ipv4_Default" &&
              cloudflare->source_occurrences[0].line == 40 &&
              cloudflare->source_occurrences[1].file == "20241114_124710_DNS_LIST.ini" &&
              cloudflare->source_occurrences[1].section == "IPv4_Default" &&
              cloudflare->source_occurrences[1].line == 15,
          "AU - Cloudflare source occurrences must be preserved");
    check(cloudflare->address_metadata.size() == 2 &&
              cloudflare->address_metadata[0].address == "1.1.1.1" &&
              cloudflare->address_metadata[0].is_global &&
              !cloudflare->address_metadata[0].is_private &&
              cloudflare->address_metadata[1].address == "1.0.0.1" &&
              cloudflare->address_metadata[1].is_global,
          "AU - Cloudflare address assessment must be preserved");

    const DnsCatalogEntry* google = find_by_id(catalog.builtin_entries(), "v4-default-ea7475eeac");
    check(google != nullptr && google->name == "US - Google Public DNS" &&
              google->primary == "8.8.8.8" && google->secondary == "8.8.4.4" &&
              google->source_occurrences.size() == 2,
          "US - Google Public DNS must be preserved");

    const DnsCatalogEntry* censurfridns = find_by_id(catalog.builtin_entries(), "v6-default-511c9c0396");
    check(censurfridns != nullptr && censurfridns->name == "DK - Censurfridns" &&
              censurfridns->protocol == DnsProtocol::Ipv6 &&
              censurfridns->primary == "2001:67c:28a4::" &&
              censurfridns->secondary == "2002:d596:2a92:1:71:53::" &&
              censurfridns->address_metadata.size() == 2 &&
              censurfridns->address_metadata[0].is_global &&
              !censurfridns->address_metadata[1].is_global &&
              censurfridns->address_metadata[1].is_private,
          "DK - Censurfridns IPv6 must be preserved including its non-global address");

    // The private entry keeps its exact UTF-8 name and both private addresses.
    const DnsCatalogEntry* private_entry = find_by_id(catalog.builtin_entries(), "v4-default-30865da1cf");
    check(private_entry != nullptr, "the private 172.29 entry must be imported");
    check(private_entry->name == hex_bytes("d987d8a7d8b3d8aa20d8a7db8cd8b1d8a7d986"),
          "the UTF-8 entry name must be preserved byte for byte");
    check(private_entry->primary == "172.29.2.100" && private_entry->secondary == "172.29.0.100",
          "the private addresses must be preserved");
    const DnsCatalogEntry* zwnj_entry = find_by_id(catalog.builtin_entries(), "v4-default-716f93d258");
    check(zwnj_entry != nullptr &&
              zwnj_entry->name == hex_bytes("d8a2d8afd8b1d8b320d8b4daa9d98620d8add8b1d981d987e2808cd8a7db8c"),
          "multi-byte UTF-8 names including U+200C must be preserved byte for byte");

    // Warnings: present for private/non-global seed addresses, absent for global ones.
    check(private_entry != nullptr && catalog.has_non_global_address(*private_entry) &&
              contains(catalog.address_warning(*private_entry), "172.29.2.100") &&
              contains(catalog.address_warning(*private_entry), "Do not assume public reachability"),
          "the 172.29 entry must warn about its private addresses");
    const DnsCatalogEntry* pubg = find_by_id(catalog.builtin_entries(), "v4-default-1dfcf4355c");
    check(pubg != nullptr && catalog.has_non_global_address(*pubg) &&
              contains(catalog.address_warning(*pubg), "10.202.10.11"),
          "the 10.202.10.11 entry must warn about its private address");
    const DnsCatalogEntry* local = find_by_id(catalog.builtin_entries(), "v4-default-8bfe5d5ca9");
    check(local != nullptr && catalog.has_non_global_address(*local) &&
              contains(catalog.address_warning(*local), "10.30.72.24"),
          "the 10.30.72.24 entry must warn about its private address");
    check(censurfridns != nullptr && catalog.has_non_global_address(*censurfridns) &&
              contains(catalog.address_warning(*censurfridns), "2002:d596:2a92:1:71:53::"),
          "the 6to4 address must warn that it is non-global");
    check(cloudflare != nullptr && !catalog.has_non_global_address(*cloudflare) &&
              catalog.address_warning(*cloudflare).empty(),
          "1.1.1.1 must not produce a non-global warning");
    check(google != nullptr && !catalog.has_non_global_address(*google) &&
              catalog.address_warning(*google).empty(),
          "8.8.8.8 must not produce a non-global warning");

    // Duplicate addresses across categories are preserved, never merged away.
    const DnsCatalogEntry* comodo_default = find_by_id(catalog.builtin_entries(), "v4-default-9a26f240f1");
    const DnsCatalogEntry* comodo_secure = find_by_id(catalog.builtin_entries(), "v4-secure-9a26f240f1");
    check(comodo_default != nullptr && comodo_secure != nullptr &&
              comodo_default->primary == comodo_secure->primary &&
              comodo_default->category == DnsCategory::General &&
              comodo_secure->category == DnsCategory::Secure,
          "duplicate addresses across categories must be preserved");
}

void test_seed_filtering() {
    const DnsCatalog catalog = import_real_seed();
    using CategoryFilter = DnsCatalog::CategoryFilter;
    using ProtocolFilter = DnsCatalog::ProtocolFilter;

    check(catalog.filtered_entries(CategoryFilter::All, ProtocolFilter::All, "").size() == 84,
          "an empty search must match every entry");
    check(catalog.filtered_entries(CategoryFilter::General, ProtocolFilter::All, "CLOUDFLARE").size() ==
              2,
          "search must be case-insensitive on names");
    check(catalog.filtered_entries(CategoryFilter::All, ProtocolFilter::All, "cloudflare").size() == 2,
          "search must find the IPv4 and the IPv6 Cloudflare entry");
    check(catalog.filtered_entries(CategoryFilter::All, ProtocolFilter::Ipv4, "google").size() == 1,
          "the protocol filter must combine with the search");
    check(catalog.filtered_entries(CategoryFilter::General, ProtocolFilter::Ipv6, "google").size() == 1,
          "category, protocol and search must combine");
    check(catalog.filtered_entries(CategoryFilter::All, ProtocolFilter::All, "1.1.1.1").size() == 1,
          "search must match primary addresses");
    check(catalog.filtered_entries(CategoryFilter::All, ProtocolFilter::All, "1.0.0.1").size() == 1,
          "search must match secondary addresses");
    check(catalog.filtered_entries(CategoryFilter::All, ProtocolFilter::All, "8.8.8.8").size() == 1,
          "search must match a specific IPv4 address");
    check(catalog.filtered_entries(CategoryFilter::All, ProtocolFilter::All,
                                    "2001:4860:4860::8888").size() == 1,
          "search must match IPv6 addresses");
    check(catalog.filtered_entries(CategoryFilter::All, ProtocolFilter::All, "censurfridns").size() == 2,
          "search must find both Censurfridns entries");
    check(catalog.filtered_entries(CategoryFilter::All, ProtocolFilter::All, "zzz-no-match").empty(),
          "a search without a match must return nothing");
    check(catalog.filtered_entries(CategoryFilter::Family, ProtocolFilter::All, "cloudflare").empty(),
          "the category filter must exclude other categories");
}

void test_malformed_seed_records() {
    std::string error;
    check(!parse_dns_catalog_seed("{ not json", &error).has_value() && !error.empty(),
          "malformed seed JSON must be rejected");
    check(!parse_dns_catalog_seed("[]", &error).has_value() && !error.empty(),
          "a non-object seed must be rejected");
    check(!parse_dns_catalog_seed("{\"schemaVersion\":1}", &error).has_value() && !error.empty(),
          "a seed without entries must be rejected");
    check(!parse_dns_catalog_seed("{\"schemaVersion\":1,\"entries\":{}}", &error).has_value(),
          "a non-array entries field must be rejected");
    check(!parse_dns_catalog_seed("{\"schemaVersion\":1,\"entries\":[1]}", &error).has_value(),
          "a non-object entry must be rejected");
    check(!parse_dns_catalog_seed("{\"schemaVersion\":2,\"entries\":[]}", &error).has_value(),
          "an unsupported schemaVersion must be rejected");

    const std::string good_entry =
        "{\"id\":\"a\",\"name\":\"Example\",\"ipVersion\":4,\"category\":\"default\","
        "\"primary\":\"1.1.1.1\"}";
    check(parse_dns_catalog_seed("{\"schemaVersion\":1,\"entries\":[" + good_entry + "]}", &error)
              .has_value(),
          "a minimal valid seed must parse");

    // Every required field is enforced.
    struct Case {
        const char* json;
        const char* why;
    };
    const Case cases[] = {
        {"{\"schemaVersion\":1,\"entries\":[{\"name\":\"x\",\"ipVersion\":4,\"category\":\"default\","
         "\"primary\":\"1.1.1.1\"}]}",
         "a missing id must be rejected"},
        {"{\"schemaVersion\":1,\"entries\":[{\"id\":\"\",\"name\":\"x\",\"ipVersion\":4,"
         "\"category\":\"default\",\"primary\":\"1.1.1.1\"}]}",
         "an empty id must be rejected"},
        {"{\"schemaVersion\":1,\"entries\":[{\"id\":\"a\",\"ipVersion\":4,\"category\":\"default\","
         "\"primary\":\"1.1.1.1\"}]}",
         "a missing name must be rejected"},
        {"{\"schemaVersion\":1,\"entries\":[{\"id\":\"a\",\"name\":\"x\",\"category\":\"default\","
         "\"primary\":\"1.1.1.1\"}]}",
         "a missing ipVersion must be rejected"},
        {"{\"schemaVersion\":1,\"entries\":[{\"id\":\"a\",\"name\":\"x\",\"ipVersion\":\"4\","
         "\"category\":\"default\",\"primary\":\"1.1.1.1\"}]}",
         "a non-numeric ipVersion must be rejected"},
        {"{\"schemaVersion\":1,\"entries\":[{\"id\":\"a\",\"name\":\"x\",\"ipVersion\":5,"
         "\"category\":\"default\",\"primary\":\"1.1.1.1\"}]}",
         "an ipVersion other than 4 or 6 must be rejected"},
        {"{\"schemaVersion\":1,\"entries\":[{\"id\":\"a\",\"name\":\"x\",\"ipVersion\":4,"
         "\"primary\":\"1.1.1.1\"}]}",
         "a missing category must be rejected"},
        {"{\"schemaVersion\":1,\"entries\":[{\"id\":\"a\",\"name\":\"x\",\"ipVersion\":4,"
         "\"category\":\"bogus\",\"primary\":\"1.1.1.1\"}]}",
         "an unknown category must be rejected"},
        {"{\"schemaVersion\":1,\"entries\":[{\"id\":\"a\",\"name\":\"x\",\"ipVersion\":4,"
         "\"category\":7,\"primary\":\"1.1.1.1\"}]}",
         "a non-string category must be rejected"},
        {"{\"schemaVersion\":1,\"entries\":[{\"id\":\"a\",\"name\":\"x\",\"ipVersion\":4,"
         "\"category\":\"default\"}]}",
         "a missing primary must be rejected"},
        {"{\"schemaVersion\":1,\"entries\":[{\"id\":\"a\",\"name\":\"x\",\"ipVersion\":4,"
         "\"category\":\"default\",\"primary\":42}]}",
         "a non-string primary must be rejected"},
        {"{\"schemaVersion\":1,\"entries\":[{\"id\":\"a\",\"name\":\"x\",\"ipVersion\":4,"
         "\"category\":\"default\",\"primary\":\"1.1.1.1\",\"secondary\":7}]}",
         "a non-string secondary must be rejected"},
        {"{\"schemaVersion\":1,\"entries\":[{\"id\":\"a\",\"name\":\"x\",\"ipVersion\":4,"
         "\"category\":\"default\",\"primary\":\"1.1.1.1\",\"sourceFlag\":1}]}",
         "a non-string sourceFlag must be rejected"},
        {"{\"schemaVersion\":1,\"entries\":[{\"id\":\"a\",\"name\":\"x\",\"ipVersion\":4,"
         "\"category\":\"default\",\"primary\":\"1.1.1.1\",\"sourceOccurrences\":{}}]}",
         "a non-array sourceOccurrences must be rejected"},
        {"{\"schemaVersion\":1,\"entries\":[{\"id\":\"a\",\"name\":\"x\",\"ipVersion\":4,"
         "\"category\":\"default\",\"primary\":\"1.1.1.1\",\"addressAssessment\":{}}]}",
         "a non-array addressAssessment must be rejected"},
        {"{\"schemaVersion\":1,\"entries\":[{\"id\":\"a\",\"name\":\"x\",\"ipVersion\":4,"
         "\"category\":\"default\",\"primary\":\"1.1.1.1\",\"unknownExtra\":[1,2,3]}]}",
         "unknown extra fields must be ignored"},
    };
    for (const Case& item : cases) {
        error.clear();
        const std::optional<DnsCatalogSeed> parsed = parse_dns_catalog_seed(item.json, &error);
        if (std::string_view(item.why) == "unknown extra fields must be ignored") {
            check(parsed.has_value(), item.why);
        } else {
            check(!parsed.has_value() && !error.empty(), item.why);
        }
    }

    // A null secondary is accepted and becomes an empty string.
    const std::optional<DnsCatalogSeed> null_secondary = parse_dns_catalog_seed(
        "{\"schemaVersion\":1,\"entries\":[{\"id\":\"a\",\"name\":\"x\",\"ipVersion\":4,"
        "\"category\":\"default\",\"primary\":\"1.1.1.1\",\"secondary\":null}]}",
        &error);
    check(null_secondary.has_value() && null_secondary->entries.size() == 1 &&
              null_secondary->entries[0].secondary.empty() &&
              null_secondary->entries[0].built_in,
          "a null secondary must be accepted and imported as an empty string");

    // import_seed(const DnsCatalogSeed&) rejects malformed records as well.
    DnsCatalogSeed broken;
    broken.schema_version = 1;
    DnsCatalogEntry broken_entry;
    broken_entry.id = "a";
    broken_entry.name = "Example";
    broken_entry.category = DnsCategory::General;
    broken_entry.protocol = DnsProtocol::Ipv4;
    broken_entry.primary = "1.1.1.1";
    broken.entries.push_back(broken_entry);
    DnsCatalog catalog;
    error.clear();
    check(catalog.import_seed(broken, &error) && error.empty(),
          "a valid pre-parsed seed must import");
    check(catalog.builtin_entries().size() == 1 && catalog.builtin_entries()[0].built_in &&
              !catalog.builtin_entries()[0].availability_verified,
          "import_seed(seed) must mark entries built in and unverified");

    broken.entries[0].id.clear();
    error.clear();
    check(!catalog.import_seed(broken, &error) && !error.empty(),
          "an entry without an id must be rejected");
    broken.entries[0].id = "a";
    broken.entries[0].primary.clear();
    error.clear();
    check(!catalog.import_seed(broken, &error) && !error.empty(),
          "an entry without a primary address must be rejected");
    broken.entries[0].primary = "1.1.1.1";
    broken.entries[0].category = DnsCategory::Custom;
    error.clear();
    check(!catalog.import_seed(broken, &error) && !error.empty(),
          "a built-in seed entry cannot use the Custom category");
    check(catalog.builtin_entries().size() == 1,
          "a rejected seed import must not replace the catalog data");
}

// ---- custom entries --------------------------------------------------------
void test_custom_entries() {
    DnsCatalog catalog = import_real_seed();
    using CategoryFilter = DnsCatalog::CategoryFilter;
    using ProtocolFilter = DnsCatalog::ProtocolFilter;
    std::string error;
    std::string id;

    DnsCustomEntryInput one_address;
    one_address.name = "My DNS One";
    one_address.protocol = DnsProtocol::Ipv4;
    one_address.primary = "9.9.9.13";
    check(catalog.add_custom(one_address, &id, &error) && error.empty() && !id.empty(),
          "a valid custom entry with one address must be accepted");
    check(id.rfind("custom-", 0) == 0, "generated custom ids must use the custom- prefix");
    const std::string first_id = id;
    std::optional<DnsCatalogEntry> stored = catalog.find(first_id);
    check(stored.has_value() && stored->name == "My DNS One" && stored->category == DnsCategory::Custom &&
              stored->protocol == DnsProtocol::Ipv4 && stored->primary == "9.9.9.13" &&
              stored->secondary.empty() && !stored->built_in && !stored->availability_verified &&
              !stored->speed_verified && !stored->security_verified,
          "the stored custom entry is incorrect");

    DnsCustomEntryInput two_addresses;
    two_addresses.name = "  My DNS Two  ";
    two_addresses.protocol = DnsProtocol::Ipv4;
    two_addresses.primary = "4.2.2.11";
    two_addresses.secondary = "4.2.2.12";
    error.clear();
    check(catalog.add_custom(two_addresses, &id, &error) && id != first_id,
          "a valid custom entry with two addresses must be accepted");
    const std::string second_id = id;
    stored = catalog.find(second_id);
    check(stored.has_value() && stored->name == "My DNS Two" && stored->primary == "4.2.2.11" &&
              stored->secondary == "4.2.2.12",
          "the custom entry must be trimmed and stored with both addresses");

    DnsCustomEntryInput ipv6_entry;
    ipv6_entry.name = "My DNS IPv6";
    ipv6_entry.protocol = DnsProtocol::Ipv6;
    ipv6_entry.primary = "2001:4860:4860::9999";
    ipv6_entry.secondary = "2001:4860:4860::9998";
    error.clear();
    check(catalog.add_custom(ipv6_entry, &id, &error), "a valid custom IPv6 entry must be accepted");
    const std::string third_id = id;

    check(catalog.custom_entries().size() == 3, "three custom entries must be stored");
    check(catalog.visible_entries().size() == 87, "custom entries must be visible");
    check(catalog.filtered_entries(CategoryFilter::Custom, ProtocolFilter::All, "").size() == 3,
          "the Custom filter must list the custom entries");
    check(catalog.filtered_entries(CategoryFilter::All, ProtocolFilter::All, "").size() == 87,
          "the All filter must list built-in and custom entries");
    check(catalog.filtered_entries(CategoryFilter::Custom, ProtocolFilter::Ipv6, "").size() == 1,
          "custom entries must respect the protocol filter");
    check(catalog.find("v4-default-ea21a4ae3e").has_value(), "built-in ids must still resolve");

    // Invalid input is rejected without changing the catalog.
    struct InvalidCase {
        const char* why;
        DnsCustomEntryInput input;
    };
    InvalidCase invalid_cases[] = {
        {"an empty name must be rejected", DnsCustomEntryInput{"", DnsProtocol::Ipv4, "9.9.9.15", ""}},
        {"a whitespace-only name must be rejected",
         DnsCustomEntryInput{"   ", DnsProtocol::Ipv4, "9.9.9.15", ""}},
        {"an overlong name must be rejected",
         DnsCustomEntryInput{std::string(81, 'a'), DnsProtocol::Ipv4, "9.9.9.15", ""}},
        {"a control character in the name must be rejected",
         DnsCustomEntryInput{std::string("bad\nname"), DnsProtocol::Ipv4, "9.9.9.15", ""}},
        {"an invalid IPv4 primary must be rejected",
         DnsCustomEntryInput{"Bad IPv4", DnsProtocol::Ipv4, "999.1.1.1", ""}},
        {"an invalid IPv6 primary must be rejected",
         DnsCustomEntryInput{"Bad IPv6", DnsProtocol::Ipv6, "2001:::1", ""}},
        {"an empty primary must be rejected",
         DnsCustomEntryInput{"No address", DnsProtocol::Ipv4, "", ""}},
        {"an IPv4 address with the IPv6 protocol must be rejected",
         DnsCustomEntryInput{"Wrong family", DnsProtocol::Ipv6, "1.1.1.1", ""}},
        {"an IPv6 address with the IPv4 protocol must be rejected",
         DnsCustomEntryInput{"Wrong family", DnsProtocol::Ipv4, "2001:db8::1", ""}},
        {"an invalid secondary must be rejected",
         DnsCustomEntryInput{"Bad secondary", DnsProtocol::Ipv4, "9.9.9.15", "999.1.1.1"}},
        {"a primary equal to the secondary must be rejected",
         DnsCustomEntryInput{"Duplicate in entry", DnsProtocol::Ipv4, "9.9.9.15", "9.9.9.15"}},
        {"a duplicate primary against a built-in must be rejected",
         DnsCustomEntryInput{"Duplicate builtin", DnsProtocol::Ipv4, "1.1.1.1", ""}},
        {"a duplicate secondary against a built-in must be rejected",
         DnsCustomEntryInput{"Duplicate builtin secondary", DnsProtocol::Ipv4, "9.9.9.15", "1.0.0.1"}},
        {"a duplicate primary against a custom entry must be rejected",
         DnsCustomEntryInput{"Duplicate custom", DnsProtocol::Ipv4, "9.9.9.13", ""}},
        {"a duplicate secondary against a custom entry must be rejected",
         DnsCustomEntryInput{"Duplicate custom secondary", DnsProtocol::Ipv4, "9.9.9.15", "4.2.2.11"}},
        {"an IPv6 duplicate against a built-in must be rejected",
         DnsCustomEntryInput{"Duplicate builtin v6", DnsProtocol::Ipv6, "2001:4860:4860::8888", ""}},
    };
    for (const InvalidCase& item : invalid_cases) {
        error.clear();
        id = "should-be-cleared";
        check(!catalog.add_custom(item.input, &id, &error) && !error.empty(), item.why);
        check(id.empty(), "a rejected add_custom must clear the returned id");
    }
    check(catalog.custom_entries().size() == 3 && catalog.visible_entries().size() == 87,
          "rejected additions must not change the catalog");

    // A name of exactly 80 bytes is accepted.
    DnsCustomEntryInput boundary;
    boundary.name = std::string(80, 'b');
    boundary.protocol = DnsProtocol::Ipv4;
    boundary.primary = "9.9.9.15";
    error.clear();
    check(catalog.add_custom(boundary, &id, &error), "an 80 byte name must be accepted");
    const std::string boundary_id = id;
    check(catalog.find(boundary_id)->name.size() == 80, "the boundary name must be stored unchanged");

    // Editing: name and addresses, self-exclusion and duplicate rejection.
    DnsCustomEntryInput edit_input;
    edit_input.name = "My DNS One Renamed";
    edit_input.protocol = DnsProtocol::Ipv4;
    edit_input.primary = "9.9.9.13";
    edit_input.secondary = "9.9.9.14";
    error.clear();
    check(catalog.edit_custom(first_id, edit_input, &error) && error.empty(),
          "an existing custom entry must be editable while keeping its own address");
    stored = catalog.find(first_id);
    check(stored.has_value() && stored->name == "My DNS One Renamed" && stored->primary == "9.9.9.13" &&
              stored->secondary == "9.9.9.14",
          "the edited custom entry is incorrect");

    DnsCustomEntryInput conflicting;
    conflicting.name = "Conflict";
    conflicting.protocol = DnsProtocol::Ipv4;
    conflicting.primary = "4.2.2.11";
    error.clear();
    check(!catalog.edit_custom(first_id, conflicting, &error) && !error.empty(),
          "editing must reject a duplicate address from another custom entry");
    conflicting.primary = "1.1.1.1";
    error.clear();
    check(!catalog.edit_custom(first_id, conflicting, &error) && !error.empty(),
          "editing must reject a duplicate address from a built-in entry");
    conflicting.name = "";
    error.clear();
    check(!catalog.edit_custom(first_id, conflicting, &error) && !error.empty(),
          "editing must reject invalid input");
    error.clear();
    check(!catalog.edit_custom("does-not-exist", edit_input, &error) && !error.empty(),
          "editing an unknown id must fail");
    check(catalog.find(first_id)->primary == "9.9.9.13",
          "rejected edits must not change the entry");

    // Deleting.
    check(catalog.delete_custom(second_id), "an existing custom entry must be deletable");
    check(!catalog.delete_custom(second_id), "deleting twice must return false");
    check(!catalog.delete_custom("does-not-exist"), "deleting an unknown id must return false");
    check(!catalog.find(second_id).has_value(), "a deleted custom entry must be gone");
    check(catalog.filtered_entries(CategoryFilter::Custom, ProtocolFilter::All, "").size() == 3,
          "the Custom filter must reflect the deletion");

    // Cleanup so later sections start from a known state.
    check(catalog.delete_custom(third_id) && catalog.delete_custom(boundary_id),
          "cleanup deletes must succeed");
    check(catalog.custom_entries().size() == 1, "one custom entry must remain");
}

void test_builtin_editing() {
    DnsCatalog catalog = import_real_seed();
    using CategoryFilter = DnsCatalog::CategoryFilter;
    using ProtocolFilter = DnsCatalog::ProtocolFilter;
    std::string error;

    const std::string builtin_id = "v4-default-ea21a4ae3e";      // AU - Cloudflare (1.1.1.1/1.0.0.1)
    const std::string private_builtin_id = "v4-default-30865da1cf";  // 172.29.2.100/172.29.0.100
    const DnsCatalogEntry* original = find_by_id(catalog.builtin_entries(), builtin_id);
    check(original != nullptr && original->name == "AU - Cloudflare" && original->primary == "1.1.1.1" &&
              original->secondary == "1.0.0.1",
          "the built-in entry used for editing must exist as supplied");
    const std::string original_name = original->name;
    const std::string original_primary = original->primary;
    const std::string original_secondary = original->secondary;
    check(!catalog.has_builtin_override(builtin_id) && catalog.builtin_overrides().empty(),
          "a fresh import must not have any built-in overrides");

    // Editing the name and both addresses.
    DnsCustomEntryInput input;
    input.name = "Edited DNS One";
    input.protocol = DnsProtocol::Ipv4;
    input.primary = "9.9.9.13";
    input.secondary = "9.9.9.14";
    check(catalog.edit_builtin(builtin_id, input, &error) && error.empty(),
          "editing the name and both addresses of a built-in entry must succeed");
    check(catalog.has_builtin_override(builtin_id) && catalog.builtin_overrides().size() == 1,
          "has_builtin_override must report the edit");
    const DnsBuiltinOverride override = catalog.builtin_overrides()[0];
    check(override.id == builtin_id && override.name == "Edited DNS One" &&
              override.primary == "9.9.9.13" && override.secondary == "9.9.9.14",
          "the stored override is incorrect");

    // find(), visible_entries() and filtered_entries() apply the override and
    // keep every other seed field untouched.
    const std::optional<DnsCatalogEntry> found = catalog.find(builtin_id);
    check(found.has_value() && found->name == "Edited DNS One" && found->primary == "9.9.9.13" &&
              found->secondary == "9.9.9.14",
          "find() must apply the override");
    check(found->id == builtin_id && found->category == DnsCategory::General &&
              found->protocol == DnsProtocol::Ipv4 && found->built_in && found->source_flag == "True" &&
              found->source_occurrences.size() == 2 &&
              found->source_occurrences[0].file == "DnsJumper.ini" &&
              found->address_metadata.size() == 2 &&
              found->address_metadata[0].address == original_primary &&
              !found->availability_verified && !found->speed_verified && !found->security_verified,
          "an overridden built-in entry must keep every other seed field");
    const std::vector<DnsCatalogEntry> visible_list = catalog.visible_entries();
    const DnsCatalogEntry* visible = find_by_id(visible_list, builtin_id);
    check(visible != nullptr && visible->name == "Edited DNS One" && visible->primary == "9.9.9.13" &&
              visible->secondary == "9.9.9.14",
          "visible_entries() must apply the override");
    check(catalog.filtered_entries(CategoryFilter::All, ProtocolFilter::All, "Edited DNS One").size() ==
              1,
          "filtered_entries() must match the overridden name");
    check(catalog.filtered_entries(CategoryFilter::All, ProtocolFilter::All, "9.9.9.13").size() == 1,
          "filtered_entries() must match the overridden primary address");
    check(catalog.filtered_entries(CategoryFilter::General, ProtocolFilter::Ipv4, "Edited DNS One")
              .size() == 1,
          "category and protocol filters must combine with the overridden values");
    check(catalog.filtered_entries(CategoryFilter::All, ProtocolFilter::All, "cloudflare").size() == 1,
          "the overridden name must replace the original name in the filter");
    check(catalog.find(builtin_id)->name == "Edited DNS One", "the override must be readable repeatedly");

    // The imported seed itself is never modified.
    const DnsCatalogEntry* seed_copy = find_by_id(catalog.builtin_entries(), builtin_id);
    check(seed_copy != nullptr && seed_copy->name == original_name &&
              seed_copy->primary == original_primary && seed_copy->secondary == original_secondary,
          "the imported seed must stay untouched when a built-in entry is edited");

    // Editing down to a single address replaces the override and clears secondary.
    DnsCustomEntryInput single = input;
    single.secondary.clear();
    error.clear();
    check(catalog.edit_builtin(builtin_id, single, &error) && error.empty(),
          "editing a built-in entry down to one address must succeed");
    check(catalog.builtin_overrides().size() == 1, "editing again must replace the override");
    check(catalog.find(builtin_id)->secondary.empty(),
          "a single-address edit must clear the secondary address");

    // The IP version of a built-in entry cannot be changed.
    DnsCustomEntryInput wrong_protocol;
    wrong_protocol.name = "Wrong version";
    wrong_protocol.protocol = DnsProtocol::Ipv6;
    wrong_protocol.primary = "2001:4860:4860::9999";
    error.clear();
    check(!catalog.edit_builtin(builtin_id, wrong_protocol, &error) &&
              error == "The IP version of a built-in entry cannot be changed.",
          "changing the IP version of a built-in entry must be rejected");
    check(catalog.find(builtin_id)->name == "Edited DNS One" && catalog.find(builtin_id)->protocol == DnsProtocol::Ipv4,
          "a rejected protocol change must not alter the entry");
    // The same check applies in the other direction.
    DnsCustomEntryInput wrong_protocol_v4;
    wrong_protocol_v4.name = "Wrong version";
    wrong_protocol_v4.protocol = DnsProtocol::Ipv4;
    wrong_protocol_v4.primary = "9.9.9.15";
    error.clear();
    check(!catalog.edit_builtin("v6-default-f8eb8aa406", wrong_protocol_v4, &error) &&
              error == "The IP version of a built-in entry cannot be changed.",
          "changing an IPv6 built-in entry to IPv4 must be rejected");

    // Only built-in ids of the imported seed can be edited.
    error.clear();
    check(!catalog.edit_builtin("does-not-exist", single, &error) && !error.empty(),
          "editing an unknown built-in id must fail");
    check(!catalog.has_builtin_override("does-not-exist"), "an unknown id must not create an override");
    error.clear();
    check(!catalog.edit_builtin("", single, &error) && !error.empty(), "an empty id must be rejected");

    // Invalid input is rejected without changing the entry.
    struct InvalidCase {
        const char* why;
        DnsCustomEntryInput input;
    };
    InvalidCase invalid_cases[] = {
        {"a blank built-in name must be rejected",
         DnsCustomEntryInput{"   ", DnsProtocol::Ipv4, "9.9.9.13", ""}},
        {"an overlong built-in name must be rejected",
         DnsCustomEntryInput{std::string(81, 'x'), DnsProtocol::Ipv4, "9.9.9.13", ""}},
        {"a control character in a built-in name must be rejected",
         DnsCustomEntryInput{std::string("bad\nname"), DnsProtocol::Ipv4, "9.9.9.13", ""}},
        {"an invalid built-in primary must be rejected",
         DnsCustomEntryInput{"Bad", DnsProtocol::Ipv4, "999.1.1.1", ""}},
        {"an empty built-in primary must be rejected", DnsCustomEntryInput{"Bad", DnsProtocol::Ipv4, "", ""}},
        {"an invalid built-in secondary must be rejected",
         DnsCustomEntryInput{"Bad", DnsProtocol::Ipv4, "9.9.9.13", "999.1.1.1"}},
        {"a built-in primary equal to its secondary must be rejected",
         DnsCustomEntryInput{"Bad", DnsProtocol::Ipv4, "9.9.9.13", "9.9.9.13"}},
    };
    for (const InvalidCase& item : invalid_cases) {
        error.clear();
        check(!catalog.edit_builtin(builtin_id, item.input, &error) && !error.empty(), item.why);
    }
    check(catalog.find(builtin_id)->name == "Edited DNS One" && catalog.find(builtin_id)->primary == "9.9.9.13",
          "rejected built-in edits must not change the entry");

    // Duplicate addresses are rejected against every visible entry, excluding
    // the entry being edited.
    DnsCustomEntryInput custom;
    custom.name = "Custom DNS";
    custom.protocol = DnsProtocol::Ipv4;
    custom.primary = "4.2.2.11";
    std::string custom_id;
    error.clear();
    check(catalog.add_custom(custom, &custom_id, &error) && error.empty(),
          "setup custom entry for the duplicate checks must be added");

    DnsCustomEntryInput duplicate_builtin;
    duplicate_builtin.name = "Duplicate builtin";
    duplicate_builtin.protocol = DnsProtocol::Ipv4;
    duplicate_builtin.primary = "8.8.8.8";
    error.clear();
    check(!catalog.edit_builtin(builtin_id, duplicate_builtin, &error) && !error.empty(),
          "a primary address used by another visible built-in entry must be rejected");
    duplicate_builtin.primary = "8.8.4.4";
    error.clear();
    check(!catalog.edit_builtin(builtin_id, duplicate_builtin, &error) && !error.empty(),
          "a primary address used as another built-in entry's secondary must be rejected");
    DnsCustomEntryInput duplicate_custom;
    duplicate_custom.name = "Duplicate custom";
    duplicate_custom.protocol = DnsProtocol::Ipv4;
    duplicate_custom.primary = "4.2.2.11";
    error.clear();
    check(!catalog.edit_builtin(builtin_id, duplicate_custom, &error) && !error.empty(),
          "a primary address used by a visible custom entry must be rejected");
    DnsCustomEntryInput duplicate_secondary = single;
    duplicate_secondary.secondary = "8.8.4.4";
    error.clear();
    check(!catalog.edit_builtin(builtin_id, duplicate_secondary, &error) && !error.empty(),
          "a secondary address used by another visible entry must be rejected");
    // Keeping the entry's own current addresses is allowed.
    error.clear();
    check(catalog.edit_builtin(builtin_id, single, &error) && error.empty(),
          "a built-in entry may keep its own address");
    check(catalog.find(builtin_id)->primary == "9.9.9.13",
          "the entry must be unchanged after the duplicate checks");

    // Overridden addresses decide the reachability warning, not the preserved
    // seed metadata.
    DnsCustomEntryInput private_edit;
    private_edit.name = "Edited private DNS";
    private_edit.protocol = DnsProtocol::Ipv4;
    private_edit.primary = "10.20.30.40";
    error.clear();
    check(catalog.edit_builtin(builtin_id, private_edit, &error) && error.empty(),
          "editing a built-in entry to a private address must succeed");
    const std::optional<DnsCatalogEntry> private_entry = catalog.find(builtin_id);
    check(private_entry.has_value() && catalog.has_non_global_address(*private_entry) &&
              contains(catalog.address_warning(*private_entry), "10.20.30.40") &&
              contains(catalog.address_warning(*private_entry), "Do not assume public reachability"),
          "an overridden private address must warn about public reachability");
    const DnsCatalogEntry* raw_global = find_by_id(catalog.builtin_entries(), builtin_id);
    check(raw_global != nullptr && catalog.has_non_global_address(*raw_global),
          "assessing the raw seed entry must use the overridden addresses");

    const DnsCatalogEntry* private_builtin = find_by_id(catalog.builtin_entries(), private_builtin_id);
    check(private_builtin != nullptr && catalog.has_non_global_address(*private_builtin),
          "the private seed entry must warn before it is edited");
    DnsCustomEntryInput global_edit;
    global_edit.name = "Now global DNS";
    global_edit.protocol = DnsProtocol::Ipv4;
    global_edit.primary = "9.9.9.16";
    error.clear();
    check(catalog.edit_builtin(private_builtin_id, global_edit, &error) && error.empty(),
          "editing the private seed entry to a global address must succeed");
    const std::optional<DnsCatalogEntry> now_global = catalog.find(private_builtin_id);
    check(now_global.has_value() && !catalog.has_non_global_address(*now_global) &&
              catalog.address_warning(*now_global).empty(),
          "an overridden global address must not warn even though the seed metadata is private");
    check(!catalog.has_non_global_address(*private_builtin),
          "assessing the raw private seed entry must use the overridden global address");

    // Custom entries are untouched by built-in editing.
    check(catalog.custom_entries().size() == 1 && catalog.custom_entries()[0].id == custom_id,
          "custom entries must survive built-in editing");
    const std::size_t visible_with_custom = catalog.visible_entries().size();

    // A removed built-in entry can still be edited.
    check(catalog.remove_builtin(builtin_id), "removing the edited built-in entry must succeed");
    check(catalog.visible_entries().size() == visible_with_custom - 1,
          "a removed built-in entry must be hidden");
    DnsCustomEntryInput removed_edit;
    removed_edit.name = "Edited while removed";
    removed_edit.protocol = DnsProtocol::Ipv4;
    removed_edit.primary = "9.9.9.13";
    error.clear();
    check(catalog.edit_builtin(builtin_id, removed_edit, &error) && error.empty(),
          "a removed built-in entry must still be editable");
    check(catalog.has_builtin_override(builtin_id) &&
              catalog.find(builtin_id)->name == "Edited while removed",
          "the override of a removed built-in entry must be stored and readable");
    check(catalog.visible_entries().size() == visible_with_custom - 1,
          "editing a removed built-in entry must not make it visible again");
    DnsCustomEntryInput duplicate_while_removed;
    duplicate_while_removed.name = "Duplicate while removed";
    duplicate_while_removed.protocol = DnsProtocol::Ipv4;
    duplicate_while_removed.primary = "8.8.8.8";
    error.clear();
    check(!catalog.edit_builtin(builtin_id, duplicate_while_removed, &error) && !error.empty(),
          "duplicate addresses must be rejected even when the edited entry is removed");

    // Restore built-ins reverts every override and every removal.
    catalog.restore_builtins();
    check(catalog.builtin_overrides().empty() && !catalog.has_builtin_override(builtin_id) &&
              !catalog.has_builtin_override(private_builtin_id),
          "restore_builtins must clear every override");
    check(catalog.removed_builtin_ids().empty() && !catalog.is_builtin_removed(builtin_id),
          "restore_builtins must clear every removal");
    check(catalog.visible_entries().size() == visible_with_custom,
          "restore_builtins must bring every built-in entry back");
    check(catalog.find(builtin_id)->name == original_name &&
              catalog.find(builtin_id)->primary == original_primary &&
              catalog.find(builtin_id)->secondary == original_secondary,
          "restore_builtins must revert the overridden name and addresses to the seed values");
    check(catalog.find(private_builtin_id)->primary == "172.29.2.100",
          "restore_builtins must revert the second overridden entry");
    check(catalog.custom_entries().size() == 1 && catalog.custom_entries()[0].id == custom_id,
          "restore_builtins must keep custom entries");

    // Plain removal and restore of a built-in entry still work.
    check(catalog.remove_builtin(builtin_id) && catalog.visible_entries().size() == visible_with_custom - 1,
          "removing a built-in entry must hide it");
    check(catalog.remove_builtin(builtin_id), "removing an already removed entry must succeed");
    catalog.restore_builtins();
    check(catalog.visible_entries().size() == visible_with_custom &&
              catalog.find(builtin_id)->name == original_name &&
              catalog.find(builtin_id)->primary == original_primary,
          "restore_builtins must restore the entry with its original seed values");
}

void test_builtin_removal() {
    DnsCatalog catalog = import_real_seed();
    std::string error;

    const std::string builtin_id = "v4-default-ea21a4ae3e";  // AU - Cloudflare (1.1.1.1)
    const std::size_t before = catalog.visible_entries().size();
    check(before == 84, "the imported catalog must expose 84 entries");
    check(!catalog.is_builtin_removed(builtin_id), "nothing is removed initially");

    check(catalog.remove_builtin(builtin_id), "removing a built-in entry must succeed");
    check(catalog.is_builtin_removed(builtin_id), "is_builtin_removed must report the removal");
    check(catalog.visible_entries().size() == before - 1, "the visible count must decrease");
    check(!catalog.remove_builtin("does-not-exist"), "removing an unknown id must return false");
    check(catalog.remove_builtin(builtin_id), "removing an already removed entry must succeed");
    check(catalog.removed_builtin_ids().size() == 1,
          "removing twice must not duplicate the removed id");

    // A removed built-in no longer blocks its address for a custom entry.
    DnsCustomEntryInput freed;
    freed.name = "Custom Cloudflare";
    freed.protocol = DnsProtocol::Ipv4;
    freed.primary = "1.1.1.1";
    std::string custom_id;
    error.clear();
    check(catalog.add_custom(freed, &custom_id, &error),
          "an address freed by a built-in removal must be usable for a custom entry");

    // The removed id persists across a state round-trip.
    ScratchDir scratch;
    const fs::path state = scratch.path / "state.json";
    error.clear();
    check(catalog.save_state(state, &error) && error.empty(), "saving the state must succeed");
    DnsCatalog reloaded = import_real_seed();
    error.clear();
    check(reloaded.load_state(state, &error) && error.empty(), "loading the state must succeed");
    check(reloaded.is_builtin_removed(builtin_id), "the removed built-in id must persist");
    check(reloaded.visible_entries().size() == 84, "only the built-in entry stays hidden after reload");
    check(reloaded.custom_entries().size() == 1, "the custom entry must persist");
    check(reloaded.custom_entries()[0].id == custom_id &&
              reloaded.custom_entries()[0].primary == "1.1.1.1",
          "the persisted custom entry must be identical");

    // Restoring built-ins keeps custom entries.
    check(reloaded.remove_builtin("v4-default-ea7475eeac"),
          "removing another built-in entry must succeed");
    reloaded.restore_builtins();
    check(!reloaded.is_builtin_removed(builtin_id) && !reloaded.is_builtin_removed("v4-default-ea7475eeac"),
          "restore_builtins must clear every removal");
    check(reloaded.removed_builtin_ids().empty(), "the removed set must be empty after a restore");
    check(reloaded.visible_entries().size() == 85,
          "restoring built-ins must bring every built-in entry back");
    check(reloaded.custom_entries().size() == 1, "restore_builtins must keep custom entries");
    check(reloaded.builtin_entries().size() == 84, "restore_builtins must not touch the seed");
}

void test_builtin_override_persistence() {
    ScratchDir scratch;
    const fs::path state = scratch.path / "nested" / "state.json";
    std::string error;

    const std::string builtin_id = "v4-default-ea21a4ae3e";          // AU - Cloudflare (IPv4)
    const std::string second_builtin_id = "v6-default-511c9c0396";   // DK - Censurfridns (IPv6)
    const std::string private_builtin_id = "v4-default-30865da1cf";  // private 172.29.x entry

    DnsCatalog source = import_real_seed();
    DnsCustomEntryInput edit_one;
    edit_one.name = "Persisted built-in edit";
    edit_one.protocol = DnsProtocol::Ipv4;
    edit_one.primary = "9.9.9.13";
    edit_one.secondary = "9.9.9.14";
    check(source.edit_builtin(builtin_id, edit_one, &error) && error.empty(),
          "setup built-in edit must succeed");
    DnsCustomEntryInput edit_two;
    edit_two.name = "Persisted IPv6 edit";
    edit_two.protocol = DnsProtocol::Ipv6;
    edit_two.primary = "2001:4860:4860::9999";
    error.clear();
    check(source.edit_builtin(second_builtin_id, edit_two, &error) && error.empty(),
          "setup IPv6 built-in edit must succeed");
    DnsCustomEntryInput edit_three;
    edit_three.name = "Persisted private edit";
    edit_three.protocol = DnsProtocol::Ipv4;
    edit_three.primary = "10.20.30.40";
    error.clear();
    check(source.edit_builtin(private_builtin_id, edit_three, &error) && error.empty(),
          "setup private built-in edit must succeed");
    DnsCustomEntryInput custom;
    custom.name = "Persisted custom";
    custom.protocol = DnsProtocol::Ipv4;
    custom.primary = "4.2.2.11";
    std::string custom_id;
    error.clear();
    check(source.add_custom(custom, &custom_id, &error) && error.empty(),
          "setup custom entry must be added");
    check(source.remove_builtin("v4-default-ea7475eeac"), "setup built-in removal must succeed");
    check(source.builtin_overrides().size() == 3, "three built-in overrides must be stored");

    error.clear();
    check(source.save_state(state, &error) && error.empty(), "save_state must succeed");
    const std::string saved = read_bytes(state);
    check(contains(saved, "\"builtinOverrides\""), "the persisted state must contain builtinOverrides");
    std::string parse_error;
    const std::optional<json::Value> document = json::parse(saved, &parse_error);
    check(document.has_value() && document->number_or("schemaVersion", 0.0) == 1.0 &&
              document->has("builtinOverrides"),
          "the persisted state must be valid JSON containing builtinOverrides");
    const json::Value* overrides = document->find("builtinOverrides");
    check(overrides != nullptr && overrides->type == json::Value::Type::Array &&
              overrides->array.size() == 3,
          "every built-in override must be persisted");
    bool saw_null_secondary = false;
    for (const json::Value& record : overrides->array) {
        const json::Value* secondary = record.find("secondary");
        if (secondary != nullptr && secondary->type == json::Value::Type::Null) saw_null_secondary = true;
    }
    check(saw_null_secondary, "a single-address override must persist a null secondary");

    // Round-trip into a fresh catalog that has the seed imported.
    DnsCatalog loaded = import_real_seed();
    error.clear();
    check(loaded.load_state(state, &error) && error.empty(), "load_state must succeed");
    check(loaded.builtin_overrides().size() == 3,
          "every built-in override must be restored by load_state");
    check(loaded.has_builtin_override(builtin_id) && loaded.has_builtin_override(second_builtin_id) &&
              loaded.has_builtin_override(private_builtin_id),
          "has_builtin_override must report the restored edits");
    const std::optional<DnsCatalogEntry> found = loaded.find(builtin_id);
    check(found.has_value() && found->name == "Persisted built-in edit" && found->primary == "9.9.9.13" &&
              found->secondary == "9.9.9.14",
          "the overridden name and addresses must be restored");
    const std::optional<DnsCatalogEntry> found_v6 = loaded.find(second_builtin_id);
    check(found_v6.has_value() && found_v6->name == "Persisted IPv6 edit" &&
              found_v6->primary == "2001:4860:4860::9999" && found_v6->secondary.empty(),
          "a single-address override must be restored with an empty secondary");
    check(loaded.custom_entries().size() == 1 && loaded.custom_entries()[0].id == custom_id &&
              loaded.removed_builtin_ids().size() == 1,
          "custom entries and removals must still round-trip");
    check(loaded.builtin_entries().size() == 84 && loaded.find(builtin_id)->source_flag == "True",
          "the imported seed must stay intact after loading state");
    check(loaded.find(private_builtin_id)->primary == "10.20.30.40" &&
              loaded.has_non_global_address(*loaded.find(private_builtin_id)),
          "the restored override must decide the reachability warning");

    // Restore built-ins reverts the catalog and clears the persisted overrides.
    loaded.restore_builtins();
    check(loaded.builtin_overrides().empty() && loaded.removed_builtin_ids().empty(),
          "restore_builtins must clear overrides and removals");
    check(loaded.find(builtin_id)->name == "AU - Cloudflare" && loaded.find(builtin_id)->primary == "1.1.1.1" &&
              loaded.find(builtin_id)->secondary == "1.0.0.1" &&
              loaded.find(second_builtin_id)->primary == "2001:67c:28a4::",
          "restore_builtins must revert every overridden entry to its seed values");
    check(loaded.custom_entries().size() == 1, "restore_builtins must keep custom entries");
    error.clear();
    check(loaded.save_state(state, &error) && error.empty(), "saving after a restore must succeed");
    std::string parse_error_restored;
    const std::optional<json::Value> restored_document = json::parse(read_bytes(state), &parse_error_restored);
    check(restored_document.has_value() && restored_document->has("builtinOverrides") &&
              restored_document->find("builtinOverrides")->type == json::Value::Type::Array &&
              restored_document->find("builtinOverrides")->array.empty() &&
              restored_document->find("removedBuiltinIds")->array.empty(),
          "a restore must persist empty override and removal lists");
    DnsCatalog reloaded = import_real_seed();
    error.clear();
    check(reloaded.load_state(state, &error) && error.empty(), "the restored state must load");
    check(reloaded.builtin_overrides().empty() && reloaded.removed_builtin_ids().empty() &&
              reloaded.find(builtin_id)->name == "AU - Cloudflare",
          "a restored catalog must show the supplied seed values with no overrides");
    check(reloaded.custom_entries().size() == 1 && reloaded.custom_entries()[0].id == custom_id,
          "the custom entry must survive the restore round-trip");

    // Backwards compatibility: a state file without builtinOverrides still loads.
    const fs::path legacy = scratch.path / "legacy.json";
    write_bytes(legacy,
                "{\"schemaVersion\":1,\"removedBuiltinIds\":[\"v4-default-ea7475eeac\"],"
                "\"customEntries\":[{\"id\":\"custom-legacy\",\"name\":\"Legacy\",\"ipVersion\":4,"
                "\"primary\":\"9.9.9.13\",\"secondary\":null}]}");
    DnsCatalog legacy_catalog = import_real_seed();
    error.clear();
    check(legacy_catalog.load_state(legacy, &error) && error.empty(),
          "a state file without builtinOverrides must still load");
    check(legacy_catalog.builtin_overrides().empty() && legacy_catalog.custom_entries().size() == 1 &&
              legacy_catalog.removed_builtin_ids().size() == 1,
          "a legacy state file must load custom entries and removals with no overrides");

    // A missing state file clears every part of the user state, overrides included.
    const fs::path missing = scratch.path / "does-not-exist.json";
    error.clear();
    check(legacy_catalog.load_state(missing, &error) && error.empty(), "a missing state file must succeed");
    check(legacy_catalog.builtin_overrides().empty() && legacy_catalog.custom_entries().empty() &&
              legacy_catalog.removed_builtin_ids().empty(),
          "a missing state file must clear custom entries, removals and overrides");

    // Overrides may be loaded before the seed is imported and applied afterwards.
    const fs::path early = scratch.path / "early.json";
    write_bytes(early,
                "{\"schemaVersion\":1,\"builtinOverrides\":[{\"id\":\"v4-default-ea21a4ae3e\","
                "\"name\":\"Early edit\",\"primary\":\"9.9.9.13\",\"secondary\":null}]}");
    DnsCatalog early_catalog;
    error.clear();
    check(early_catalog.load_state(early, &error) && error.empty(),
          "an override must load before the seed is imported");
    check(early_catalog.builtin_overrides().size() == 1,
          "the override must be stored even before the seed is imported");
    check(early_catalog.import_seed(read_bytes(locate_seed_file()), &error) && error.empty(),
          "importing the seed after loading state must succeed");
    check(early_catalog.has_builtin_override(builtin_id) &&
              early_catalog.find(builtin_id)->name == "Early edit",
          "a stored override must be applied once the matching built-in entry exists");
    // An override for an unknown built-in id is stored but never invents an entry.
    const fs::path unknown_id = scratch.path / "unknown-id.json";
    write_bytes(unknown_id,
                "{\"schemaVersion\":1,\"builtinOverrides\":[{\"id\":\"no-such-builtin\",\"name\":\"Unknown\","
                "\"primary\":\"9.9.9.13\"}]}");
    DnsCatalog unknown_catalog = import_real_seed();
    error.clear();
    check(unknown_catalog.load_state(unknown_id, &error) && error.empty(),
          "an override for an unknown built-in id must be stored rather than silently dropped");
    check(unknown_catalog.builtin_overrides().size() == 1 &&
              !unknown_catalog.has_builtin_override(builtin_id) &&
              unknown_catalog.find("no-such-builtin") == std::nullopt,
          "an override for an unknown id must not create an entry");

    // Malformed overrides fail the load and leave the catalog untouched.
    DnsCatalog intact = import_real_seed();
    DnsCustomEntryInput keeper;
    keeper.name = "Keeper";
    keeper.protocol = DnsProtocol::Ipv4;
    keeper.primary = "4.2.2.11";
    std::string keeper_id;
    error.clear();
    check(intact.add_custom(keeper, &keeper_id, &error) && error.empty(), "setup keeper entry must be added");
    error.clear();
    check(intact.edit_builtin(builtin_id, edit_one, &error) && error.empty(),
          "setup keeper built-in edit must succeed");
    const std::size_t visible_before = intact.visible_entries().size();
    const std::size_t overrides_before = intact.builtin_overrides().size();
    struct MalformedOverride {
        const char* why;
        const char* json;
    };
    const MalformedOverride malformed_cases[] = {
        {"a non-array builtinOverrides must be rejected", "{\"schemaVersion\":1,\"builtinOverrides\":7}"},
        {"a non-object override must be rejected", "{\"schemaVersion\":1,\"builtinOverrides\":[7]}"},
        {"an override without an id must be rejected",
         "{\"schemaVersion\":1,\"builtinOverrides\":[{\"name\":\"x\",\"primary\":\"9.9.9.13\"}]}"},
        {"an override with an empty name must be rejected",
         "{\"schemaVersion\":1,\"builtinOverrides\":[{\"id\":\"v4-default-ea21a4ae3e\",\"name\":\"\","
         "\"primary\":\"9.9.9.13\"}]}"},
        {"an override with an invalid address must be rejected",
         "{\"schemaVersion\":1,\"builtinOverrides\":[{\"id\":\"v4-default-ea21a4ae3e\",\"name\":\"x\","
         "\"primary\":\"999.1.1.1\"}]}"},
        {"an override whose address family does not match the built-in entry must be rejected",
         "{\"schemaVersion\":1,\"builtinOverrides\":[{\"id\":\"v4-default-ea21a4ae3e\",\"name\":\"x\","
         "\"primary\":\"2001:4860:4860::9999\"}]}"},
        {"duplicate override ids must be rejected",
         "{\"schemaVersion\":1,\"builtinOverrides\":[{\"id\":\"v4-default-ea21a4ae3e\",\"name\":\"a\","
         "\"primary\":\"9.9.9.13\"},{\"id\":\"v4-default-ea21a4ae3e\",\"name\":\"b\",\"primary\":\"9.9.9.15\"}]}"},
        {"a non-string secondary must be rejected",
         "{\"schemaVersion\":1,\"builtinOverrides\":[{\"id\":\"v4-default-ea21a4ae3e\",\"name\":\"a\","
         "\"primary\":\"9.9.9.13\",\"secondary\":7}]}"},
    };
    for (const MalformedOverride& item : malformed_cases) {
        const fs::path bad = scratch.path / "bad.json";
        write_bytes(bad, item.json);
        error.clear();
        check(!intact.load_state(bad, &error) && !error.empty(), item.why);
        check(intact.builtin_overrides().size() == overrides_before &&
                  intact.has_builtin_override(builtin_id) && intact.custom_entries().size() == 1 &&
                  intact.visible_entries().size() == visible_before,
              "a rejected state must leave the catalog untouched");
    }
    check(intact.find(builtin_id)->name == "Persisted built-in edit" &&
              intact.find(builtin_id)->primary == "9.9.9.13",
          "a rejected load must keep the existing override");
    check(intact.builtin_entries().size() == 84, "a rejected load must not touch the seed");
}

void test_persistence() {
    ScratchDir scratch;
    const fs::path state = scratch.path / "nested" / "state.json";
    std::string error;

    DnsCatalog source = import_real_seed();
    DnsCustomEntryInput first;
    first.name = "Persisted One";
    first.protocol = DnsProtocol::Ipv4;
    first.primary = "9.9.9.13";
    first.secondary = "9.9.9.14";
    DnsCustomEntryInput second;
    second.name = "Persisted Two";
    second.protocol = DnsProtocol::Ipv6;
    second.primary = "2001:4860:4860::9999";
    std::string first_id;
    std::string second_id;
    check(source.add_custom(first, &first_id, &error), "setup custom entry one must be added");
    check(source.add_custom(second, &second_id, &error), "setup custom entry two must be added");
    check(source.remove_builtin("v4-default-ea21a4ae3e"), "setup built-in removal must succeed");

    // Saving creates the parent directory and writes the documented schema.
    error.clear();
    check(source.save_state(state, &error) && error.empty(), "save_state must succeed");
    check(fs::is_regular_file(state), "save_state must create the file");
    const std::string saved = read_bytes(state);
    check(contains(saved, "\"schemaVersion\": 1") && contains(saved, "\"removedBuiltinIds\"") &&
              contains(saved, "\"customEntries\"") && contains(saved, "\"secondary\": null"),
          "the persisted state must use the documented schema");
    std::string parse_error;
    const std::optional<json::Value> document = json::parse(saved, &parse_error);
    check(document.has_value() && document->number_or("schemaVersion", 0.0) == 1.0,
          "the persisted state must be valid JSON");

    // Round-trip into a fresh catalog.
    DnsCatalog loaded = import_real_seed();
    error.clear();
    check(loaded.load_state(state, &error) && error.empty(), "load_state must succeed");
    check(loaded.custom_entries().size() == 2, "both custom entries must be restored");
    check(loaded.custom_entries()[0].id == first_id && loaded.custom_entries()[0].name == "Persisted One" &&
              loaded.custom_entries()[0].primary == "9.9.9.13" &&
              loaded.custom_entries()[0].secondary == "9.9.9.14" &&
              loaded.custom_entries()[0].protocol == DnsProtocol::Ipv4 &&
              loaded.custom_entries()[0].category == DnsCategory::Custom &&
              !loaded.custom_entries()[0].built_in,
          "the first custom entry must round-trip exactly");
    check(loaded.custom_entries()[1].id == second_id && loaded.custom_entries()[1].name == "Persisted Two" &&
              loaded.custom_entries()[1].secondary.empty() &&
              loaded.custom_entries()[1].protocol == DnsProtocol::Ipv6,
          "the second custom entry must round-trip exactly");
    check(loaded.removed_builtin_ids().size() == 1 &&
              loaded.removed_builtin_ids()[0] == "v4-default-ea21a4ae3e",
          "the removed built-in id must round-trip");
    check(loaded.is_builtin_removed("v4-default-ea21a4ae3e") && loaded.visible_entries().size() == 85,
          "the loaded catalog must hide exactly the removed built-in entry");
    check(loaded.builtin_entries().size() == 84, "loading state must not replace the seed");

    // A missing state file loads as empty user state and succeeds.
    const fs::path missing = scratch.path / "does-not-exist.json";
    error.clear();
    check(loaded.load_state(missing, &error) && error.empty(),
          "a missing state file must load as empty state and succeed");
    check(loaded.custom_entries().empty() && loaded.removed_builtin_ids().empty(),
          "a missing state file must clear the user state");
    check(loaded.visible_entries().size() == 84 && loaded.builtin_entries().size() == 84,
          "loading a missing state file must keep the imported built-in catalog");

    // Malformed state is rejected and leaves the catalog and the file untouched.
    DnsCatalog intact = import_real_seed();
    DnsCustomEntryInput keeper;
    keeper.name = "Keeper";
    keeper.protocol = DnsProtocol::Ipv4;
    keeper.primary = "9.9.9.13";
    std::string keeper_id;
    check(intact.add_custom(keeper, &keeper_id, &error), "setup keeper entry must be added");
    check(intact.remove_builtin("v4-default-ea21a4ae3e"), "setup keeper removal must succeed");
    const std::size_t visible_before = intact.visible_entries().size();

    const fs::path malformed = scratch.path / "malformed.json";
    write_bytes(malformed, "{ this is not json");
    const std::string malformed_bytes = read_bytes(malformed);
    error.clear();
    check(!intact.load_state(malformed, &error) && !error.empty(),
          "a malformed state file must be rejected");
    check(intact.custom_entries().size() == 1 && intact.custom_entries()[0].id == keeper_id &&
              intact.removed_builtin_ids().size() == 1 &&
              intact.visible_entries().size() == visible_before,
          "a rejected load must not change the catalog state");
    check(read_bytes(malformed) == malformed_bytes, "a rejected load must not rewrite the file");

    // Valid JSON with invalid entries is rejected as well.
    struct MalformedState {
        const char* why;
        const char* json;
    };
    const MalformedState malformed_states[] = {
        {"a wrong schemaVersion must be rejected", "{\"schemaVersion\":2,\"customEntries\":[]}"},
        {"a non-array removedBuiltinIds must be rejected",
         "{\"schemaVersion\":1,\"removedBuiltinIds\":7,\"customEntries\":[]}"},
        {"a non-array customEntries must be rejected",
         "{\"schemaVersion\":1,\"customEntries\":\"nope\"}"},
        {"a custom entry without an id must be rejected",
         "{\"schemaVersion\":1,\"customEntries\":[{\"name\":\"x\",\"ipVersion\":4,"
         "\"primary\":\"9.9.9.13\"}]}"},
        {"a custom entry with an invalid address must be rejected",
         "{\"schemaVersion\":1,\"customEntries\":[{\"id\":\"custom-1\",\"name\":\"x\",\"ipVersion\":4,"
         "\"primary\":\"999.1.1.1\"}]}"},
        {"a custom entry with an empty name must be rejected",
         "{\"schemaVersion\":1,\"customEntries\":[{\"id\":\"custom-1\",\"name\":\"\",\"ipVersion\":4,"
         "\"primary\":\"9.9.9.13\"}]}"},
        {"a custom entry with a wrong address family must be rejected",
         "{\"schemaVersion\":1,\"customEntries\":[{\"id\":\"custom-1\",\"name\":\"x\",\"ipVersion\":6,"
         "\"primary\":\"9.9.9.13\"}]}"},
        {"duplicate custom ids must be rejected",
         "{\"schemaVersion\":1,\"customEntries\":[{\"id\":\"custom-1\",\"name\":\"a\",\"ipVersion\":4,"
         "\"primary\":\"9.9.9.13\"},{\"id\":\"custom-1\",\"name\":\"b\",\"ipVersion\":4,"
         "\"primary\":\"9.9.9.15\"}]}"},
        {"duplicate custom addresses must be rejected",
         "{\"schemaVersion\":1,\"customEntries\":[{\"id\":\"custom-1\",\"name\":\"a\",\"ipVersion\":4,"
         "\"primary\":\"9.9.9.13\"},{\"id\":\"custom-2\",\"name\":\"b\",\"ipVersion\":4,"
         "\"primary\":\"9.9.9.13\"}]}"},
        {"a non-string removed id must be rejected",
         "{\"schemaVersion\":1,\"removedBuiltinIds\":[7],\"customEntries\":[]}"},
    };
    for (const MalformedState& item : malformed_states) {
        write_bytes(malformed, item.json);
        error.clear();
        check(!intact.load_state(malformed, &error) && !error.empty(), item.why);
        check(intact.custom_entries().size() == 1 && intact.custom_entries()[0].id == keeper_id &&
                  intact.removed_builtin_ids().size() == 1 &&
                  intact.visible_entries().size() == visible_before,
              "a rejected state must leave the catalog untouched");
    }

    // The seed is still intact after every failed load.
    check(intact.builtin_entries().size() == 84 &&
              intact.find("v4-default-ea21a4ae3e").has_value(),
          "the imported seed must survive rejected state loads");

    // A valid hand-written state file loads.
    write_bytes(malformed,
                "{\"schemaVersion\":1,\"removedBuiltinIds\":[\"v4-default-ea7475eeac\"],"
                "\"customEntries\":[{\"id\":\"custom-abc\",\"name\":\"Hand written\",\"ipVersion\":4,"
                "\"primary\":\"9.9.9.13\",\"secondary\":null}]}");
    error.clear();
    check(intact.load_state(malformed, &error) && error.empty(),
          "a valid hand-written state file must load");
    check(intact.custom_entries().size() == 1 && intact.custom_entries()[0].id == "custom-abc" &&
              intact.custom_entries()[0].secondary.empty() &&
              intact.removed_builtin_ids().size() == 1 &&
              intact.removed_builtin_ids()[0] == "v4-default-ea7475eeac",
          "the hand-written state must be applied");

    // Empty and invalid state paths are rejected.
    error.clear();
    check(!intact.load_state(fs::path(), &error) && !error.empty(), "an empty path must be rejected");
    error.clear();
    check(!intact.save_state(fs::path(), &error) && !error.empty(),
          "saving to an empty path must fail");
}

void test_address_warnings_for_custom_entries() {
    DnsCatalog catalog = import_real_seed();
    std::string error;
    DnsCustomEntryInput private_entry;
    private_entry.name = "Private custom";
    private_entry.protocol = DnsProtocol::Ipv4;
    private_entry.primary = "10.20.30.40";
    std::string id;
    check(catalog.add_custom(private_entry, &id, &error), "a private custom entry must be accepted");
    const std::optional<DnsCatalogEntry> stored = catalog.find(id);
    check(stored.has_value() && catalog.has_non_global_address(*stored) &&
              contains(catalog.address_warning(*stored), "10.20.30.40") &&
              contains(catalog.address_warning(*stored), "Do not assume public reachability"),
          "a custom private address must warn that it is not publicly reachable");

    DnsCustomEntryInput global_entry;
    global_entry.name = "Global custom";
    global_entry.protocol = DnsProtocol::Ipv4;
    global_entry.primary = "9.9.9.13";
    error.clear();
    check(catalog.add_custom(global_entry, &id, &error), "a global custom entry must be accepted");
    const std::optional<DnsCatalogEntry> global_stored = catalog.find(id);
    check(global_stored.has_value() && !catalog.has_non_global_address(*global_stored) &&
              catalog.address_warning(*global_stored).empty(),
          "a global custom address must not warn");

    // Invalid addresses count as non-global.
    DnsCatalogEntry broken;
    broken.id = "custom-broken";
    broken.name = "Broken";
    broken.category = DnsCategory::Custom;
    broken.protocol = DnsProtocol::Ipv4;
    broken.primary = "not-an-address";
    check(catalog.has_non_global_address(broken) &&
              contains(catalog.address_warning(broken), "not-an-address"),
          "an invalid address must count as non-global");
}
void test_benchmark_ui_count_and_concurrency_helpers() {
    using namespace ui::win32;
    check(dns_benchmark_step_queries(0, false) == 1 && dns_benchmark_step_queries(1, false) == 1 &&
              dns_benchmark_step_queries(1, true) == 2 &&
              dns_benchmark_step_queries(5, true) == 6 &&
              dns_benchmark_step_queries(100, true) == 100 &&
              dns_benchmark_step_queries(1000, true) == 100,
          "the DNS queries-per-server stepper must stay within one-to-one-hundred bounds");
    check(dns_benchmark_step_icmp_probes(0, false) == 1 &&
              dns_benchmark_step_icmp_probes(1, false) == 1 &&
              dns_benchmark_step_icmp_probes(5, false) == 4 &&
              dns_benchmark_step_icmp_probes(5, true) == 6 &&
              dns_benchmark_step_icmp_probes(100, true) == 100 &&
              dns_benchmark_step_icmp_probes(1000, true) == 100 &&
              dns_benchmark_step_icmp_probes(1000, false) == 99,
          "the ICMP probes-per-server stepper must stay within one-to-one-hundred bounds");
    check(dns_benchmark_step_concurrency(0, false) == 1 &&
              dns_benchmark_step_concurrency(1, false) == 1 &&
              dns_benchmark_step_concurrency(1, true) == 2 &&
              dns_benchmark_step_concurrency(8, true) == 8,
          "the UI concurrency stepper must stay within the engine's one-to-eight bounds");
    DnsUiState state;
    check(!state.benchmark.open && !state.benchmark.running &&
              state.benchmark.dns_queries_per_server == 5 &&
              state.benchmark.icmp_probes_per_server == 5 &&
              state.benchmark.concurrency == 4 && state.benchmark.icmp_enabled &&
              !state.benchmark.tcp_enabled,
          "opening state must be idle with five queries, five ICMP probes, concurrency four and optional ICMP visible by default");

    DnsBenchmarkSnapshot snapshot;
    snapshot.plan.dns_queries_per_server = 2;
    snapshot.plan.icmp_probes_per_server = 2;
    snapshot.plan.udp_enabled = true;
    snapshot.plan.tcp_enabled = true;
    snapshot.plan.icmp_enabled = true;
    snapshot.expected_requests = 6;
    snapshot.attempted_requests = 3;
    snapshot.completed_requests = 2;
    snapshot.elapsed = std::chrono::milliseconds(1500);
    const std::wstring progress = dns_benchmark_request_progress_text(snapshot);
    check(progress.find(L"2/6 completed") != std::wstring::npos &&
              progress.find(L"3 attempted") != std::wstring::npos &&
              progress.find(L"1.5 s") != std::wstring::npos,
          "benchmark progress text must show completed/expected, attempted and elapsed");

    DnsBenchmarkTargetMetrics metrics;
    metrics.expected_requests = 6;
    metrics.attempted_requests = 2;
    metrics.completed_requests = 1;
    snapshot.status = DnsBenchmarkStatus::Running;
    check(dns_benchmark_target_status(metrics, snapshot, false).text == L"Testing 1/6" &&
              dns_benchmark_target_status(metrics, snapshot, false).kind ==
                  DnsBenchmarkTargetStatusUi::Kind::Running,
          "a target in progress must show its completed/expected request count");
    check(dns_benchmark_target_status(metrics, snapshot, true).text == L"Cancelling" &&
              dns_benchmark_target_status(metrics, snapshot, true).kind ==
                  DnsBenchmarkTargetStatusUi::Kind::Cancelled,
          "a stopping target must show Cancelling");
    DnsBenchmarkTargetMetrics untouched;
    untouched.expected_requests = 6;
    DnsBenchmarkSnapshot cancelled = snapshot;
    cancelled.status = DnsBenchmarkStatus::Cancelled;
    cancelled.cancelled = true;
    check(dns_benchmark_target_status(untouched, cancelled, false).text == L"Not tested" &&
              dns_benchmark_target_status(untouched, cancelled, false).kind ==
                  DnsBenchmarkTargetStatusUi::Kind::NotTested,
          "an untouched target in a cancelled run must show Not tested");
    metrics.cancelled = true;
    check(dns_benchmark_target_status(metrics, cancelled, false).text == L"Cancelled · 1/6" &&
              dns_benchmark_target_status(metrics, cancelled, false).kind ==
                  DnsBenchmarkTargetStatusUi::Kind::Cancelled,
          "an attempted unfinished target must show Cancelled with partial counts");
    DnsBenchmarkTargetMetrics completed;
    completed.expected_requests = 6;
    completed.attempted_requests = 6;
    completed.completed_requests = 6;
    completed.dns.successful_queries = 2;
    completed.tcp.successful_queries = 2;
    completed.icmp.sent = 2;
    completed.icmp.received = 2;
    completed.completed = true;
    check(dns_benchmark_target_status(completed, snapshot, false).text == L"Completed" &&
              dns_benchmark_target_status(completed, snapshot, false).kind ==
                  DnsBenchmarkTargetStatusUi::Kind::Completed,
          "a fully attempted target must show Completed");
    completed.cancelled = true;
    check(dns_benchmark_target_status(completed, snapshot, false).text ==
                  L"Completed · cancelled sample" &&
              dns_benchmark_target_status(completed, snapshot, false).kind ==
                  DnsBenchmarkTargetStatusUi::Kind::Completed,
          "a target completed before cancellation must keep its completed state");
    DnsBenchmarkTargetMetrics unsupported;
    unsupported.expected_requests = 6;
    unsupported.attempted_requests = 6;
    unsupported.completed_requests = 6;
    unsupported.completed = true;
    unsupported.dns.unsupported_queries = 2;
    unsupported.tcp.unsupported_queries = 2;
    unsupported.icmp.unsupported = 2;
    check(dns_benchmark_target_all_unsupported(unsupported, snapshot.plan),
          "a target whose every planned request is Unsupported must be recognised");
    check(dns_benchmark_target_status(unsupported, snapshot, false).text == L"Unsupported" &&
              dns_benchmark_target_status(unsupported, snapshot, false).kind ==
                  DnsBenchmarkTargetStatusUi::Kind::Unsupported,
          "an all-unsupported target must show Unsupported");
    unsupported.icmp.unsupported = 1;
    unsupported.icmp.access_denied = 1;
    check(!dns_benchmark_target_all_unsupported(unsupported, snapshot.plan) &&
              dns_benchmark_target_status(unsupported, snapshot, false).text == L"Completed",
          "a mixed unsupported/access-denied target must not be labelled all-unsupported");
    DnsBenchmarkSnapshot failed = snapshot;
    failed.status = DnsBenchmarkStatus::Failed;
    metrics.cancelled = false;
    check(dns_benchmark_target_status(metrics, failed, false).text == L"Incomplete · 1/6" &&
              dns_benchmark_target_status(metrics, failed, false).kind ==
                  DnsBenchmarkTargetStatusUi::Kind::Failed &&
              dns_benchmark_target_status(untouched, failed, false).text == L"Not tested",
          "failed runs must distinguish attempted incomplete targets from untouched targets");
}

void test_benchmark_ui_literal_target_helpers() {
    using namespace ui::win32;
    DnsCatalogEntry entry;
    entry.name = "One entry";
    entry.protocol = DnsProtocol::Ipv4;
    entry.primary = "1.1.1.1";
    entry.secondary = "resolver.example";
    DnsBenchmarkTargetCollectionUi one = dns_benchmark_entry_targets(entry);
    check(one.targets.size() == 1 && one.targets[0].server_address == "1.1.1.1" &&
              one.invalid_addresses == 1,
          "individual targets must accept literal addresses and reject hostname resolution");
    entry.protocol = DnsProtocol::Ipv6;
    entry.primary = "2001:0db8:0000:0000::1";
    entry.secondary = "2001:db8::1";
    one = dns_benchmark_entry_targets(entry);
    check(one.targets.size() == 1 && one.targets[0].server_address == "2001:db8::1" &&
              one.duplicate_addresses == 1,
          "IPv6 literals must be canonicalized and duplicate addresses merged");

    std::vector<DnsCatalogEntry> catalog;
    for (int index = 0; index < 10; ++index) {
        DnsCatalogEntry item;
        item.name = "Server " + std::to_string(index);
        item.primary = "10.0.0." + std::to_string(index * 2 + 1);
        item.secondary = "10.0.0." + std::to_string(index * 2 + 2);
        catalog.push_back(item);
    }
    DnsCatalogEntry duplicate;
    duplicate.name = "Duplicate";
    duplicate.primary = "10.0.0.1";
    catalog.push_back(duplicate);
    DnsCatalogEntry invalid;
    invalid.name = "Invalid";
    invalid.primary = "resolver.example";
    catalog.push_back(invalid);
    const DnsBenchmarkTargetCollectionUi all = dns_benchmark_catalog_targets(catalog);
    check(all.targets.size() == 20 && all.capped_addresses == 0 &&
              all.duplicate_addresses == 1 && all.invalid_addresses == 1 &&
              all.targets.front().server_address == "10.0.0.1" &&
              all.targets.back().server_address == "10.0.0.20",
          "Test All must include every valid unique literal rather than silently omitting catalog servers");
    const DnsBenchmarkTargetCollectionUi bounded = dns_benchmark_catalog_targets(catalog, 16);
    check(bounded.targets.size() == 16 && bounded.capped_addresses == 4,
          "an explicit caller workload limit must still report every omitted address");

    DnsUiState state;
    DnsCatalogRowUi row;
    row.id = "chosen";
    row.name = L"Chosen";
    row.protocol = L"IPv4";
    row.primary = L"1.1.1.1";
    row.secondary = L"1.0.0.1";
    state.catalog_rows.push_back(row);
    state.selected_catalog_id = row.id;
    state.ipv4_selection.active = true;
    state.ipv4_selection.primary = L"1.1.1.1";
    state.ipv4_selection.secondary = L"8.8.8.8";
    state.ipv6_selection.active = true;
    state.ipv6_selection.primary = L"2606:4700:4700::1111";
    state.ipv6_selection.automatic = false;
    const DnsBenchmarkTargetCollectionUi selected = dns_benchmark_selected_targets(state);
    check(selected.targets.size() == 4 && selected.duplicate_addresses == 1,
          "selected catalog and static server addresses must be combined without duplicate queries");
    state.ipv4_selection.automatic = true;
    state.ipv4_selection.primary.clear();
    state.ipv4_selection.secondary.clear();
    state.ipv6_selection.active = false;
    const DnsBenchmarkTargetCollectionUi automatic_only = dns_benchmark_selected_targets(state);
    check(automatic_only.targets.size() == 2,
          "only literal addresses from the selected catalog may remain after DNS becomes automatic");
    state.selected_catalog_id.clear();
    check(dns_benchmark_selected_targets(state).targets.empty(),
          "automatic DHCP must not become a system-resolver benchmark target");

    state.selected_catalog_id = "chosen";
    state.catalog_rows.clear();
    const DnsCatalogEntry hidden_selection{"chosen", "Hidden choice", DnsCategory::Custom,
                                           DnsProtocol::Ipv4, "9.9.9.9", "149.112.112.112"};
    const DnsBenchmarkTargetCollectionUi hidden_targets =
        dns_benchmark_selected_targets(state, {hidden_selection});
    check(hidden_targets.targets.size() == 2 && hidden_targets.targets[0].server_address == "9.9.9.9" &&
              hidden_targets.targets[1].server_address == "149.112.112.112",
          "a selected catalog entry must remain testable when a filter hides its visible row");
}

void test_benchmark_ui_summary_and_protocol_text() {
    using namespace ui::win32;
    DnsBenchmarkSnapshot snapshot;
    snapshot.status = DnsBenchmarkStatus::Running;
    snapshot.targets.resize(5);
    snapshot.targets[0].target = {"1.1.1.1", DnsProtocol::Ipv4, "One"};
    snapshot.targets[0].completed = true;
    snapshot.targets[0].dns.successful_queries = 10;
    snapshot.targets[0].dns.average_response_ms = 10.0;
    snapshot.targets[1].target = {"8.8.8.8", DnsProtocol::Ipv4, "Two"};
    snapshot.targets[1].completed = true;
    snapshot.targets[1].dns.successful_queries = 2;
    snapshot.targets[1].dns.failed_queries = 1;
    snapshot.targets[1].dns.average_response_ms = 20.0;
    snapshot.targets[2].completed = false;
    snapshot.targets[2].cancelled = true;
    snapshot.targets[2].dns.successful_queries = 1;
    snapshot.targets[2].dns.average_response_ms = 0.1;
    snapshot.targets[2].dns.failed_queries = 99;
    snapshot.targets[3].completed = true;
    snapshot.targets[3].cancelled = true;
    snapshot.targets[3].dns.successful_queries = 1;
    snapshot.targets[3].dns.average_response_ms = 0.2;
    snapshot.targets[4].target = {"9.9.9.9", DnsProtocol::Ipv4, "Not tested"};
    snapshot.targets[4].completed = false;
    snapshot.targets[0].tcp.successful_queries = 4;
    snapshot.targets[0].tcp.average_response_ms = 50.0;
    snapshot.targets[1].tcp.successful_queries = 1;
    snapshot.targets[1].tcp.failed_queries = 1;
    snapshot.targets[1].tcp.unsupported_queries = 2;
    snapshot.targets[1].tcp.average_response_ms = 100.0;
    snapshot.targets[2].tcp.successful_queries = 99;
    snapshot.targets[2].tcp.failed_queries = 37;
    snapshot.targets[2].tcp.unsupported_queries = 9;
    snapshot.targets[2].tcp.average_response_ms = 0.1;
    snapshot.targets[3].tcp.successful_queries = 88;
    snapshot.targets[3].tcp.average_response_ms = 0.2;
    snapshot.targets[4].tcp.failed_queries = 77;
    const DnsBenchmarkComparisonUi summary = dns_benchmark_comparative_summary(snapshot);
    check(summary.completed_targets == 2 && summary.total_targets == 5 &&
              summary.dns_successful_queries == 12 && summary.dns_failed_queries == 1,
          "comparative counts must include only attempted, completed, non-cancelled targets");
    check(summary.best_dns_response_ms && std::abs(*summary.best_dns_response_ms - 10.0) < 0.000001 &&
              summary.average_dns_response_ms &&
              std::abs(*summary.average_dns_response_ms - 140.0 / 12.0) < 0.000001 &&
              summary.best_target_label == L"One",
          "best and average DNS response must be sample-weighted and exclude partial targets");
    check(std::abs(summary.dns_failure_percent - 100.0 / 13.0) < 0.000001,
          "comparative DNS failure percentage must use successful and failed DNS attempts only");
    check(summary.tcp_successful_queries == 5 && summary.tcp_failed_queries == 1 &&
              summary.tcp_unsupported_queries == 2 && summary.dns_unsupported_queries == 0 &&
              summary.best_tcp_response_ms &&
              std::abs(*summary.best_tcp_response_ms - 50.0) < 0.000001 &&
              summary.average_tcp_response_ms &&
              std::abs(*summary.average_tcp_response_ms - 60.0) < 0.000001 &&
              summary.best_tcp_target_label == L"One" &&
              std::abs(summary.tcp_failure_percent - 100.0 / 6.0) < 0.000001,
          "TCP comparison metrics must aggregate TCP samples independently of UDP");

    DnsBenchmarkTargetMetrics metrics;
    metrics.dns.failed_queries = 5;
    metrics.dns.failure_percent = 100.0;
    metrics.icmp.sent = 5;
    metrics.icmp.received = 5;
    metrics.icmp.lost = 0;
    metrics.icmp.loss_percent = 0.0;
    metrics.icmp.min_rtt_ms = 1.0;
    metrics.icmp.average_rtt_ms = 2.0;
    metrics.icmp.max_rtt_ms = 3.0;
    metrics.icmp.jitter_ms = 0.5;
    const std::wstring dns_text = dns_benchmark_dns_metrics_text(metrics.dns);
    const std::wstring icmp_text = dns_benchmark_icmp_metrics_text(metrics.icmp, true);
    check(dns_text.find(L"UDP/53:") != std::wstring::npos &&
              dns_text.find(L"success 0") != std::wstring::npos &&
              dns_text.find(L"timeout 0") != std::wstring::npos &&
              dns_text.find(L"errors 0") != std::wstring::npos &&
              dns_text.find(L"loss 100.0%") != std::wstring::npos &&
              dns_text.find(L"min N/A") != std::wstring::npos &&
              dns_text.find(L"avg N/A") != std::wstring::npos &&
              dns_text.find(L"max N/A") != std::wstring::npos &&
              dns_text.find(L"jitter N/A") != std::wstring::npos &&
              dns_text.find(L"ICMP") == std::wstring::npos,
          "DNS response, jitter and loss metrics must be labelled independently of ICMP");
    check(icmp_text.find(L"sent 5") != std::wstring::npos &&
              icmp_text.find(L"received 5") != std::wstring::npos &&
              icmp_text.find(L"lost 0") != std::wstring::npos &&
              icmp_text.find(L"loss 0.0%") != std::wstring::npos &&
              icmp_text.find(L"min RTT 1.0 ms") != std::wstring::npos &&
              icmp_text.find(L"avg RTT 2.0 ms") != std::wstring::npos &&
              icmp_text.find(L"max RTT 3.0 ms") != std::wstring::npos &&
              icmp_text.find(L"jitter 0.5 ms") != std::wstring::npos &&
              icmp_text.find(L"100.0%") == std::wstring::npos,
          "DNS failures must never be formatted as ICMP loss");
    DnsBenchmarkIcmpMetrics timeouts;
    timeouts.sent = 5;
    timeouts.lost = 5;
    timeouts.timeouts = 4;
    timeouts.errors = 1;
    timeouts.loss_percent = 100.0;
    const std::wstring timeout_text = dns_benchmark_icmp_metrics_text(timeouts, true);
    check(timeout_text.find(L"loss 100.0%") != std::wstring::npos &&
              timeout_text.find(L"timeouts 4") != std::wstring::npos &&
              timeout_text.find(L"errors 1") != std::wstring::npos &&
              timeout_text.find(L"min RTT N/A") != std::wstring::npos &&
              timeout_text.find(L"avg RTT N/A") != std::wstring::npos &&
              timeout_text.find(L"max RTT N/A") != std::wstring::npos &&
              timeout_text.find(L"jitter N/A") != std::wstring::npos &&
              timeout_text.find(L"0.0 ms") == std::wstring::npos,
          "all-timeout ICMP must show loss with N/A latency/jitter, never fake zeros");
    DnsBenchmarkIcmpMetrics unsupported;
    unsupported.unsupported = 3;
    const std::wstring unsupported_text = dns_benchmark_icmp_metrics_text(unsupported, true);
    check(unsupported_text.find(L"ICMP: Unsupported") != std::wstring::npos &&
              unsupported_text.find(L"sent 0") != std::wstring::npos &&
              unsupported_text.find(L"lost 0") != std::wstring::npos &&
              unsupported_text.find(L"loss N/A") != std::wstring::npos &&
              unsupported_text.find(L"unsupported 3") != std::wstring::npos,
          "unsupported ICMP must explicitly show Unsupported rather than packet loss");
    DnsBenchmarkIcmpMetrics not_sent;
    not_sent.not_sent = 2;
    not_sent.access_denied = 1;
    const std::wstring not_sent_text = dns_benchmark_icmp_metrics_text(not_sent, true);
    check(not_sent_text.find(L"ICMP: Access denied") != std::wstring::npos &&
              not_sent_text.find(L"sent 0") != std::wstring::npos &&
              not_sent_text.find(L"lost 0") != std::wstring::npos &&
              not_sent_text.find(L"loss N/A") != std::wstring::npos &&
              not_sent_text.find(L"access denied 1") != std::wstring::npos &&
              not_sent_text.find(L"not sent 2") != std::wstring::npos,
          "pre-send ICMP outcomes must be reported without being shown as packet loss");
    DnsBenchmarkIcmpMetrics pre_send;
    pre_send.not_sent = 1;
    const std::wstring pre_send_text = dns_benchmark_icmp_metrics_text(pre_send, true);
    check(pre_send_text.find(L"ICMP: Not sent") != std::wstring::npos &&
              pre_send_text.find(L"loss N/A") != std::wstring::npos &&
              pre_send_text.find(L"not sent 1") != std::wstring::npos,
          "an unreachable/not-sent target must not be shown as packet loss");
    const std::wstring not_tested_text =
        dns_benchmark_icmp_metrics_text(DnsBenchmarkIcmpMetrics{}, true);
    check(not_tested_text.find(L"ICMP: Not tested") != std::wstring::npos &&
              not_tested_text.find(L"no echo probes were sent") != std::wstring::npos,
          "enabled ICMP with no attempts must show Not tested");
    DnsBenchmarkIcmpMetrics unreachable;
    unreachable.sent = 3;
    unreachable.lost = 3;
    unreachable.network_unreachable = 1;
    unreachable.timeouts = 2;
    unreachable.loss_percent = 100.0;
    const std::wstring unreachable_text = dns_benchmark_icmp_metrics_text(unreachable, true);
    check(unreachable_text.find(L"ICMP: No replies") != std::wstring::npos &&
              unreachable_text.find(L"unreachable 1") != std::wstring::npos &&
              unreachable_text.find(L"timeouts 2") != std::wstring::npos &&
              unreachable_text.find(L"loss 100.0%") != std::wstring::npos,
          "transmitted ICMP with no replies must report timeout/unreachable outcomes as loss");
    check(dns_benchmark_number(-1.0) == L"N/A" &&
              dns_benchmark_percent_text(false, 0.0) == L"N/A" &&
              dns_benchmark_latency_text(std::nullopt) == L"N/A",
          "unavailable numeric UI values must render as N/A without stray percent signs");
    const std::wstring disabled_text =
        dns_benchmark_icmp_metrics_text(DnsBenchmarkIcmpMetrics{}, false);
    check(disabled_text.find(L"ICMP: Disabled") != std::wstring::npos &&
              disabled_text.find(L"no echo probes were sent") != std::wstring::npos,
          "disabled ICMP must not imply that echo was attempted or unsupported");

    DnsBenchmarkTargetMetrics tcp_metrics;
    tcp_metrics.tcp.successful_queries = 3;
    tcp_metrics.tcp.failed_queries = 2;
    tcp_metrics.tcp.timeouts = 1;
    tcp_metrics.tcp.errors = 1;
    tcp_metrics.tcp.failure_percent = 40.0;
    tcp_metrics.tcp.min_response_ms = 12.5;
    tcp_metrics.tcp.average_response_ms = 20.0;
    tcp_metrics.tcp.max_response_ms = 30.0;
    tcp_metrics.tcp.jitter_ms = 7.5;
    const std::wstring tcp_text =
        dns_benchmark_dns_metrics_text(tcp_metrics.tcp, L"TCP/53", true);
    check(tcp_text.find(L"TCP/53:") != std::wstring::npos &&
              tcp_text.find(L"success 3") != std::wstring::npos &&
              tcp_text.find(L"timeout 1") != std::wstring::npos &&
              tcp_text.find(L"errors 1") != std::wstring::npos &&
              tcp_text.find(L"loss 40.0%") != std::wstring::npos &&
              tcp_text.find(L"min 12.5 ms") != std::wstring::npos &&
              tcp_text.find(L"avg 20.0 ms") != std::wstring::npos &&
              tcp_text.find(L"max 30.0 ms") != std::wstring::npos &&
              tcp_text.find(L"jitter 7.5 ms") != std::wstring::npos &&
              tcp_text.find(L"UDP") == std::wstring::npos,
          "TCP metrics must be labelled with the TCP transport and all required outcomes");
    const std::wstring tcp_disabled_text =
        dns_benchmark_dns_metrics_text(tcp_metrics.tcp, L"TCP/53", false);
    check(tcp_disabled_text.find(L"TCP/53: Disabled") != std::wstring::npos &&
              tcp_disabled_text.find(L"no queries were sent") != std::wstring::npos &&
              tcp_disabled_text.find(L"loss") == std::wstring::npos &&
              tcp_disabled_text.find(L"0.0") == std::wstring::npos,
          "disabled TCP must show Disabled without loss or fake latency values");
    const std::wstring tcp_not_tested_text =
        dns_benchmark_dns_metrics_text(DnsBenchmarkDnsMetrics{}, L"TCP/53", true);
    check(tcp_not_tested_text.find(L"TCP/53: Not tested") != std::wstring::npos &&
              tcp_not_tested_text.find(L"no queries were sent") != std::wstring::npos &&
              tcp_not_tested_text.find(L"N/A") == std::wstring::npos,
          "TCP with no attempts must show Not tested instead of fake metrics");
    DnsBenchmarkDnsMetrics tcp_unsupported;
    tcp_unsupported.unsupported_queries = 2;
    const std::wstring tcp_unsupported_text =
        dns_benchmark_dns_metrics_text(tcp_unsupported, L"TCP/53", true);
    check(tcp_unsupported_text.find(L"TCP/53: Unsupported") != std::wstring::npos &&
              tcp_unsupported_text.find(L"no queries were sent") != std::wstring::npos,
          "unavailable TCP transport must show Unsupported without implying UDP fallback");
    const std::wstring summary_disabled =
        dns_benchmark_transport_summary_text(L"TCP/53", false, 0, 0, 0, 0.0);
    check(summary_disabled == L"TCP/53: Disabled",
          "disabled transport summary must not imply queries or loss");
    check(dns_benchmark_transport_summary_text(L"TCP/53", true, 0, 0, 0, 0.0) ==
              L"TCP/53: Not tested",
          "enabled transport with no attempts must summarize as Not tested");
    check(dns_benchmark_transport_summary_text(L"TCP/53", true, 0, 0, 2, 0.0) ==
              L"TCP/53: Unsupported",
          "enabled transport with only unsupported attempts must summarize as Unsupported");
    const std::wstring summary_tcp =
        dns_benchmark_transport_summary_text(L"TCP/53", true, 3, 2, 1, 40.0);
    check(summary_tcp.find(L"TCP/53: success 3") != std::wstring::npos &&
              summary_tcp.find(L"failed 2") != std::wstring::npos &&
              summary_tcp.find(L"loss 40.0%") != std::wstring::npos &&
              summary_tcp.find(L"unsupported 1") != std::wstring::npos &&
              summary_tcp.find(L"UDP") == std::wstring::npos,
          "per-transport summary must keep UDP and TCP outcomes separate");
}

void test_benchmark_ui_query_name_and_detailed_metrics_text() {
    using namespace ui::win32;
    const DnsBenchmarkUiState defaults;
    check(defaults.query_name == L"example.com" && !defaults.query_focus,
          "the benchmark query hostname must default to example.com");
    const auto blank = dns_benchmark_query_name_from_text(L"");
    const auto lower = dns_benchmark_query_name_from_text(L"example.com");
    const auto mixed = dns_benchmark_query_name_from_text(L"Example.COM.");
    const auto root = dns_benchmark_query_name_from_text(L".");
    check(blank && *blank == "example.com" && lower && *lower == "example.com" &&
              mixed && *mixed == "Example.COM." && root && *root == ".",
          "valid hostnames and the blank default must produce query names");
    check(!dns_benchmark_query_name_from_text(L"bad name") &&
              !dns_benchmark_query_name_from_text(L" example.com") &&
              !dns_benchmark_query_name_from_text(L"example.com ") &&
              !dns_benchmark_query_name_from_text(L"-bad.example") &&
              !dns_benchmark_query_name_from_text(L"bad..example") &&
              !dns_benchmark_query_name_from_text(L"ex\u00e4mple.com") &&
              !dns_benchmark_query_name_from_text(std::wstring(64, L'a') + L".com"),
          "malformed, whitespace, non-ASCII and overlong hostnames must be rejected");

    DnsBenchmarkDnsMetrics metrics;
    metrics.successful_queries = 4;
    metrics.first_response_ms = 12.0;
    metrics.subsequent_successful_queries = 3;
    metrics.subsequent_average_response_ms = 25.0;
    metrics.subsequent_median_response_ms = 20.0;
    metrics.failed_queries = 9;
    metrics.errors = 8;
    metrics.timeouts = 1;
    metrics.nodata_responses = 1;
    metrics.nxdomain_responses = 1;
    metrics.servfail_responses = 1;
    metrics.refused_responses = 1;
    metrics.truncated_responses = 1;
    metrics.other_rcode_responses = 1;
    metrics.malformed_responses = 1;
    metrics.transport_errors = 1;
    const std::wstring text = dns_benchmark_dns_metrics_text(metrics, L"TCP/53", true);
    check(text.find(L"first 12.0 ms") != std::wstring::npos &&
              text.find(L"repeat avg 25.0 ms") != std::wstring::npos &&
              text.find(L"repeat median 20.0 ms") != std::wstring::npos &&
              text.find(L"cache-affected") != std::wstring::npos &&
              text.find(L"NODATA 1") != std::wstring::npos &&
              text.find(L"NXDOMAIN 1") != std::wstring::npos &&
              text.find(L"SERVFAIL 1") != std::wstring::npos &&
              text.find(L"REFUSED 1") != std::wstring::npos &&
              text.find(L"truncated 1") != std::wstring::npos &&
              text.find(L"other-rcode 1") != std::wstring::npos &&
              text.find(L"malformed 1") != std::wstring::npos &&
              text.find(L"transport 1") != std::wstring::npos,
          "DNS text must show first/subsequent samples, median, cache caveat and detailed classes");
    DnsBenchmarkDnsMetrics single = metrics;
    single.subsequent_successful_queries = 0;
    single.subsequent_average_response_ms.reset();
    single.subsequent_median_response_ms.reset();
    const std::wstring single_text = dns_benchmark_dns_metrics_text(single, L"UDP/53", true);
    check(single_text.find(L"first 12.0 ms") != std::wstring::npos &&
              single_text.find(L"repeat avg") == std::wstring::npos &&
              single_text.find(L"cache-affected") == std::wstring::npos,
          "a single successful response must not fabricate repeated-sample statistics");
}

void test_benchmark_ui_simplified_ping_presentation() {
    using namespace ui::win32;
    DnsBenchmarkUiState defaults;
    check(!defaults.advanced_open,
          "Advanced Diagnostics must be collapsed by default so technical controls stay hidden");

    DnsBenchmarkSnapshot snapshot;
    snapshot.status = DnsBenchmarkStatus::Running;
    snapshot.plan.icmp_enabled = true;

    // A real ICMP reply must show green Ping even when every DNS query failed.
    DnsBenchmarkTargetMetrics metrics;
    metrics.dns.failed_queries = 5;
    metrics.dns.failure_percent = 100.0;
    metrics.icmp.sent = 5;
    metrics.icmp.received = 5;
    metrics.icmp.lost = 0;
    metrics.icmp.loss_percent = 0.0;
    metrics.icmp.latest_rtt_ms = 12.3;
    metrics.icmp.average_rtt_ms = 14.2;
    metrics.icmp.jitter_ms = 1.5;
    DnsBenchmarkPingStatusUi ping = dns_benchmark_ping_status(metrics, snapshot, false);
    check(ping.kind == DnsBenchmarkPingStatusUi::Kind::Reachable && ping.green &&
              ping.status == L"Reachable" && ping.latest == L"12.3 ms" &&
              ping.average == L"14.2 ms" && ping.jitter == L"1.5 ms" && ping.loss == L"0.0%",
          "successful ICMP must produce green Reachable Ping with RTT/jitter/loss even when DNS fails");

    // Live partial replies keep green Ping and report real loss/reply count.
    metrics.icmp.received = 3;
    metrics.icmp.lost = 2;
    metrics.icmp.loss_percent = 40.0;
    metrics.icmp.latest_rtt_ms = 15.0;
    metrics.icmp.average_rtt_ms = 16.0;
    metrics.icmp.jitter_ms = 2.0;
    ping = dns_benchmark_ping_status(metrics, snapshot, false);
    check(ping.green && ping.kind == DnsBenchmarkPingStatusUi::Kind::Reachable &&
              ping.status == L"Reachable (3/5 replies)" && ping.latest == L"15.0 ms" &&
              ping.average == L"16.0 ms" && ping.jitter == L"2.0 ms" && ping.loss == L"40.0%",
          "partial ICMP replies must stay green while showing replies and packet loss");

    // Jitter needs at least two successful samples; never fabricate it.
    metrics.icmp.jitter_ms.reset();
    metrics.icmp.latest_rtt_ms = 0.0;
    metrics.icmp.loss_percent = 33.333333;
    metrics.icmp.sent = 3;
    metrics.icmp.received = 2;
    metrics.icmp.lost = 1;
    ping = dns_benchmark_ping_status(metrics, snapshot, false);
    check(ping.latest == L"0.0 ms" && ping.jitter == L"N/A" && ping.loss == L"33.3%",
          "unavailable jitter must render N/A while real zero RTT and rounded loss remain valid");

    // All-loss ICMP is not green and has no fabricated latency.
    DnsBenchmarkTargetMetrics no_reply;
    no_reply.dns.failed_queries = 5;
    no_reply.icmp.sent = 5;
    no_reply.icmp.lost = 5;
    no_reply.icmp.timeouts = 4;
    no_reply.icmp.errors = 1;
    no_reply.icmp.loss_percent = 100.0;
    ping = dns_benchmark_ping_status(no_reply, snapshot, false);
    check(ping.kind == DnsBenchmarkPingStatusUi::Kind::NoReply && !ping.green &&
              ping.status == L"No reply" && ping.latest == L"N/A" && ping.average == L"N/A" &&
              ping.jitter == L"N/A" && ping.loss == L"100.0%",
          "ICMP with no replies must report No reply with N/A latency and real 100% loss");

    // Unsupported or blocked ICMP is neutral, never loss or a red Ping.
    DnsBenchmarkTargetMetrics unavailable;
    unavailable.icmp.unsupported = 3;
    unavailable.icmp.access_denied = 1;
    unavailable.icmp.not_sent = 1;
    ping = dns_benchmark_ping_status(unavailable, snapshot, false);
    check(ping.kind == DnsBenchmarkPingStatusUi::Kind::Unavailable && !ping.green &&
              ping.status == L"Unavailable" && ping.latest == L"N/A" &&
              ping.average == L"N/A" && ping.jitter == L"N/A" && ping.loss == L"N/A",
          "unsupported/access-denied/not-sent ICMP must be neutral Unavailable with N/A metrics");

    // Disabled ICMP overrides any stale metrics.
    DnsBenchmarkSnapshot disabled_snapshot = snapshot;
    disabled_snapshot.plan.icmp_enabled = false;
    ping = dns_benchmark_ping_status(metrics, disabled_snapshot, false);
    check(ping.kind == DnsBenchmarkPingStatusUi::Kind::Disabled && !ping.green &&
              ping.status == L"Disabled" && ping.latest == L"N/A" && ping.average == L"N/A" &&
              ping.jitter == L"N/A" && ping.loss == L"N/A",
          "disabled ICMP must show Disabled with N/A metrics rather than stale or fake values");

    // Not tested, testing and cancelled are distinct neutral states.
    DnsBenchmarkSnapshot idle_snapshot = snapshot;
    idle_snapshot.status = DnsBenchmarkStatus::Completed;
    const DnsBenchmarkTargetMetrics untouched;
    ping = dns_benchmark_ping_status(untouched, idle_snapshot, false);
    check(ping.kind == DnsBenchmarkPingStatusUi::Kind::NotTested && !ping.green &&
              ping.status == L"Not tested" && ping.latest == L"N/A" && ping.loss == L"N/A",
          "untouched ICMP must show Not tested with N/A metrics");
    ping = dns_benchmark_ping_status(untouched, snapshot, false);
    check(ping.kind == DnsBenchmarkPingStatusUi::Kind::Testing && !ping.green &&
              ping.status == L"Testing...",
          "running ICMP with no replies yet must show Testing, not failure");
    DnsBenchmarkTargetMetrics cancelled;
    cancelled.icmp.cancelled = 2;
    ping = dns_benchmark_ping_status(cancelled, snapshot, false);
    check(ping.kind == DnsBenchmarkPingStatusUi::Kind::Cancelled && !ping.green &&
              ping.status == L"Cancelled" && ping.latest == L"N/A" && ping.loss == L"N/A",
          "cancelled ICMP must be neutral Cancelled without fabricated metrics");
    ping = dns_benchmark_ping_status(untouched, idle_snapshot, true);
    check(ping.kind == DnsBenchmarkPingStatusUi::Kind::Cancelled && !ping.green,
          "stopping a benchmark must mark untouched Ping rows Cancelled, not No reply");

    // IPv4 and IPv6 servers keep independent results and Ping rows.
    DnsBenchmarkSnapshot dual;
    dual.status = DnsBenchmarkStatus::Completed;
    dual.plan.icmp_enabled = true;
    DnsBenchmarkTargetMetrics ipv4;
    ipv4.target = DnsBenchmarkTarget{"1.1.1.1", DnsProtocol::Ipv4, "Cloudflare"};
    ipv4.completed = true;
    ipv4.icmp.sent = 5;
    ipv4.icmp.received = 5;
    ipv4.icmp.lost = 0;
    ipv4.icmp.loss_percent = 0.0;
    ipv4.icmp.latest_rtt_ms = 10.0;
    ipv4.icmp.average_rtt_ms = 11.0;
    ipv4.icmp.jitter_ms = 0.5;
    DnsBenchmarkTargetMetrics ipv6;
    ipv6.target = DnsBenchmarkTarget{"2606:4700:4700::1111", DnsProtocol::Ipv6, "Cloudflare IPv6"};
    ipv6.completed = true;
    ipv6.icmp.sent = 5;
    ipv6.icmp.received = 4;
    ipv6.icmp.lost = 1;
    ipv6.icmp.loss_percent = 20.0;
    ipv6.icmp.latest_rtt_ms = 22.5;
    ipv6.icmp.average_rtt_ms = 20.0;
    ipv6.icmp.jitter_ms = 1.2;
    dual.targets = {ipv4, ipv6};
    const DnsBenchmarkPingStatusUi ping4 = dns_benchmark_ping_status(dual.targets[0], dual, false);
    const DnsBenchmarkPingStatusUi ping6 = dns_benchmark_ping_status(dual.targets[1], dual, false);
    check(dual.targets[0].target.protocol == DnsProtocol::Ipv4 &&
              dual.targets[1].target.protocol == DnsProtocol::Ipv6 &&
              dual.targets[0].target.server_address == "1.1.1.1" &&
              dual.targets[1].target.server_address == "2606:4700:4700::1111" &&
              ping4.green && ping6.green && ping4.latest == L"10.0 ms" &&
              ping6.latest == L"22.5 ms" && ping4.loss == L"0.0%" && ping6.loss == L"20.0%" &&
              ping6.status == L"Reachable (4/5 replies)",
          "IPv4 and IPv6 targets must keep separate addresses, protocols and Ping results");
}

}  // namespace

void run_dns_catalog_tests() {
    test_json_lite();
    test_dns_address_validation();
    test_dns_address_canonical();
    test_dns_address_classification();
    test_dns_config_matches();
    test_seed_import();
    test_seed_filtering();
    test_malformed_seed_records();
    test_custom_entries();
    test_builtin_removal();
    test_builtin_editing();
    test_builtin_override_persistence();
    test_persistence();
    test_address_warnings_for_custom_entries();
    test_benchmark_ui_count_and_concurrency_helpers();
    test_benchmark_ui_literal_target_helpers();
    test_benchmark_ui_summary_and_protocol_text();
    test_benchmark_ui_query_name_and_detailed_metrics_text();
    test_benchmark_ui_simplified_ping_presentation();
}
}  // namespace mnm

int main() {
    try {
        mnm::run_dns_catalog_tests();
    } catch (const std::exception& error) {
        std::cerr << "dns catalog tests failed: " << error.what() << '\n';
        return 1;
    }
    std::cout << "dns catalog tests passed\n";
    return 0;
}
