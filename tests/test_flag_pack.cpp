#include "mnm/app/flag_pack.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace mnm;

namespace {
void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

std::vector<std::uint8_t> load_bundle() {
    const std::filesystem::path source_relative = std::filesystem::path(__FILE__).parent_path() /
                                                  ".." / "src" / "ui" / "win32" / "flags.pack";
    const std::filesystem::path candidates[] = {
        source_relative, std::filesystem::path("src") / "ui" / "win32" / "flags.pack",
        std::filesystem::path("flags.pack")};
    for (const auto& path : candidates) {
        std::ifstream input(path, std::ios::binary);
        if (!input) continue;
        std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(input)),
                                        std::istreambuf_iterator<char>());
        if (!bytes.empty()) return bytes;
    }
    throw std::runtime_error("flags.pack could not be opened");
}

void append_u16(std::vector<std::uint8_t>& out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFu));
}

void append_u32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 24) & 0xFFu));
}

std::vector<std::uint8_t> make_pack(const std::vector<std::pair<std::string, std::string>>& entries) {
    const std::size_t header = 8 + 2 + entries.size() * 12;
    std::vector<std::uint8_t> out;
    const std::string magic = "MNMFLAG1";
    out.insert(out.end(), magic.begin(), magic.end());
    append_u16(out, static_cast<std::uint16_t>(entries.size()));
    std::uint32_t offset = static_cast<std::uint32_t>(header);
    for (const auto& entry : entries) {
        out.push_back(static_cast<std::uint8_t>(entry.first[0]));
        out.push_back(static_cast<std::uint8_t>(entry.first[1]));
        append_u16(out, 0);
        append_u32(out, offset);
        append_u32(out, static_cast<std::uint32_t>(entry.second.size()));
        offset += static_cast<std::uint32_t>(entry.second.size());
    }
    for (const auto& entry : entries) {
        out.insert(out.end(), entry.second.begin(), entry.second.end());
    }
    return out;
}

void test_synthetic_packs() {
    const auto bytes = make_pack({{"DE", "germany"}, {"US", "united-states"}});
    const auto parsed = FlagPack::parse(bytes);
    check(parsed.has_value(), "well-formed synthetic pack must parse");
    check(parsed->size() == 2, "synthetic pack entry count must match");
    const auto de = parsed->find("DE");
    check(de.size() == 7 && std::string(de.begin(), de.end()) == "germany",
          "DE payload must be addressable");
    const auto us_lower = parsed->find("us");
    check(us_lower.size() == 13 && std::string(us_lower.begin(), us_lower.end()) == "united-states",
          "lookup must be case-insensitive");
    check(parsed->find("FR").empty(), "missing code must return an empty span");
    check(parsed->find("USA").empty(), "three-letter code must be rejected");
    check(parsed->find("D1").empty(), "non-letter code must be rejected");
    check(parsed->find("").empty(), "empty code must be rejected");
    const auto codes = parsed->codes();
    check(codes.size() == 2 && codes[0] == "DE" && codes[1] == "US",
          "codes() must enumerate the table in order");

    check(!FlagPack::parse(std::vector<std::uint8_t>{}).has_value(), "empty buffer must be rejected");
    check(!FlagPack::parse(std::vector<std::uint8_t>(10, 0)).has_value(),
          "bad magic must be rejected");

    const auto tail = make_pack({{"DE", "x"}});
    auto tail_truncated = tail;
    tail_truncated.resize(tail_truncated.size() - 1);
    check(!FlagPack::parse(tail_truncated).has_value(),
          "payload shorter than the table size must be rejected");

    auto unsorted = make_pack({{"US", "u"}, {"DE", "d"}});
    check(!FlagPack::parse(unsorted).has_value(), "unsorted entries must be rejected");
    auto duplicate = make_pack({{"DE", "d"}, {"DE", "d"}});
    check(!FlagPack::parse(duplicate).has_value(), "duplicate entries must be rejected");

    auto reserved = make_pack({{"DE", "d"}});
    reserved[10 + 2] = 1;  // non-zero reserved field
    check(!FlagPack::parse(reserved).has_value(), "non-zero reserved entry field must be rejected");

    auto bad_code = make_pack({{"D1", "d"}});
    check(!FlagPack::parse(bad_code).has_value(), "non-letter table code must be rejected");
}

