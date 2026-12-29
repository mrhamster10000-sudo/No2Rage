// Included before the project header because dns_catalog.hpp uses
// std::uint64_t without including <cstdint> itself.
#include <cstdint>

#include "mnm/app/dns_catalog.hpp"

#include "mnm/app/dns_address.hpp"
#include "mnm/app/json_lite.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace mnm {
namespace {
namespace fs = std::filesystem;

constexpr std::size_t kMaxStateFileBytes = 1024u * 1024u;  // 1 MiB
constexpr std::size_t kMaxCustomNameBytes = 80;
constexpr std::size_t kMaxCustomIdBytes = 128;

void set_error(std::string* error, std::string message) {
    if (error != nullptr) *error = std::move(message);
}

void clear_error(std::string* error) {
    if (error != nullptr) error->clear();
}

bool is_ascii_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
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

bool contains_case_insensitive(std::string_view haystack, std::string_view needle_lower) {
    if (needle_lower.empty()) return true;
    if (haystack.size() < needle_lower.size()) return false;
    const std::string lowered = lower_ascii(haystack);
    return lowered.find(needle_lower) != std::string::npos;
}

bool has_control_character(std::string_view text) noexcept {
    for (const char c : text) {
        const unsigned char byte = static_cast<unsigned char>(c);
        if (byte < 0x20u || byte == 0x7Fu) return true;
    }
    return false;
}

char lower_hex_digit(std::uint64_t value) noexcept {
    value &= 0x0Fu;
    return static_cast<char>(value < 10 ? '0' + value : 'a' + (value - 10));
}

bool number_to_int(const json::Value& value, int& out) noexcept {
    if (value.type != json::Value::Type::Number) return false;
    double integral = 0.0;
    if (std::modf(value.number, &integral) != 0.0) return false;
    const double minimum = static_cast<double>(std::numeric_limits<int>::min());
    const double maximum = static_cast<double>(std::numeric_limits<int>::max());
    if (value.number < minimum || value.number > maximum) return false;
    out = static_cast<int>(integral);
    return true;
}

std::string number_text(double value) {
    const std::string text = json::stringify(json::make_number(value));
    return text;
}

// ---- JSON field readers ----------------------------------------------------
bool require_string_field(const json::Value& object, std::string_view key, std::string& out,
                          std::string* error, const std::string& context) {
    const json::Value* value = object.find(key);
    if (value == nullptr) {
        set_error(error, context + " is missing the required '" + std::string(key) + "' field.");
        return false;
    }
    if (value->type != json::Value::Type::String) {
        set_error(error, context + " field '" + std::string(key) + "' must be a string.");
        return false;
    }
    out = value->string;
    return true;
}

// Absent or null yields an empty string; any other type is a malformed record.
bool optional_string_field(const json::Value& object, std::string_view key, std::string& out,
                           std::string* error, const std::string& context) {
    const json::Value* value = object.find(key);
    if (value == nullptr || value->type == json::Value::Type::Null) {
        out.clear();
        return true;
    }
    if (value->type != json::Value::Type::String) {
        set_error(error, context + " field '" + std::string(key) + "' must be a string or null.");
        return false;
    }
    out = value->string;
    return true;
}

bool require_protocol_field(const json::Value& object, std::string_view key, DnsProtocol& out,
                            std::string* error, const std::string& context) {
    const json::Value* value = object.find(key);
    if (value == nullptr) {
        set_error(error, context + " is missing the required '" + std::string(key) + "' field.");
        return false;
    }
    if (value->type != json::Value::Type::Number) {
        set_error(error, context + " field '" + std::string(key) + "' must be the number 4 or 6.");
        return false;
    }
    if (value->number == 4.0) {
        out = DnsProtocol::Ipv4;
        return true;
    }
    if (value->number == 6.0) {
        out = DnsProtocol::Ipv6;
        return true;
    }
    set_error(error, context + " field '" + std::string(key) + "' must be 4 or 6.");
    return false;
}

bool require_category_field(const json::Value& object, std::string_view key, DnsCategory& out,
                            std::string* error, const std::string& context) {
    std::string id;
    if (!require_string_field(object, key, id, error, context)) return false;
    const std::optional<DnsCategory> category = dns_category_from_seed_id(id);
    if (!category.has_value()) {
        set_error(error, context + " has unknown category '" + id +
                              "' (expected 'default', 'family' or 'secure').");
        return false;
    }
    out = *category;
    return true;
}

bool optional_bool_field(const json::Value& object, std::string_view key, bool& out,
                         std::string* error, const std::string& context) {
    const json::Value* value = object.find(key);
    if (value == nullptr) {
        out = false;
        return true;
    }
    if (value->type != json::Value::Type::Bool) {
        set_error(error, context + " field '" + std::string(key) + "' must be a boolean.");
        return false;
    }
    out = value->boolean;
    return true;
}

// ---- State file I/O --------------------------------------------------------
enum class FileState { Missing, Loaded, Failed };

FileState read_state_file(const fs::path& path, std::string& contents, std::string* error) {
    contents.clear();
    std::error_code ec;
    const bool exists = fs::exists(path, ec);
    if (ec) {
        set_error(error, "Could not inspect DNS catalog state file: " + ec.message());
        return FileState::Failed;
    }
    if (!exists) return FileState::Missing;

    std::error_code type_ec;
    const bool regular = fs::is_regular_file(path, type_ec);
    if (type_ec || !regular) {
        set_error(error, "DNS catalog state path is not a regular file.");
        return FileState::Failed;
    }

    std::ifstream in(path, std::ios::binary);
    if (!in) {
        set_error(error, "Could not open DNS catalog state file for reading.");
        return FileState::Failed;
    }
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size < 0) {
        set_error(error, "Could not determine the size of the DNS catalog state file.");
        return FileState::Failed;
    }
    if (static_cast<std::uint64_t>(size) > kMaxStateFileBytes) {
        set_error(error, "DNS catalog state file is larger than the 1 MiB limit.");
        return FileState::Failed;
    }
    in.seekg(0, std::ios::beg);
    std::string buffer(static_cast<std::size_t>(size), '\0');
    if (!buffer.empty() && !in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()))) {
        set_error(error, "Could not read the DNS catalog state file.");
        return FileState::Failed;
    }
    contents = std::move(buffer);
    return FileState::Loaded;
}

