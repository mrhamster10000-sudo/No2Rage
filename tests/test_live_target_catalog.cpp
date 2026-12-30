#include "mnm/app/live_target_catalog.hpp"

#include <atomic>
#include <chrono>
#include <iostream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace mnm;
using namespace std::chrono_literals;

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

template <class Exception, class Function>
void expect_throws(Function&& function, const char* why) {
    bool threw = false;
    try {
        function();
    } catch (const Exception&) {
        threw = true;
    }
    check(threw, why);
}

Target make_target(std::string id, std::string address, bool enabled = true,
                   std::chrono::milliseconds timeout = 300ms) {
    return Target{std::move(id), "Name " + std::to_string(address.size()), std::move(address), enabled, timeout};
}

const TargetCatalogEntry* find_entry(const TargetCatalogSnapshot& snapshot, std::string_view id) {
    for (const auto& entry : snapshot.entries) {
        if (entry.target.id == id) return &entry;
    }
    return nullptr;
}

void test_revisions_and_current_status() {
    LiveTargetCatalog catalog;
    check(catalog.list().empty() && catalog.snapshot().generation == 0, "new catalog must be empty");

    const auto rev_a = catalog.add(make_target("a", "192.0.2.1"));
    const auto rev_b = catalog.add(make_target("b", "192.0.2.2"));
    check(rev_a != 0 && rev_b != 0 && rev_a != rev_b && rev_b > rev_a,
          "added targets must receive unique increasing revisions");
    check(catalog.contains("a") && catalog.contains("b") && !catalog.contains("missing") &&
              catalog.find("missing") == std::nullopt && catalog.find("a")->ipv4 == "192.0.2.1",
          "catalog lookup mismatch");
    auto snapshot = catalog.snapshot();
    check(snapshot.generation == 2 && snapshot.entries.size() == 2 &&
              snapshot.entries[0].target.id == "a" && snapshot.entries[0].revision == rev_a &&
              snapshot.entries[1].target.id == "b" && snapshot.entries[1].revision == rev_b,
          "snapshot entries mismatch");
    check(catalog.is_current("a", rev_a) && catalog.is_current("b", rev_b) &&
              !catalog.is_current("a", rev_b) && !catalog.is_current("a", 0) &&
              !catalog.is_current("missing", rev_a),
          "current revision checks mismatch");

    // Validation and duplicate rules are identical to TargetManager.
    expect_throws<std::invalid_argument>(
        [&] { catalog.add(Target{"bad", "Bad", "999.1.1.1"}); }, "invalid target accepted");
    expect_throws<std::invalid_argument>(
        [&] { catalog.add(make_target("a", "192.0.2.9")); }, "duplicate id accepted");
    expect_throws<std::invalid_argument>(
        [&] { catalog.add(make_target("dup", "192.0.2.1")); }, "duplicate address accepted");
    expect_throws<std::out_of_range>(
        [&] { catalog.edit(make_target("missing", "192.0.2.9")); }, "unknown edit accepted");
    check(!catalog.remove("missing") && !catalog.set_enabled("missing", false),
          "missing target mutation must return false");
    check(catalog.snapshot().generation == 2 && catalog.is_current("a", rev_a) &&
              catalog.is_current("b", rev_b),
          "failed mutations changed the catalog");

    // Editing one target bumps only that target's revision.
    const auto rev_b_edit = catalog.edit(make_target("b", "192.0.2.22", true, 500ms));
    check(rev_b_edit > rev_b && catalog.is_current("a", rev_a) &&
              !catalog.is_current("b", rev_b) && catalog.is_current("b", rev_b_edit),
          "edit must bump only the edited target revision");

    // An identical edit is a successful no-op: neither revision nor generation
    // changes, and an in-flight outcome for this exact definition stays current.
    const auto before_noop = catalog.snapshot();
    const auto unchanged_b = catalog.find("b");
    check(unchanged_b.has_value(), "identical edit fixture missing");
    const auto rev_b_noop = catalog.edit(*unchanged_b);
    const auto after_noop = catalog.snapshot();
    check(rev_b_noop == rev_b_edit && after_noop.generation == before_noop.generation &&
              find_entry(after_noop, "b")->revision == rev_b_edit &&
              catalog.is_current("b", rev_b_edit),
          "identical edit changed revision/generation or invalidated the current definition");

    // Disabling invalidates in-flight outcomes; re-enabling uses a fresh revision.
    check(catalog.set_enabled("b", false), "disable failed");
    check(!catalog.is_current("b", rev_b_edit) && catalog.is_current("a", rev_a),
          "disabled target must not accept outcomes");
    snapshot = catalog.snapshot();
    const auto disabled_rev = find_entry(snapshot, "b")->revision;
    check(disabled_rev != rev_b_edit, "disable must assign a fresh revision");
    check(catalog.set_enabled("b", false), "idempotent disable failed");
    snapshot = catalog.snapshot();
    check(find_entry(snapshot, "b")->revision == disabled_rev,
          "no-op disable must not assign another revision");
    check(catalog.set_enabled("b", true), "enable failed");
    snapshot = catalog.snapshot();
    const auto enabled_rev = find_entry(snapshot, "b")->revision;
    check(enabled_rev != disabled_rev && enabled_rev != rev_b_edit &&
              catalog.is_current("b", enabled_rev) && !catalog.is_current("b", disabled_rev),
          "re-enable must assign a fresh revision");

    // Removing invalidates; adding the same ID again never reuses its revision.
    check(catalog.remove("a"), "remove failed");
    check(!catalog.is_current("a", rev_a) && !catalog.contains("a") && catalog.find("a") == std::nullopt,
          "removed target must not be current");
    check(!catalog.remove("a"), "repeated remove must return false");
    const auto rev_a_new = catalog.add(make_target("a", "192.0.2.1"));
    check(rev_a_new != rev_a && rev_a_new > enabled_rev && catalog.is_current("a", rev_a_new) &&
              !catalog.is_current("a", rev_a),
          "re-added target must receive a new revision");

    // replace_all keeps revisions for unchanged targets and bumps changed ones.
    TargetManager replacement = catalog.manager_snapshot();
    replacement.edit(Target{"a", "Name 9", "192.0.2.1", true, 250ms});
    replacement.add(make_target("c", "192.0.2.3"));
    std::uint64_t c_rev = 0;
    catalog.replace_all(replacement);
    snapshot = catalog.snapshot();
    const auto* a_entry = find_entry(snapshot, "a");
    const auto* b_entry = find_entry(snapshot, "b");
    const auto* c_entry = find_entry(snapshot, "c");
    check(a_entry && b_entry && c_entry, "replace_all lost targets");
    c_rev = c_entry->revision;
    check(a_entry->revision != rev_a_new && catalog.is_current("a", a_entry->revision) &&
              !catalog.is_current("a", rev_a_new),
          "changed target must get a new revision on replace_all");
    check(b_entry->revision == enabled_rev && catalog.is_current("b", enabled_rev),
          "unchanged target must keep its revision on replace_all");
    check(c_rev > a_entry->revision && catalog.is_current("c", c_rev),
          "new target revision on replace_all mismatch");
}

