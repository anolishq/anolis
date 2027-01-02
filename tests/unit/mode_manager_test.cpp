/**
 * mode_manager_test.cpp - ModeManager unit tests
 *
 * Tests:
 * - Valid state transitions (MANUAL<->AUTO, MANUAL<->IDLE, Any->FAULT, FAULT->MANUAL)
 * - Invalid transitions (FAULT->AUTO, FAULT->IDLE blocked)
 * - Mode change callbacks
 * - Thread-safety of mode queries
 * - String conversion functions
 * - Edge cases (same mode, multiple callbacks)
 */

#include "control/mode_manager.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace anolis::automation;

/**
 * Test Fixture: ModeManagerTest
 *
 * Provides fresh ModeManager instance for each test.
 */
class ModeManagerTest : public ::testing::Test {
protected:
    void SetUp() override {
        // ModeManager now defaults to IDLE; explicitly create in MANUAL for most tests
        mode_manager_ = std::make_unique<ModeManager>(RuntimeMode::MANUAL);
    }

    void TearDown() override { mode_manager_.reset(); }

    std::unique_ptr<ModeManager> mode_manager_;
};

/******************************************************************************
 * String Conversion Tests
 ******************************************************************************/

TEST(ModeManagerStringTest, ModeToString) {
    EXPECT_STREQ(mode_to_string(RuntimeMode::MANUAL), "MANUAL");
    EXPECT_STREQ(mode_to_string(RuntimeMode::AUTO), "AUTO");
    EXPECT_STREQ(mode_to_string(RuntimeMode::IDLE), "IDLE");
    EXPECT_STREQ(mode_to_string(RuntimeMode::FAULT), "FAULT");
}

TEST(ModeManagerStringTest, StringToMode) {
    EXPECT_EQ(string_to_mode("MANUAL").value(), RuntimeMode::MANUAL);
    EXPECT_EQ(string_to_mode("AUTO").value(), RuntimeMode::AUTO);
    EXPECT_EQ(string_to_mode("IDLE").value(), RuntimeMode::IDLE);
    EXPECT_EQ(string_to_mode("FAULT").value(), RuntimeMode::FAULT);
}

TEST(ModeManagerStringTest, StringToModeInvalid) {
    // Invalid strings return nullopt (strict validation)
    EXPECT_FALSE(string_to_mode("INVALID").has_value());
    EXPECT_FALSE(string_to_mode("").has_value());
    EXPECT_FALSE(string_to_mode("manual").has_value());  // Case-sensitive
    EXPECT_FALSE(string_to_mode("auto").has_value());
}

TEST(ModeManagerStringTest, RoundTripConversion) {
    // Verify mode_to_string() -> string_to_mode() round-trip
    EXPECT_EQ(string_to_mode(mode_to_string(RuntimeMode::MANUAL)).value(), RuntimeMode::MANUAL);
    EXPECT_EQ(string_to_mode(mode_to_string(RuntimeMode::AUTO)).value(), RuntimeMode::AUTO);
    EXPECT_EQ(string_to_mode(mode_to_string(RuntimeMode::IDLE)).value(), RuntimeMode::IDLE);
    EXPECT_EQ(string_to_mode(mode_to_string(RuntimeMode::FAULT)).value(), RuntimeMode::FAULT);
}

/******************************************************************************
 * Initialization Tests
 ******************************************************************************/

TEST(ModeManagerInitTest, InitializesInIdleByDefault) {
    // Test default constructor creates IDLE mode
    ModeManager manager;
    EXPECT_EQ(manager.current_mode(), RuntimeMode::IDLE);
}

TEST(ModeManagerInitTest, InitializesInSpecifiedMode) {
    ModeManager manager_auto(RuntimeMode::AUTO);
    EXPECT_EQ(manager_auto.current_mode(), RuntimeMode::AUTO);

    ModeManager manager_idle(RuntimeMode::IDLE);
    EXPECT_EQ(manager_idle.current_mode(), RuntimeMode::IDLE);

    ModeManager manager_fault(RuntimeMode::FAULT);
    EXPECT_EQ(manager_fault.current_mode(), RuntimeMode::FAULT);
}

/******************************************************************************
 * Valid Transition Tests
 ******************************************************************************/

TEST_F(ModeManagerTest, TransitionManualToAuto) {
    std::string error;
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::AUTO, error));
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::AUTO);
    EXPECT_TRUE(error.empty());
}

