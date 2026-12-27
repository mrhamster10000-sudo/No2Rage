#include "mnm/core/target.hpp"

#include <iostream>
#include <set>
#include <source_location>
#include <stdexcept>
#include <utility>

namespace {
using namespace mnm;
using namespace std::chrono_literals;

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

template<class F> void rejects_invalid(F f, std::source_location loc = std::source_location::current()) {
    try { f(); }
    catch (const std::invalid_argument&) { return; }
    throw std::runtime_error("expected invalid_argument at line " + std::to_string(loc.line()));
}

template<class F> void rejects_range(F f, std::source_location loc = std::source_location::current()) {
    try { f(); }
    catch (const std::out_of_range&) { return; }
    throw std::runtime_error("expected out_of_range at line " + std::to_string(loc.line()));
}

Target make_target(std::string id = "t1", std::string name = "Example", std::string ip = "192.0.2.1",
                   bool enabled = true, std::chrono::milliseconds timeout = 750ms) {
    return {std::move(id), std::move(name), std::move(ip), enabled, timeout};
}

void test_ipv4_validation() {
    for (std::string_view valid : {"0.0.0.0", "127.0.0.1", "4.2.2.4", "8.8.8.8", "192.168.1.1", "255.255.255.255"}) {
        check(is_valid_ipv4(valid), "rejected valid IPv4 literal");
    }
    for (std::string_view invalid : {"", ".", "1.2.3", "1.2.3.4.5", "1..3.4", "1.2.3.", ".1.2.3", "256.0.0.1",
                                     "1.2.3.256", "1.2.3.-1", "1.2.3.+4", "01.2.3.4", "1.2.3.04", "1234.1.1.1",
                                     "localhost", "a.b.c.d", " 1.2.3.4", "1.2.3.4 ", "1.2.3.4/24", "1.2.3.4:80",
                                     "1.2.3.4\n"}) {
        check(!is_valid_ipv4(invalid), "accepted invalid IPv4 literal");
    }
}

void test_default_targets() {
    const auto manager = TargetManager::with_default_targets();
    const auto targets = manager.list();
    check(targets.size() == 2, "expected two default targets");
    check(targets[0].ipv4 == "4.2.2.4" && targets[1].ipv4 == "8.8.8.8", "unexpected default addresses");
    std::set<std::string> ids;
    for (const auto& target : targets) {
        check(!target.id.empty() && ids.insert(target.id).second, "default IDs must be non-empty and unique");
        check(!target.display_name.empty(), "default display name missing");
        check(target.enabled, "default target must be enabled");
        check(target.timeout > 0ms, "default timeout must be positive");
        check(manager.find(target.id) != nullptr, "default target not findable");
    }
    check(TargetManager{}.list().empty(), "default-constructed manager should be empty");
}

void test_add_and_list() {
    TargetManager manager;
    manager.add(make_target("t2", "Second", "192.0.2.2", false, 250ms));
    manager.add(make_target("t1"));
    const auto targets = manager.list();
    check(targets.size() == 2, "expected two targets");
    check(targets[0].id == "t2" && targets[0].display_name == "Second" && targets[0].ipv4 == "192.0.2.2" &&
              !targets[0].enabled && targets[0].timeout == 250ms, "first target fields changed");
    check(targets[1].id == "t1" && targets[1].ipv4 == "192.0.2.1", "second target fields changed");
    const auto* found = manager.find("t1");
    check(found != nullptr && found->id == "t1" && found->display_name == "Example", "find returned wrong target");
    check(manager.find("missing") == nullptr, "find should return null for unknown id");
}

void test_add_rejections() {
    auto manager = TargetManager::with_default_targets();
    const auto before = manager.list();
    rejects_invalid([&] { manager.add(make_target("default-1")); });
    rejects_invalid([&] { manager.add(make_target("t1", "Name", "256.1.1.1")); });
    rejects_invalid([&] { manager.add(make_target("t1", "Name", "example.com")); });
    rejects_invalid([&] { manager.add(make_target("t1", "Name", "192.0.2.1", true, 0ms)); });
    rejects_invalid([&] { manager.add(make_target("t1", "Name", "192.0.2.1", true, -5ms)); });
    rejects_invalid([&] { manager.add(make_target("", "Name")); });
    rejects_invalid([&] { manager.add(make_target("t1", "")); });
    const auto after = manager.list();
    check(after.size() == before.size(), "rejected add modified the manager");
    check(manager.find("t1") == nullptr, "rejected target was inserted");
}

void test_edit() {
    TargetManager manager;
    manager.add(make_target());
    manager.add(make_target("t2", "Other", "192.0.2.2"));
    manager.edit(make_target("t1", "Renamed", "198.51.100.7", false, 2000ms));
    const auto targets = manager.list();
    check(targets.size() == 2, "edit changed target count");
    check(targets[0].id == "t1" && targets[0].display_name == "Renamed" && targets[0].ipv4 == "198.51.100.7" &&
              !targets[0].enabled && targets[0].timeout == 2000ms, "edit did not update fields");
    check(targets[1].id == "t2" && targets[1].display_name == "Other", "edit touched another target");

    rejects_invalid([&] { manager.edit(make_target("t1", "Bad", "999.1.1.1")); });
    rejects_invalid([&] { manager.edit(make_target("t1", "Bad", "192.0.2.1", true, 0ms)); });
    rejects_invalid([&] { manager.edit(make_target("t1", "")); });
    rejects_range([&] { manager.edit(make_target("missing")); });
    const auto* unchanged = manager.find("t1");
    check(unchanged != nullptr && unchanged->display_name == "Renamed" && unchanged->ipv4 == "198.51.100.7" &&
              unchanged->timeout == 2000ms && !unchanged->enabled, "rejected edit modified the target");
}

void test_remove() {
    auto manager = TargetManager::with_default_targets();
    check(manager.remove("default-1"), "remove of existing target should succeed");
    check(manager.find("default-1") == nullptr, "removed target still present");
    check(manager.list().size() == 1 && manager.list()[0].id == "default-2", "wrong target removed");
    check(!manager.remove("default-1"), "remove of missing target should fail");
    manager.add(make_target("default-1", "Re-added", "192.0.2.1"));
    check(manager.find("default-1") != nullptr && manager.list().size() == 2, "removed id could not be reused");
}

void test_enable_disable() {
    auto manager = TargetManager::with_default_targets();
    check(manager.set_enabled("default-1", false), "disable should succeed");
    check(!manager.find("default-1")->enabled, "target should be disabled");
    check(manager.find("default-2")->enabled, "disable touched another target");
    check(manager.set_enabled("default-1", true), "enable should succeed");
    check(manager.find("default-1")->enabled, "target should be enabled");
    check(!manager.set_enabled("missing", false), "set_enabled on missing id should fail");
}
}

int main() {
    try {
        test_ipv4_validation();
        test_default_targets();
        test_add_and_list();
        test_add_rejections();
        test_edit();
        test_remove();
        test_enable_disable();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