void test_concurrent_mutations_and_readers() {
    LiveTargetCatalog catalog;
    catalog.add(make_target("steady-a", "192.0.2.1"));
    catalog.add(make_target("steady-b", "192.0.2.2"));

    std::atomic<bool> failed{false};
    std::atomic<bool> stop_readers{false};
    std::mutex record_mutex;
    std::map<std::uint64_t, std::string> revision_owner;
    std::map<std::string, std::uint64_t> highest_revision;

    auto fail = [&](const std::string& why) {
        bool expected = false;
        if (failed.compare_exchange_strong(expected, true)) std::cerr << "concurrent failure: " << why << '\n';
    };
    auto record = [&](const std::string& id, std::uint64_t revision) {
        if (revision == 0) {
            fail("zero revision for " + id);
            return;
        }
        std::lock_guard lock(record_mutex);
        const auto [owner, inserted] = revision_owner.emplace(revision, id);
        if (!inserted && owner->second != id) {
            fail("revision " + std::to_string(revision) + " for " + id + " already owned by " + owner->second);
        }
        // Readers may observe a live revision later than the mutating thread's
        // own report, so track the maximum seen and verify ownership only.
        auto [highest, seen] = highest_revision.emplace(id, revision);
        if (!seen || revision > highest->second) highest->second = revision;
    };

    std::vector<std::thread> workers;
    // Toggle enable/disable on one stable target and record its revisions.
    workers.emplace_back([&] {
        try {
            for (int i = 0; i < 400; ++i) {
                check(catalog.set_enabled("steady-a", i % 2 == 0), "concurrent set_enabled failed");
                const auto snap = catalog.snapshot();
                const auto* entry = find_entry(snap, "steady-a");
                check(entry != nullptr, "steady target disappeared");
                record("steady-a", entry->revision);
                if ((i % 2) == 0 && !catalog.is_current("steady-a", entry->revision)) {
                    fail("steady-a not current after enable i=" + std::to_string(i));
                }
            }
        } catch (const std::exception& e) {
            fail(std::string("toggle thread exception: ") + e.what());
        }
    });
    // Repeatedly edit another stable target.
    workers.emplace_back([&] {
        try {
            for (int i = 0; i < 400; ++i) {
                const auto revision = catalog.edit(make_target(
                    "steady-b", "192.0.2.2", true, std::chrono::milliseconds{100 + (i % 400)}));
                record("steady-b", revision);
            }
        } catch (const std::exception& e) {
            fail(std::string("edit thread exception: ") + e.what());
        }
    });
    // Add/edit/remove dynamic targets. Each worker owns its own ID range.
    for (int worker = 0; worker < 2; ++worker) {
        workers.emplace_back([&, worker] {
            try {
                for (int i = 0; i < 150; ++i) {
                    const std::string id = "dyn-" + std::to_string(worker) + "-" + std::to_string(i);
                    const std::string address = "dyn-" + std::to_string(worker) + "-" + std::to_string(i) + ".example.com";
                    record(id, catalog.add(make_target(id, address)));
                    record(id, catalog.edit(make_target(id, address, false)));
                    check(catalog.remove(id), "concurrent remove failed");
                    if (catalog.is_current(id, 1)) fail("removed target current: " + id);
                }
            } catch (const std::exception& e) {
                fail(std::string("dynamic thread exception: ") + e.what());
            }
        });
    }
    // Readers snapshot continuously; every entry must be self-consistent and
    // revision ownership must stay unique.
    workers.emplace_back([&] {
        try {
            while (!stop_readers.load()) {
                const auto snapshot = catalog.snapshot();
                for (const auto& entry : snapshot.entries) {
                    check(!entry.target.id.empty(), "snapshot entry without id");
                    record(entry.target.id, entry.revision);
                    // A dynamic target may disappear between the snapshot and
                    // find(); either result is valid as long as lookup is safe.
                    (void)catalog.find(entry.target.id);
                    (void)catalog.contains(entry.target.id);
                }
                (void)catalog.is_current("steady-a", 12345);
                (void)catalog.manager_snapshot();
                (void)catalog.list();
            }
        } catch (const std::exception& e) {
            fail(std::string("reader thread exception: ") + e.what());
        }
    });

    for (std::size_t i = 0; i < workers.size() - 1; ++i) workers[i].join();
    stop_readers.store(true);
    workers.back().join();
    check(!failed.load(), "concurrent catalog access failed or reused a revision");

    const auto snapshot = catalog.snapshot();
    check(snapshot.entries.size() == 2, "dynamic targets were not fully removed");
    for (const auto& entry : snapshot.entries) {
        check(entry.revision != 0, "snapshot entry missing revision");
    }
    check(catalog.add(make_target("after", "192.0.2.99")) > 0, "catalog unusable after concurrency test");
}
}  // namespace

int main() {
    try {
        test_revisions_and_current_status();
        test_concurrent_mutations_and_readers();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    std::cout << "live target catalog tests passed\n";
    return 0;
}