TEST_F(ModeManagerTest, TransitionAutoToManual) {
    std::string error;
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::AUTO, error));
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::MANUAL, error));
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::MANUAL);
    EXPECT_TRUE(error.empty());
}

TEST_F(ModeManagerTest, TransitionManualToIdle) {
    std::string error;
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::IDLE, error));
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::IDLE);
    EXPECT_TRUE(error.empty());
}

TEST_F(ModeManagerTest, TransitionIdleToManual) {
    std::string error;
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::IDLE, error));
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::MANUAL, error));
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::MANUAL);
    EXPECT_TRUE(error.empty());
}

// IDLE -> MANUAL moves toward actuation: a FAULT requested while its
// before-callbacks run refuses its commit (#775).
TEST_F(ModeManagerTest, IdleToManualIsRefusedOnceAFaultIsRequestedDuringIt) {
    std::string error;
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::IDLE, error));
    mode_manager_->on_before_mode_change([this](RuntimeMode prev, RuntimeMode next, std::string &) {
        if (prev == RuntimeMode::IDLE && next == RuntimeMode::MANUAL) {
            std::string fault_error;
            EXPECT_TRUE(mode_manager_->set_mode(RuntimeMode::FAULT, fault_error));
        }
        return true;
    });
    EXPECT_FALSE(mode_manager_->set_mode(RuntimeMode::MANUAL, error));
    EXPECT_EQ(error, "Refused: a FAULT was requested during this transition");
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::FAULT);
}

TEST_F(ModeManagerTest, TransitionToFaultFromAnyMode) {
    std::string error;

    // From MANUAL
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::FAULT, error));
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::FAULT);

    // From FAULT back to MANUAL
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::MANUAL, error));

    // From AUTO
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::AUTO, error));
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::FAULT, error));
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::FAULT);

    // From FAULT back to MANUAL
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::MANUAL, error));

    // From IDLE
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::IDLE, error));
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::FAULT, error));
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::FAULT);
}

TEST_F(ModeManagerTest, TransitionFaultToManualRecovery) {
    std::string error;

    // Enter FAULT
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::FAULT, error));
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::FAULT);

    // Recover to MANUAL
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::MANUAL, error));
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::MANUAL);
    EXPECT_TRUE(error.empty());
}

TEST_F(ModeManagerTest, SameModeIsNoOp) {
    std::string error;

    // Set to MANUAL (already in MANUAL)
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::MANUAL, error));
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::MANUAL);
    EXPECT_TRUE(error.empty());

    // Set to AUTO, then AUTO again
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::AUTO, error));
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::AUTO, error));
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::AUTO);
    EXPECT_TRUE(error.empty());
}

/******************************************************************************
 * Invalid Transition Tests (Safety-Critical)
 ******************************************************************************/

TEST_F(ModeManagerTest, BlockFaultToAutoTransition) {
    std::string error;

    // Enter FAULT
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::FAULT, error));

    // Attempt FAULT -> AUTO (should fail)
    ASSERT_FALSE(mode_manager_->set_mode(RuntimeMode::AUTO, error));
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::FAULT);  // Still in FAULT
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("Invalid mode transition"), std::string::npos);
}

TEST_F(ModeManagerTest, BlockFaultToIdleTransition) {
    std::string error;

    // Enter FAULT
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::FAULT, error));

    // Attempt FAULT -> IDLE (should fail)
    ASSERT_FALSE(mode_manager_->set_mode(RuntimeMode::IDLE, error));
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::FAULT);  // Still in FAULT
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("Invalid mode transition"), std::string::npos);
}

TEST_F(ModeManagerTest, BlockAutoToIdleDirectTransition) {
    std::string error;

    // Enter AUTO
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::AUTO, error));

    // Attempt AUTO -> IDLE (should fail - must go through MANUAL)
    ASSERT_FALSE(mode_manager_->set_mode(RuntimeMode::IDLE, error));
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::AUTO);  // Still in AUTO
    EXPECT_FALSE(error.empty());
}

TEST_F(ModeManagerTest, BlockIdleToAutoDirectTransition) {
    std::string error;

    // Enter IDLE
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::IDLE, error));

    // Attempt IDLE -> AUTO (should fail - must go through MANUAL)
    ASSERT_FALSE(mode_manager_->set_mode(RuntimeMode::AUTO, error));
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::IDLE);  // Still in IDLE
    EXPECT_FALSE(error.empty());
}

