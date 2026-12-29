#include "registry/kept_per_inventory.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "registry/device_registry.hpp"

using anolis::registry::DeviceRegistry;
using anolis::registry::Inventory;
using anolis::registry::KeptPerInventory;
using anolis::registry::RegisteredDevice;
namespace check = anolis::registry::check;

namespace {

RegisteredDevice device(const std::string &id) {
    RegisteredDevice d;
    d.provider_id = "p0";
    d.device_id = id;
    return d;
}

// Records each difference in place of aborting, for the length of a test.
class RecordedDifferences {
public:
    RecordedDifferences()
        : previous_(check::set_difference_handler(
              [this](const char *kind, const std::string &, const std::string &) { kinds.emplace_back(kind); })) {}
    ~RecordedDifferences() { check::set_difference_handler(previous_); }
    RecordedDifferences(const RecordedDifferences &) = delete;
    RecordedDifferences &operator=(const RecordedDifferences &) = delete;

    std::vector<std::string> kinds;

private:
    check::DifferenceHandler previous_;
};

}  // namespace

// #1131: worked out once per inventory and handed out again, and again only
// when a publish gives it another.
TEST(KeptPerInventoryTest, AnAnswerIsKeptUntilAnotherInventoryIsPublished) {
    DeviceRegistry registry;
    registry.commit_provider_devices("p0", {device("a")});
    KeptPerInventory<size_t> kept(
        "test", [](const Inventory &inventory) { return inventory.devices().size(); },
        [](size_t n) { return std::to_string(n); });

    const auto first = kept.get(registry.inventory());
    EXPECT_EQ(*first, 1U);
    EXPECT_EQ(kept.get(registry.inventory()), first) << "a second read of one inventory gets the kept answer";

    registry.commit_provider_devices("p0", {device("b")});
    const auto second = kept.get(registry.inventory());
    EXPECT_NE(second, first) << "a publish gives it another inventory";
    EXPECT_EQ(*second, 2U);
}

// #1131: a difference goes to the handler, which by default aborts, so a check
// that finds one cannot pass unseen.
TEST(KeptPerInventoryTest, ADifferenceIsReported) {
    RecordedDifferences recorded;
    check::compare("same", "a", "a");
    check::compare("test", "kept", "fresh");
    EXPECT_EQ(recorded.kinds, std::vector<std::string>{"test"});
}

// #1131: in a build with ANOLIS_CHECK_INVENTORY, an answer that depends on
// something other than the inventory and the config is caught at its next read.
TEST(KeptPerInventoryTest, AnAnswerThatReadsSomethingElseIsCaught) {
    if (!check::enabled()) {
        GTEST_SKIP() << "only a build with ANOLIS_CHECK_INVENTORY compares kept answers";
    }
    RecordedDifferences recorded;
    DeviceRegistry registry;
    registry.commit_provider_devices("p0", {device("a")});
    int outside = 0;
    KeptPerInventory<int> kept(
        "test", [&outside](const Inventory &) { return outside; }, [](int n) { return std::to_string(n); });
    (void)kept.get(registry.inventory());
    EXPECT_TRUE(recorded.kinds.empty()) << "the first read works the answer out; there is nothing to compare";
    outside = 1;
    (void)kept.get(registry.inventory());
    EXPECT_EQ(recorded.kinds, std::vector<std::string>{"test"});
}