bool write_state_file(const fs::path& path, const std::string& contents, std::string* error) {
    const fs::path parent = path.parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        fs::create_directories(parent, ec);
        if (ec) {
            set_error(error, "Could not create the DNS catalog state directory: " + ec.message());
            return false;
        }
    }
    static std::atomic<unsigned> temporary_sequence{0};
    fs::path temporary = path;
    temporary += ".tmp";
    temporary += std::to_string(temporary_sequence.fetch_add(1) + 1);
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (!out) {
            set_error(error, "Could not open a temporary DNS catalog state file for writing.");
            return false;
        }
        out.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        out.flush();
        if (!out) {
            out.close();
            std::error_code ignored;
            fs::remove(temporary, ignored);
            set_error(error, "Could not write the DNS catalog state file.");
            return false;
        }
    }
#ifdef _WIN32
    if (!MoveFileExW(temporary.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD code = GetLastError();
        std::error_code ignored;
        fs::remove(temporary, ignored);
        set_error(error, "Could not replace the DNS catalog state file: " +
                             std::error_code(static_cast<int>(code), std::system_category()).message());
        return false;
    }
#else
    std::error_code ec;
    fs::rename(temporary, path, ec);
    if (ec) {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        set_error(error, "Could not replace the DNS catalog state file: " + ec.message());
        return false;
    }
#endif
    return true;
}

// ---- Address metadata ------------------------------------------------------
// Preserved seed metadata is authoritative for built-in entries where it was
// supplied, otherwise every present address is assessed directly. Invalid
// addresses always count as non-global. When an override replaces the addresses
// of a built-in entry, the preserved metadata describes the original addresses
// and must not be used, so the overridden addresses are assessed directly.
struct AddressWarningInfo {
    std::vector<std::string> addresses;
    std::size_t invalid_count = 0;
};

AddressWarningInfo collect_non_global_addresses(const DnsCatalogEntry& entry,
                                                const DnsBuiltinOverride* override) {
    AddressWarningInfo info;
    const bool overridden = override != nullptr;
    if (!overridden && entry.built_in && !entry.address_metadata.empty()) {
        for (const DnsAddressMetadata& metadata : entry.address_metadata) {
            if (metadata.address.empty()) continue;
            if (metadata.is_global && !metadata.is_private && !metadata.is_loopback &&
                !metadata.is_link_local) {
                continue;
            }
            info.addresses.push_back(metadata.address);
        }
        return info;
    }
    const std::string primary = overridden ? override->primary : entry.primary;
    const std::string secondary = overridden ? override->secondary : entry.secondary;
    const std::string addresses[2] = {primary, secondary};
    for (const std::string& address : addresses) {
        if (address.empty()) continue;
        const DnsAddressAssessment assessment = assess_dns_address(entry.protocol, address);
        if (assessment.is_global && !assessment.is_private && !assessment.is_loopback &&
            !assessment.is_link_local) {
            continue;
        }
        if (assessment.classification == DnsAddressClass::Unknown) ++info.invalid_count;
        info.addresses.push_back(address);
    }
    return info;
}

const DnsCatalogEntry* find_seed_entry(const DnsCatalogSeed& seed, std::string_view id) {
    for (const DnsCatalogEntry& entry : seed.entries) {
        if (entry.id == id) return &entry;
    }
    return nullptr;
}

const DnsBuiltinOverride* find_override(const std::vector<DnsBuiltinOverride>& overrides,
                                        std::string_view id) {
    for (const DnsBuiltinOverride& entry : overrides) {
        if (entry.id == id) return &entry;
    }
    return nullptr;
}

// An override only applies to a built-in entry when its addresses belong to the
// entry's IP version. edit_builtin enforces that; this guard also covers an
// override loaded before the matching seed was imported.
bool override_applies_to(const DnsCatalogEntry& entry, const DnsBuiltinOverride& override) {
    if (!entry.built_in) return false;
    if (!is_valid_dns_address(entry.protocol, override.primary)) return false;
    if (!override.secondary.empty() && !is_valid_dns_address(entry.protocol, override.secondary)) {
        return false;
    }
    return true;
}

// Applies an override to the copy of a built-in entry that is handed out to
// callers. Everything except name, primary and secondary stays exactly as the
// seed supplied it.
DnsCatalogEntry apply_override(const DnsCatalogEntry& entry, const DnsBuiltinOverride* override) {
    DnsCatalogEntry result = entry;
    if (override != nullptr && override_applies_to(entry, *override)) {
        result.name = override->name;
        result.primary = override->primary;
        result.secondary = override->secondary;
    }
    return result;
}

// The override that is actually in effect for `entry`, or nullptr.
const DnsBuiltinOverride* effective_override(const DnsCatalogEntry& entry,
                                             const std::vector<DnsBuiltinOverride>& overrides) {
    if (!entry.built_in) return nullptr;
    const DnsBuiltinOverride* override = find_override(overrides, entry.id);
    if (override == nullptr || !override_applies_to(entry, *override)) return nullptr;
    return override;
}

DnsCustomEntryInput trimmed_input(const DnsCustomEntryInput& input) {
    DnsCustomEntryInput cleaned;
    cleaned.name = trim_ascii(input.name);
    cleaned.protocol = input.protocol;
    cleaned.primary = trim_ascii(input.primary);
    cleaned.secondary = trim_ascii(input.secondary);
    return cleaned;
}