TEST_F(ModeManagerTest, FaultRecoveryRequiresManualStep) {
    std::string error;

    // Enter FAULT
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::FAULT, error));

    // Cannot go directly to AUTO
    ASSERT_FALSE(mode_manager_->set_mode(RuntimeMode::AUTO, error));

    // Must go through MANUAL first
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::MANUAL, error));
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::AUTO, error));
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::AUTO);
}

/******************************************************************************
 * Callback Tests
 ******************************************************************************/

TEST_F(ModeManagerTest, CallbackInvokedOnModeChange) {
    bool callback_invoked = false;
    RuntimeMode captured_old = RuntimeMode::MANUAL;
    RuntimeMode captured_new = RuntimeMode::MANUAL;

    mode_manager_->on_mode_change([&](RuntimeMode old_mode, RuntimeMode new_mode) {
        callback_invoked = true;
        captured_old = old_mode;
        captured_new = new_mode;
    });

    std::string error;
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::AUTO, error));

    EXPECT_TRUE(callback_invoked);
    EXPECT_EQ(captured_old, RuntimeMode::MANUAL);
    EXPECT_EQ(captured_new, RuntimeMode::AUTO);
}

TEST_F(ModeManagerTest, CallbackNotInvokedOnSameMode) {
    bool callback_invoked = false;

    mode_manager_->on_mode_change([&](RuntimeMode, RuntimeMode) { callback_invoked = true; });

    std::string error;
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::MANUAL, error));  // Same as current

    EXPECT_FALSE(callback_invoked);
}

TEST_F(ModeManagerTest, CallbackNotInvokedOnInvalidTransition) {
    bool callback_invoked = false;

    mode_manager_->on_mode_change([&](RuntimeMode, RuntimeMode) { callback_invoked = true; });

    std::string error;
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::FAULT, error));

    callback_invoked = false;  // Reset

    // Try invalid transition
    ASSERT_FALSE(mode_manager_->set_mode(RuntimeMode::AUTO, error));

    EXPECT_FALSE(callback_invoked);
}

TEST_F(ModeManagerTest, MultipleCallbacksInvoked) {
    int callback_count = 0;

    mode_manager_->on_mode_change([&](RuntimeMode, RuntimeMode) { callback_count++; });

    mode_manager_->on_mode_change([&](RuntimeMode, RuntimeMode) { callback_count++; });

    mode_manager_->on_mode_change([&](RuntimeMode, RuntimeMode) { callback_count++; });

    std::string error;
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::AUTO, error));

    EXPECT_EQ(callback_count, 3);
}

TEST_F(ModeManagerTest, CallbackExceptionsDoNotAbortTransition) {
    bool second_callback_invoked = false;

    // First callback throws
    mode_manager_->on_mode_change([](RuntimeMode, RuntimeMode) { throw std::runtime_error("Callback error"); });

    // Second callback should still be invoked
    mode_manager_->on_mode_change([&](RuntimeMode, RuntimeMode) { second_callback_invoked = true; });

    std::string error;
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::AUTO, error));

    // Mode change succeeded despite callback exception
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::AUTO);
    EXPECT_TRUE(second_callback_invoked);
}

TEST_F(ModeManagerTest, BeforeCallbackCanRejectTransition) {
    mode_manager_->on_before_mode_change([](RuntimeMode previous_mode, RuntimeMode next_mode, std::string &error) {
        if (previous_mode == RuntimeMode::MANUAL && next_mode == RuntimeMode::AUTO) {
            error = "Rejected by before callback";
            return false;
        }
        return true;
    });

    std::string error;
    EXPECT_FALSE(mode_manager_->set_mode(RuntimeMode::AUTO, error));
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::MANUAL);
    EXPECT_EQ(error, "Rejected by before callback");
}

TEST_F(ModeManagerTest, BeforeCallbackExceptionRejectsTransition) {
    mode_manager_->on_before_mode_change(
        [](RuntimeMode, RuntimeMode, std::string &) -> bool { throw std::runtime_error("boom"); });

    std::string error;
    EXPECT_FALSE(mode_manager_->set_mode(RuntimeMode::AUTO, error));
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::MANUAL);
    EXPECT_NE(error.find("Before mode change callback error"), std::string::npos);
}

TEST_F(ModeManagerTest, BeforeCallbackRunsBeforeAfterCallback) {
    std::vector<std::string> call_order;

    mode_manager_->on_before_mode_change([&](RuntimeMode, RuntimeMode, std::string &) {
        call_order.push_back("before");
        return true;
    });
    mode_manager_->on_mode_change([&](RuntimeMode, RuntimeMode) { call_order.push_back("after"); });

    std::string error;
    ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::AUTO, error));
    ASSERT_EQ(call_order.size(), 2u);
    EXPECT_EQ(call_order[0], "before");
    EXPECT_EQ(call_order[1], "after");
}

