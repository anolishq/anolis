#include "control/silent_last.hpp"

#include <gtest/gtest.h>

#include <set>
#include <string>
#include <vector>

namespace {

// Runs "<provider>/<n>" items; the ones in `silent` get no reply.
std::vector<std::string> order(const std::vector<std::string> &items, const std::set<std::string> &silent) {
    std::vector<std::string> ran;
    anolis::control::run_silent_last(items, anolis::control::provider_of_handle, [&](const std::string &item) {
        ran.push_back(item);
        return silent.count(item) > 0;
    });
    return ran;
}

using Items = std::vector<std::string>;

}  // namespace

TEST(SilentLastTest, KeepsTheOrderWhileEveryProviderAnswers) {
    const Items items = {"a/1", "b/1", "a/2", "b/2"};
    EXPECT_EQ(order(items, {}), items);
}

TEST(SilentLastTest, TheRestOfASilentProvidersItemsRunLastInTheirOrder) {
    EXPECT_EQ(order({"a/1", "a/2", "b/1", "a/3", "c/1"}, {"a/1"}), (Items{"a/1", "b/1", "c/1", "a/2", "a/3"}));
}

TEST(SilentLastTest, TwoSilentProvidersKeepTheirOrderBetweenThem) {
    EXPECT_EQ(order({"a/1", "b/1", "b/2", "a/2", "c/1"}, {"a/1", "b/1"}), (Items{"a/1", "b/1", "c/1", "b/2", "a/2"}));
}

// One that stays silent is still tried for each of its items.
TEST(SilentLastTest, EveryItemRunsOnce) {
    EXPECT_EQ(order({"a/1", "a/2", "a/3"}, {"a/1", "a/2", "a/3"}), (Items{"a/1", "a/2", "a/3"}));
}

// An item that calls no provider is never held back.
TEST(SilentLastTest, AnItemWithoutAProviderKeepsItsPlace) {
    Items ran;
    anolis::control::run_silent_last(
        Items{"x", "y"}, [](const std::string &) { return std::string(); },
        [&](const std::string &item) {
            ran.push_back(item);
            return true;
        });
    EXPECT_EQ(ran, (Items{"x", "y"}));
}