// Fills an override from a state file record. The built-in entry may be unknown
// (state can be loaded before the seed is imported), in which case the address
// family is inferred from the primary address so malformed content is still
// rejected instead of being stored.
bool parse_builtin_override_record(const json::Value& record, const DnsCatalogEntry* seed_entry,
                                   DnsBuiltinOverride& out, std::string* error,
                                   const std::string& context) {
    if (record.type != json::Value::Type::Object) {
        set_error(error, context + " must be a JSON object.");
        return false;
    }
    std::string id;
    if (!require_string_field(record, "id", id, error, context)) return false;
    if (id.empty() || id.size() > kMaxCustomIdBytes || has_control_character(id)) {
        set_error(error, context + " has an invalid 'id' (a non-empty string without control "
                              "characters is required).");
        return false;
    }
    std::string name;
    if (!require_string_field(record, "name", name, error, context)) return false;
    std::string primary;
    if (!require_string_field(record, "primary", primary, error, context)) return false;
    std::string secondary;
    if (!optional_string_field(record, "secondary", secondary, error, context)) return false;

    DnsProtocol protocol = DnsProtocol::Ipv4;
    if (seed_entry != nullptr) {
        protocol = seed_entry->protocol;
    } else if (is_valid_dns_address(DnsProtocol::Ipv4, trim_ascii(primary))) {
        protocol = DnsProtocol::Ipv4;
    } else if (is_valid_dns_address(DnsProtocol::Ipv6, trim_ascii(primary))) {
        protocol = DnsProtocol::Ipv6;
    } else {
        set_error(error, context + " has an invalid 'primary' address '" + primary +
                              "' (expected a valid IPv4 or IPv6 address).");
        return false;
    }

    DnsCustomEntryInput input;
    input.name = name;
    input.protocol = protocol;
    input.primary = primary;
    input.secondary = secondary;
    std::string validation_error;
    if (!DnsCatalog::validate_custom_input(input, &validation_error)) {
        set_error(error, context + ": " + validation_error);
        return false;
    }
    const DnsCustomEntryInput cleaned = trimmed_input(input);
    out = DnsBuiltinOverride{};
    out.id = id;
    out.name = cleaned.name;
    out.primary = cleaned.primary;
    out.secondary = cleaned.secondary;
    return true;
}

bool id_in_use(const DnsCatalogSeed& seed, const std::vector<DnsCatalogEntry>& custom,
               std::string_view id) {
    for (const DnsCatalogEntry& entry : custom) {
        if (entry.id == id) return true;
    }
    for (const DnsCatalogEntry& entry : seed.entries) {
        if (entry.id == id) return true;
    }
    return false;
}

// FNV-1a over the entry content; no random_device and no wall-clock time are
// used, so generated ids stay stable and reproducible.
std::uint64_t content_hash(const DnsCustomEntryInput& input) {
    std::uint64_t hash = 1469598103934665603ull;
    auto mix = [&hash](std::string_view text) {
        for (const char c : text) {
            hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(c));
            hash *= 1099511628211ull;
        }
    };
    mix(input.name);
    mix("\x1f");
    mix(input.primary);
    mix("\x1f");
    mix(input.secondary);
    return hash;
}

std::string hex16(std::uint64_t value) {
    std::string digits(16, '0');
    for (int i = 15; i >= 0; --i) {
        digits[static_cast<std::size_t>(i)] = lower_hex_digit(value);
        value >>= 4;
    }
    return digits;
}

// Rejects a primary or secondary address that is already used by another
// visible entry of the same protocol. `excluded_id` skips the entry being edited.
bool reject_duplicate_addresses(const std::vector<DnsCatalogEntry>& visible,
                                const DnsCustomEntryInput& input, std::string_view excluded_id,
                                std::string* error) {
    const std::string primary = canonical_dns_address(input.protocol, trim_ascii(input.primary));
    const std::string secondary =
        input.secondary.empty() ? std::string()
                                : canonical_dns_address(input.protocol, trim_ascii(input.secondary));
    for (const DnsCatalogEntry& entry : visible) {
        if (!excluded_id.empty() && entry.id == excluded_id) continue;
        if (entry.protocol != input.protocol) continue;
        const std::string entry_primary = canonical_dns_address(entry.protocol, entry.primary);
        const std::string entry_secondary =
            entry.secondary.empty() ? std::string()
                                    : canonical_dns_address(entry.protocol, entry.secondary);
        const std::string label = entry.name.empty() ? entry.id : entry.name;
        if (!primary.empty() &&
            (primary == entry_primary || (!entry_secondary.empty() && primary == entry_secondary))) {
            set_error(error, "The primary address " + primary + " is already used by '" + label + "'.");
            return false;
        }
        if (!secondary.empty() &&
            (secondary == entry_primary || (!entry_secondary.empty() && secondary == entry_secondary))) {
            set_error(error,
                      "The secondary address " + secondary + " is already used by '" + label + "'.");
            return false;
        }
    }
    return true;
}

// "custom-<16 hex>" from a stable content hash plus a monotonic counter; the
// counter guarantees uniqueness without random_device or wall-clock time.
std::string generate_custom_id(const DnsCatalogSeed& seed,
                               const std::vector<DnsCatalogEntry>& custom,
                               const DnsCustomEntryInput& input, std::uint64_t& counter) {
    const std::uint64_t hash = content_hash(input);
    for (;;) {
        ++counter;
        std::uint64_t mixed = hash ^ (counter * 0x9E3779B97F4A7C15ull);
        mixed ^= mixed >> 30;
        mixed *= 0xBF58476D1CE4E5B9ull;
        mixed ^= mixed >> 27;
        mixed *= 0x94D049BB133111EBull;
        mixed ^= mixed >> 31;
        const std::string id = "custom-" + hex16(mixed);
        if (!id_in_use(seed, custom, id)) return id;
    }
}

