// One provider's turn (#1117): first come, first served, with a bounded wait.

#include "provider/provider_turn.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

using anolis::provider::Priority;
using anolis::provider::ProviderTurn;
using anolis::provider::ProviderTurns;
using namespace std::chrono_literals;

namespace {

// Waits until `turn` reports `count` waiters, so the next thread to arrive is
// known to arrive after them.
void wait_for_waiters(const ProviderTurn &turn, std::size_t count) {
    for (int i = 0; i < 5000 && turn.waiting() < count; ++i) {
        std::this_thread::sleep_for(1ms);
    }
    ASSERT_EQ(turn.waiting(), count);
}

}  // namespace

TEST(ProviderTurnTest, WaitersAreServedInTheOrderTheyArrived) {
    ProviderTurn turn;
    auto first = turn.take();

    constexpr int kWaiters = 6;
    std::mutex order_mutex;
    std::vector<int> order;
    std::vector<std::thread> threads;
    for (int i = 0; i < kWaiters; ++i) {
        threads.emplace_back([&, i] {
            auto held = turn.take();
            std::lock_guard<std::mutex> lock(order_mutex);
            order.push_back(i);
        });
        wait_for_waiters(turn, static_cast<std::size_t>(i) + 1);
    }
    first = ProviderTurn::Held();  // give it back
    for (auto &thread : threads) {
        thread.join();
    }
    EXPECT_EQ(order, (std::vector<int>{0, 1, 2, 3, 4, 5}));
    EXPECT_EQ(turn.served(), static_cast<std::uint64_t>(kWaiters) + 1);
    EXPECT_EQ(turn.waiting(), 0u);
}

// #986: a stop's requests go ahead of all others that wait, in their own order,
// and not of the one in progress.
TEST(ProviderTurnTest, AStopsRequestsGoAheadOfEveryOtherWaiter) {
    ProviderTurn turn;
    auto in_progress = turn.take();

    std::mutex order_mutex;
    std::vector<int> order;
    std::vector<std::thread> threads;
    const std::vector<Priority> arrivals = {Priority::Rest, Priority::Stop, Priority::Rest, Priority::Stop};
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&, i] {
            auto held = turn.take(arrivals[static_cast<std::size_t>(i)]);
            std::lock_guard<std::mutex> lock(order_mutex);
            order.push_back(i);
        });
        wait_for_waiters(turn, static_cast<std::size_t>(i) + 1);
    }
    {
        std::lock_guard<std::mutex> lock(order_mutex);
        EXPECT_TRUE(order.empty()) << "a stop interrupted the exchange in progress";
    }
    in_progress = ProviderTurn::Held();
    for (auto &thread : threads) {
        thread.join();
    }
    EXPECT_EQ(order, (std::vector<int>{1, 3, 0, 2}));
}

// #1221: a stop's calls to devices that may not answer go ahead of the others that wait, as a
// second stop may wait for one of them, but let one of those through after a call and its read.
TEST(ProviderTurnTest, LateCallsGoAheadOfTheRestButTwoInARowAtMost) {
    ProviderTurn turn;
    auto in_progress = turn.take();
    std::mutex order_mutex;
    std::vector<int> order;
    std::vector<std::thread> threads;
    enum class As { Rest, Late, Stop };
    const std::vector<As> arrivals = {As::Rest, As::Rest, As::Late, As::Late, As::Late, As::Stop, As::Late};
    for (std::size_t i = 0; i < arrivals.size(); ++i) {
        threads.emplace_back([&, i] {
            std::optional<anolis::provider::LateCalls> late;
            if (arrivals[i] == As::Late) {
                late.emplace();
            }
            auto held = turn.take(arrivals[i] == As::Stop ? Priority::Stop : Priority::Rest);
            std::lock_guard<std::mutex> lock(order_mutex);
            order.push_back(static_cast<int>(i));
        });
        wait_for_waiters(turn, i + 1);
    }
    in_progress = ProviderTurn::Held();
    for (auto &thread : threads) {
        thread.join();
    }
    EXPECT_EQ(order, (std::vector<int>{5, 2, 3, 0, 4, 6, 1}));
}

// #411: a bounded wait gives up while the turn is held, and leaves the queue
// without holding up the waiter after it.
TEST(ProviderTurnTest, ABoundedWaitThatRunsOutLeavesTheQueue) {
    ProviderTurn turn;
    auto first = turn.take();

    std::atomic<bool> bounded_done{false};
    bool bounded_got_it = true;
    std::thread bounded([&] {
        auto held = turn.take_within(50ms);
        bounded_got_it = static_cast<bool>(held);
        bounded_done = true;
    });
    wait_for_waiters(turn, 1);

    // Bounded, so a queue stalled behind the given-up ticket fails here
    // instead of hanging the test.
    std::atomic<bool> later_got_it{false};
    std::thread later([&] { later_got_it = static_cast<bool>(turn.take_within(5s)); });
    wait_for_waiters(turn, 2);

    bounded.join();
    EXPECT_TRUE(bounded_done);
    EXPECT_FALSE(bounded_got_it);
    EXPECT_EQ(turn.served(), 1u) << "a wait that ran out was counted as served";
    EXPECT_EQ(turn.waiting(), 1u) << "the bounded waiter left the queue";

    first = ProviderTurn::Held();
    later.join();
    EXPECT_TRUE(later_got_it) << "the waiter after the one that gave up was held up";
    EXPECT_EQ(turn.waiting(), 0u);
}

TEST(ProviderTurnTest, AFreeTurnIsTakenAtOnceEvenWithABoundedWait) {
    ProviderTurn turn;
    auto held = turn.take_within(0ms);
    EXPECT_TRUE(static_cast<bool>(held));
    held = ProviderTurn::Held();
    EXPECT_TRUE(static_cast<bool>(turn.take_within(0ms)));
}

TEST(ProviderTurnTest, AnExceptionGivesTheTurnBack) {
    ProviderTurn turn;
    EXPECT_THROW(
        {
            auto held = turn.take();
            throw std::runtime_error("exchange failed");
        },
        std::runtime_error);
    EXPECT_TRUE(static_cast<bool>(turn.take_within(0ms))) << "the turn was not given back";
}

TEST(ProviderTurnTest, MovingAHeldTurnGivesItBackOnce) {
    ProviderTurn turn;
    auto held = turn.take();
    ProviderTurn::Held moved(std::move(held));
    EXPECT_FALSE(static_cast<bool>(held));  // NOLINT(bugprone-use-after-move): checking the moved-from state
    EXPECT_TRUE(static_cast<bool>(moved));
    EXPECT_FALSE(static_cast<bool>(turn.take_within(0ms))) << "still held through the moved guard";
    moved = ProviderTurn::Held();
    EXPECT_TRUE(static_cast<bool>(turn.take_within(0ms)));
}

TEST(ProviderTurnsTest, OneTurnPerProviderId) {
    ProviderTurns turns;
    const auto bread = turns.for_id("bread0");
    EXPECT_EQ(turns.for_id("bread0"), bread);
    EXPECT_NE(turns.for_id("sim0"), bread);
}
