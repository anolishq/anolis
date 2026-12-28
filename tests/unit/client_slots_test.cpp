#include "http/client_slots.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

using anolis::http::ClientSlots;

TEST(ClientSlotsTest, APlaceIsGivenBackWithItsLastCopy) {
    ClientSlots slots(2);
    auto first = slots.try_take();
    const auto second = slots.try_take();
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);
    EXPECT_FALSE(slots.try_take());

    auto copy = first;
    first.reset();
    EXPECT_FALSE(slots.try_take()) << "a copy still holds the place";
    copy.reset();
    EXPECT_TRUE(slots.try_take());
}

// #581: the limit was checked and the count raised in two steps, so clients
// arriving together could all pass the check first.
TEST(ClientSlotsTest, ClientsArrivingTogetherNeverExceedTheLimit) {
    constexpr int kLimit = 2;
    constexpr int kClients = 8;
    ClientSlots slots(kLimit);
    std::atomic<int> holding{0};
    std::atomic<int> most{0};
    std::atomic<int> ready{0};
    std::atomic<bool> stop{false};
    std::vector<std::thread> clients;
    for (int i = 0; i < kClients; ++i) {
        clients.emplace_back([&] {
            // All of them competing at once, not one after another.
            ready.fetch_add(1);
            while (ready.load() < kClients) {
            }
            while (!stop.load()) {
                if (const auto place = slots.try_take()) {
                    const int now = holding.fetch_add(1) + 1;
                    int seen = most.load();
                    while (now > seen && !most.compare_exchange_weak(seen, now)) {
                    }
                    holding.fetch_sub(1);
                }
            }
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    stop.store(true);
    for (auto &client : clients) {
        client.join();
    }
    EXPECT_LE(most.load(), kLimit);

    std::vector<std::shared_ptr<const void>> after;
    while (auto place = slots.try_take()) {
        after.push_back(std::move(place));
    }
    EXPECT_EQ(after.size(), static_cast<size_t>(kLimit)) << "every place was given back";
}
