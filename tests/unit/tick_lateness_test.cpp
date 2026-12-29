/**
 * tick_lateness_test.cpp - how late the tick loop starts its ticks (#1106).
 *
 * The arithmetic is tested on time points it is given. The loop is tested with
 * a tick held in a device call: those checks are lower bounds on what the test
 * itself measured, so a slow machine only passes them by more.
 */

#include "automation/tick_lateness.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "automation/bt_runtime.hpp"
#include "control/call_router.hpp"
#include "control/mode_manager.hpp"
#include "mocks/mock_provider_handle.hpp"
#include "registry/device_registry.hpp"
#include "registry/provider_registry.hpp"
#include "state/state_cache.hpp"

using namespace std::chrono_literals;
using anolis::automation::AutomationStatus;
using anolis::automation::RuntimeMode;
using anolis::automation::TickLateness;
using anolis::automation::TickLatenessView;
using anolis::tests::MockProviderHandle;
using ::testing::_;
using ::testing::Invoke;
using ::testing::NiceMock;
using ::testing::Return;

namespace {

const TickLateness::Clock::time_point kStart{1h};

TickLatenessView view_at(const TickLateness& lateness, TickLateness::Clock::time_point now) {
    auto snap = lateness.snapshot(now);
    EXPECT_TRUE(snap.has_value());
    return snap ? TickLateness::summarize(std::move(*snap)) : TickLatenessView{};
}

}  // namespace

TEST(TickLatenessTest, NothingBeforeTheFirstTick) {
    TickLateness lateness;
    lateness.configure(100ms);
    EXPECT_FALSE(lateness.snapshot(kStart).has_value());
}

TEST(TickLatenessTest, TicksOnTimeReadNearZero) {
    TickLateness lateness;
    lateness.configure(100ms);
    for (int i = 0; i < 10; ++i) {
        lateness.started(kStart + i * 100ms, kStart + i * 100ms + 70us);
    }
    const auto view = view_at(lateness, kStart + 950ms);
    EXPECT_EQ(view.period_ms, 100);
    EXPECT_EQ(view.window_ticks, 10u);
    EXPECT_DOUBLE_EQ(view.p50_ms, 0.07);
    EXPECT_DOUBLE_EQ(view.p99_ms, 0.07);
    EXPECT_DOUBLE_EQ(view.max_ms, 0.07);
    EXPECT_EQ(view.ticks, 10u);
    EXPECT_EQ(view.missed_ticks, 0u);
    EXPECT_DOUBLE_EQ(view.run_max_ms, 0.07);
    EXPECT_DOUBLE_EQ(view.overdue_ms, 0.0);
}

// The first tick takes 740 ms and the loop runs the seven owed since back to
// back: 640, 540, 440, 340, 240 and 140 ms late are missed, 40 ms is not.
TEST(TickLatenessTest, AStallMakesTheTicksItHeldUpLateAndMissed) {
    TickLateness lateness;
    lateness.configure(100ms);
    lateness.started(kStart, kStart);
    for (int i = 1; i <= 7; ++i) {
        lateness.started(kStart + i * 100ms, kStart + 740ms);
    }
    const auto view = view_at(lateness, kStart + 750ms);
    EXPECT_EQ(view.ticks, 8u);
    EXPECT_EQ(view.missed_ticks, 6u);
    EXPECT_DOUBLE_EQ(view.p50_ms, 240.0);  // the 4th of 0, 40, 140, 240, 340, ...
    EXPECT_DOUBLE_EQ(view.p99_ms, 640.0);
    EXPECT_DOUBLE_EQ(view.max_ms, 640.0);
    EXPECT_DOUBLE_EQ(view.run_max_ms, 640.0);
    EXPECT_DOUBLE_EQ(view.overdue_ms, 0.0);
}

TEST(TickLatenessTest, ATickIsMissedFromExactlyOnePeriodLate) {
    TickLateness lateness;
    lateness.configure(100ms);
    lateness.started(kStart, kStart + 100ms - 1ns);
    EXPECT_EQ(view_at(lateness, kStart + 100ms).missed_ticks, 0u);
    lateness.started(kStart + 100ms, kStart + 200ms);
    EXPECT_EQ(view_at(lateness, kStart + 200ms).missed_ticks, 1u);
}

