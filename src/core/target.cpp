#include "mnm/core/target.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace mnm {
namespace {
constexpr std::size_t max_display_name_bytes = 128;
constexpr std::size_t max_hostname_length = 253;

bool ascii_alpha(unsigned char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

void validate(const Target& target) {
    if (target.id.empty()) throw std::invalid_argument("target id cannot be empty");
    if (target.display_name.empty()) throw std::invalid_argument("target display name cannot be empty");
    if (target.display_name.size() > max_display_name_bytes)
        throw std::invalid_argument("target display name is too long");
    unsigned char previous = 0;
    bool has_non_space = false;
    for (unsigned char c : target.display_name) {
        if (c < 0x20 || c == 0x7f) throw std::invalid_argument("target display name contains control characters");
        if (c != ' ' && c != '\t') has_non_space = true;
        previous = c;
    }
    if (!has_non_space) throw std::invalid_argument("target display name cannot be blank");
    if (previous == ' ' || previous == '\t')
        throw std::invalid_argument("target display name cannot end with whitespace");
    if (target.display_name.front() == ' ' || target.display_name.front() == '\t')
        throw std::invalid_argument("target display name cannot start with whitespace");
    if (!is_valid_target_address(target.ipv4))
        throw std::invalid_argument("invalid target address: " + target.ipv4);
    if (target.timeout <= std::chrono::milliseconds::zero())
        throw std::invalid_argument("probe timeout must be positive");
}

template<class Self>
auto locate(Self& targets, std::string_view id) {
    return std::find_if(targets.begin(), targets.end(),
                        [id](const Target& target) { return std::string_view{target.id} == id; });
}

void ensure_unique_address(const std::vector<Target>& targets, const Target& candidate,
                           std::string_view excluded_id = {}) {
    for (const auto& existing : targets) {
        if (!excluded_id.empty() && existing.id == excluded_id) continue;
        if (same_target_address(existing.ipv4, candidate.ipv4))
            throw std::invalid_argument("duplicate target address: " + candidate.ipv4);
    }
}
}

bool is_valid_ipv4(std::string_view text) noexcept {
    std::size_t pos = 0;
    for (int octet = 0; octet < 4; ++octet) {
        const auto start = pos;
        unsigned value = 0;
        while (pos < text.size() && text[pos] != '.') {
            const char c = text[pos];
            if (c < '0' || c > '9') return false;
            value = value * 10 + static_cast<unsigned>(c - '0');
            ++pos;
            if (pos - start > 3) return false;
        }
        const auto length = pos - start;
        if (length == 0 || value > 255 || (length > 1 && text[start] == '0')) return false;
        if (octet < 3) {
            if (pos >= text.size() || text[pos] != '.') return false;
            ++pos;
        }
    }
    return pos == text.size();
}

bool is_valid_hostname(std::string_view text) noexcept {
    if (text.empty() || text.size() > max_hostname_length) return false;
    bool all_labels_numeric = true;
    std::size_t label_start = 0;
    for (std::size_t i = 0; i <= text.size(); ++i) {
        if (i == text.size() || text[i] == '.') {
            const std::size_t length = i - label_start;
            if (length == 0 || length > 63) return false;
            if (text[label_start] == '-' || text[i - 1] == '-') return false;
            bool label_numeric = true;
            for (std::size_t j = label_start; j < i; ++j) {
                const unsigned char c = static_cast<unsigned char>(text[j]);
                if (c == '-') {
                    label_numeric = false;
                } else if (c >= '0' && c <= '9') {
                    // numeric digit
                } else if (ascii_alpha(c)) {
                    label_numeric = false;
                } else {
                    return false;
                }
            }
            if (!label_numeric) all_labels_numeric = false;
            label_start = i + 1;
        }
    }
    return !all_labels_numeric;
}

bool is_valid_target_address(std::string_view text) noexcept {
    return is_valid_ipv4(text) || is_valid_hostname(text);
}

bool same_target_address(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) return false;
    for (std::size_t i = 0; i < left.size(); ++i) {
        unsigned char a = static_cast<unsigned char>(left[i]);
        unsigned char b = static_cast<unsigned char>(right[i]);
        if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

TargetManager TargetManager::with_default_targets() {
    TargetManager manager;
    manager.add({"default-1", "4.2.2.4", "4.2.2.4", true, default_probe_timeout});
    manager.add({"default-2", "8.8.8.8", "8.8.8.8", true, default_probe_timeout});
    return manager;
}

void TargetManager::add(Target target) {
    validate(target);
    if (find(target.id) != nullptr) throw std::invalid_argument("duplicate target id: " + target.id);
    ensure_unique_address(targets_, target);
    targets_.push_back(std::move(target));
}

void TargetManager::edit(Target updated) {
    validate(updated);
    const auto it = locate(targets_, updated.id);
    if (it == targets_.end()) throw std::out_of_range("unknown target id: " + updated.id);
    ensure_unique_address(targets_, updated, updated.id);
    *it = std::move(updated);
}

bool TargetManager::remove(std::string_view id) {
    const auto it = locate(targets_, id);
    if (it == targets_.end()) return false;
    targets_.erase(it);
    return true;
}

bool TargetManager::set_enabled(std::string_view id, bool enabled) {
    const auto it = locate(targets_, id);
    if (it == targets_.end()) return false;
    it->enabled = enabled;
    return true;
}

const Target* TargetManager::find(std::string_view id) const noexcept {
    const auto it = locate(targets_, id);
    return it == targets_.end() ? nullptr : &*it;
}

std::vector<Target> TargetManager::list() const {
    return targets_;
}
}