#pragma once

#include "mnm/app/dns_address.hpp"
#include "mnm/app/dns_types.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mnm {
enum class DnsCategory { General, Family, Secure, Custom };

[[nodiscard]] const char* dns_category_name(DnsCategory category) noexcept;
// Maps the seed's "default", "family", "secure" identifiers to categories.
[[nodiscard]] std::optional<DnsCategory> dns_category_from_seed_id(std::string_view id) noexcept;

struct DnsSourceOccurrence {
    std::string file;
    std::string section;
    int line = 0;
};

struct DnsAddressMetadata {
    std::string address;
    bool is_global = false;
    bool is_private = false;
    bool is_loopback = false;
    bool is_link_local = false;
};

// A built-in entry is imported exactly as supplied and is explicitly not
// marked availability/speed/security verified. A custom entry is created by
// the user and is always in the Custom category.
struct DnsCatalogEntry {
    std::string id;
    std::string name;
    DnsCategory category = DnsCategory::General;
    DnsProtocol protocol = DnsProtocol::Ipv4;
    std::string primary;
    std::string secondary;  // empty when the entry has only one address
    std::string source_flag;
    std::vector<DnsSourceOccurrence> source_occurrences;
    std::vector<DnsAddressMetadata> address_metadata;
    bool built_in = false;
    bool availability_verified = false;
    bool speed_verified = false;
    bool security_verified = false;
};

// A user edit of one built-in catalog entry. The imported seed itself is never
// modified: the override is applied to name/primary/secondary whenever an entry
// is read back, and Restore built-ins discards every override.
struct DnsBuiltinOverride {
    std::string id;
    std::string name;
    std::string primary;
    std::string secondary;  // empty when the entry has only one address
};

struct DnsCategoryGroup {
    std::string id;
    std::string label;
};

struct DnsCatalogProvenance {
    std::vector<std::string> files;
    int raw_entries_parsed = 0;
    int unique_entries = 0;
    std::string deduplication;
    std::string important;
};

struct DnsCatalogSeed {
    int schema_version = 0;
    std::string catalog_name;
    DnsCatalogProvenance provenance;
    std::vector<DnsCategoryGroup> groups;
    std::vector<DnsCatalogEntry> entries;
};

// Parses the supplied seed JSON. Unknown fields are ignored. All supplied
// entries are preserved (including duplicate addresses across categories and
// private/non-global addresses); malformed records are rejected rather than
// silently dropped.
[[nodiscard]] std::optional<DnsCatalogSeed> parse_dns_catalog_seed(std::string_view json,
                                                                   std::string* error = nullptr);

struct DnsCustomEntryInput {
    std::string name;
    DnsProtocol protocol = DnsProtocol::Ipv4;
    std::string primary;
    std::string secondary;
};

class DnsCatalog {
public:
    enum class CategoryFilter { All, General, Family, Secure, Custom };
    enum class ProtocolFilter { All, Ipv4, Ipv6 };

    // Replaces the built-in seed data. Custom entries, the persisted removed set and
    // every built-in override are left unchanged so the caller can load state
    // separately.
    [[nodiscard]] bool import_seed(std::string_view json, std::string* error = nullptr);
    [[nodiscard]] bool import_seed(const DnsCatalogSeed& seed, std::string* error = nullptr);

    [[nodiscard]] const DnsCatalogSeed& seed() const noexcept { return seed_; }
    [[nodiscard]] const std::vector<DnsCatalogEntry>& builtin_entries() const noexcept {
        return seed_.entries;
    }
    [[nodiscard]] const std::vector<DnsCatalogEntry>& custom_entries() const noexcept {
        return custom_;
    }
    [[nodiscard]] const std::vector<std::string>& removed_builtin_ids() const noexcept {
        return removed_builtin_ids_;
    }
    [[nodiscard]] bool is_builtin_removed(std::string_view id) const noexcept;
    [[nodiscard]] bool has_builtin_override(std::string_view id) const noexcept;
    // Every stored built-in override, in the order they were created.
    [[nodiscard]] std::vector<DnsBuiltinOverride> builtin_overrides() const;

    // Built-in entries that have not been removed plus all custom entries, in
    // import order with custom entries last. A built-in override is applied to
    // the returned name/primary/secondary; every other field stays exactly as
    // supplied by the seed.
    [[nodiscard]] std::vector<DnsCatalogEntry> visible_entries() const;
    [[nodiscard]] std::vector<DnsCatalogEntry> filtered_entries(
        CategoryFilter category, ProtocolFilter protocol, std::string_view search) const;
    [[nodiscard]] std::optional<DnsCatalogEntry> find(std::string_view id) const;

    // Custom entry management. Duplicate addresses are rejected against every
    // visible entry of the same protocol, including built-in entries.
    [[nodiscard]] bool add_custom(const DnsCustomEntryInput& input, std::string* id_out = nullptr,
                                  std::string* error = nullptr);
    [[nodiscard]] bool edit_custom(std::string_view id, const DnsCustomEntryInput& input,
                                   std::string* error = nullptr);
    [[nodiscard]] bool delete_custom(std::string_view id);
    // Edits the name and addresses of a built-in entry without touching the
    // imported seed. The id must be a built-in id of the imported seed, even when
    // that entry is currently removed. The IP version of a built-in entry cannot
    // be changed. The override is applied to later reads and is persisted with the
    // rest of the user state.
    [[nodiscard]] bool edit_builtin(std::string_view id, const DnsCustomEntryInput& input,
                                    std::string* error = nullptr);
    // Marks a built-in entry removed; returns false when the id is not a
    // built-in entry. Removing an already removed entry succeeds.
    [[nodiscard]] bool remove_builtin(std::string_view id);
    // Clears all built-in removals and all built-in overrides, restoring the
    // supplied catalog defaults. Custom entries are preserved.
    void restore_builtins() noexcept;

    [[nodiscard]] static bool validate_custom_input(const DnsCustomEntryInput& input,
                                                    std::string* error = nullptr);
    // True when any supplied or computed address is private, loopback,
    // link-local, multicast, documentation/reserved, or otherwise non-global.
    // A built-in entry with an override is assessed on its overridden addresses,
    // because the preserved seed metadata describes the original addresses.
    [[nodiscard]] bool has_non_global_address(const DnsCatalogEntry& entry) const;
    [[nodiscard]] std::string address_warning(const DnsCatalogEntry& entry) const;

    // Persists only user state: custom entries, removed built-in ids and built-in
    // overrides. A missing state file loads as empty state and succeeds.
    [[nodiscard]] bool load_state(const std::filesystem::path& path,
                                  std::string* error = nullptr);
    [[nodiscard]] bool save_state(const std::filesystem::path& path,
                                  std::string* error = nullptr) const;

private:
    DnsCatalogSeed seed_;
    std::vector<DnsCatalogEntry> custom_;
    std::vector<std::string> removed_builtin_ids_;
    std::vector<DnsBuiltinOverride> builtin_overrides_;
    std::uint64_t custom_id_counter_ = 0;
};
}  // namespace mnm
