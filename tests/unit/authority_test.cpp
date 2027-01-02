#include "control/authority.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using anolis::automation::RuntimeMode;
using anolis::control::admit_function;
using anolis::control::admit_mode;
using anolis::control::admit_since;
using anolis::control::Authority;
using anolis::control::Caller;
using anolis::control::IActuationLatch;
using anolis::control::judge_commit;
using anolis::control::judge_request;
using anolis::control::ModeReading;
using anolis::control::StopMark;
using anolis::control::Transition;
using anolis::control::TransitionVerdict;
using Kind = Caller::Kind;
using Verdict = TransitionVerdict::Kind;

constexpr const char *kDevice = "p0/d0";

Authority in(RuntimeMode mode) {
    Authority authority;
    authority.mode = ModeReading{};
    authority.mode->mode = mode;
    authority.stop = StopMark{};
    return authority;
}

Caller caller(Kind kind) { return {kind, std::nullopt, false}; }

anolis::values::FunctionSpec actuating(std::vector<std::string> allowed_modes = {}) {
    anolis::values::FunctionSpec spec{};
    spec.function_name = "set";
    spec.category = anolis::values::FunctionCategory::Actuate;
    spec.allowed_modes = std::move(allowed_modes);
    return spec;
}

std::string message(const std::optional<anolis::control::Refusal> &refusal) {
    return refusal ? refusal->message : "admitted";
}

TEST(AuthorityTest, TheTreeHearsThatAutoEndedBeforeAnyModeGate) {
    auto authority = in(RuntimeMode::IDLE);
    const auto refusal = admit_mode(authority, caller(Kind::Tree), true);
    ASSERT_TRUE(refusal);
    EXPECT_EQ(refusal->message, "Automation has stopped: the runtime is leaving or has left AUTO");
    EXPECT_TRUE(refusal->automation_stopped);

    authority = in(RuntimeMode::AUTO);
    authority.mode->leaving_auto = true;
    EXPECT_EQ(message(admit_mode(authority, caller(Kind::Tree), true)),
              "Automation has stopped: the runtime is leaving or has left AUTO");
    authority.mode->leaving_auto = false;
    EXPECT_FALSE(admit_mode(authority, caller(Kind::Tree), true));
}

TEST(AuthorityTest, OnlyAClientsCallIsBlockedInAutoAndOnlyUnderBlock) {
    const auto authority = in(RuntimeMode::AUTO);
    EXPECT_EQ(message(admit_mode(authority, caller(Kind::Operator), true)),
              "Manual call blocked in AUTO mode (policy: BLOCK)");
    EXPECT_FALSE(admit_mode(authority, caller(Kind::Operator), false));
    EXPECT_FALSE(admit_mode(authority, caller(Kind::HookMakingSafe), true));
}

TEST(AuthorityTest, IdleRefusesAllButTheStopTheSafeStatesAndHooksIntoFaultThatLeaveNoMode) {
    const auto authority = in(RuntimeMode::IDLE);
    for (const auto kind : {Kind::Operator, Kind::HookTowardActuation, Kind::HookMakingSafe}) {
        EXPECT_EQ(message(admit_mode(authority, caller(kind), true)), "Control operations blocked in IDLE mode");
    }
    EXPECT_FALSE(admit_mode(authority, caller(Kind::HookEnteringFault), true));
    EXPECT_EQ(message(admit_mode(authority, {Kind::HookEnteringFault, std::nullopt, true}, true)),
              "Control operations blocked in IDLE mode");
    for (const auto kind : {Kind::Stop, Kind::StartupSafeState, Kind::Reassert}) {
        EXPECT_FALSE(admit_mode(authority, caller(kind), true));
    }
}

TEST(AuthorityTest, AHookTowardActuationIsRefusedOnceAFaultIsRequestedSinceItsTransition) {
    auto authority = in(RuntimeMode::MANUAL);
    authority.mode->fault_requests = 3;
    EXPECT_FALSE(admit_mode(authority, {Kind::HookTowardActuation, 3, false}, true));
    EXPECT_EQ(message(admit_mode(authority, {Kind::HookTowardActuation, 2, false}, true)),
              "Refused: a FAULT was requested during this transition");
    // With no mark, as mode_hook_request's two-argument form gives it.
    EXPECT_FALSE(admit_mode(authority, {Kind::HookTowardActuation, std::nullopt, false}, true));
}

TEST(AuthorityTest, WithoutAModeManagerACallIsJudgedAsInManual) {
    Authority authority;
    EXPECT_FALSE(admit_mode(authority, caller(Kind::Tree), true));
    EXPECT_EQ(message(admit_function(authority, caller(Kind::Operator), actuating({"AUTO"}), "set", kDevice)),
              "set is allowed only in AUTO; the runtime is in MANUAL");
}

