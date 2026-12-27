#include "mnm/core/target.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace mnm {
namespace {
void validate(const Target& target) {
    if (target.id.empty()) throw std::invalid_argument("target id cannot be empty");
    if (target.display_name.empty()) throw std::invalid_argument("target display name cannot be empty");
    if (!is_valid_ipv4(target.ipv4)) throw std::invalid_argument("invalid IPv4 literal: " + target.ipv4);
    if (target.timeout <= std::chrono::milliseconds::zero())
        throw std::invalid_argument("probe timeout must be positive");
}

template<class Self>
auto locate(Self& targets, std::string_view id) {
    return std::find_if(targets.begin(), targets.end(),
                        [id](const Target& target) { return std::string_view{target.id} == id; });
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

TargetManager TargetManager::with_default_targets() {
    TargetManager manager;
    manager.add({"default-1", "4.2.2.4", "4.2.2.4", true, default_probe_timeout});
    manager.add({"default-2", "8.8.8.8", "8.8.8.8", true, default_probe_timeout});
    return manager;
}

void TargetManager::add(Target target) {
    validate(target);
    if (find(target.id) != nullptr) throw std::invalid_argument("duplicate target id: " + target.id);
    targets_.push_back(std::move(target));
}

void TargetManager::edit(Target updated) {
    validate(updated);
    const auto it = locate(targets_, updated.id);
    if (it == targets_.end()) throw std::out_of_range("unknown target id: " + updated.id);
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