TEST_F(ModeManagerTest, BeforeCallbackCannotRejectFaultTransition) {
    mode_manager_->on_before_mode_change([](RuntimeMode, RuntimeMode next_mode, std::string &error) {
        if (next_mode == RuntimeMode::FAULT) {
            error = "Simulated failure while entering FAULT";
            return false;
        }
        return true;
    });

    std::string error;
    EXPECT_TRUE(mode_manager_->set_mode(RuntimeMode::FAULT, error));
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::FAULT);
}

TEST_F(ModeManagerTest, BeforeCallbackExceptionCannotBlockFaultTransition) {
    mode_manager_->on_before_mode_change([](RuntimeMode, RuntimeMode next_mode, std::string &) -> bool {
        if (next_mode == RuntimeMode::FAULT) {
            throw std::runtime_error("boom while entering fault");
        }
        return true;
    });

    std::string error;
    EXPECT_TRUE(mode_manager_->set_mode(RuntimeMode::FAULT, error));
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::FAULT);
}

/******************************************************************************
 * Transitions that commit while a request's before-callbacks run (#528)
 ******************************************************************************/

namespace {

// Runs `concurrent` on another thread from inside the first before-callback
// for `requested`, so it commits while that request is between its two locks.
void race_inside_before_callbacks(ModeManager &mode, RuntimeMode requested, RuntimeMode concurrent,
                                  bool &concurrent_ok) {
    auto raced = std::make_shared<std::atomic<bool>>(false);
    mode.on_before_mode_change(
        [&mode, raced, requested, concurrent, &concurrent_ok](RuntimeMode, RuntimeMode next, std::string &) {
            if (next == requested && !raced->exchange(true)) {
                std::thread other([&mode, concurrent, &concurrent_ok] {
                    std::string error;
                    concurrent_ok = mode.set_mode(concurrent, error);
                });
                other.join();
            }
            return true;
        });
}

}  // namespace

TEST(ModeManagerConcurrentCommitTest, AutoToManualCannotCommitDuringAPendingFault) {
    ModeManager mode(RuntimeMode::AUTO);
    std::vector<std::pair<RuntimeMode, RuntimeMode>> committed;
    mode.on_mode_change([&](RuntimeMode prev, RuntimeMode next) { committed.emplace_back(prev, next); });
    bool concurrent_ok = false;
    race_inside_before_callbacks(mode, RuntimeMode::FAULT, RuntimeMode::MANUAL, concurrent_ok);

    std::string error;
    EXPECT_TRUE(mode.set_mode(RuntimeMode::FAULT, error)) << error;
    EXPECT_FALSE(concurrent_ok);
    EXPECT_EQ(mode.current_mode(), RuntimeMode::FAULT);
    const std::vector<std::pair<RuntimeMode, RuntimeMode>> expected{{RuntimeMode::AUTO, RuntimeMode::FAULT}};
    EXPECT_EQ(committed, expected);
}

// #763: otherwise FAULT would commit from AUTO, and a before-only AUTO -> FAULT
// hook, chosen against MANUAL, would never have run.
TEST(ModeManagerConcurrentCommitTest, ManualToAutoCannotCommitDuringAPendingFault) {
    ModeManager mode(RuntimeMode::MANUAL);
    std::vector<std::pair<RuntimeMode, RuntimeMode>> committed;
    mode.on_mode_change([&](RuntimeMode prev, RuntimeMode next) { committed.emplace_back(prev, next); });
    bool concurrent_ok = false;
    race_inside_before_callbacks(mode, RuntimeMode::FAULT, RuntimeMode::AUTO, concurrent_ok);

    std::string error;
    EXPECT_TRUE(mode.set_mode(RuntimeMode::FAULT, error)) << error;
    EXPECT_FALSE(concurrent_ok);
    EXPECT_EQ(mode.current_mode(), RuntimeMode::FAULT);
    const std::vector<std::pair<RuntimeMode, RuntimeMode>> expected{{RuntimeMode::MANUAL, RuntimeMode::FAULT}};
    EXPECT_EQ(committed, expected);
}