TEST(AuthorityTest, AllowedModesComesBeforeTheLatch) {
    auto authority = in(RuntimeMode::MANUAL);
    authority.stop->latched = true;
    EXPECT_EQ(message(admit_function(authority, caller(Kind::Operator), actuating({"auto", "IDLE"}), "set", kDevice)),
              "set is allowed only in auto, IDLE; the runtime is in MANUAL");
    const auto refusal = admit_function(authority, caller(Kind::Tree), actuating(), "set", kDevice);
    // The tree is stopped by AUTO ending first: MANUAL is not AUTO.
    EXPECT_EQ(message(refusal), "Automation has stopped: the runtime is leaving or has left AUTO");

    const auto latched = admit_function(authority, caller(Kind::Operator), actuating({"MANUAL"}), "set", kDevice);
    EXPECT_EQ(message(latched), "Actuation latched by e-stop (POST /v0/estop/clear to release)");
    EXPECT_FALSE(latched->automation_stopped);
}

TEST(AuthorityTest, TheLatchPassesReadsTheStopAndTheSafeStates) {
    auto authority = in(RuntimeMode::MANUAL);
    authority.stop->latched = true;
    auto read = actuating();
    read.category = anolis::values::FunctionCategory::Read;
    EXPECT_FALSE(admit_function(authority, caller(Kind::Operator), read, "get", kDevice));
    for (const auto kind : {Kind::Stop, Kind::StartupSafeState, Kind::Reassert}) {
        EXPECT_FALSE(admit_function(authority, caller(kind), actuating({"AUTO"}), "set", kDevice));
    }
    // Every hook meets the latch, a hook into FAULT included (#648).
    EXPECT_TRUE(admit_function(authority, caller(Kind::HookEnteringFault), actuating(), "set", kDevice));
}

TEST(AuthorityTest, DeviceLossHoldsOnlyTheTreeBack) {
    auto authority = in(RuntimeMode::AUTO);
    authority.lost_devices = {kDevice};
    EXPECT_EQ(message(admit_function(authority, caller(Kind::Tree), actuating(), "set", kDevice)),
              "Device was unreachable and has not been re-armed; once a read succeeds, re-enter AUTO to resume "
              "automation");
    EXPECT_FALSE(admit_function(authority, caller(Kind::Tree), actuating(), "set", "p0/other"));
    EXPECT_FALSE(admit_function(authority, caller(Kind::HookMakingSafe), actuating(), "set", kDevice));
}

TEST(AuthorityTest, SinceAdmittedTheLatchComesFirstThenTheStaleRule) {
    auto authority = in(RuntimeMode::IDLE);
    authority.stop = StopMark{2, true};
    const auto refusal = admit_since(authority, caller(Kind::Tree), actuating(), "set", kDevice, {1, false}, true);
    EXPECT_EQ(message(refusal), "Actuation latched by e-stop (POST /v0/estop/clear to release)");
    EXPECT_TRUE(refusal->automation_stopped);

    authority.stop = StopMark{2, false};
    const auto stale = admit_since(authority, caller(Kind::Tree), actuating(), "set", kDevice, {1, false}, true);
    EXPECT_EQ(message(stale), "Refused: this call is from before a stop, or from while it held; it was not sent");
    EXPECT_TRUE(stale->automation_stopped);

    // A fresh mark: the mode decides, as the router's re-check asks it.
    EXPECT_EQ(message(admit_since(authority, caller(Kind::Tree), actuating(), "set", kDevice, {2, false}, true)),
              "Automation has stopped: the runtime is leaving or has left AUTO");
}

// The router cannot reach this: device loss judges only the tree, and the tree
// meets allowed_modes only once the mode has left AUTO, where automation has
// stopped first. The unit still keeps the router's order.
TEST(AuthorityTest, SinceAdmittedAllowedModesComesBeforeDeviceLoss) {
    auto authority = in(RuntimeMode::AUTO);
    authority.lost_devices = {kDevice};
    EXPECT_EQ(
        message(admit_since(authority, caller(Kind::Tree), actuating({"MANUAL"}), "set", kDevice, StopMark{}, true)),
        "set is allowed only in MANUAL; the runtime is in AUTO");
}

TEST(AuthorityTest, AStaleMarkRefusesAllButWhatMakesOutputsSafe) {
    auto authority = in(RuntimeMode::MANUAL);
    authority.stop = StopMark{1, false};
    const StopMark asked{1, true};  // asked for while the latch held, and it has been cleared
    EXPECT_TRUE(admit_since(authority, caller(Kind::Operator), actuating(), "set", kDevice, asked, true));
    EXPECT_TRUE(admit_since(authority, caller(Kind::HookTowardActuation), actuating(), "set", kDevice, asked, true));
    for (const auto kind : {Kind::HookMakingSafe, Kind::HookEnteringFault, Kind::Stop, Kind::Reassert}) {
        EXPECT_FALSE(admit_since(authority, caller(kind), actuating(), "set", kDevice, asked, true));
    }
}

// A latch whose stop engages and is cleared right after the first of the two
// reads read_stop makes, whichever it is.
class StopBetweenTheReads : public IActuationLatch {
public:
    bool is_engaged() const override {
        stop_and_clear();
        return false;
    }
    std::uint64_t stops() const override {
        const auto counted = stops_;
        stop_and_clear();
        return counted;
    }

private:
    void stop_and_clear() const {
        if (!done_) {
            done_ = true;
            ++stops_;
        }
    }
    mutable bool done_ = false;
    mutable std::uint64_t stops_ = 0;
};