TEST(TickLatenessTest, PercentilesAreNearestRank) {
    TickLateness lateness;
    lateness.configure(1s);
    for (int i = 60; i >= 1; --i) {
        lateness.started(kStart, kStart + i * 1ms);
    }
    const auto view = view_at(lateness, kStart);
    EXPECT_DOUBLE_EQ(view.p50_ms, 30.0);
    EXPECT_DOUBLE_EQ(view.p99_ms, 60.0);

    lateness.configure(100ms);
    for (int i = 200; i >= 1; --i) {
        lateness.started(kStart, kStart + i * 1ms);
    }
    EXPECT_DOUBLE_EQ(view_at(lateness, kStart).p99_ms, 198.0);
    EXPECT_DOUBLE_EQ(view_at(lateness, kStart).max_ms, 200.0);
}

// A tick still running is not late itself; the one after it is owed.
TEST(TickLatenessTest, OverdueGrowsUntilTheNextTickStartsOrNoneIsOwed) {
    TickLateness lateness;
    lateness.configure(100ms);
    lateness.started(kStart, kStart + 30ms);
    EXPECT_DOUBLE_EQ(view_at(lateness, kStart + 99ms).overdue_ms, 0.0);
    EXPECT_DOUBLE_EQ(view_at(lateness, kStart + 350ms).overdue_ms, 250.0);
    lateness.started(kStart + 100ms, kStart + 350ms);
    EXPECT_DOUBLE_EQ(view_at(lateness, kStart + 350ms).overdue_ms, 150.0) << "the loop is still behind";
    lateness.end_run();
    EXPECT_DOUBLE_EQ(view_at(lateness, kStart + 10s).overdue_ms, 0.0);
    EXPECT_EQ(view_at(lateness, kStart + 10s).ticks, 2u) << "the run's numbers stay";
}

// The loop held off the ticks due at 100 to 2000 ms and starts the one due at
// 2100: twenty never run, the oldest of them waited 2 s for a tick.
TEST(TickLatenessTest, TicksPassedOverAreMissedAndLatenessCountsFromTheOldest) {
    for (const auto own : {70us, 150070us}) {
        TickLateness lateness;
        lateness.configure(100ms);
        lateness.started(kStart, kStart);
        lateness.returned(kStart + 1s);  // the hold began with a hang; not counted twice
        lateness.started(kStart + 2100ms, kStart + 2100ms + own);
        const auto view = view_at(lateness, kStart + 2100ms + own);
        EXPECT_EQ(view.ticks, 2u);
        EXPECT_EQ(view.missed_ticks, own < 100ms ? 20u : 21u);
        EXPECT_DOUBLE_EQ(view.max_ms, own < 100ms ? 2000.07 : 2150.07);
        EXPECT_DOUBLE_EQ(view.run_max_ms, view.max_ms);
    }
}

TEST(TickLatenessTest, TicksPassedOverBeforeARunsFirstAreMissed) {
    TickLateness lateness;
    lateness.configure(100ms);
    lateness.started(kStart, kStart + 5s);
    lateness.begin_run(kStart + 6s);
    EXPECT_FALSE(lateness.snapshot(kStart + 6s).has_value()) << "the last run's numbers are gone";
    lateness.started(kStart + 6500ms, kStart + 6500ms);
    const auto view = view_at(lateness, kStart + 6500ms);
    EXPECT_EQ(view.ticks, 1u);
    EXPECT_EQ(view.missed_ticks, 5u);
    EXPECT_DOUBLE_EQ(view.run_max_ms, 500.0);
}

// The last tick ran 1.4 s. The thirteen due from 100 to 1300 ms had not started
// when the next was due.
TEST(TickLatenessTest, WhatTheLastTickHeldUpIsCountedOnlyIfItsRunWentOn) {
    TickLateness lateness;
    lateness.configure(100ms);
    lateness.started(kStart, kStart);
    lateness.returned(kStart + 1400ms);
    lateness.end_run();
    lateness.end_run();
    auto view = view_at(lateness, kStart + 5s);
    EXPECT_EQ(view.ticks, 1u);
    EXPECT_EQ(view.missed_ticks, 13u);
    EXPECT_DOUBLE_EQ(view.run_max_ms, 1300.0);
    EXPECT_DOUBLE_EQ(view.max_ms, 0.0) << "the window holds started ticks only";
    EXPECT_DOUBLE_EQ(view.overdue_ms, 0.0);

    lateness.begin_run(kStart + 5s);
    lateness.started(kStart + 5s, kStart + 5s);
    lateness.end_run();
    view = view_at(lateness, kStart + 9s);
    EXPECT_EQ(view.missed_ticks, 0u);
    EXPECT_DOUBLE_EQ(view.run_max_ms, 0.0);
}