bool parse_custom_entry_record(const json::Value& record, DnsCatalogEntry& out, std::string* error,
                               const std::string& context) {
    if (record.type != json::Value::Type::Object) {
        set_error(error, context + " must be a JSON object.");
        return false;
    }
    std::string id;
    if (!require_string_field(record, "id", id, error, context)) return false;
    if (id.empty() || id.size() > kMaxCustomIdBytes || has_control_character(id)) {
        set_error(error, context + " has an invalid 'id' (a non-empty string without control "
                              "characters is required).");
        return false;
    }
    std::string name;
    if (!require_string_field(record, "name", name, error, context)) return false;
    DnsProtocol protocol = DnsProtocol::Ipv4;
    if (!require_protocol_field(record, "ipVersion", protocol, error, context)) return false;
    std::string primary;
    if (!require_string_field(record, "primary", primary, error, context)) return false;
    std::string secondary;
    if (!optional_string_field(record, "secondary", secondary, error, context)) return false;

    DnsCustomEntryInput input;
    input.name = name;
    input.protocol = protocol;
    input.primary = primary;
    input.secondary = secondary;
    std::string validation_error;
    if (!DnsCatalog::validate_custom_input(input, &validation_error)) {
        set_error(error, context + ": " + validation_error);
        return false;
    }
    const DnsCustomEntryInput cleaned = trimmed_input(input);
    out = DnsCatalogEntry{};
    out.id = id;
    out.name = cleaned.name;
    out.category = DnsCategory::Custom;
    out.protocol = cleaned.protocol;
    out.primary = cleaned.primary;
    out.secondary = cleaned.secondary;
    out.source_flag.clear();
    out.source_occurrences.clear();
    out.address_metadata.clear();
    out.built_in = false;
    out.availability_verified = false;
    out.speed_verified = false;
    out.security_verified = false;
    return true;
}
}  // namespace

const char* dns_category_name(DnsCategory category) noexcept {
    switch (category) {
    case DnsCategory::General:
        return "General";
    case DnsCategory::Family:
        return "Family";
    case DnsCategory::Secure:
        return "Secure";
    case DnsCategory::Custom:
        return "Custom";
    }
    return "General";
}

std::optional<DnsCategory> dns_category_from_seed_id(std::string_view id) noexcept {
    if (id == "default") return DnsCategory::General;
    if (id == "family") return DnsCategory::Family;
    if (id == "secure") return DnsCategory::Secure;
    return std::nullopt;
}

std::optional<DnsCatalogSeed> parse_dns_catalog_seed(std::string_view json_text, std::string* error) {
    clear_error(error);
    std::string parse_error;
    const std::optional<json::Value> root = json::parse(json_text, &parse_error);
    if (!root.has_value()) {
        set_error(error, "DNS catalog seed is not valid JSON: " + parse_error);
        return std::nullopt;
    }
    if (root->type != json::Value::Type::Object) {
        set_error(error, "DNS catalog seed must be a JSON object.");
        return std::nullopt;
    }

    DnsCatalogSeed seed;
    if (const json::Value* version = root->find("schemaVersion")) {
        if (version->type != json::Value::Type::Number) {
            set_error(error, "DNS catalog seed field 'schemaVersion' must be a number.");
            return std::nullopt;
        }
        if (version->number != 1.0) {
            set_error(error, "Unsupported DNS catalog seed schemaVersion " + number_text(version->number) +
                                 "; expected 1.");
            return std::nullopt;
        }
        seed.schema_version = 1;
    }
    if (const json::Value* catalog = root->find("catalog")) {
        if (catalog->type != json::Value::Type::String) {
            set_error(error, "DNS catalog seed field 'catalog' must be a string.");
            return std::nullopt;
        }
        seed.catalog_name = catalog->string;
    }

    if (const json::Value* provenance = root->find("provenance")) {
        if (provenance->type != json::Value::Type::Object) {
            set_error(error, "DNS catalog seed field 'provenance' must be an object.");
            return std::nullopt;
        }
        if (const json::Value* files = provenance->find("files")) {
            if (files->type != json::Value::Type::Array) {
                set_error(error, "DNS catalog seed field 'provenance.files' must be an array.");
                return std::nullopt;
            }
            for (const json::Value& file_value : files->array) {
                if (file_value.type == json::Value::Type::String) {
                    seed.provenance.files.push_back(file_value.string);
                } else if (file_value.type == json::Value::Type::Object) {
                    const json::Value* name = file_value.find("name");
                    if (name == nullptr || name->type != json::Value::Type::String) {
                        set_error(error,
                                  "DNS catalog seed 'provenance.files' entries must be strings or "
                                  "objects with a string 'name'.");
                        return std::nullopt;
                    }
                    seed.provenance.files.push_back(name->string);
                } else {
                    set_error(error,
                              "DNS catalog seed 'provenance.files' entries must be strings or "
                              "objects with a string 'name'.");
                    return std::nullopt;
                }
            }
        }
        if (const json::Value* raw = provenance->find("rawEntriesParsed")) {
            if (!number_to_int(*raw, seed.provenance.raw_entries_parsed)) {
                set_error(error, "DNS catalog seed field 'provenance.rawEntriesParsed' must be a "
                                 "number.");
                return std::nullopt;
            }
        }
        if (const json::Value* unique = provenance->find("uniqueEntries")) {
            if (!number_to_int(*unique, seed.provenance.unique_entries)) {
                set_error(error, "DNS catalog seed field 'provenance.uniqueEntries' must be a number.");
                return std::nullopt;
            }
        }
        if (!optional_string_field(*provenance, "deduplication", seed.provenance.deduplication,
                                   error, "DNS catalog seed 'provenance'")) {
            return std::nullopt;
        }
        if (!optional_string_field(*provenance, "important", seed.provenance.important, error,
                                   "DNS catalog seed 'provenance'")) {
            return std::nullopt;
        }
    }

    if (const json::Value* groups = root->find("groups")) {
        if (groups->type != json::Value::Type::Array) {
            set_error(error, "DNS catalog seed field 'groups' must be an array.");
            return std::nullopt;
        }
        for (std::size_t index = 0; index < groups->array.size(); ++index) {
            const json::Value& group = groups->array[index];
            const std::string context = "DNS catalog seed group " + std::to_string(index + 1);
            if (group.type != json::Value::Type::Object) {
                set_error(error, context + " must be a JSON object.");
                return std::nullopt;
            }
            DnsCategoryGroup parsed;
            if (!require_string_field(group, "id", parsed.id, error, context)) return std::nullopt;
            if (!require_string_field(group, "label", parsed.label, error, context)) {
                return std::nullopt;
            }
            seed.groups.push_back(std::move(parsed));
        }
    }

    const json::Value* entries = root->find("entries");
    if (entries == nullptr) {
        set_error(error, "DNS catalog seed is missing the required 'entries' array.");
        return std::nullopt;
    }
    if (entries->type != json::Value::Type::Array) {
        set_error(error, "DNS catalog seed field 'entries' must be an array.");
        return std::nullopt;
    }

    seed.entries.reserve(entries->array.size());
    for (std::size_t index = 0; index < entries->array.size(); ++index) {
        const json::Value& record = entries->array[index];
        const std::string position = "DNS catalog seed entry " + std::to_string(index + 1);
        if (record.type != json::Value::Type::Object) {
            set_error(error, position + " must be a JSON object.");
            return std::nullopt;
        }

        DnsCatalogEntry entry;
        std::string id;
        if (!require_string_field(record, "id", id, error, position)) return std::nullopt;
        if (id.empty()) {
            set_error(error, position + " has an empty 'id'.");
            return std::nullopt;
        }
        const std::string context = position + " ('" + id + "')";
        entry.id = std::move(id);

        if (!require_string_field(record, "name", entry.name, error, context)) return std::nullopt;
        if (entry.name.empty()) {
            set_error(error, context + " has an empty 'name'.");
            return std::nullopt;
        }
        if (!require_protocol_field(record, "ipVersion", entry.protocol, error, context)) {
            return std::nullopt;
        }
        if (!require_category_field(record, "category", entry.category, error, context)) {
            return std::nullopt;
        }
        if (!require_string_field(record, "primary", entry.primary, error, context)) {
            return std::nullopt;
        }
        if (entry.primary.empty()) {
            set_error(error, context + " has an empty 'primary' address.");
            return std::nullopt;
        }
        if (!optional_string_field(record, "secondary", entry.secondary, error, context)) {
            return std::nullopt;
        }
        if (!optional_string_field(record, "sourceFlag", entry.source_flag, error, context)) {
            return std::nullopt;
        }

        if (const json::Value* occurrences = record.find("sourceOccurrences")) {
            if (occurrences->type != json::Value::Type::Array) {
                set_error(error, context + " field 'sourceOccurrences' must be an array.");
                return std::nullopt;
            }
            for (const json::Value& occurrence : occurrences->array) {
                if (occurrence.type != json::Value::Type::Object) {
                    set_error(error, context + " 'sourceOccurrences' entries must be objects.");
                    return std::nullopt;
                }
                DnsSourceOccurrence parsed;
                const std::string occurrence_context = context + " 'sourceOccurrences'";
                if (!optional_string_field(occurrence, "file", parsed.file, error,
                                           occurrence_context)) {
                    return std::nullopt;
                }
                if (!optional_string_field(occurrence, "section", parsed.section, error,
                                           occurrence_context)) {
                    return std::nullopt;
                }
                if (const json::Value* line = occurrence.find("line")) {
                    if (!number_to_int(*line, parsed.line)) {
                        set_error(error, occurrence_context + " field 'line' must be a number.");
                        return std::nullopt;
                    }
                }
                entry.source_occurrences.push_back(std::move(parsed));
            }
        }

        if (const json::Value* assessment = record.find("addressAssessment")) {
            if (assessment->type != json::Value::Type::Array) {
                set_error(error, context + " field 'addressAssessment' must be an array.");
                return std::nullopt;
            }
            for (const json::Value& item : assessment->array) {
                if (item.type != json::Value::Type::Object) {
                    set_error(error, context + " 'addressAssessment' entries must be objects.");
                    return std::nullopt;
                }
                DnsAddressMetadata metadata;
                const std::string assessment_context = context + " 'addressAssessment'";
                if (!require_string_field(item, "address", metadata.address, error,
                                          assessment_context)) {
                    return std::nullopt;
                }
                if (!optional_bool_field(item, "isGlobal", metadata.is_global, error,
                                         assessment_context)) {
                    return std::nullopt;
                }
                if (!optional_bool_field(item, "isPrivate", metadata.is_private, error,
                                         assessment_context)) {
                    return std::nullopt;
                }
                if (!optional_bool_field(item, "isLoopback", metadata.is_loopback, error,
                                         assessment_context)) {
                    return std::nullopt;
                }
                if (!optional_bool_field(item, "isLinkLocal", metadata.is_link_local, error,
                                         assessment_context)) {
                    return std::nullopt;
                }
                entry.address_metadata.push_back(std::move(metadata));
            }
        }

        // Imported entries are always built in and never verified: the addresses
        // come from a supplied list, not from a live check.
        entry.built_in = true;
        entry.availability_verified = false;
        entry.speed_verified = false;
        entry.security_verified = false;
        seed.entries.push_back(std::move(entry));
    }
    return seed;
}

