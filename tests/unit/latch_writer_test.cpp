// anolishq/anolis#910: the stop latch's disk writes run in order, off the
// caller's thread.

#include "control/latch_writer.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <sys/resource.h>
#include <unistd.h>
#endif

using anolis::control::LatchWriter;

TEST(LatchWriterTest, BeforeStartAWriteRunsOnTheCallersThread) {
    LatchWriter writer;
    std::thread::id ran_on;
    auto done = writer.submit([&] { ran_on = std::this_thread::get_id(); });
    EXPECT_EQ(done.wait_for(std::chrono::seconds(0)), std::future_status::ready);
    EXPECT_EQ(ran_on, std::this_thread::get_id());
}

// Without a thread of its own a write runs on the caller's, and a stop and a hold
// can write at once.
TEST(LatchWriterTest, WritesOfTwoCallersDoNotOverlap) {
    LatchWriter writer;
    std::atomic<int> running{0};
    std::atomic<bool> overlapped{false};
    const auto write = [&] {
        writer.submit([&] {
            overlapped = ++running > 1 || overlapped;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            --running;
        });
    };
    std::vector<std::thread> callers;
    for (int i = 0; i < 8; ++i) {
        callers.emplace_back(write);
    }
    for (auto &caller : callers) {
        caller.join();
    }
    EXPECT_FALSE(overlapped);
}

TEST(LatchWriterTest, WritesRunInOrderAndDestructionFinishesThem) {
    std::vector<int> ran;
    std::promise<void> disk;
    auto writer = std::make_unique<LatchWriter>();
    writer->start();
    auto first = writer->submit([&, ready = disk.get_future().share()] {
        ready.wait();
        ran.push_back(0);
    });
    for (int i = 1; i < 5; ++i) {
        writer->submit([&ran, i] { ran.push_back(i); });
    }
    EXPECT_EQ(first.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);

    auto destroyed = std::async(std::launch::async, [&writer] { writer.reset(); });
    EXPECT_EQ(destroyed.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);
    disk.set_value();
    destroyed.get();
    EXPECT_EQ(ran, (std::vector<int>{0, 1, 2, 3, 4}));
}

#ifndef _WIN32
TEST(LatchWriterTest, WithoutAThreadAWriteStillRuns) {
    if (::geteuid() == 0) {
        GTEST_SKIP() << "needs a user that the process limit applies to";
    }
    LatchWriter writer;
    rlimit before{};
    ASSERT_EQ(::getrlimit(RLIMIT_NPROC, &before), 0);
    const rlimit none{0, before.rlim_max};
    ASSERT_EQ(::setrlimit(RLIMIT_NPROC, &none), 0);
    writer.start();
    ASSERT_EQ(::setrlimit(RLIMIT_NPROC, &before), 0);

    std::thread::id ran_on;
    writer.submit([&] { ran_on = std::this_thread::get_id(); });
    EXPECT_EQ(ran_on, std::this_thread::get_id());
}
#endif
