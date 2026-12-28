#include "mnm/core/target.hpp"

#include <iostream>
#include <set>
#include <source_location>
#include <stdexcept>
#include <string>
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

void test_hostname_and_address_validation() {
    const std::string label63(63, 'a');
    const std::string host253 = label63 + "." + label63 + "." + label63 + "." + std::string(61, 'b');
    const std::string host254 = label63 + "." + label63 + "." + label63 + "." + std::string(62, 'b');
    check(host253.size() == 253 && is_valid_hostname(host253), "rejected maximum-length hostname");
    check(host254.size() == 254 && !is_valid_hostname(host254), "accepted overlong hostname");

    for (std::string_view valid : {"localhost", "example.com", "EXAMPLE.COM", "sub-1.example.com",
                                   "a-b.c-d", "xn--bcher-kva.example", "123.example", "123abc.example"}) {
        check(is_valid_hostname(valid), "rejected valid hostname");
        check(is_valid_target_address(valid), "rejected valid domain target");
    }
    for (std::string_view invalid : {"", ".", ".example.com", "example.com.", "example..com", "-example.com",
                                     "example-.com", "example.-com", "exa_mple.com", "example .com",
                                     " example.com", "example.com ", "example.com\n", "1.2.3", "123",
                                     "256.1.1.1", "1.2.3.4.5", "example.com:80", "example.com/path",
                                     "ex\xC3\xA4mple.com"}) {
        check(!is_valid_hostname(invalid), "accepted invalid hostname");
    }
    check(!is_valid_hostname(label63 + std::string(1, 'a') + ".com"), "accepted 64-character label");
    check(!is_valid_target_address("example..com"), "accepted invalid domain target");
    check(is_valid_target_address("192.0.2.1"), "rejected IPv4 target address");
    check(!is_valid_target_address("192.0.2.999"), "accepted invalid numeric target address");

    check(same_target_address("Example.COM", "example.com"), "address comparison must ignore ASCII case");
    check(same_target_address("192.0.2.1", "192.0.2.1"), "equal IPv4 addresses must compare equal");
    check(!same_target_address("example.com", "example.org"), "different addresses compared equal");
    check(!same_target_address("example.com", "example.com."), "address lengths must match");
}

void test_display_name_validation() {
    TargetManager manager;
    manager.add(make_target("long", std::string(128, 'x'), "192.0.2.1"));
    manager.add(make_target("utf8", "Cafe \xC3\xA9", "192.0.2.2"));
    check(manager.find("long") != nullptr && manager.find("utf8") != nullptr, "rejected valid display names");

    for (std::string_view invalid : {"", " ", "\t", " leading", "trailing ", "with\ttab", "line\nbreak"}) {
        rejects_invalid([&] {
            manager.add(make_target("bad", std::string(invalid), "192.0.2.3"));
        });
    }
    rejects_invalid([&] {
        manager.add(make_target("too-long", std::string(129, 'x'), "192.0.2.3"));
    });
    check(manager.list().size() == 2 && manager.find("bad") == nullptr, "invalid display name was inserted");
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
    manager.add(make_target("d1", "Domain", "Example.COM", true, 900ms));
    const auto targets = manager.list();
    check(targets.size() == 3, "expected three targets");
    check(targets[0].id == "t2" && targets[0].display_name == "Second" && targets[0].ipv4 == "192.0.2.2" &&
              !targets[0].enabled && targets[0].timeout == 250ms, "first target fields changed");
    check(targets[1].id == "t1" && targets[1].ipv4 == "192.0.2.1", "second target fields changed");
    check(targets[2].id == "d1" && targets[2].ipv4 == "Example.COM" && targets[2].timeout == 900ms,
          "domain target fields changed");
    const auto* found = manager.find("t1");
    check(found != nullptr && found->id == "t1" && found->display_name == "Example", "find returned wrong target");
    check(manager.find("missing") == nullptr, "find should return null for unknown id");
}

void test_add_rejections() {
    auto manager = TargetManager::with_default_targets();
    manager.add(make_target("d1", "Example", "example.com"));
    const auto before = manager.list();
    rejects_invalid([&] { manager.add(make_target("default-1", "Dup ID", "192.0.2.1")); });
    rejects_invalid([&] { manager.add(make_target("t1", "Name", "256.1.1.1")); });
    rejects_invalid([&] { manager.add(make_target("t1", "Name", "example..com")); });
    rejects_invalid([&] { manager.add(make_target("t1", "Name", "bad_host")); });
    rejects_invalid([&] { manager.add(make_target("t1", "Name", "example.com")); });
    rejects_invalid([&] { manager.add(make_target("t1", "Name", "EXAMPLE.COM")); });
    rejects_invalid([&] { manager.add(make_target("t1", "Name", "4.2.2.4")); });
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

    manager.edit(make_target("t1", "Domain", "Example.COM"));
    check(manager.find("t1")->ipv4 == "Example.COM", "edit did not accept a domain target");
    manager.edit(make_target("t1", "Domain", "example.com"));
    check(manager.find("t1")->ipv4 == "example.com", "edit should exclude its own address from duplicates");
    manager.edit(make_target("t2", "Renamed", "198.51.100.7", false, 2000ms));

    rejects_invalid([&] { manager.edit(make_target("t1", "Dup", "198.51.100.7", true, 500ms)); });
    rejects_invalid([&] { manager.edit(make_target("t1", "Bad", "999.1.1.1")); });
    rejects_invalid([&] { manager.edit(make_target("t1", "Bad", "example..com")); });
    rejects_invalid([&] { manager.edit(make_target("t1", " leading", "192.0.2.1")); });
    rejects_invalid([&] { manager.edit(make_target("t1", "Bad", "192.0.2.1", true, 0ms)); });
    rejects_invalid([&] { manager.edit(make_target("t1", "")); });
    rejects_range([&] { manager.edit(make_target("missing")); });
    const auto* unchanged = manager.find("t2");
    check(unchanged != nullptr && unchanged->display_name == "Renamed" && unchanged->ipv4 == "198.51.100.7" &&
              unchanged->timeout == 2000ms && !unchanged->enabled, "rejected edit modified the target");
    check(manager.find("t1")->ipv4 == "example.com", "rejected duplicate edit modified the target");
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
        test_hostname_and_address_validation();
        test_display_name_validation();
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