bool DnsCatalog::import_seed(std::string_view json_text, std::string* error) {
    std::optional<DnsCatalogSeed> parsed = parse_dns_catalog_seed(json_text, error);
    if (!parsed.has_value()) return false;
    return import_seed(*parsed, error);
}

bool DnsCatalog::import_seed(const DnsCatalogSeed& seed, std::string* error) {
    clear_error(error);
    DnsCatalogSeed imported;
    imported.schema_version = seed.schema_version;
    imported.catalog_name = seed.catalog_name;
    imported.provenance = seed.provenance;
    imported.groups = seed.groups;
    imported.entries.reserve(seed.entries.size());

    for (std::size_t index = 0; index < seed.entries.size(); ++index) {
        DnsCatalogEntry entry = seed.entries[index];
        const std::string position = "DNS catalog seed entry " + std::to_string(index + 1);
        const std::string context = position + " ('" + entry.id + "')";
        if (entry.id.empty()) {
            set_error(error, position + " has an empty 'id'.");
            return false;
        }
        if (entry.name.empty()) {
            set_error(error, context + " has an empty 'name'.");
            return false;
        }
        if (entry.category == DnsCategory::Custom) {
            set_error(error, context +
                                  " cannot use the Custom category; built-in seed entries must be "
                                  "General, Family or Secure.");
            return false;
        }
        if (entry.category != DnsCategory::General && entry.category != DnsCategory::Family &&
            entry.category != DnsCategory::Secure) {
            set_error(error, context + " has an unknown category.");
            return false;
        }
        if (entry.protocol != DnsProtocol::Ipv4 && entry.protocol != DnsProtocol::Ipv6) {
            set_error(error, context + " has an invalid 'ipVersion' (expected 4 or 6).");
            return false;
        }
        if (entry.primary.empty()) {
            set_error(error, context + " has an empty 'primary' address.");
            return false;
        }
        // A supplied secondary address is preserved exactly as given.
        // Imported entries are always built in and explicitly unverified.
        entry.built_in = true;
        entry.availability_verified = false;
        entry.speed_verified = false;
        entry.security_verified = false;
        imported.entries.push_back(std::move(entry));
    }

    seed_ = std::move(imported);
    // Custom entries, the persisted removed set and every built-in override are
    // intentionally preserved: a state file may be loaded before or after this
    // import, and an override is applied once its built-in entry exists.
    return true;
}

