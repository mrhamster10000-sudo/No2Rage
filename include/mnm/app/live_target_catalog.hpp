#pragma once

#include "mnm/core/target.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mnm {
// One target plus the revision that identifies the exact configuration that
// was snapshotted. Revisions are globally monotonic and never reused.
struct TargetCatalogEntry {
    Target target;
    std::uint64_t revision = 0;
};

// Immutable point-in-time view of the live target catalog, in insertion order.
struct TargetCatalogSnapshot {
    std::uint64_t generation = 0;
    std::vector<TargetCatalogEntry> entries;
};

// Thread-safe, live target collection used by a running monitor. It enforces
// the same validation and duplicate rules as TargetManager while allowing
// add/edit/remove/enable changes concurrently with probing. Every successful
// mutation of a target's configuration (add, edit, disable, enable) assigns a
// fresh revision; unrelated target changes leave a target's revision intact.
// is_current(id, revision) therefore rejects outcomes from deleted, disabled
// or reconfigured targets while accepting outcomes from untouched ones.
class LiveTargetCatalog final {
public:
    LiveTargetCatalog() = default;
    explicit LiveTargetCatalog(TargetManager initial);

    LiveTargetCatalog(const LiveTargetCatalog&) = delete;
    LiveTargetCatalog& operator=(const LiveTargetCatalog&) = delete;

    // Same validation/exception contract as TargetManager. Returns the new
    // target revision. An identical edit is a successful no-op that returns the
    // existing revision. Storage failures are not handled here.
    std::uint64_t add(Target target);
    std::uint64_t edit(const Target& updated);
    bool remove(std::string_view id);
    bool set_enabled(std::string_view id, bool enabled);
    // Replaces the whole catalog (used when every target timeout changes).
    // Targets whose configuration is unchanged keep their revision.
    void replace_all(TargetManager replacement);

    [[nodiscard]] TargetCatalogSnapshot snapshot() const;
    [[nodiscard]] TargetManager manager_snapshot() const;
    [[nodiscard]] std::vector<Target> list() const;
    [[nodiscard]] std::optional<Target> find(std::string_view id) const;
    [[nodiscard]] bool contains(std::string_view id) const;

    // True only when id still exists, is enabled and its current revision is
    // exactly the supplied non-zero revision.
    [[nodiscard]] bool is_current(std::string_view id, std::uint64_t revision) const noexcept;

private:
    [[nodiscard]] static bool same_target(const Target& left, const Target& right) noexcept;
    [[nodiscard]] std::uint64_t next_revision_locked() noexcept { return next_revision_++; }

    mutable std::mutex mutex_;
    TargetManager targets_;
    std::map<std::string, std::uint64_t, std::less<>> revisions_;
    std::uint64_t next_revision_ = 1;
    std::uint64_t generation_ = 0;
};
}  // namespace mnm