TEST(AuthorityTest, TheStopIsReadLatchFirstSoAStopAndClearBetweenTheReadsIsStale) {
    const StopBetweenTheReads latch;
    const StopMark asked{0, false};
    // Read the other way, it gives {0, false}, and a call from before the stop
    // would be admitted (#1200).
    EXPECT_TRUE(anolis::control::is_stale(anolis::control::read_stop(latch), asked));
}

ModeReading reading(RuntimeMode mode) {
    ModeReading out;
    out.mode = mode;
    return out;
}

TEST(AuthorityTest, ARequestForTheModeInForceIsDone) {
    EXPECT_EQ(judge_request(reading(RuntimeMode::FAULT), RuntimeMode::FAULT).kind, Verdict::Done);
    EXPECT_EQ(judge_request(reading(RuntimeMode::MANUAL), RuntimeMode::AUTO).kind, Verdict::Proceed);
}

TEST(AuthorityTest, ARequestIsRefusedForAFaultInProgressThenValidityThenIdleWaiting) {
    auto mode = reading(RuntimeMode::FAULT);
    mode.fault_pending = true;
    EXPECT_EQ(judge_request(mode, RuntimeMode::AUTO).error, "Refused: a transition to FAULT is in progress");
    mode.fault_pending = false;
    EXPECT_EQ(judge_request(mode, RuntimeMode::AUTO).error, "Invalid mode transition: FAULT -> AUTO");

    mode = reading(RuntimeMode::MANUAL);
    mode.leave_auto_after_callbacks = true;
    EXPECT_EQ(judge_request(mode, RuntimeMode::IDLE).error,
              "Refused: a transition out of AUTO is still running its after-hooks");
    EXPECT_EQ(judge_request(mode, RuntimeMode::AUTO).kind, Verdict::Proceed);
    // FAULT is never refused at its request.
    mode.fault_pending = true;
    EXPECT_EQ(judge_request(mode, RuntimeMode::FAULT).kind, Verdict::Proceed);
}

TEST(AuthorityTest, ACommitTowardActuationIsRefusedOnceAFaultIsRequestedSinceItsRequest) {
    auto mode = reading(RuntimeMode::FAULT);
    mode.fault_requests = 2;
    EXPECT_EQ(judge_commit(mode, Transition{RuntimeMode::FAULT, RuntimeMode::MANUAL, 1}).error,
              "Refused: a FAULT was requested during this recovery");
    mode.mode = RuntimeMode::MANUAL;
    EXPECT_EQ(judge_commit(mode, Transition{RuntimeMode::MANUAL, RuntimeMode::AUTO, 1}).error,
              "Refused: a FAULT was requested during this transition");
    // Leaving AUTO does not move toward actuation.
    mode.mode = RuntimeMode::AUTO;
    EXPECT_EQ(judge_commit(mode, Transition{RuntimeMode::AUTO, RuntimeMode::MANUAL, 1}).kind, Verdict::Proceed);
}

TEST(AuthorityTest, AFaultThatFindsTheModeMovedCommitsFromWhereItIs) {
    const auto verdict =
        judge_commit(reading(RuntimeMode::MANUAL), Transition{RuntimeMode::AUTO, RuntimeMode::FAULT, 1});
    EXPECT_EQ(verdict.kind, Verdict::Proceed);
    EXPECT_EQ(verdict.from, RuntimeMode::MANUAL);
    EXPECT_EQ(judge_commit(reading(RuntimeMode::FAULT), Transition{RuntimeMode::AUTO, RuntimeMode::FAULT, 1}).kind,
              Verdict::Done);
    EXPECT_EQ(judge_commit(reading(RuntimeMode::IDLE), Transition{RuntimeMode::MANUAL, RuntimeMode::AUTO, 0}).error,
              "Concurrent mode change detected while processing transition callbacks");
}

TEST(AuthorityTest, ACommitHearsOfAFaultInProgressBeforeIdleWaiting) {
    auto mode = reading(RuntimeMode::MANUAL);
    mode.fault_pending = true;
    mode.leave_auto_after_callbacks = true;
    EXPECT_EQ(judge_commit(mode, Transition{RuntimeMode::MANUAL, RuntimeMode::IDLE, 0}).error,
              "Refused: a transition to FAULT is in progress");
}

TEST(AuthorityTest, ACommitWaitsForAFaultInProgressUnlessItIsAFault) {
    auto mode = reading(RuntimeMode::MANUAL);
    mode.fault_pending = true;
    EXPECT_EQ(judge_commit(mode, Transition{RuntimeMode::MANUAL, RuntimeMode::AUTO, 0}).error,
              "Refused: a transition to FAULT is in progress");
    EXPECT_EQ(judge_commit(mode, Transition{RuntimeMode::MANUAL, RuntimeMode::FAULT, 0}).kind, Verdict::Proceed);
}

}  // namespace