bool DnsCatalog::is_builtin_removed(std::string_view id) const noexcept {
    for (const std::string& removed : removed_builtin_ids_) {
        if (removed == id) return true;
    }
    return false;
}

std::vector<DnsCatalogEntry> DnsCatalog::visible_entries() const {
    std::vector<DnsCatalogEntry> result;
    result.reserve(seed_.entries.size() + custom_.size());
    for (const DnsCatalogEntry& entry : seed_.entries) {
        if (is_builtin_removed(entry.id)) continue;
        result.push_back(apply_override(entry, find_override(builtin_overrides_, entry.id)));
    }
    for (const DnsCatalogEntry& entry : custom_) result.push_back(entry);
    return result;
}

std::vector<DnsCatalogEntry> DnsCatalog::filtered_entries(CategoryFilter category,
                                                          ProtocolFilter protocol,
                                                          std::string_view search) const {
    const std::string needle = lower_ascii(search);
    std::vector<DnsCatalogEntry> result;
    for (const DnsCatalogEntry& entry : visible_entries()) {
        switch (category) {
        case CategoryFilter::All:
            break;
        case CategoryFilter::General:
            if (entry.category != DnsCategory::General) continue;
            break;
        case CategoryFilter::Family:
            if (entry.category != DnsCategory::Family) continue;
            break;
        case CategoryFilter::Secure:
            if (entry.category != DnsCategory::Secure) continue;
            break;
        case CategoryFilter::Custom:
            if (entry.category != DnsCategory::Custom) continue;
            break;
        }
        switch (protocol) {
        case ProtocolFilter::All:
            break;
        case ProtocolFilter::Ipv4:
            if (entry.protocol != DnsProtocol::Ipv4) continue;
            break;
        case ProtocolFilter::Ipv6:
            if (entry.protocol != DnsProtocol::Ipv6) continue;
            break;
        }
        if (!needle.empty() && !contains_case_insensitive(entry.name, needle) &&
            !contains_case_insensitive(entry.primary, needle) &&
            !contains_case_insensitive(entry.secondary, needle)) {
            continue;
        }
        result.push_back(entry);
    }
    return result;
}

std::optional<DnsCatalogEntry> DnsCatalog::find(std::string_view id) const {
    for (const DnsCatalogEntry& entry : custom_) {
        if (entry.id == id) return entry;
    }
    for (const DnsCatalogEntry& entry : seed_.entries) {
        if (entry.id == id) return apply_override(entry, find_override(builtin_overrides_, entry.id));
    }
    return std::nullopt;
}

bool DnsCatalog::validate_custom_input(const DnsCustomEntryInput& input, std::string* error) {
    clear_error(error);
    const std::string name = trim_ascii(input.name);
    const std::string primary = trim_ascii(input.primary);
    const std::string secondary = trim_ascii(input.secondary);
    if (name.empty()) {
        set_error(error, "DNS server name must not be empty.");
        return false;
    }
    if (name.size() > kMaxCustomNameBytes) {
        set_error(error, "DNS server name must be at most " + std::to_string(kMaxCustomNameBytes) +
                             " bytes.");
        return false;
    }
    if (has_control_character(name)) {
        set_error(error, "DNS server name must not contain control characters.");
        return false;
    }
    if (input.protocol != DnsProtocol::Ipv4 && input.protocol != DnsProtocol::Ipv6) {
        set_error(error, "DNS server protocol must be IPv4 or IPv6.");
        return false;
    }
    const std::string protocol_name = dns_protocol_name(input.protocol);
    if (primary.empty()) {
        set_error(error, "Primary " + protocol_name + " address must not be empty.");
        return false;
    }
    if (!is_valid_dns_address(input.protocol, primary)) {
        set_error(error, "Primary address '" + primary + "' is not a valid " + protocol_name +
                             " address.");
        return false;
    }
    if (!secondary.empty()) {
        if (!is_valid_dns_address(input.protocol, secondary)) {
            set_error(error, "Secondary address '" + secondary + "' is not a valid " + protocol_name +
                                 " address.");
            return false;
        }
        if (canonical_dns_address(input.protocol, primary) ==
            canonical_dns_address(input.protocol, secondary)) {
            set_error(error, "Primary and secondary addresses must differ.");
            return false;
        }
    }
    return true;
}

bool DnsCatalog::add_custom(const DnsCustomEntryInput& input, std::string* id_out,
                            std::string* error) {
    if (id_out != nullptr) id_out->clear();
    if (!validate_custom_input(input, error)) return false;
    const DnsCustomEntryInput cleaned = trimmed_input(input);
    if (!reject_duplicate_addresses(visible_entries(), cleaned, {}, error)) return false;

    DnsCatalogEntry entry;
    entry.id = generate_custom_id(seed_, custom_, cleaned, custom_id_counter_);
    entry.name = cleaned.name;
    entry.category = DnsCategory::Custom;
    entry.protocol = cleaned.protocol;
    entry.primary = cleaned.primary;
    entry.secondary = cleaned.secondary;
    entry.source_flag.clear();
    entry.source_occurrences.clear();
    entry.address_metadata.clear();
    entry.built_in = false;
    entry.availability_verified = false;
    entry.speed_verified = false;
    entry.security_verified = false;

    const std::string id = entry.id;
    custom_.push_back(std::move(entry));
    if (id_out != nullptr) *id_out = id;
    clear_error(error);
    return true;
}