const char* const kIsoAlpha2 =
    "AD AE AF AG AI AL AM AO AQ AR AS AT AU AW AX AZ BA BB BD BE BF BG BH BI BJ BL BM BN BO BQ "
    "BR BS BT BV BW BY BZ CA CC CD CF CG CH CI CK CL CM CN CO CR CU CV CW CX CY CZ DE DJ DK DM DO "
    "DZ EC EE EG EH ER ES ET FI FJ FK FM FO FR GA GB GD GE GF GG GH GI GL GM GN GP GQ GR GS GT GU "
    "GW GY HK HM HN HR HT HU ID IE IL IM IN IO IQ IR IS IT JE JM JO JP KE KG KH KI KM KN KP KR KW "
    "KY KZ LA LB LC LI LK LR LS LT LU LV LY MA MC MD ME MF MG MH MK ML MM MN MO MP MQ MR MS MT MU "
    "MV MW MX MY MZ NA NC NE NF NG NI NL NO NP NR NU NZ OM PA PE PF PG PH PK PL PM PN PR PS PT PW "
    "PY QA RE RO RS RU RW SA SB SC SD SE SG SH SI SJ SK SL SM SN SO SR SS ST SV SX SY SZ TC TD TF "
    "TG TH TJ TK TL TM TN TO TR TT TV TW TZ UA UG UM US UY UZ VA VC VE VG VI VN VU WF WS YE YT ZA "
    "ZM ZW";

void test_bundled_pack() {
    const std::vector<std::uint8_t> bytes = load_bundle();
    const auto parsed = FlagPack::parse(bytes);
    check(parsed.has_value(), "bundled flags.pack must parse");
    check(parsed->size() == 257, "bundled pack must contain 257 two-letter flags");

    std::vector<std::string> iso;
    {
        std::string token;
        for (const char c : std::string_view(kIsoAlpha2)) {
            if (c == ' ') {
                if (!token.empty()) iso.push_back(token);
                token.clear();
            } else {
                token.push_back(c);
            }
        }
        if (!token.empty()) iso.push_back(token);
    }
    check(iso.size() == 249, "test ISO list must contain 249 codes");
    const std::uint8_t signature[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    for (const auto& code : iso) {
        const auto png = parsed->find(code);
        check(png.size() > sizeof(signature), "every ISO 3166-1 alpha-2 code needs a bundled PNG");
        check(std::equal(std::begin(signature), std::end(signature), png.begin()),
              "bundled flag payload must be a PNG");
    }

    // Non-ISO codes commonly returned for special jurisdictions stay supported.
    for (const char* code : {"EU", "XK", "UN", "XX"}) {
        check(!parsed->find(code).empty(), "special flag code must be present");
    }
    check(parsed->find("ZZ").empty(), "unknown code must fall back to the placeholder");
    check(parsed->find("zz").empty(), "unknown lowercase code must fall back to the placeholder");
    check(parsed->find("1A").empty(), "malformed code must fall back to the placeholder");

    std::set<std::string> unique;
    for (const auto code : parsed->codes()) {
        unique.emplace(code);
        check(code.size() == 2, "enumerated code must be two letters");
        check(!parsed->find(code).empty(), "enumerated code must resolve");
    }
    check(unique.size() == 257, "enumerated codes must be unique");
}
}  // namespace

int main() {
    try {
        test_synthetic_packs();
        test_bundled_pack();
    } catch (const std::exception& exception) {
        std::cerr << "flag pack test failed: " << exception.what() << '\n';
        return 1;
    }
    std::cout << "flag pack tests passed\n";
    return 0;
}