// 60 ticks at 1 Hz fill the window. The run's largest and its counts outlive
// what the window forgets, which after a stall longer than the window is at
// once: the burst that catches up pushes the largest out.
TEST(TickLatenessTest, TheWindowForgetsAndTheRunDoesNot) {
    TickLateness lateness;
    lateness.configure(1s);
    lateness.started(kStart, kStart);
    for (int i = 1; i <= 90; ++i) {
        lateness.started(kStart + i * 1s, kStart + 90s);
    }
    const auto view = view_at(lateness, kStart + 90s);
    EXPECT_EQ(view.window_ticks, 60u);
    EXPECT_DOUBLE_EQ(view.max_ms, 59000.0);
    EXPECT_DOUBLE_EQ(view.run_max_ms, 89000.0);
    EXPECT_EQ(view.ticks, 91u);
    EXPECT_EQ(view.missed_ticks, 89u);
}

TEST(TickLatenessTest, ResetForgetsTheRun) {
    TickLateness lateness;
    lateness.configure(100ms);
    lateness.started(kStart, kStart + 5s);
    lateness.reset();
    EXPECT_FALSE(lateness.snapshot(kStart + 10s).has_value());
    lateness.started(kStart + 6s, kStart + 6s);
    const auto view = view_at(lateness, kStart + 6s);
    EXPECT_EQ(view.ticks, 1u);
    EXPECT_EQ(view.window_ticks, 1u);
    EXPECT_EQ(view.missed_ticks, 0u);
    EXPECT_DOUBLE_EQ(view.run_max_ms, 0.0);
}

namespace {

// Holds a device call, and so the tick that made it, until released, or for
// 20 s: a read that waits for the tick then fails its test, not hangs it.
class Gate {
public:
    void close() { set(true); }
    void open() { set(false); }
    void pass() {
        std::unique_lock<std::mutex> lock(mutex_);
        waiting_ = closed_;
        cv_.wait_for(lock, 20s, [this] { return !closed_; });
        waiting_ = false;
    }
    bool holding() {
        std::lock_guard<std::mutex> lock(mutex_);
        return waiting_;
    }

private:
    void set(bool closed) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            closed_ = closed;
        }
        cv_.notify_all();
    }
    std::mutex mutex_;
    std::condition_variable cv_;
    bool closed_ = false;
    bool waiting_ = false;
};