bool DnsCatalog::edit_custom(std::string_view id, const DnsCustomEntryInput& input,
                             std::string* error) {
    clear_error(error);
    const auto it = std::find_if(custom_.begin(), custom_.end(),
                                 [id](const DnsCatalogEntry& entry) {
                                     return std::string_view{entry.id} == id;
                                 });
    if (it == custom_.end()) {
        set_error(error, "Unknown custom DNS catalog entry '" + std::string(id) + "'.");
        return false;
    }
    if (!validate_custom_input(input, error)) return false;
    const DnsCustomEntryInput cleaned = trimmed_input(input);
    if (!reject_duplicate_addresses(visible_entries(), cleaned, id, error)) return false;

    it->name = cleaned.name;
    it->protocol = cleaned.protocol;
    it->primary = cleaned.primary;
    it->secondary = cleaned.secondary;
    it->category = DnsCategory::Custom;
    it->source_flag.clear();
    it->source_occurrences.clear();
    it->address_metadata.clear();
    it->built_in = false;
    it->availability_verified = false;
    it->speed_verified = false;
    it->security_verified = false;
    clear_error(error);
    return true;
}

bool DnsCatalog::delete_custom(std::string_view id) {
    const auto it = std::find_if(custom_.begin(), custom_.end(),
                                 [id](const DnsCatalogEntry& entry) {
                                     return std::string_view{entry.id} == id;
                                 });
    if (it == custom_.end()) return false;
    custom_.erase(it);
    return true;
}

bool DnsCatalog::has_builtin_override(std::string_view id) const noexcept {
    return find_override(builtin_overrides_, id) != nullptr;
}

std::vector<DnsBuiltinOverride> DnsCatalog::builtin_overrides() const { return builtin_overrides_; }

bool DnsCatalog::edit_builtin(std::string_view id, const DnsCustomEntryInput& input,
                              std::string* error) {
    clear_error(error);
    const DnsCatalogEntry* seed_entry = find_seed_entry(seed_, id);
    if (seed_entry == nullptr) {
        set_error(error, "Unknown built-in DNS catalog entry '" + std::string(id) + "'.");
        return false;
    }
    // The IP version of a built-in entry is part of the supplied catalog and
    // cannot be changed, so it is checked before anything else.
    if (input.protocol != seed_entry->protocol) {
        set_error(error, "The IP version of a built-in entry cannot be changed.");
        return false;
    }
    if (!validate_custom_input(input, error)) return false;
    const DnsCustomEntryInput cleaned = trimmed_input(input);
    if (!reject_duplicate_addresses(visible_entries(), cleaned, id, error)) return false;

    DnsBuiltinOverride override;
    override.id = std::string(id);
    override.name = cleaned.name;
    override.primary = cleaned.primary;
    override.secondary = cleaned.secondary;
    for (DnsBuiltinOverride& existing : builtin_overrides_) {
        if (existing.id == id) {
            existing = std::move(override);
            clear_error(error);
            return true;
        }
    }
    builtin_overrides_.push_back(std::move(override));
    clear_error(error);
    return true;
}

bool DnsCatalog::remove_builtin(std::string_view id) {
    bool is_builtin = false;
    for (const DnsCatalogEntry& entry : seed_.entries) {
        if (entry.id == id) {
            is_builtin = true;
            break;
        }
    }
    if (!is_builtin) return false;
    if (!is_builtin_removed(id)) removed_builtin_ids_.emplace_back(id);
    return true;
}

void DnsCatalog::restore_builtins() noexcept {
    removed_builtin_ids_.clear();
    builtin_overrides_.clear();
}

bool DnsCatalog::has_non_global_address(const DnsCatalogEntry& entry) const {
    return !collect_non_global_addresses(entry, effective_override(entry, builtin_overrides_))
                .addresses.empty();
}

std::string DnsCatalog::address_warning(const DnsCatalogEntry& entry) const {
    const AddressWarningInfo info =
        collect_non_global_addresses(entry, effective_override(entry, builtin_overrides_));
    if (info.addresses.empty()) return {};
    std::string list;
    for (std::size_t i = 0; i < info.addresses.size(); ++i) {
        if (i != 0) list += ", ";
        list += info.addresses[i];
    }
    const bool all_invalid = info.invalid_count == info.addresses.size();
    return std::string(all_invalid ? "Invalid DNS server address: " : "Private or non-global address: ") +
           list + ". Do not assume public reachability.";
}