// The window closes at the commit, not when set_mode returns: a recovery made
// from a FAULT after-callback is not refused.
TEST(ModeManagerConcurrentCommitTest, AnOrdinaryTransitionCommitsOnceTheFaultHasCommitted) {
    ModeManager mode(RuntimeMode::AUTO);
    std::string recovery_error;
    bool recovered = false;
    mode.on_mode_change([&](RuntimeMode, RuntimeMode next) {
        if (next == RuntimeMode::FAULT) {
            recovered = mode.set_mode(RuntimeMode::MANUAL, recovery_error);
        }
    });

    std::string error;
    ASSERT_TRUE(mode.set_mode(RuntimeMode::FAULT, error)) << error;
    EXPECT_TRUE(recovered) << recovery_error;
    EXPECT_EQ(mode.current_mode(), RuntimeMode::MANUAL);
}

TEST(ModeManagerConcurrentCommitTest, FaultIsANoOpWhenAnotherFaultEntryCommitsFirst) {
    ModeManager mode(RuntimeMode::AUTO);
    std::vector<std::pair<RuntimeMode, RuntimeMode>> committed;
    mode.on_mode_change([&](RuntimeMode prev, RuntimeMode next) { committed.emplace_back(prev, next); });
    bool concurrent_ok = false;
    race_inside_before_callbacks(mode, RuntimeMode::FAULT, RuntimeMode::FAULT, concurrent_ok);

    std::string error;
    EXPECT_TRUE(mode.set_mode(RuntimeMode::FAULT, error)) << error;
    EXPECT_TRUE(concurrent_ok);
    EXPECT_EQ(mode.current_mode(), RuntimeMode::FAULT);
    const std::vector<std::pair<RuntimeMode, RuntimeMode>> expected{{RuntimeMode::AUTO, RuntimeMode::FAULT}};
    EXPECT_EQ(committed, expected);  // entered once, not twice

    // The second request never reached its own commit, and still cleared.
    EXPECT_TRUE(mode.set_mode(RuntimeMode::MANUAL, error)) << error;
}

// The order the commit-time check exists for: the ordinary request is already
// in its before-callbacks when the FAULT starts, so the check at its start
// passed.
TEST(ModeManagerConcurrentCommitTest, AnOrdinaryRequestAlreadyInFlightIsRefusedWhenAFaultStarts) {
    ModeManager mode(RuntimeMode::MANUAL);
    std::vector<std::pair<RuntimeMode, RuntimeMode>> committed;
    mode.on_mode_change([&](RuntimeMode prev, RuntimeMode next) { committed.emplace_back(prev, next); });
    std::promise<void> ordinary_in_before, fault_in_before, ordinary_finished;
    mode.on_before_mode_change([&](RuntimeMode, RuntimeMode next, std::string &) {
        if (next == RuntimeMode::AUTO) {
            ordinary_in_before.set_value();
            fault_in_before.get_future().wait();
        } else if (next == RuntimeMode::FAULT) {
            fault_in_before.set_value();
            ordinary_finished.get_future().wait();
        }
        return true;
    });

    bool ordinary_ok = true;
    std::thread ordinary([&] {
        std::string error;
        ordinary_ok = mode.set_mode(RuntimeMode::AUTO, error);
        ordinary_finished.set_value();
    });
    ordinary_in_before.get_future().wait();
    std::string error;
    EXPECT_TRUE(mode.set_mode(RuntimeMode::FAULT, error)) << error;
    ordinary.join();

    EXPECT_FALSE(ordinary_ok);
    const std::vector<std::pair<RuntimeMode, RuntimeMode>> expected{{RuntimeMode::MANUAL, RuntimeMode::FAULT}};
    EXPECT_EQ(committed, expected);
}

// Refused at its start, so its before-callbacks do not run alongside the FAULT.
TEST(ModeManagerConcurrentCommitTest, AnOrdinaryRequestMadeDuringAPendingFaultRunsNoBeforeCallbacks) {
    ModeManager mode(RuntimeMode::MANUAL);
    std::atomic<int> ordinary_callbacks{0};
    bool raced = false;
    bool ordinary_ok = true;
    mode.on_before_mode_change([&](RuntimeMode, RuntimeMode next, std::string &) {
        if (next == RuntimeMode::AUTO) {
            ++ordinary_callbacks;
        } else if (next == RuntimeMode::FAULT && !raced) {
            raced = true;
            std::thread other([&] {
                std::string error;
                ordinary_ok = mode.set_mode(RuntimeMode::AUTO, error);
            });
            other.join();
        }
        return true;
    });

    std::string error;
    EXPECT_TRUE(mode.set_mode(RuntimeMode::FAULT, error)) << error;
    EXPECT_FALSE(ordinary_ok);
    EXPECT_EQ(ordinary_callbacks.load(), 0);
}