bool wait_until(const std::function<bool()>& holds) {
    const auto deadline = std::chrono::steady_clock::now() + 20s;
    while (!holds()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

// The real loop, ticking a tree of one device call or of `root`.
class TickLatenessLoopTest : public ::testing::Test {
protected:
    TickLatenessLoopTest() {
        ON_CALL(*mock, is_available()).WillByDefault(Return(true));
        ON_CALL(*mock, list_devices(_)).WillByDefault(Invoke([](std::vector<anolis::tests::Device>& devices) {
            devices.emplace_back().set_device_id("dev1");
            return true;
        }));
        ON_CALL(*mock, describe_device("dev1", _))
            .WillByDefault(Invoke([](const std::string&, anolis::tests::DescribeDeviceResponse& response) {
                response.mutable_device()->set_device_id("dev1");
                auto* function = response.mutable_capabilities()->add_functions();
                function->set_name("step");
                function->set_function_id(1);
                return true;
            }));
        ON_CALL(*mock, call(_, _, _, _, _)).WillByDefault(Invoke([this](auto&&...) {
            gate.pass();
            return true;
        }));
        providers.add_provider("sim0", mock);
        registry.discover_provider("sim0", *mock);
        router.set_mode_manager(&mode, "BLOCK");
    }
    ~TickLatenessLoopTest() override {
        gate.open();
        runtime.stop();
        std::error_code ec;
        std::filesystem::remove(tree_path, ec);
    }

    void start(const std::string& root = R"(<CallDevice device_handle="sim0/dev1" function_name="step"/>)",
               int rate_hz = 10) {
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        tree_path = std::filesystem::temp_directory_path() / ("anolis-1106-" + std::to_string(nonce) + ".xml");
        std::ofstream(tree_path, std::ios::binary)
            << R"(<root BTCPP_format="4"><BehaviorTree ID="Main">)" << root << "</BehaviorTree></root>";
        ASSERT_TRUE(runtime.load_tree(tree_path.string()));
        ASSERT_TRUE(runtime.start(rate_hz));
    }
    void enter(RuntimeMode target) {
        std::string error;
        ASSERT_TRUE(mode.set_mode(target, error)) << error;
    }
    // Past the time a tick would be overdue, then until the loop has had a turn.
    void expect_no_tick_owed() {
        std::this_thread::sleep_for(350ms);
        EXPECT_TRUE(wait_until([&] { return lateness().overdue_ms == 0.0; })) << "still " << lateness().overdue_ms;
    }
    TickLatenessView lateness() { return runtime.status().tick_lateness.value_or(TickLatenessView{}); }

    Gate gate;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache{registry, 100};
    anolis::control::CallRouter router{registry, state_cache};
    anolis::registry::ProviderRegistry providers{registry};
    anolis::automation::ModeManager mode{RuntimeMode::MANUAL};
    std::shared_ptr<NiceMock<MockProviderHandle>> mock = std::make_shared<NiceMock<MockProviderHandle>>();
    anolis::automation::BTRuntime runtime{state_cache, router, providers, mode, nullptr};
    std::filesystem::path tree_path;
};

}  // namespace

// The median, so single late wake-ups do not matter; a nominal time wrong by
// one period would read 100 ms.
TEST_F(TickLatenessLoopTest, AnIdleTreeReadsNearZero) {
    start("<AlwaysSuccess/>");
    enter(RuntimeMode::AUTO);
    ASSERT_TRUE(wait_until([&] { return lateness().ticks >= 10; }));
    const auto view = lateness();
    EXPECT_EQ(view.period_ms, 100);
    EXPECT_LT(view.p50_ms, 50.0);
}

TEST_F(TickLatenessLoopTest, AStalledTickShowsWhileItHangsAndAfter) {
    start();
    enter(RuntimeMode::AUTO);
    ASSERT_TRUE(wait_until([&] { return lateness().ticks >= 1; }));
    gate.close();
    ASSERT_TRUE(wait_until([&] { return gate.holding(); }));
    const auto held_from = std::chrono::steady_clock::now();

    // Read from another thread, as a read that waits for the tick does not return.
    TickLatenessView before;
    auto read = std::async(std::launch::async, [&] {
        before = lateness();
        return wait_until([&] { return lateness().overdue_ms > 600.0; });
    });
    const bool answered = read.wait_for(10s) == std::future_status::ready;
    EXPECT_TRUE(gate.holding()) << "control: the tick must still hang";
    const auto during = answered ? lateness() : TickLatenessView{};
    const std::chrono::duration<double, std::milli> held = std::chrono::steady_clock::now() - held_from;
    gate.open();
    ASSERT_TRUE(answered) << "status() waited for the tick";
    EXPECT_TRUE(read.get()) << "overdue_ms did not show the hung tick";
    EXPECT_EQ(during.ticks, before.ticks) << "no tick starts while one hangs";

    // The held tick was in its call at held_from, so the next was due at most a
    // period later and started no sooner than `held` after it.
    const auto owed = static_cast<uint64_t>(held.count() / 100.0);
    ASSERT_TRUE(wait_until([&] { return lateness().ticks > before.ticks + owed; }));
    const auto after = lateness();
    EXPECT_GE(after.run_max_ms, held.count() - 100.0);
    EXPECT_GE(after.max_ms, held.count() - 100.0);
    EXPECT_GE(after.missed_ticks, before.missed_ticks + static_cast<uint64_t>((held.count() - 100.0) / 100.0));
}

TEST_F(TickLatenessLoopTest, TheNumbersBelongToARun) {
    start();
    std::this_thread::sleep_for(250ms);
    EXPECT_FALSE(runtime.status().tick_lateness.has_value()) << "before the first AUTO";

    enter(RuntimeMode::AUTO);
    gate.close();
    ASSERT_TRUE(wait_until([&] { return lateness().overdue_ms > 300.0; }));
    gate.open();
    ASSERT_TRUE(wait_until([&] { return lateness().ticks >= 5; }));
    enter(RuntimeMode::MANUAL);
    expect_no_tick_owed();
    const auto left = lateness();
    EXPECT_GE(left.ticks, 5u) << "kept after AUTO is left";
    EXPECT_GE(left.run_max_ms, 300.0);
    EXPECT_EQ(runtime.status().status, AutomationStatus::Idle) << "what tells a reader the numbers are the last run's";

    // Held in its first tick, so the new run stays at one however slow this is.
    gate.close();
    enter(RuntimeMode::AUTO);
    EXPECT_TRUE(wait_until([&] { return lateness().ticks == 1; })) << "a new run counts from the start";
}

// The FAULT hooks run on the tick thread, where no tick is owed.
TEST_F(TickLatenessLoopTest, NoTickIsOwedWhileAFaultIsHandled) {
    std::atomic<bool> handling{false};
    mode.on_mode_change([&](RuntimeMode, RuntimeMode next) {
        if (next == RuntimeMode::FAULT) {
            handling = true;
            gate.pass();
        }
    });
    gate.close();
    // Throws at its first tick (#279).
    start(R"(<SetBlackboard output_key="anolis.bt_service_context" value="no"/>)");
    enter(RuntimeMode::AUTO);
    ASSERT_TRUE(wait_until([&] { return handling.load(); }));
    std::this_thread::sleep_for(350ms);
    const auto view = lateness();
    EXPECT_EQ(view.ticks, 1u) << "the tick that threw counts";
    EXPECT_EQ(view.overdue_ms, 0.0);
}

TEST_F(TickLatenessLoopTest, NoTickIsOwedOnceTheTreeHasEnded) {
    runtime.set_stop_on_terminal(true);
    start("<AlwaysSuccess/>");
    enter(RuntimeMode::AUTO);
    ASSERT_TRUE(wait_until([&] { return runtime.status().status == AutomationStatus::Completed; }));
    expect_no_tick_owed();
    EXPECT_EQ(lateness().ticks, 1u);
}

TEST_F(TickLatenessLoopTest, NoTickIsOwedOnceTheLoopHasStopped) {
    start("<AlwaysSuccess/>");
    enter(RuntimeMode::AUTO);
    ASSERT_TRUE(wait_until([&] { return lateness().ticks >= 2; }));
    runtime.stop();
    expect_no_tick_owed();
}

// A before-hook holds the exit from AUTO, on its own or after the last tick
// hung, and then lets it through or vetoes it. The loop passes ticks over while
// it is held. Vetoed, the run goes on and they were missed, never run. Let
// through, they were never owed, but what the hung tick held up was.
struct HeldExit {
    bool after_a_hang;
    bool vetoed;
};
class TickLatenessHeldExitTest : public TickLatenessLoopTest, public ::testing::WithParamInterface<HeldExit> {};

TEST_P(TickLatenessHeldExitTest, CountsWhatTheRunWasOwed) {
    Gate hook;
    hook.close();
    mode.on_before_mode_change([&](RuntimeMode, RuntimeMode next, std::string&) {
        if (next != RuntimeMode::MANUAL) {
            return true;
        }
        hook.pass();
        return !GetParam().vetoed;
    });
    start();
    enter(RuntimeMode::AUTO);
    ASSERT_TRUE(wait_until([&] { return lateness().ticks >= 2; }));
    if (GetParam().after_a_hang) {
        gate.close();
        ASSERT_TRUE(wait_until([&] { return gate.holding(); }));
    }
    std::thread leaving([&] {
        std::string error;
        EXPECT_EQ(mode.set_mode(RuntimeMode::MANUAL, error), !GetParam().vetoed) << error;
    });
    EXPECT_TRUE(wait_until([&] { return hook.holding(); }));
    TickLatenessView hung;
    if (GetParam().after_a_hang) {
        EXPECT_TRUE(wait_until([&] { return lateness().overdue_ms > 300.0; }));
        hung = lateness();
        gate.open();
    }
    EXPECT_TRUE(wait_until([&] { return lateness().overdue_ms > hung.overdue_ms + 600.0; }))
        << "the ticks passed over do not show";
    EXPECT_TRUE(mode.is_leaving_auto()) << "control: the hook must still hold the exit";
    EXPECT_EQ(runtime.status().status, AutomationStatus::Running);
    const auto held = lateness();
    hook.open();
    leaving.join();

    // Nothing started since the tick `held` is overdue from, so these bounds do
    // not depend on when anything ran.
    if (GetParam().vetoed) {
        ASSERT_TRUE(wait_until([&] { return lateness().ticks > held.ticks; }));
        const auto after = lateness();
        EXPECT_GE(after.run_max_ms, held.overdue_ms);
        EXPECT_GE(after.max_ms, held.overdue_ms);
        EXPECT_GE(after.missed_ticks, held.missed_ticks + static_cast<uint64_t>(held.overdue_ms / 100.0));
        return;
    }
    expect_no_tick_owed();
    const auto after = lateness();
    EXPECT_EQ(after.ticks, held.ticks);
    EXPECT_LT(after.run_max_ms, std::max(held.run_max_ms + 1.0, held.overdue_ms)) << "the held exit was counted";
    if (GetParam().after_a_hang) {
        EXPECT_GE(after.run_max_ms, hung.overdue_ms) << "the hang was not";
        EXPECT_GE(after.missed_ticks, held.missed_ticks + static_cast<uint64_t>(hung.overdue_ms / 100.0));
    }
}

INSTANTIATE_TEST_SUITE_P(HungOrNotVetoedOrNot, TickLatenessHeldExitTest,
                         ::testing::Values(HeldExit{false, false}, HeldExit{false, true}, HeldExit{true, false},
                                           HeldExit{true, true}),
                         [](const auto& param_info) {
                             return std::string(param_info.param.after_a_hang ? "AfterAHang" : "SlowHook") +
                                    (param_info.param.vetoed ? "Vetoed" : "LetThrough");
                         });

// No other tick starts to show what the last one held up, so it is counted when
// that tick returns.
TEST_F(TickLatenessLoopTest, ALastTickThatHangsAndEndsTheTreeIsCounted) {
    runtime.set_stop_on_terminal(true);
    gate.close();
    start();
    enter(RuntimeMode::AUTO);
    ASSERT_TRUE(wait_until([&] { return lateness().overdue_ms > 300.0; }));
    const auto hung = lateness();
    gate.open();
    ASSERT_TRUE(wait_until([&] { return runtime.status().status == AutomationStatus::Completed; }));
    const auto after = lateness();
    EXPECT_EQ(after.ticks, 1u);
    EXPECT_GE(after.run_max_ms, hung.overdue_ms);
    EXPECT_GE(after.missed_ticks, static_cast<uint64_t>(hung.overdue_ms / 100.0));
    EXPECT_EQ(after.overdue_ms, 0.0);
}

TEST_F(TickLatenessLoopTest, ALastTickThatHangsAndThrowsIsCounted) {
    gate.close();
    start(R"(<Sequence><CallDevice device_handle="sim0/dev1" function_name="step"/>)"
          R"(<SetBlackboard output_key="anolis.bt_service_context" value="no"/></Sequence>)");
    enter(RuntimeMode::AUTO);
    ASSERT_TRUE(wait_until([&] { return lateness().overdue_ms > 300.0; }));
    const auto hung = lateness();
    gate.open();
    ASSERT_TRUE(wait_until([&] { return mode.current_mode() == RuntimeMode::FAULT; }));
    const auto after = lateness();
    EXPECT_GE(after.run_max_ms, hung.overdue_ms);
    EXPECT_GE(after.missed_ticks, static_cast<uint64_t>(hung.overdue_ms / 100.0));
}

// When it was left is not known, so none of the hang is put down to the run.
TEST_F(TickLatenessLoopTest, ATickStillHangingWhenAutoIsLeftIsNotCounted) {
    start();
    enter(RuntimeMode::AUTO);
    ASSERT_TRUE(wait_until([&] { return lateness().ticks >= 2; }));
    gate.close();
    ASSERT_TRUE(wait_until([&] { return gate.holding(); }));
    enter(RuntimeMode::MANUAL);
    ASSERT_TRUE(wait_until([&] { return lateness().overdue_ms > 300.0; })) << "it shows while it hangs";
    const auto hung = lateness();
    gate.open();
    expect_no_tick_owed();
    const auto after = lateness();
    EXPECT_EQ(after.ticks, hung.ticks);
    EXPECT_EQ(after.missed_ticks, hung.missed_ticks);
    EXPECT_EQ(after.run_max_ms, hung.run_max_ms);
}

// Every read here copies the window the loop is writing, 1000 times a second.
TEST_F(TickLatenessLoopTest, StatusReadsRaceTheLoopAtTheHighestRate) {
    start("<AlwaysSuccess/>", 1000);
    enter(RuntimeMode::AUTO);
    ASSERT_TRUE(wait_until([&] { return lateness().ticks >= 500; }));
    const auto view = lateness();
    EXPECT_EQ(view.period_ms, 1);
    EXPECT_EQ(view.window_ticks, view.ticks);
    EXPECT_LE(view.p50_ms, view.p99_ms);
    EXPECT_LE(view.p99_ms, view.max_ms);
    EXPECT_EQ(view.max_ms, view.run_max_ms);
}
