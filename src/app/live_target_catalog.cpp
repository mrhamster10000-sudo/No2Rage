#include "mnm/app/live_target_catalog.hpp"

#include <utility>

namespace mnm {
LiveTargetCatalog::LiveTargetCatalog(TargetManager initial) : targets_(std::move(initial)) {
    for (const auto& target : targets_.list()) {
        revisions_.emplace(target.id, next_revision_locked());
    }
}

bool LiveTargetCatalog::same_target(const Target& left, const Target& right) noexcept {
    return left.id == right.id && left.display_name == right.display_name &&
           left.ipv4 == right.ipv4 && left.enabled == right.enabled &&
           left.timeout == right.timeout;
}

std::uint64_t LiveTargetCatalog::add(Target target) {
    const std::string id = target.id;
    std::lock_guard lock(mutex_);
    targets_.add(std::move(target));
    const std::uint64_t revision = next_revision_locked();
    revisions_[id] = revision;
    ++generation_;
    return revision;
}

std::uint64_t LiveTargetCatalog::edit(const Target& updated) {
    std::lock_guard lock(mutex_);
    const Target* existing = targets_.find(updated.id);
    if (existing && same_target(*existing, updated)) {
        return revisions_.at(updated.id);
    }
    targets_.edit(updated);
    const std::uint64_t revision = next_revision_locked();
    revisions_[updated.id] = revision;
    ++generation_;
    return revision;
}

bool LiveTargetCatalog::remove(std::string_view id) {
    std::lock_guard lock(mutex_);
    if (!targets_.remove(id)) return false;
    revisions_.erase(std::string{id});
    ++generation_;
    return true;
}

bool LiveTargetCatalog::set_enabled(std::string_view id, bool enabled) {
    std::lock_guard lock(mutex_);
    const Target* existing = targets_.find(id);
    if (!existing) return false;
    if (existing->enabled == enabled) return true;
    if (!targets_.set_enabled(id, enabled)) return false;
    const std::uint64_t revision = next_revision_locked();
    revisions_[std::string{id}] = revision;
    ++generation_;
    return true;
}

void LiveTargetCatalog::replace_all(TargetManager replacement) {
    std::lock_guard lock(mutex_);
    std::map<std::string, std::uint64_t, std::less<>> next_revisions;
    for (const auto& target : replacement.list()) {
        const auto old_revision = revisions_.find(target.id);
        const Target* old_target = targets_.find(target.id);
        if (old_revision != revisions_.end() && old_target && same_target(*old_target, target)) {
            next_revisions.emplace(target.id, old_revision->second);
        } else {
            next_revisions.emplace(target.id, next_revision_locked());
        }
    }
    targets_ = std::move(replacement);
    revisions_ = std::move(next_revisions);
    ++generation_;
}

TargetCatalogSnapshot LiveTargetCatalog::snapshot() const {
    std::lock_guard lock(mutex_);
    TargetCatalogSnapshot result;
    result.generation = generation_;
    const auto list = targets_.list();
    result.entries.reserve(list.size());
    for (const auto& target : list) {
        const auto revision = revisions_.find(target.id);
        if (revision == revisions_.end()) continue;
        result.entries.push_back(TargetCatalogEntry{target, revision->second});
    }
    return result;
}

TargetManager LiveTargetCatalog::manager_snapshot() const {
    std::lock_guard lock(mutex_);
    return targets_;
}

std::vector<Target> LiveTargetCatalog::list() const {
    std::lock_guard lock(mutex_);
    return targets_.list();
}

std::optional<Target> LiveTargetCatalog::find(std::string_view id) const {
    std::lock_guard lock(mutex_);
    const Target* target = targets_.find(id);
    if (!target) return std::nullopt;
    return *target;
}

bool LiveTargetCatalog::contains(std::string_view id) const {
    std::lock_guard lock(mutex_);
    return targets_.find(id) != nullptr;
}

bool LiveTargetCatalog::is_current(std::string_view id, std::uint64_t revision) const noexcept {
    if (revision == 0) return false;
    std::lock_guard lock(mutex_);
    const Target* target = targets_.find(id);
    if (target && !target->enabled) return false;
    const auto current = revisions_.find(id);
    return current != revisions_.end() && current->second == revision;
}
}  // namespace mnm