TEST(ModeManagerConcurrentCommitTest, NonFaultRequestIsStillRefusedWhenAnotherTransitionCommitsFirst) {
    ModeManager mode(RuntimeMode::MANUAL);
    bool concurrent_ok = false;
    race_inside_before_callbacks(mode, RuntimeMode::AUTO, RuntimeMode::IDLE, concurrent_ok);

    std::string error;
    EXPECT_FALSE(mode.set_mode(RuntimeMode::AUTO, error));
    EXPECT_TRUE(concurrent_ok);
    EXPECT_NE(error.find("Concurrent mode change"), std::string::npos) << error;
    EXPECT_EQ(mode.current_mode(), RuntimeMode::IDLE);
}

/******************************************************************************
 * Thread-Safety Tests
 ******************************************************************************/

TEST_F(ModeManagerTest, ConcurrentModeQueriesAreSafe) {
    constexpr int kNumThreads = 10;
    constexpr int kQueriesPerThread = 1000;

    std::vector<std::thread> threads;
    threads.reserve(kNumThreads);
    std::atomic<int> query_count{0};

    for (int i = 0; i < kNumThreads; ++i) {
        threads.emplace_back([&]() {
            for (int q = 0; q < kQueriesPerThread; ++q) {
                RuntimeMode mode = mode_manager_->current_mode();
                (void)mode;  // Suppress unused warning
                query_count++;
            }
        });
    }

    for (auto &t : threads) {
        t.join();
    }

    EXPECT_EQ(query_count.load(), kNumThreads * kQueriesPerThread);
}

TEST_F(ModeManagerTest, ConcurrentModeChangesAreSafe) {
    constexpr int kNumThreads = 8;
    constexpr int kChangesPerThread = 100;

    std::atomic<int> successful_transitions{0};
    std::atomic<int> failed_transitions{0};

    std::vector<std::thread> threads;
    threads.reserve(kNumThreads);

    for (int i = 0; i < kNumThreads; ++i) {
        threads.emplace_back([&, i]() {
            for (int c = 0; c < kChangesPerThread; ++c) {
                std::string error;
                RuntimeMode target = (i % 2 == 0) ? RuntimeMode::AUTO : RuntimeMode::IDLE;

                // Try to transition
                if (mode_manager_->set_mode(target, error)) {
                    successful_transitions++;
                } else {
                    failed_transitions++;
                }

                // Return to MANUAL occasionally
                if (c % 10 == 0) {
                    mode_manager_->set_mode(RuntimeMode::MANUAL, error);
                }
            }
        });
    }

    for (auto &t : threads) {
        t.join();
    }

    // Mode should be in a valid state
    RuntimeMode final_mode = mode_manager_->current_mode();
    EXPECT_TRUE(final_mode == RuntimeMode::MANUAL || final_mode == RuntimeMode::AUTO ||
                final_mode == RuntimeMode::IDLE);

    // Total transitions attempted
    EXPECT_GT(successful_transitions.load(), 0);
}

TEST_F(ModeManagerTest, CallbackRegistrationDuringTransitionsIsSafe) {
    std::atomic<int> callback_count{0};
    std::atomic<bool> keep_running{true};

    // Thread 1: Register callbacks
    std::thread registration_thread([&]() {
        while (keep_running) {
            mode_manager_->on_mode_change([&](RuntimeMode, RuntimeMode) { callback_count++; });
            std::this_thread::sleep_for(std::chrono::microseconds(10));
        }
    });

    // Thread 2: Trigger mode changes
    std::thread transition_thread([&]() {
        for (int i = 0; i < 50; ++i) {
            std::string error;
            mode_manager_->set_mode(RuntimeMode::AUTO, error);
            mode_manager_->set_mode(RuntimeMode::MANUAL, error);
            std::this_thread::sleep_for(std::chrono::microseconds(20));
        }
    });

    transition_thread.join();
    keep_running = false;
    registration_thread.join();

    // No crashes means thread-safety is working
    EXPECT_GT(callback_count.load(), 0);
}

/******************************************************************************
 * Commit guards (#239)
 ******************************************************************************/

