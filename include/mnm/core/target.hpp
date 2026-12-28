#pragma once

#include <chrono>
#include <string>
#include <string_view>
#include <vector>

namespace mnm {
inline constexpr std::chrono::milliseconds default_probe_timeout{1000};

struct Target {
    std::string id;
    std::string display_name;
    // Canonical IPv4 literal or DNS hostname (stored in the existing column).
    std::string ipv4;
    bool enabled{true};
    std::chrono::milliseconds timeout{default_probe_timeout};
};

// Accepts canonical dotted-decimal IPv4 literals only: four octets 0-255,
// no leading zeros, signs, whitespace or surrounding characters.
[[nodiscard]] bool is_valid_ipv4(std::string_view text) noexcept;

// Accepts a DNS hostname: dot-separated 1-63 character ASCII labels containing
// letters, digits or hyphens, not starting/ending with a hyphen, total length
// at most 253. Dotted all-numeric strings are not hostnames.
[[nodiscard]] bool is_valid_hostname(std::string_view text) noexcept;

// Accepts either a canonical IPv4 literal or a DNS hostname.
[[nodiscard]] bool is_valid_target_address(std::string_view text) noexcept;

// ASCII case-insensitive address comparison for duplicate detection.
[[nodiscard]] bool same_target_address(std::string_view left, std::string_view right) noexcept;

// In-memory, insertion-ordered collection of unique targets. Mutations reject
// invalid fields, duplicate IDs and duplicate addresses (case-insensitive for
// hostnames) with std::invalid_argument; unknown IDs return false from
// remove/set_enabled and std::out_of_range from edit.
class TargetManager {
public:
    TargetManager() = default;
    [[nodiscard]] static TargetManager with_default_targets();

    // ID is immutable once added; edit replaces the remaining fields.
    void add(Target target);
    void edit(Target updated);
    bool remove(std::string_view id);
    bool set_enabled(std::string_view id, bool enabled);
    [[nodiscard]] const Target* find(std::string_view id) const noexcept;
    [[nodiscard]] std::vector<Target> list() const;

private:
    std::vector<Target> targets_;
};
}