bool DnsCatalog::load_state(const std::filesystem::path& path, std::string* error) {
    clear_error(error);
    if (path.empty() || path.filename().empty()) {
        set_error(error, "DNS catalog state path must name a file.");
        return false;
    }
    std::string contents;
    switch (read_state_file(path, contents, error)) {
    case FileState::Missing:
        // A missing state file loads as empty user state and succeeds; the
        // imported built-in catalog is left untouched.
        custom_.clear();
        removed_builtin_ids_.clear();
        builtin_overrides_.clear();
        return true;
    case FileState::Failed:
        return false;
    case FileState::Loaded:
        break;
    }

    std::string parse_error;
    const std::optional<json::Value> root = json::parse(contents, &parse_error);
    if (!root.has_value()) {
        set_error(error, "Malformed DNS catalog state file: " + parse_error);
        return false;
    }
    if (root->type != json::Value::Type::Object) {
        set_error(error, "Malformed DNS catalog state file: the root value must be an object.");
        return false;
    }
    const json::Value* version = root->find("schemaVersion");
    if (version == nullptr || version->type != json::Value::Type::Number || version->number != 1.0) {
        set_error(error, "Malformed DNS catalog state file: 'schemaVersion' must be the number 1.");
        return false;
    }

    std::vector<std::string> removed_ids;
    if (const json::Value* removed = root->find("removedBuiltinIds")) {
        if (removed->type != json::Value::Type::Array) {
            set_error(error, "Malformed DNS catalog state file: 'removedBuiltinIds' must be an array.");
            return false;
        }
        for (std::size_t index = 0; index < removed->array.size(); ++index) {
            const json::Value& item = removed->array[index];
            if (item.type != json::Value::Type::String || item.string.empty() ||
                has_control_character(item.string)) {
                set_error(error, "Malformed DNS catalog state file: 'removedBuiltinIds' must contain "
                                 "non-empty strings.");
                return false;
            }
            const bool already_present =
                std::find(removed_ids.begin(), removed_ids.end(), item.string) != removed_ids.end();
            if (!already_present) removed_ids.push_back(item.string);
        }
    }

    std::vector<DnsCatalogEntry> loaded_custom;
    if (const json::Value* entries = root->find("customEntries")) {
        if (entries->type != json::Value::Type::Array) {
            set_error(error, "Malformed DNS catalog state file: 'customEntries' must be an array.");
            return false;
        }
        for (std::size_t index = 0; index < entries->array.size(); ++index) {
            const std::string context =
                "Malformed DNS catalog state file: custom entry " + std::to_string(index + 1);
            DnsCatalogEntry entry;
            if (!parse_custom_entry_record(entries->array[index], entry, error, context)) return false;
            for (const DnsCatalogEntry& existing : loaded_custom) {
                if (existing.id == entry.id) {
                    set_error(error, context + " repeats the id '" + entry.id + "'.");
                    return false;
                }
            }
            loaded_custom.push_back(std::move(entry));
        }
        // Duplicate addresses between loaded custom entries are malformed state.
        for (std::size_t i = 0; i < loaded_custom.size(); ++i) {
            for (std::size_t j = i + 1; j < loaded_custom.size(); ++j) {
                const DnsCatalogEntry& left = loaded_custom[i];
                const DnsCatalogEntry& right = loaded_custom[j];
                if (left.protocol != right.protocol) continue;
                const std::string left_primary = canonical_dns_address(left.protocol, left.primary);
                const std::string right_primary =
                    canonical_dns_address(right.protocol, right.primary);
                const std::string left_secondary =
                    left.secondary.empty() ? std::string()
                                           : canonical_dns_address(left.protocol, left.secondary);
                const std::string right_secondary =
                    right.secondary.empty() ? std::string()
                                            : canonical_dns_address(right.protocol, right.secondary);
                const bool clash = left_primary == right_primary ||
                                   (!right_secondary.empty() && left_primary == right_secondary) ||
                                   (!left_secondary.empty() && left_secondary == right_primary) ||
                                   (!left_secondary.empty() && !right_secondary.empty() &&
                                    left_secondary == right_secondary);
                if (clash) {
                    set_error(error, "Malformed DNS catalog state file: custom entries '" + left.id +
                                         "' and '" + right.id + "' share the same address.");
                    return false;
                }
            }
        }
    }

    std::vector<DnsBuiltinOverride> loaded_overrides;
    // 'builtinOverrides' is optional so state files written before built-in
    // entries became editable still load.
    if (const json::Value* overrides = root->find("builtinOverrides")) {
        if (overrides->type != json::Value::Type::Array) {
            set_error(error, "Malformed DNS catalog state file: 'builtinOverrides' must be an array.");
            return false;
        }
        for (std::size_t index = 0; index < overrides->array.size(); ++index) {
            const std::string context =
                "Malformed DNS catalog state file: built-in override " + std::to_string(index + 1);
            const json::Value& record = overrides->array[index];
            // The id decides which built-in entry the override belongs to. The
            // seed may not have been imported yet, in which case the override is
            // validated from its own content and applied once a matching built-in
            // entry exists.
            const DnsCatalogEntry* seed_entry = nullptr;
            if (record.type == json::Value::Type::Object) {
                const json::Value* id_value = record.find("id");
                if (id_value != nullptr && id_value->type == json::Value::Type::String) {
                    seed_entry = find_seed_entry(seed_, id_value->string);
                }
            }
            DnsBuiltinOverride override;
            if (!parse_builtin_override_record(record, seed_entry, override, error, context)) {
                return false;
            }
            for (const DnsBuiltinOverride& existing : loaded_overrides) {
                if (existing.id == override.id) {
                    set_error(error, context + " repeats the id '" + override.id + "'.");
                    return false;
                }
            }
            loaded_overrides.push_back(std::move(override));
        }
    }

    // Validation succeeded: replace the user state and keep the imported seed.
    custom_ = std::move(loaded_custom);
    removed_builtin_ids_ = std::move(removed_ids);
    builtin_overrides_ = std::move(loaded_overrides);
    return true;
}

bool DnsCatalog::save_state(const std::filesystem::path& path, std::string* error) const {
    clear_error(error);
    if (path.empty() || path.filename().empty()) {
        set_error(error, "DNS catalog state path must name a file.");
        return false;
    }

    json::Value root = json::make_object();
    json::set(root, "schemaVersion", json::make_number(1.0));

    json::Value removed_ids = json::make_array();
    for (const std::string& id : removed_builtin_ids_) {
        removed_ids.array.push_back(json::make_string(id));
    }
    json::set(root, "removedBuiltinIds", std::move(removed_ids));

    json::Value entries = json::make_array();
    for (const DnsCatalogEntry& entry : custom_) {
        json::Value record = json::make_object();
        json::set(record, "id", json::make_string(entry.id));
        json::set(record, "name", json::make_string(entry.name));
        json::set(record, "ipVersion",
                  json::make_number(entry.protocol == DnsProtocol::Ipv6 ? 6.0 : 4.0));
        json::set(record, "primary", json::make_string(entry.primary));
        if (entry.secondary.empty()) {
            json::set(record, "secondary", json::make_null());
        } else {
            json::set(record, "secondary", json::make_string(entry.secondary));
        }
        entries.array.push_back(std::move(record));
    }
    json::set(root, "customEntries", std::move(entries));

    json::Value overrides = json::make_array();
    for (const DnsBuiltinOverride& override : builtin_overrides_) {
        json::Value record = json::make_object();
        json::set(record, "id", json::make_string(override.id));
        json::set(record, "name", json::make_string(override.name));
        json::set(record, "primary", json::make_string(override.primary));
        if (override.secondary.empty()) {
            json::set(record, "secondary", json::make_null());
        } else {
            json::set(record, "secondary", json::make_string(override.secondary));
        }
        overrides.array.push_back(std::move(record));
    }
    json::set(root, "builtinOverrides", std::move(overrides));

    std::string text = json::stringify(root, 2);
    text.push_back('\n');
    return write_state_file(path, text, error);
}
}  // namespace mnm