TEST_F(ModeManagerTest, CommitGuardRefusalKeepsTheModeAndSkipsAfterCallbacks) {
    bool notified = false;
    mode_manager_->on_mode_change([&](RuntimeMode, RuntimeMode) { notified = true; });
    mode_manager_->add_commit_guard([](RuntimeMode, RuntimeMode next, std::string &error) {
        if (next != RuntimeMode::AUTO) return true;
        error = "refused at commit";
        return false;
    });

    std::string error;
    EXPECT_FALSE(mode_manager_->set_mode(RuntimeMode::AUTO, error));
    EXPECT_EQ(error, "refused at commit");
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::MANUAL);
    EXPECT_FALSE(notified);

    EXPECT_TRUE(mode_manager_->set_mode(RuntimeMode::IDLE, error)) << error;
}

TEST_F(ModeManagerTest, CommitGuardJudgesTheStateAfterTheBeforeCallbacks) {
    // A before-callback that changes the world (as the before_transition hooks
    // can, for seconds) runs first; the guard sees the changed world.
    bool changed = false;
    mode_manager_->on_before_mode_change([&](RuntimeMode, RuntimeMode, std::string &) {
        changed = true;
        return true;
    });
    mode_manager_->add_commit_guard([&](RuntimeMode, RuntimeMode, std::string &error) {
        error = "changed while the transition was in flight";
        return !changed;
    });

    std::string error;
    EXPECT_FALSE(mode_manager_->set_mode(RuntimeMode::AUTO, error));
    EXPECT_EQ(error, "changed while the transition was in flight");
}

TEST_F(ModeManagerTest, CommitGuardIsNotConsultedForFault) {
    int consulted = 0;
    mode_manager_->add_commit_guard([&](RuntimeMode, RuntimeMode, std::string &) {
        ++consulted;
        return false;
    });

    std::string error;
    EXPECT_TRUE(mode_manager_->set_mode(RuntimeMode::FAULT, error)) << error;
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::FAULT);
    EXPECT_EQ(consulted, 0);
}

TEST_F(ModeManagerTest, ThrowingCommitGuardRefusesTheTransition) {
    mode_manager_->add_commit_guard(
        [](RuntimeMode, RuntimeMode, std::string &) -> bool { throw std::runtime_error("registry unreadable"); });

    std::string error;
    EXPECT_FALSE(mode_manager_->set_mode(RuntimeMode::AUTO, error));
    EXPECT_EQ(error, "Mode commit guard error: registry unreadable");
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::MANUAL);
}

// #910: after-callbacks run unlocked, so those of a change can still be running
// when a FAULT commits. What must know the order listens to the commits.
TEST_F(ModeManagerTest, CommitListenersSeeChangesInTheOrderTheyHappen) {
    std::vector<RuntimeMode> committed;
    std::vector<RuntimeMode> notified;
    mode_manager_->on_commit([&](RuntimeMode, RuntimeMode next) { committed.push_back(next); });
    mode_manager_->on_mode_change([&](RuntimeMode, RuntimeMode next) {
        if (next == RuntimeMode::AUTO) {
            std::string fault_error;
            EXPECT_TRUE(mode_manager_->set_mode(RuntimeMode::FAULT, fault_error)) << fault_error;
        }
    });
    mode_manager_->on_mode_change([&](RuntimeMode, RuntimeMode next) { notified.push_back(next); });

    std::string error;
    EXPECT_TRUE(mode_manager_->set_mode(RuntimeMode::AUTO, error)) << error;
    EXPECT_EQ(committed, (std::vector<RuntimeMode>{RuntimeMode::AUTO, RuntimeMode::FAULT}));
    EXPECT_EQ(notified, (std::vector<RuntimeMode>{RuntimeMode::FAULT, RuntimeMode::AUTO}));
}

TEST_F(ModeManagerTest, AThrowingCommitListenerDoesNotStopTheTransition) {
    int notified = 0;
    mode_manager_->on_commit([](RuntimeMode, RuntimeMode) { throw std::runtime_error("no memory"); });
    mode_manager_->on_mode_change([&](RuntimeMode, RuntimeMode) { ++notified; });

    std::string error;
    EXPECT_TRUE(mode_manager_->set_mode(RuntimeMode::FAULT, error)) << error;
    EXPECT_EQ(mode_manager_->current_mode(), RuntimeMode::FAULT);
    EXPECT_EQ(notified, 1);
}

namespace {

// Adds a call named for the mode it leads to, as a hook that failed does.
void note_a_failed_hook(RuntimeMode next, const std::string &reason) {
    if (auto *failed = ModeManager::failed_hook_calls(); failed != nullptr) {
        failed->push_back({"dev", mode_to_string(next), reason, {}, false});
    }
}

}  // namespace

// #1184: the list belongs to the request that gave it. A transition nested in it
// without one leaves nothing there, and it is gone when the request returns.
TEST_F(ModeManagerTest, FailedHookCallsGoToTheRequestThatAskedForThem) {
    mode_manager_->on_before_mode_change([](RuntimeMode, RuntimeMode next, std::string &) {
        note_a_failed_hook(next, "before");
        return true;
    });
    mode_manager_->on_mode_change([this](RuntimeMode, RuntimeMode next) {
        if (next == RuntimeMode::AUTO) {
            std::string fault_error;
            EXPECT_TRUE(mode_manager_->set_mode(RuntimeMode::FAULT, fault_error)) << fault_error;
        }
        note_a_failed_hook(next, "after");
    });

    std::string error;
    std::vector<FailedHookCall> failed;
    EXPECT_TRUE(mode_manager_->set_mode(RuntimeMode::AUTO, error, &failed)) << error;
    ASSERT_EQ(failed.size(), 2U);
    EXPECT_EQ(failed[0].function + " " + failed[0].error, "AUTO before");
    EXPECT_EQ(failed[1].function + " " + failed[1].error, "AUTO after");
    EXPECT_EQ(ModeManager::failed_hook_calls(), nullptr);
}

// Two requests for FAULT run their hooks at the same time, each on its thread,
// and neither leaves them before both have noted their calls.
TEST_F(ModeManagerTest, RequestsAtOnceDoNotMixTheirFailedHookCalls) {
    std::atomic<int> arrived{0};
    std::atomic<int> noted{0};
    const auto wait_for_both = [](std::atomic<int> &count) {
        ++count;
        for (int i = 0; i < 5000 && count < 2; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    mode_manager_->on_before_mode_change([&](RuntimeMode, RuntimeMode next, std::string &) {
        if (next != RuntimeMode::FAULT) {
            return true;
        }
        wait_for_both(arrived);
        std::ostringstream thread;
        thread << std::this_thread::get_id();
        for (int i = 0; i < 3; ++i) {
            note_a_failed_hook(next, thread.str());
        }
        wait_for_both(noted);
        return true;
    });

    for (int round = 0; round < 50; ++round) {
        std::string error;
        ASSERT_TRUE(mode_manager_->set_mode(RuntimeMode::MANUAL, error)) << error;
        arrived = 0;
        noted = 0;
        const auto request = [this] {
            std::ostringstream own;
            own << std::this_thread::get_id();
            std::string refusal;
            std::vector<FailedHookCall> failed;
            EXPECT_TRUE(mode_manager_->set_mode(RuntimeMode::FAULT, refusal, &failed)) << refusal;
            EXPECT_EQ(failed.size(), 3U);
            for (const auto &call : failed) {
                EXPECT_EQ(call.error, own.str());
            }
        };
        std::thread other(request);
        request();
        other.join();
        ASSERT_EQ(noted, 2) << "the requests did not overlap";
    }
}

// #1195: what a stop matches a hook's `from` against.
// A software stop asks which changes to FAULT its latch cut short (#1195).
TEST_F(ModeManagerTest, AChangeToFaultIsCountedByTheModeItCameFrom) {
    using Entries = ModeManager::FaultEntries;
    std::string error;
    std::vector<int> while_running;
    mode_manager_->on_mode_change([&](RuntimeMode from, RuntimeMode) {
        while_running.push_back(mode_manager_->fault_reading().entries.in_after_callbacks.at(Entries::index(from)));
    });
    for (const auto next : {RuntimeMode::AUTO, RuntimeMode::FAULT, RuntimeMode::FAULT, RuntimeMode::MANUAL,
                            RuntimeMode::FAULT, RuntimeMode::MANUAL, RuntimeMode::IDLE}) {
        ASSERT_TRUE(mode_manager_->set_mode(next, error)) << error;
    }
    const auto reading = mode_manager_->fault_reading();
    EXPECT_EQ(reading.mode, RuntimeMode::IDLE);
    EXPECT_EQ(reading.entries.committed.at(Entries::index(RuntimeMode::AUTO)), 1u) << "a request in FAULT counts";
    EXPECT_EQ(reading.entries.committed.at(Entries::index(RuntimeMode::MANUAL)), 1u);
    EXPECT_EQ(reading.entries.committed.at(Entries::index(RuntimeMode::IDLE)), 0u);
    EXPECT_EQ(while_running, (std::vector<int>{0, 1, 0, 1, 0, 0}));
    EXPECT_EQ(reading.entries.in_after_callbacks, (std::array<int, 4>{}));
}
