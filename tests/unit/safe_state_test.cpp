#include "control/safe_state.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "control/call_router.hpp"
#include "control/latch_store.hpp"
#include "control/mode_manager.hpp"
#include "mocks/mock_provider_handle.hpp"
#include "registry/device_registry.hpp"
#include "registry/kept_per_inventory.hpp"
#include "registry/provider_registry.hpp"
#include "runtime/actuation_gate.hpp"
#include "runtime/config.hpp"
#include "state/state_cache.hpp"

using namespace anolis;
using namespace testing;
using namespace anolis::tests;

namespace {

runtime::ModeTransitionCallConfig make_call(const std::string& handle, const std::string& function_name) {
    runtime::ModeTransitionCallConfig call;
    call.device_handle = handle;
    call.function_name = function_name;
    // The test actuator's "set_output" has a required "pwm" arg; supply it so
    // declared hooks/setpoints pass argument validation.
    call.args["pwm"] = automation::ParameterValue{0.0};
    return call;
}

}  // namespace

class SafeStateTest : public Test {
protected:
    void SetUp() override {
        registry = std::make_unique<registry::DeviceRegistry>();
        state_cache = std::make_unique<state::StateCache>(*registry, 100);
        call_router = std::make_unique<control::CallRouter>(*registry, *state_cache);
        provider_registry = std::make_unique<registry::ProviderRegistry>(*registry);

        mock_provider = std::make_shared<StrictMock<MockProviderHandle>>();
        mock_provider->_id = "sim0";
        EXPECT_CALL(*mock_provider, is_available()).WillRepeatedly(Return(true));
        provider_registry->add_provider("sim0", mock_provider);
    }

    // Register an actuating "set_output" (CATEGORY_ACTUATE) with a required double
    // "pwm" arg. `arg_type` lets a test force a non-numeric required arg.
    void RegisterActuator(
        anolis::deviceprovider::v1::ValueType arg_type = anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE,
        std::optional<double> min_double = std::nullopt) {
        EXPECT_CALL(*mock_provider, list_devices(_)).WillOnce(Invoke([](std::vector<Device>& devices) {
            Device dev;
            dev.set_device_id("heater");
            devices.push_back(dev);
            return true;
        }));

        EXPECT_CALL(*mock_provider, describe_device("heater", _))
            .WillOnce(Invoke([arg_type, min_double](const std::string&, DescribeDeviceResponse& response) {
                response.mutable_device()->set_device_id("heater");
                auto* caps = response.mutable_capabilities();
                auto* fn = caps->add_functions();
                fn->set_name("set_output");
                fn->set_function_id(1);
                fn->mutable_policy()->set_category(
                    anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_ACTUATE);
                auto* arg = fn->add_args();
                arg->set_name("pwm");
                arg->set_type(arg_type);
                arg->set_required(true);
                if (min_double.has_value()) {
                    arg->set_min_double(*min_double);
                }
                return true;
            }));

        registry->discover_provider("sim0", *mock_provider);
    }

    std::unique_ptr<control::SafeStateController> make_controller() {
        return std::make_unique<control::SafeStateController>(*registry, *call_router, *provider_registry, safety);
    }

    runtime::SafetyConfig safety;
    std::unique_ptr<registry::DeviceRegistry> registry;
    std::unique_ptr<state::StateCache> state_cache;
    std::unique_ptr<control::CallRouter> call_router;
    std::unique_ptr<registry::ProviderRegistry> provider_registry;
    std::shared_ptr<MockProviderHandle> mock_provider;
};

TEST_F(SafeStateTest, NoDeclaredSafeStateReportsNoneAndLatches) {
    RegisterActuator();
    auto controller = make_controller();

    // StrictMock: no call() expected — a None ladder must not actuate.
    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::None);
    EXPECT_TRUE(result.actions.empty());
    EXPECT_TRUE(controller->is_engaged());

    const auto cap = controller->capability();
    EXPECT_EQ(cap.software_safe_state, control::SafeStateKind::None);
    EXPECT_EQ(cap.uncovered_actuating_functions, 1u);  // one actuator, no setpoint
    EXPECT_EQ(cap.uncovered_functions,
              std::vector<std::string>{"sim0/heater/set_output"});  // #698: named, not only counted
    EXPECT_TRUE(cap.latched);
}

// #1131: the plan is kept per published inventory, and worked out again for
// the next one: a restart that drops an actuator takes it out of the plan.
TEST_F(SafeStateTest, ThePlanFollowsAPublishedInventory) {
    RegisterActuator();
    auto controller = make_controller();
    EXPECT_EQ(controller->capability().uncovered_functions, std::vector<std::string>{"sim0/heater/set_output"});

    registry->commit_provider_devices("sim0", {}, true);
    const auto cap = controller->capability();
    EXPECT_TRUE(cap.uncovered_functions.empty()) << "the plan of the inventory before the publish";
    EXPECT_EQ(cap.uncovered_actuating_functions, 0u);
}

TEST_F(SafeStateTest, HooksRungRunsDeclaredHooks) {
    RegisterActuator();
    safety.safe_state.hooks.push_back(make_call("sim0/heater", "set_output"));
    auto controller = make_controller();

    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));

    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::Hooks);
    ASSERT_EQ(result.actions.size(), 1u);
    EXPECT_TRUE(result.actions[0].success);
}

// #986: while the ladder runs, one timeout ends a provider's session.
TEST_F(SafeStateTest, TheLadderTellsTheProvidersTurns) {
    RegisterActuator();
    safety.safe_state.hooks.push_back(make_call("sim0/heater", "set_output"));
    auto controller = make_controller();
    provider::ProviderTurns turns;
    controller->set_provider_turns(&turns);
    const auto turn = turns.for_id("another");

    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).Times(2).WillRepeatedly(Invoke([&](auto&&...) {
        EXPECT_TRUE(turn->making_safe());
        return true;
    }));
    EXPECT_FALSE(turn->making_safe());
    EXPECT_TRUE(controller->trigger("test").safe_state_achieved);
    EXPECT_FALSE(turn->making_safe());
    controller->reassert_for("sim0/heater");
    EXPECT_FALSE(turn->making_safe());
}

// #986: only a stop's own calls go ahead of the other requests that wait, with
// the read after each. The startup safe state and a re-assert do not.
TEST_F(SafeStateTest, OnlyAStopsCallsGoFirst) {
    using provider::Priority;
    RegisterActuator();
    safety.safe_state.hooks.push_back(make_call("sim0/heater", "set_output"));
    auto controller = make_controller();
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillRepeatedly(Return(true));

    controller->drive_safe_state({});
    controller->reassert_for("sim0/heater");
    EXPECT_EQ(mock_provider->priorities, (std::vector<Priority>{Priority::Rest, Priority::Rest}));
    mock_provider->priorities.clear();
    controller->trigger("test");
    EXPECT_EQ(mock_provider->priorities, std::vector<Priority>{Priority::Stop});
}

TEST_F(SafeStateTest, AStopsZeroGoesFirstToo) {
    RegisterActuator();
    safety.safe_state.zero_is_safe = true;
    auto controller = make_controller();
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));
    controller->trigger("test");
    EXPECT_EQ(mock_provider->priorities, std::vector<provider::Priority>{provider::Priority::Stop});
}

// One verdict for the whole rung (#256): a single failed call means the safe
// state was not achieved, even though the other calls landed.
TEST_F(SafeStateTest, OneFailedRungCallMeansSafeStateNotAchieved) {
    RegisterActuator();
    safety.safe_state.hooks.push_back(make_call("sim0/heater", "set_output"));
    safety.safe_state.hooks.push_back(make_call("sim0/heater", "set_output"));
    auto controller = make_controller();

    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true)).WillOnce(Return(false));
    EXPECT_CALL(*mock_provider, last_error()).WillRepeatedly(Return("bus timeout"));
    EXPECT_CALL(*mock_provider, last_status_code())
        .WillRepeatedly(Return(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE));

    const auto result = controller->trigger("test");
    ASSERT_EQ(result.actions.size(), 2u);
    EXPECT_TRUE(result.actions[0].success);
    EXPECT_FALSE(result.actions[1].success);
    EXPECT_FALSE(result.safe_state_achieved);
}

TEST_F(SafeStateTest, AllRungCallsSucceedingMeansSafeStateAchieved) {
    RegisterActuator();
    safety.safe_state.hooks.push_back(make_call("sim0/heater", "set_output"));
    auto controller = make_controller();

    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));

    EXPECT_TRUE(controller->trigger("test").safe_state_achieved);
}

TEST_F(SafeStateTest, NoRungMeansSafeStateNotAchieved) {
    RegisterActuator();
    auto controller = make_controller();

    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::None);
    EXPECT_FALSE(result.safe_state_achieved);
}

// A rung that issues nothing has achieved nothing: the zero rung on an
// inventory with no ACTUATE function sends no call.
TEST_F(SafeStateTest, RungThatIssuesNoCallMeansSafeStateNotAchieved) {
    safety.safe_state.zero_is_safe = true;
    auto controller = make_controller();

    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::Zero);
    EXPECT_TRUE(result.actions.empty());
    EXPECT_FALSE(result.safe_state_achieved);
}

// The verdict is logged at WARN when the safe state was not achieved.
TEST_F(SafeStateTest, UnachievedVerdictIsLoggedAtWarn) {
    RegisterActuator();
    auto controller = make_controller();

    std::ostringstream captured;
    auto* previous = std::cerr.rdbuf(captured.rdbuf());
    controller->trigger("test");
    std::cerr.rdbuf(previous);

    EXPECT_THAT(captured.str(),
                HasSubstr("[WARN]  [SafeState] E-stop ladder=none actions=0 safe_state_achieved=false"));
}

TEST_F(SafeStateTest, SetpointsApplyOnlyWithFullCoverage) {
    RegisterActuator();
    safety.safe_state.setpoints.push_back(make_call("sim0/heater", "set_output"));
    auto controller = make_controller();

    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));

    EXPECT_EQ(controller->capability().software_safe_state, control::SafeStateKind::Setpoints);
    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::Setpoints);
}

// The plan is per output (#640): an actuating function no setpoint drives,
// with no zero to fall back on, is reported as not driven, a config failure,
// without a call. The declared setpoint still goes out; here it names a
// function the device does not have, so it fails before the provider too.
TEST_F(SafeStateTest, AnOutputNoSetpointDrivesIsReportedNotDriven) {
    RegisterActuator();
    safety.safe_state.setpoints.push_back(make_call("sim0/heater", "some_other_fn"));
    auto controller = make_controller();

    const auto cap = controller->capability();
    EXPECT_EQ(cap.software_safe_state, control::SafeStateKind::Setpoints);
    EXPECT_EQ(cap.uncovered_functions, std::vector<std::string>{"sim0/heater/set_output"});

    // StrictMock: no call() expected.
    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::Setpoints);
    ASSERT_EQ(result.actions.size(), 2u);
    EXPECT_EQ(result.actions[0].function, "some_other_fn");
    EXPECT_FALSE(result.actions[0].success);
    EXPECT_EQ(result.actions[1].function, "set_output");
    EXPECT_FALSE(result.actions[1].success);
    EXPECT_EQ(result.actions[1].cause, control::FailureCause::Config);
    EXPECT_THAT(result.actions[1].error, HasSubstr("no setpoint drives it and zero_is_safe is not set"));
    EXPECT_FALSE(result.safe_state_achieved);
}

// A setpoint that names every actuating function but cannot dispatch covers
// nothing (#253), so it must not be chosen ahead of the zero rung (#640). Here
// the setpoint's pwm is below the provider's declared minimum of 0.
TEST_F(SafeStateTest, UndispatchableSetpointsDoNotShadowZero) {
    RegisterActuator(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE, 0.0);  // pwm >= 0
    auto setpoint = make_call("sim0/heater", "set_output");
    setpoint.args["pwm"] = automation::ParameterValue{-5.0};
    safety.safe_state.setpoints.push_back(setpoint);
    safety.safe_state.zero_is_safe = true;
    auto controller = make_controller();

    const auto cap = controller->capability();
    EXPECT_EQ(cap.software_safe_state, control::SafeStateKind::Zero);
    EXPECT_EQ(cap.uncovered_actuating_functions, 0u);

    // The zero rung drives pwm to 0; StrictMock fails on any other call.
    EXPECT_CALL(*mock_provider, call("heater", 1, "set_output", Truly([](const ValueMap& args) {
                                         const auto it = args.find("pwm");
                                         return it != args.end() && it->second.double_value() == 0.0;
                                     }),
                                     _))
        .WillOnce(Return(true));
    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::Zero);
    ASSERT_EQ(result.actions.size(), 1u);
    EXPECT_TRUE(result.actions[0].success);
    EXPECT_TRUE(result.safe_state_achieved);
}

// The same setpoint with no zero to fall back on: the output is reported not
// driven, a config failure naming why, with no call. The plan is not `none`:
// a safe state is declared, it cannot drive this output.
TEST_F(SafeStateTest, AnUndispatchableSetpointWithoutZeroIsReportedNotDriven) {
    RegisterActuator(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE, 0.0);
    auto setpoint = make_call("sim0/heater", "set_output");
    setpoint.args["pwm"] = automation::ParameterValue{-5.0};
    safety.safe_state.setpoints.push_back(setpoint);
    auto controller = make_controller();

    const auto cap = controller->capability();
    EXPECT_EQ(cap.software_safe_state, control::SafeStateKind::Setpoints);
    EXPECT_EQ(cap.uncovered_functions, std::vector<std::string>{"sim0/heater/set_output"});

    // StrictMock: no call() expected.
    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::Setpoints);
    ASSERT_EQ(result.actions.size(), 1u);
    EXPECT_FALSE(result.actions[0].success);
    EXPECT_EQ(result.actions[0].cause, control::FailureCause::Config);
    EXPECT_THAT(result.actions[0].error, HasSubstr("Value -5 below minimum 0"));
    EXPECT_FALSE(result.safe_state_achieved);
}

// Whatever makes the setpoint undispatchable, the capability and the e-stop
// say the same thing: the output is not driven, and why.
TEST_F(SafeStateTest, AnUndispatchableSetpointIsReportedTheSameWayForEveryReason) {
    RegisterActuator(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE, 0.0);
    auto below_min = make_call("sim0/heater", "set_output");
    below_min.args["pwm"] = automation::ParameterValue{-5.0};
    auto wrong_type = make_call("sim0/heater", "set_output");
    wrong_type.args["pwm"] = automation::ParameterValue{std::string("high")};
    auto missing = make_call("sim0/heater", "set_output");
    missing.args.clear();

    for (const auto& [setpoint, why] :
         {std::pair<runtime::ModeTransitionCallConfig, std::string>{below_min, "below minimum"},
          {wrong_type, "Type mismatch"},
          {missing, "Missing required argument: pwm"}}) {
        SCOPED_TRACE(why);
        safety.safe_state.setpoints = {setpoint};
        auto controller = make_controller();
        const auto cap = controller->capability();
        EXPECT_EQ(cap.software_safe_state, control::SafeStateKind::Setpoints);
        EXPECT_EQ(cap.uncovered_functions, std::vector<std::string>{"sim0/heater/set_output"});
        const auto result = controller->trigger("test");
        ASSERT_EQ(result.actions.size(), 1u);
        EXPECT_EQ(result.actions[0].cause, control::FailureCause::Config);
        EXPECT_THAT(result.actions[0].error, HasSubstr(why));
        controller->clear();
    }
}

// A function with a good and a bad setpoint: the good one is sent. The bad one
// is not sent (it would be refused before the provider), but one function can
// drive several outputs, one setpoint per index, so the good one does not
// stand in for it: it is reported not driven, a config failure, and the run is
// not achieved. The function stays out of the uncovered list: it is driven.
TEST_F(SafeStateTest, ABadSetpointBesideAGoodOneForTheSameFunctionIsReportedNotDriven) {
    RegisterActuator(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE, 0.0);
    auto bad = make_call("sim0/heater", "set_output");
    bad.args["pwm"] = automation::ParameterValue{-5.0};
    safety.safe_state.setpoints = {bad, make_call("sim0/heater", "set_output")};
    // StrictMock: one call per pass, the good setpoint. No zero is sent.
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).Times(2).WillRepeatedly(Return(true));
    for (const bool zero_is_safe : {false, true}) {
        SCOPED_TRACE(zero_is_safe ? "zero_is_safe" : "no zero");
        safety.safe_state.zero_is_safe = zero_is_safe;
        auto controller = make_controller();

        const auto result = controller->trigger("test");
        EXPECT_EQ(result.kind, control::SafeStateKind::Setpoints);
        ASSERT_EQ(result.actions.size(), 2u);
        EXPECT_TRUE(result.actions[0].success);
        EXPECT_FALSE(result.actions[1].success);
        EXPECT_EQ(result.actions[1].cause, control::FailureCause::Config);
        EXPECT_EQ(result.actions[1].error, "setpoint: Argument 'pwm': Value -5 below minimum 0");
        EXPECT_FALSE(result.safe_state_achieved);
        EXPECT_TRUE(controller->capability().uncovered_functions.empty());
    }
}

// What install.sh reads (#634): the refused sibling is a config failure in the
// startup run, so the install fails, as it did before the per-output plan.
TEST_F(SafeStateTest, StartupRunReportsABadSetpointBesideAGoodOneAsAConfigFailure) {
    RegisterActuator(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE, 0.0);
    auto bad = make_call("sim0/heater", "set_output");
    bad.args["pwm"] = automation::ParameterValue{-5.0};
    safety.safe_state.setpoints = {make_call("sim0/heater", "set_output"), bad};
    auto controller = make_controller();

    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));
    controller->drive_safe_state();
    const auto report = controller->startup_report();
    EXPECT_TRUE(report.ran);
    EXPECT_FALSE(report.safe_state_achieved);
    ASSERT_EQ(report.failed_actions.size(), 1u);
    EXPECT_EQ(report.failed_actions[0].device_handle, "sim0/heater");
    EXPECT_EQ(report.failed_actions[0].function, "set_output");
    EXPECT_EQ(report.failed_actions[0].cause, control::FailureCause::Config);
}

// With no ACTUATE function in the inventory, a declared plan does not count as
// "drives no output": it has no outputs to drive. That keeps the e-stop's
// FAULT hooks refused and the gate note off, as they were before #640 for a
// zero rung on such an inventory. Only an undeclared safe state does.
TEST_F(SafeStateTest, APlanOnAnInventoryWithNoActuatorsIsNotOneThatDrivesNothing) {
    EXPECT_CALL(*mock_provider, list_devices(_)).WillOnce(Invoke([](std::vector<Device>& devices) {
        Device dev;
        dev.set_device_id("panel");
        devices.push_back(dev);
        return true;
    }));
    EXPECT_CALL(*mock_provider, describe_device("panel", _))
        .WillOnce(Invoke([](const std::string&, DescribeDeviceResponse& response) {
            response.mutable_device()->set_device_id("panel");
            auto* fn = response.mutable_capabilities()->add_functions();
            fn->set_name("set_mode");  // untagged: actuating to the latch, not to the plan
            fn->set_function_id(1);
            return true;
        }));
    registry->discover_provider("sim0", *mock_provider);

    safety.safe_state.zero_is_safe = true;
    const auto zero = control::plan_safe_state(*registry, *call_router, safety);
    EXPECT_EQ(zero.kind, control::SafeStateKind::Zero);
    EXPECT_EQ(zero.actuating_functions, 0u);
    EXPECT_FALSE(zero.drives_no_output());

    safety.safe_state.zero_is_safe = false;
    const auto none = control::plan_safe_state(*registry, *call_router, safety);
    EXPECT_EQ(none.kind, control::SafeStateKind::None);
    EXPECT_TRUE(none.drives_no_output());
}

// #634: an install fails when safety.on_startup cannot run the safe state the
// config declares. The startup run must report the undriven output as a config
// failure, not "no safe state declared".
TEST_F(SafeStateTest, StartupRunReportsAnUndispatchableSetpointAsAConfigFailure) {
    RegisterActuator(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE, 0.0);
    auto setpoint = make_call("sim0/heater", "set_output");
    setpoint.args["pwm"] = automation::ParameterValue{-5.0};
    safety.safe_state.setpoints.push_back(setpoint);
    auto controller = make_controller();

    controller->drive_safe_state();
    const auto report = controller->startup_report();
    EXPECT_TRUE(report.ran);
    EXPECT_EQ(report.kind, control::SafeStateKind::Setpoints);
    EXPECT_FALSE(report.safe_state_achieved);
    ASSERT_EQ(report.failed_actions.size(), 1u);
    EXPECT_EQ(report.failed_actions[0].device_handle, "sim0/heater");
    EXPECT_EQ(report.failed_actions[0].cause, control::FailureCause::Config);
}

TEST_F(SafeStateTest, ZeroRungZeroesActuatorsWhenDeclaredSafe) {
    RegisterActuator();
    safety.safe_state.zero_is_safe = true;
    auto controller = make_controller();

    EXPECT_CALL(*mock_provider, call("heater", 1, "set_output", _, _)).WillOnce(Return(true));

    EXPECT_EQ(controller->capability().software_safe_state, control::SafeStateKind::Zero);
    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::Zero);
    ASSERT_EQ(result.actions.size(), 1u);
    EXPECT_TRUE(result.actions[0].success);
}

// #679: a device the probe reports lost is not called. Each call to it would
// wait out its timeout; seven of them held a stop out of FAULT for 33 s. It
// is recorded as not driven, so the stop is still not achieved.
TEST_F(SafeStateTest, AnUnreachableDeviceIsNotCalledAndTheStopIsNotAchieved) {
    RegisterActuator();
    safety.safe_state.hooks.push_back(make_call("sim0/heater", "set_output"));
    auto controller = make_controller();
    controller->set_unreachable_probe([](const std::string& handle) { return handle == "sim0/heater"; });

    // StrictMock: no call() expected.
    const auto result = controller->trigger("test");
    ASSERT_EQ(result.actions.size(), 1u);
    EXPECT_FALSE(result.actions[0].success);
    EXPECT_FALSE(result.actions[0].sent);
    EXPECT_NE(result.actions[0].error.find("is unreachable"), std::string::npos) << result.actions[0].error;
    EXPECT_FALSE(result.safe_state_achieved);
    EXPECT_TRUE(controller->is_engaged());
}

TEST_F(SafeStateTest, AReachableDeviceIsStillCalled) {
    RegisterActuator();
    safety.safe_state.hooks.push_back(make_call("sim0/heater", "set_output"));
    auto controller = make_controller();
    controller->set_unreachable_probe([](const std::string&) { return false; });

    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));

    EXPECT_TRUE(controller->trigger("test").safe_state_achieved);
}

TEST_F(SafeStateTest, TheZeroRungSkipsAnUnreachableDeviceToo) {
    RegisterActuator();
    safety.safe_state.zero_is_safe = true;
    auto controller = make_controller();
    controller->set_unreachable_probe([](const std::string& handle) { return handle == "sim0/heater"; });

    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::Zero);
    ASSERT_EQ(result.actions.size(), 1u);
    EXPECT_FALSE(result.actions[0].sent);
    EXPECT_FALSE(result.safe_state_achieved);
}

TEST_F(SafeStateTest, ZeroRungRefusesNonNumericRequiredArg) {
    RegisterActuator(anolis::deviceprovider::v1::VALUE_TYPE_STRING);
    safety.safe_state.zero_is_safe = true;
    auto controller = make_controller();

    // StrictMock: no call() — we cannot invent a zero for a required string arg.
    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::Zero);
    ASSERT_EQ(result.actions.size(), 1u);
    EXPECT_FALSE(result.actions[0].success);
    EXPECT_THAT(result.actions[0].error, HasSubstr("cannot zero"));
}

//=============================================================================
// uncovered_actuating_functions: dispatchable coverage of the active rung (#253)
//=============================================================================

// A hooks safe state that drives every actuating function has no gap. The
// count used to look at setpoints only, so this read 1.
TEST_F(SafeStateTest, HooksCoveringEveryActuatorCountZeroUncovered) {
    RegisterActuator();
    safety.safe_state.hooks.push_back(make_call("sim0/heater", "set_output"));
    auto controller = make_controller();

    const auto cap = controller->capability();
    EXPECT_EQ(cap.software_safe_state, control::SafeStateKind::Hooks);
    EXPECT_EQ(cap.uncovered_actuating_functions, 0u);
    EXPECT_TRUE(cap.uncovered_functions.empty());
}

// A hook that names the function but cannot pass validate_call (here: its
// required argument is missing) does not cover it.
TEST_F(SafeStateTest, UndispatchableHookDoesNotCover) {
    RegisterActuator();
    auto call = make_call("sim0/heater", "set_output");
    call.args.clear();
    safety.safe_state.hooks.push_back(call);
    auto controller = make_controller();

    EXPECT_EQ(controller->capability().uncovered_actuating_functions, 1u);
    EXPECT_EQ(controller->capability().uncovered_functions, std::vector<std::string>{"sim0/heater/set_output"});
}

TEST_F(SafeStateTest, HookOnAnotherFunctionDoesNotCover) {
    RegisterActuator();
    safety.safe_state.hooks.push_back(make_call("sim0/heater", "some_other_fn"));
    auto controller = make_controller();

    EXPECT_EQ(controller->capability().uncovered_actuating_functions, 1u);
}

TEST_F(SafeStateTest, SetpointsCoveringEveryActuatorCountZeroUncovered) {
    RegisterActuator();
    safety.safe_state.setpoints.push_back(make_call("sim0/heater", "set_output"));
    auto controller = make_controller();

    EXPECT_EQ(controller->capability().uncovered_actuating_functions, 0u);
}

// The zero rung covers a function only when it can build the call.
TEST_F(SafeStateTest, ZeroRungCoversNumericActuator) {
    RegisterActuator();
    safety.safe_state.zero_is_safe = true;
    auto controller = make_controller();

    EXPECT_EQ(controller->capability().uncovered_actuating_functions, 0u);
}

TEST_F(SafeStateTest, ZeroRungDoesNotCoverActuatorItCannotBuild) {
    RegisterActuator(anolis::deviceprovider::v1::VALUE_TYPE_STRING);
    safety.safe_state.zero_is_safe = true;
    auto controller = make_controller();

    EXPECT_EQ(controller->capability().uncovered_actuating_functions, 1u);
    EXPECT_EQ(controller->capability().uncovered_functions, std::vector<std::string>{"sim0/heater/set_output"});
}

// Rung 3 builds pwm=0, but the provider declares min 1: the e-stop call
// fails validation, so the function is not covered.
TEST_F(SafeStateTest, ZeroRungDoesNotCoverActuatorWhoseMinExcludesZero) {
    RegisterActuator(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE, 1.0);
    safety.safe_state.zero_is_safe = true;
    auto controller = make_controller();

    EXPECT_EQ(controller->capability().uncovered_actuating_functions, 1u);
}

TEST_F(SafeStateTest, UncoveredHelperNamesTheFunction) {
    RegisterActuator();
    const auto uncovered = control::uncovered_actuating_functions(*registry, *call_router, {});
    ASSERT_EQ(uncovered.size(), 1u);
    EXPECT_EQ(uncovered[0], "sim0/heater/set_output");

    EXPECT_TRUE(
        control::uncovered_actuating_functions(*registry, *call_router, {make_call("sim0/heater", "set_output")})
            .empty());
}

TEST_F(SafeStateTest, ClearReleasesLatch) {
    RegisterActuator();
    auto controller = make_controller();

    controller->trigger("test");
    EXPECT_TRUE(controller->is_engaged());

    controller->clear();
    EXPECT_FALSE(controller->is_engaged());
    EXPECT_FALSE(controller->capability().latched);
}

TEST_F(SafeStateTest, ZeroRungSkipsNonActuateFunctions) {
    EXPECT_CALL(*mock_provider, list_devices(_)).WillOnce(Invoke([](std::vector<Device>& devices) {
        Device dev;
        dev.set_device_id("mixed");
        devices.push_back(dev);
        return true;
    }));
    EXPECT_CALL(*mock_provider, describe_device("mixed", _))
        .WillOnce(Invoke([](const std::string&, DescribeDeviceResponse& response) {
            response.mutable_device()->set_device_id("mixed");
            auto* caps = response.mutable_capabilities();

            auto* actuate = caps->add_functions();
            actuate->set_name("set_output");
            actuate->set_function_id(1);
            actuate->mutable_policy()->set_category(
                anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_ACTUATE);
            auto* pwm = actuate->add_args();
            pwm->set_name("pwm");
            pwm->set_type(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE);
            pwm->set_required(true);

            auto* config = caps->add_functions();  // must NOT be zeroed
            config->set_name("calibrate");
            config->set_function_id(2);
            config->mutable_policy()->set_category(anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_CONFIG);
            auto* offset = config->add_args();
            offset->set_name("offset");
            offset->set_type(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE);
            offset->set_required(true);
            return true;
        }));
    registry->discover_provider("sim0", *mock_provider);

    safety.safe_state.zero_is_safe = true;
    auto controller = make_controller();

    // Only the ACTUATE function is driven; StrictMock fails if CONFIG is called.
    EXPECT_CALL(*mock_provider, call("mixed", 1, "set_output", _, _)).WillOnce(Return(true));

    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::Zero);
    ASSERT_EQ(result.actions.size(), 1u);
    EXPECT_EQ(result.actions[0].function, "set_output");
}

TEST_F(SafeStateTest, ZeroRungRefusesActuatorWithNoRequiredArg) {
    EXPECT_CALL(*mock_provider, list_devices(_)).WillOnce(Invoke([](std::vector<Device>& devices) {
        Device dev;
        dev.set_device_id("btn");
        devices.push_back(dev);
        return true;
    }));
    EXPECT_CALL(*mock_provider, describe_device("btn", _))
        .WillOnce(Invoke([](const std::string&, DescribeDeviceResponse& response) {
            response.mutable_device()->set_device_id("btn");
            auto* fn = response.mutable_capabilities()->add_functions();
            fn->set_name("pulse");  // ACTUATE but no args -> nothing to zero
            fn->set_function_id(1);
            fn->mutable_policy()->set_category(anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_ACTUATE);
            return true;
        }));
    registry->discover_provider("sim0", *mock_provider);

    safety.safe_state.zero_is_safe = true;
    auto controller = make_controller();

    // StrictMock: no call() — a no-arg actuator must not be bare-invoked.
    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::Zero);
    ASSERT_EQ(result.actions.size(), 1u);
    EXPECT_FALSE(result.actions[0].success);
    EXPECT_THAT(result.actions[0].error, HasSubstr("no numeric required argument"));
}

// The safe pole of a boolean is unknown: false releases a brake as readily as
// it disables a drive. Rung 3 must report the function as not driven rather
// than send a guessed bool (#255).
TEST_F(SafeStateTest, ZeroRungNeverSendsBoolArgument) {
    RegisterActuator(anolis::deviceprovider::v1::VALUE_TYPE_BOOL);
    safety.safe_state.zero_is_safe = true;
    auto controller = make_controller();

    // StrictMock: any call() would fail this test.
    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::Zero);
    ASSERT_EQ(result.actions.size(), 1u);
    EXPECT_EQ(result.actions[0].function, "set_output");
    EXPECT_FALSE(result.actions[0].success);
    EXPECT_THAT(result.actions[0].error, HasSubstr("cannot zero"));
}

// A skipped call never reaches execute_call, so nothing else logs it. The
// e-stop must say at WARN which function it did not drive, and why.
TEST_F(SafeStateTest, TriggerWarnsForEachActionNotDriven) {
    RegisterActuator(anolis::deviceprovider::v1::VALUE_TYPE_BOOL);
    safety.safe_state.zero_is_safe = true;
    auto controller = make_controller();

    // The logger writes to std::cerr; capture it in memory.
    std::ostringstream captured;
    auto* previous = std::cerr.rdbuf(captured.rdbuf());
    controller->trigger("test");
    std::cerr.rdbuf(previous);
    const std::string log = captured.str();

    EXPECT_THAT(log, HasSubstr("[WARN]  [SafeState] E-stop did not drive sim0/heater/set_output: cannot zero "
                               "required non-numeric argument 'pwm'"));
}

//=============================================================================
// reassert_for: per-device re-issue on a lost device's return (#285)
//=============================================================================

// The setpoints rung is the one the hooks-only walk missed. A machine that
// declares setpoints and no hooks must still get its safe state re-asserted.
TEST_F(SafeStateTest, ReassertForRunsTheSetpointsRungForOneDevice) {
    RegisterActuator();
    safety.safe_state.setpoints.push_back(make_call("sim0/heater", "set_output"));
    auto controller = make_controller();

    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));

    const auto result = controller->reassert_for("sim0/heater");
    EXPECT_EQ(result.kind, control::SafeStateKind::Setpoints);
    ASSERT_EQ(result.actions.size(), 1u);
    EXPECT_TRUE(result.actions[0].success);

    // Re-asserting is not an e-stop: no latch, no FAULT.
    EXPECT_FALSE(controller->is_engaged());
    EXPECT_FALSE(result.fault_requested);
}

TEST_F(SafeStateTest, ReassertForRunsTheZeroRungForOneDevice) {
    RegisterActuator();
    safety.safe_state.zero_is_safe = true;
    auto controller = make_controller();

    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));

    const auto result = controller->reassert_for("sim0/heater");
    EXPECT_EQ(result.kind, control::SafeStateKind::Zero);
    ASSERT_EQ(result.actions.size(), 1u);
    EXPECT_FALSE(controller->is_engaged());
}

// Only the returning device is driven. A hook for some other device on the
// same provider is not re-run just because this one came back.
TEST_F(SafeStateTest, ReassertForIssuesNothingForOtherDevices) {
    RegisterActuator();
    safety.safe_state.hooks.push_back(make_call("sim0/heater", "set_output"));
    auto controller = make_controller();

    // StrictMock: any call() would fail this test.
    const auto result = controller->reassert_for("sim0/pump");
    EXPECT_EQ(result.kind, control::SafeStateKind::Hooks);
    EXPECT_TRUE(result.actions.empty());
}

// The startup run (#362) is the e-stop ladder and verdict without the e-stop:
// no latch, no FAULT. A mode manager is attached, as on an automation
// machine, so "no FAULT" is something the controller could have done.
TEST_F(SafeStateTest, DriveSafeStateRunsTheLadderWithoutLatching) {
    RegisterActuator();
    safety.safe_state.hooks.push_back(make_call("sim0/heater", "set_output"));
    auto controller = make_controller();
    automation::ModeManager mode(automation::RuntimeMode::MANUAL);
    controller->set_mode_manager(&mode);

    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));

    const auto result = controller->drive_safe_state();
    EXPECT_EQ(result.kind, control::SafeStateKind::Hooks);
    ASSERT_EQ(result.actions.size(), 1u);
    EXPECT_TRUE(result.safe_state_achieved);
    EXPECT_FALSE(result.fault_requested);
    EXPECT_EQ(mode.current_mode(), automation::RuntimeMode::MANUAL);
    EXPECT_FALSE(controller->is_engaged());

    const auto report = controller->startup_report();
    EXPECT_TRUE(report.ran);
    EXPECT_EQ(report.kind, control::SafeStateKind::Hooks);
    EXPECT_TRUE(report.safe_state_achieved);
    EXPECT_TRUE(report.failed_actions.empty());
}

TEST_F(SafeStateTest, StartupReportKeepsOnlyTheFailedCalls) {
    RegisterActuator();
    safety.safe_state.hooks.push_back(make_call("sim0/heater", "set_output"));
    safety.safe_state.hooks.push_back(make_call("sim0/heater", "set_output"));
    auto controller = make_controller();

    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true)).WillOnce(Return(false));
    EXPECT_CALL(*mock_provider, last_error()).WillRepeatedly(Return("bus timeout"));
    EXPECT_CALL(*mock_provider, last_status_code())
        .WillRepeatedly(Return(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE));

    controller->drive_safe_state();
    const auto report = controller->startup_report();
    EXPECT_TRUE(report.ran);
    EXPECT_FALSE(report.safe_state_achieved);
    ASSERT_EQ(report.failed_actions.size(), 1u);
    EXPECT_EQ(report.failed_actions[0].device_handle, "sim0/heater");
    EXPECT_FALSE(report.failed_actions[0].success);
    EXPECT_FALSE(report.failed_actions[0].error.empty());
}

//=============================================================================
// Why a call failed: the config, or the run (#616)
//=============================================================================

// The zero rung cannot build a zero for a required string argument, on any
// run: the config's safe state cannot be planned on this device.
TEST_F(SafeStateTest, AZeroThatCannotBeBuiltIsAConfigFailure) {
    RegisterActuator(anolis::deviceprovider::v1::VALUE_TYPE_STRING);
    safety.safe_state.zero_is_safe = true;
    auto controller = make_controller();

    controller->drive_safe_state();
    const auto report = controller->startup_report();
    ASSERT_EQ(report.failed_actions.size(), 1u);
    EXPECT_EQ(report.failed_actions[0].cause, control::FailureCause::Config);
}

// An argument outside the function's range is refused before the provider is
// called, which also fails the same way on every run.
TEST_F(SafeStateTest, AnArgumentOutOfRangeIsAConfigFailure) {
    RegisterActuator(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE, 1.0);  // pwm >= 1; the hook sends 0
    safety.safe_state.hooks.push_back(make_call("sim0/heater", "set_output"));
    auto controller = make_controller();

    // StrictMock: the provider is never called.
    controller->drive_safe_state();
    const auto report = controller->startup_report();
    ASSERT_EQ(report.failed_actions.size(), 1u);
    EXPECT_THAT(report.failed_actions[0].error, HasSubstr("below minimum"));
    EXPECT_EQ(report.failed_actions[0].cause, control::FailureCause::Config);
}

TEST_F(SafeStateTest, ACallTheProviderFailsIsARunFailure) {
    RegisterActuator();
    safety.safe_state.hooks.push_back(make_call("sim0/heater", "set_output"));
    auto controller = make_controller();

    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(false));
    EXPECT_CALL(*mock_provider, last_error()).WillRepeatedly(Return("bus timeout"));
    EXPECT_CALL(*mock_provider, last_status_code())
        .WillRepeatedly(Return(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE));

    controller->drive_safe_state();
    const auto report = controller->startup_report();
    ASSERT_EQ(report.failed_actions.size(), 1u);
    EXPECT_EQ(report.failed_actions[0].cause, control::FailureCause::Run);
}

// A provider can reject a call's arguments itself, after it was sent: the
// device's own state, not the config, may be why, so it is not a config
// failure.
TEST_F(SafeStateTest, ArgumentsTheProviderRejectsAreARunFailure) {
    RegisterActuator();
    safety.safe_state.hooks.push_back(make_call("sim0/heater", "set_output"));
    auto controller = make_controller();

    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(false));
    EXPECT_CALL(*mock_provider, last_error()).WillRepeatedly(Return("out of range for this board"));
    EXPECT_CALL(*mock_provider, last_status_code())
        .WillRepeatedly(Return(anolis::deviceprovider::v1::Status_Code_CODE_INVALID_ARGUMENT));

    controller->drive_safe_state();
    const auto report = controller->startup_report();
    ASSERT_EQ(report.failed_actions.size(), 1u);
    EXPECT_EQ(report.failed_actions[0].cause, control::FailureCause::Run);
}

TEST_F(SafeStateTest, StartupReportIsNotRunBeforeDriveOrWithNoSafeState) {
    RegisterActuator();
    auto controller = make_controller();
    EXPECT_FALSE(controller->startup_report().ran);

    controller->drive_safe_state();  // no safe state declared: rung none
    const auto report = controller->startup_report();
    EXPECT_FALSE(report.ran);
    EXPECT_EQ(report.kind, control::SafeStateKind::None);
    EXPECT_FALSE(report.safe_state_achieved);
}

//=============================================================================
// -> FAULT mode-transition hooks on the e-stop's FAULT entry (#251)
//=============================================================================

// An automation machine wired as Runtime wires it: the controller is the
// router's latch and drives FAULT through the mode manager, and a `to: FAULT`
// hook drives heater/set_output. The stop makes that call itself when its own
// plan drives nothing (#1195). On any other transition the mode manager's
// callback makes it, with a request from runtime::mode_hook_request, as both of
// Runtime's hook sites do; hook_results has those.
class EstopFaultHookTest : public SafeStateTest {
protected:
    enum class Site { Before, After };

    void Wire(control::SafeStateController& controller, Site site = Site::Before) {
        call_router->set_mode_manager(&mode, "BLOCK");
        call_router->set_actuation_latch(&controller);
        controller.set_mode_manager(&mode);
        auto& group = site == Site::Before ? hooks.before_transition : hooks.after_transition;
        group.push_back({hook_from, hook_to, true, {make_call("sim0/heater", "set_output")}});
        controller.set_transition_hooks(&hooks);
        if (site == Site::Before) {
            mode.on_before_mode_change(
                [this, &controller](automation::RuntimeMode prev, automation::RuntimeMode next, std::string&) {
                    RunHook(controller, prev, next);
                    return true;
                });
        } else {
            mode.on_mode_change([this, &controller](automation::RuntimeMode prev, automation::RuntimeMode next) {
                RunHook(controller, prev, next);
            });
        }
    }

    void RunHook(const control::SafeStateController& controller, automation::RuntimeMode prev,
                 automation::RuntimeMode next) {
        if (controller.entering_fault_on_this_thread()) {
            return;
        }
        const runtime::ModeTransitionHookConfig hook{hook_from, hook_to, true, {}};
        const auto call = make_call("sim0/heater", "set_output");
        hook_results.push_back(
            call_router->execute_call(runtime::mode_hook_request(hook, call, prev, next, mode), *provider_registry));
    }

    static control::CallRequest HookRequest(automation::RuntimeMode next) {
        return runtime::mode_hook_request(make_call("sim0/heater", "set_output"), next);
    }

    // The hook makes the call the rung makes, so the provider gets it once.
    void TriggerUnderRungAndExpectOneCall(control::SafeStateKind expected_kind) {
        auto controller = make_controller();
        Wire(*controller);
        EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));

        const auto result = controller->trigger("test");
        EXPECT_EQ(result.kind, expected_kind);
        EXPECT_TRUE(result.safe_state_achieved);
        EXPECT_TRUE(result.fault_ok);
        EXPECT_TRUE(hook_results.empty()) << "the FAULT entry ran the hook as well";
    }

    automation::ModeManager mode{automation::RuntimeMode::MANUAL};
    std::string hook_from = "*";
    std::string hook_to = "FAULT";
    runtime::ModeTransitionHooksConfig hooks;
    std::vector<control::CallResult> hook_results;
};

TEST_F(EstopFaultHookTest, RungNoneRunsTheFaultEntryHooks) {
    RegisterActuator();
    auto controller = make_controller();
    Wire(*controller);
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));

    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::None);
    EXPECT_TRUE(result.actions.empty());
    EXPECT_FALSE(result.safe_state_achieved) << "the ladder ran nothing";
    EXPECT_TRUE(result.fault_ok);
    EXPECT_EQ(mode.current_mode(), automation::RuntimeMode::FAULT);
    EXPECT_TRUE(controller->is_engaged());
    EXPECT_TRUE(result.failed_hook_calls.empty());
    EXPECT_TRUE(hook_results.empty()) << "the FAULT entry made the call a second time";
    EXPECT_FALSE(controller->entering_fault_on_this_thread()) << "the mark must not outlive the FAULT entry";
}

// #1195: in FAULT already, the entry fires no hooks, so the stop's own calls are
// the only ones. Each press makes them, whoever entered FAULT.
TEST_F(EstopFaultHookTest, EachStopMakesTheHookCallsInFaultToo) {
    RegisterActuator();
    auto controller = make_controller();
    Wire(*controller);
    std::string err;
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).Times(3).WillRepeatedly(Return(true));
    ASSERT_TRUE(mode.set_mode(automation::RuntimeMode::FAULT, err)) << err;
    ASSERT_EQ(hook_results.size(), 1u);

    EXPECT_TRUE(controller->trigger("first").failed_hook_calls.empty());
    EXPECT_TRUE(controller->trigger("second").failed_hook_calls.empty());
    EXPECT_EQ(hook_results.size(), 1u);
    EXPECT_EQ(mode.current_mode(), automation::RuntimeMode::FAULT);
}

// `from` is matched against the mode FAULT was entered from, on a second stop too.
TEST_F(EstopFaultHookTest, AHookToFaultIsMadeWhateverItsFrom) {
    RegisterActuator();
    hook_from = "IDLE";
    auto controller = make_controller();
    Wire(*controller);
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).Times(2).WillRepeatedly(Return(true));
    controller->trigger("in MANUAL");
    controller->trigger("in FAULT, from MANUAL");
}

// For leaving MANUAL to any mode: made for the change to FAULT the latch cut
// short, on each press until it is cleared. Not again for one that went through.
TEST_F(EstopFaultHookTest, AHookForLeavingAModeIsMadeWhereTheLatchCutItShort) {
    RegisterActuator();
    hook_from = "MANUAL";
    hook_to = "";
    auto controller = make_controller();
    Wire(*controller, Site::After);
    controller->hold("observed");  // StrictMock: no call() expected
    ASSERT_EQ(mode.current_mode(), automation::RuntimeMode::FAULT);

    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).Times(2).WillRepeatedly(Return(true));
    controller->trigger("latched since MANUAL");
    controller->trigger("again");
    ::testing::Mock::VerifyAndClearExpectations(mock_provider.get());

    ASSERT_EQ(controller->clear(), std::nullopt);
    controller->trigger("in FAULT, nothing cut short");  // no call() expected
}

// The hook went through on an earlier change to FAULT, which the hold did not cut short.
TEST_F(EstopFaultHookTest, AHookForLeavingAModeIsNotMadeForAChangeBeforeTheHold) {
    RegisterActuator();
    std::string err;
    for (const auto next :
         {automation::RuntimeMode::FAULT, automation::RuntimeMode::MANUAL, automation::RuntimeMode::IDLE}) {
        ASSERT_TRUE(mode.set_mode(next, err)) << err;
    }
    hook_from = "MANUAL";
    hook_to = "";
    auto controller = make_controller();
    Wire(*controller, Site::After);
    controller->hold("observed, in IDLE");
    controller->trigger("in FAULT, from IDLE");  // StrictMock: no call() expected
}

// FAULT is never entered from FAULT, so this one is for leaving it.
TEST_F(EstopFaultHookTest, AHookForLeavingFaultIsNeverMade) {
    RegisterActuator();
    hook_from = "FAULT";
    hook_to = "";
    auto controller = make_controller();
    Wire(*controller);
    std::ostringstream captured;
    std::streambuf* old = std::cerr.rdbuf(captured.rdbuf());
    controller->trigger("in MANUAL");  // StrictMock: no call() expected
    controller->trigger("in FAULT");
    std::cerr.rdbuf(old);
    EXPECT_THAT(captured.str(), HasSubstr("no -> FAULT hook matches FAULT"));
}

// The ladder leaves out a device held as lost, as its return re-asserts the
// declared safe state. Here none is declared, so the call has to be made now.
TEST_F(EstopFaultHookTest, ADeviceHeldAsLostStillGetsTheHookCall) {
    RegisterActuator();
    auto controller = make_controller();
    Wire(*controller);
    controller->set_unreachable_probe([](const std::string&) { return true; });
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));
    EXPECT_TRUE(controller->trigger("test").failed_hook_calls.empty());
}

// An exception out of a call is a call that failed: the next one is still made
// and FAULT is entered. Whether the provider got it is not known.
TEST_F(EstopFaultHookTest, AHookCallThatThrowsIsListedAndTheRestOfTheStopStillRuns) {
    RegisterActuator();
    auto controller = make_controller();
    Wire(*controller);
    hooks.before_transition[0].calls.assign(3, make_call("sim0/heater", "set_output"));
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _))
        .WillOnce(Throw(std::runtime_error("out of order")))
        .WillOnce(Throw(7))
        .WillOnce(Return(true));
    const auto result = controller->trigger("test");
    ASSERT_EQ(result.failed_hook_calls.size(), 2u);
    for (const auto& failed : result.failed_hook_calls) {
        EXPECT_EQ(failed.device_handle + "/" + failed.function, "sim0/heater/set_output");
        EXPECT_TRUE(failed.may_have_run);
    }
    EXPECT_EQ(result.failed_hook_calls[0].error, "Internal error during the call: out of order");
    EXPECT_TRUE(result.fault_ok);
    EXPECT_EQ(mode.current_mode(), automation::RuntimeMode::FAULT);
}

TEST_F(EstopFaultHookTest, ACallOfTheDeclaredSafeStateThatThrowsIsListedToo) {
    RegisterActuator();
    safety.safe_state.hooks.assign(2, make_call("sim0/heater", "set_output"));
    auto controller = make_controller();
    Wire(*controller);
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _))
        .WillOnce(Throw(std::runtime_error("out of order")))
        .WillOnce(Return(true));
    const auto result = controller->trigger("test");
    ASSERT_EQ(result.actions.size(), 2u);
    EXPECT_FALSE(result.actions[0].success);
    EXPECT_TRUE(result.actions[0].may_have_run);
    EXPECT_TRUE(result.actions[1].success);
    EXPECT_FALSE(result.safe_state_achieved);
    EXPECT_EQ(mode.current_mode(), automation::RuntimeMode::FAULT);
}

TEST_F(EstopFaultHookTest, AZeroThatThrowsIsListedToo) {
    RegisterActuator();
    safety.safe_state.zero_is_safe = true;
    auto controller = make_controller();
    Wire(*controller);
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Throw(std::runtime_error("no")));
    const auto result = controller->trigger("test");
    ASSERT_EQ(result.actions.size(), 1u);
    EXPECT_TRUE(result.actions[0].may_have_run);
    EXPECT_EQ(mode.current_mode(), automation::RuntimeMode::FAULT);
}

TEST_F(EstopFaultHookTest, ASaveThatThrowsDoesNotEndTheStop) {
    RegisterActuator();
    const auto data_dir = std::filesystem::path(::testing::TempDir()) / "anolis-1195-throws";
    std::filesystem::remove_all(data_dir);
    auto controller = make_controller();
    controller->attach_latch_store(std::make_unique<control::LatchStore>(
        data_dir, "cfg", [](const std::filesystem::path&, bool) -> bool { throw std::runtime_error("the disk"); }));
    Wire(*controller);
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));
    EXPECT_TRUE(controller->trigger("test").fault_ok);
    EXPECT_TRUE(controller->is_engaged());
    EXPECT_EQ(mode.current_mode(), automation::RuntimeMode::FAULT);
}

// A device that may be lost or not is called. The plan stays in charge, so the
// FAULT hook is not made after it.
TEST_F(EstopFaultHookTest, AnUnreachableProbeThatThrowsHalfwayLeavesThePlanInCharge) {
    RegisterActuator();
    safety.safe_state.hooks.assign(2, make_call("sim0/heater", "set_output"));
    auto controller = make_controller();
    Wire(*controller);
    int asked = 0;
    controller->set_unreachable_probe([&asked](const std::string&) -> bool {
        if (++asked == 2) {
            throw std::runtime_error("halfway");
        }
        return false;
    });
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).Times(2).WillRepeatedly(Return(true));
    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::Hooks);
    EXPECT_EQ(result.actions.size(), 2u);
    EXPECT_TRUE(result.safe_state_achieved);
    EXPECT_EQ(control::warning_for(result), std::nullopt);
    EXPECT_EQ(mode.current_mode(), automation::RuntimeMode::FAULT);
}

// Without a plan the FAULT hooks are what is left. A build with
// ANOLIS_CHECK_INVENTORY has a place for the plan to throw.
TEST_F(EstopFaultHookTest, AStopThatCannotWorkOutItsPlanMakesTheFaultHooks) {
    if (!registry::check::enabled()) {
        GTEST_SKIP() << "only a build with ANOLIS_CHECK_INVENTORY can make the plan throw";
    }
    RegisterActuator();
    safety.safe_state.hooks = {make_call("sim0/heater", "set_output")};
    auto controller = make_controller();
    Wire(*controller);
    controller->prepare_plan();
    safety.safe_state.hooks.push_back(make_call("sim0/heater", "set_output"));  // no longer the plan that is kept
    const auto previous = registry::check::set_difference_handler(
        [](const char*, const std::string&, const std::string&) { throw std::runtime_error("no plan"); });
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));
    const auto result = controller->trigger("test");
    registry::check::set_difference_handler(previous);
    EXPECT_EQ(result.kind, control::SafeStateKind::Hooks) << "what is declared";
    EXPECT_TRUE(result.actions.empty());
    EXPECT_FALSE(result.safe_state_achieved);
    EXPECT_THAT(control::warning_for(result).value_or(""), HasSubstr("could not be worked out"));
    EXPECT_EQ(mode.current_mode(), automation::RuntimeMode::FAULT);
}

TEST(EstopWarningTest, SaysWhatTheStopDidWithoutAPlan) {
    control::EstopResult result;
    EXPECT_THAT(control::warning_for(result).value_or(""),
                AllOf(HasSubstr("No software safe state is declared"),
                      HasSubstr("makes only the calls of the FAULT hooks"), Not(HasSubstr("called_later"))));
    result.called_later = {"sim0/pump0"};
    EXPECT_THAT(control::warning_for(result).value_or(""),
                HasSubstr("It makes those to the devices in called_later only after this reply"));
    result.called_later.clear();
    result.kind = control::SafeStateKind::Zero;
    EXPECT_EQ(control::warning_for(result), std::nullopt);
    result.no_plan = true;
    EXPECT_THAT(control::warning_for(result).value_or(""),
                AllOf(HasSubstr("could not be worked out"), Not(HasSubstr("is declared"))));
}

// The startup run and a re-assert report such a call too, and go on.
TEST_F(SafeStateTest, ACallThatThrowsAtStartupOrInAReassertIsReported) {
    RegisterActuator();
    safety.safe_state.hooks.assign(2, make_call("sim0/heater", "set_output"));
    auto controller = make_controller();
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _))
        .WillOnce(Throw(std::runtime_error("out of order")))
        .WillOnce(Return(true))
        .WillOnce(Throw(std::runtime_error("out of order")))
        .WillOnce(Return(true));
    controller->drive_safe_state();
    const auto startup = controller->startup_report();
    ASSERT_EQ(startup.failed_actions.size(), 1u);
    EXPECT_TRUE(startup.failed_actions[0].may_have_run);
    EXPECT_FALSE(startup.safe_state_achieved);
    const auto again = controller->reassert_for("sim0/heater");
    ASSERT_EQ(again.actions.size(), 2u);
    EXPECT_FALSE(again.actions[0].success);
    EXPECT_TRUE(again.actions[1].success);
}

TEST_F(EstopFaultHookTest, AFailedHookCallIsListedAndTheNextIsStillMade) {
    RegisterActuator();
    auto controller = make_controller();
    Wire(*controller);
    hooks.before_transition[0].calls.insert(hooks.before_transition[0].calls.begin(), make_call("sim0/gone", "off"));
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));

    const auto result = controller->trigger("test");
    ASSERT_EQ(result.failed_hook_calls.size(), 1u);
    EXPECT_EQ(result.failed_hook_calls[0].device_handle, "sim0/gone");
    EXPECT_EQ(result.failed_hook_calls[0].cause, control::FailureCause::Config);
    EXPECT_FALSE(result.failed_hook_calls[0].may_have_run);
    EXPECT_TRUE(result.actions.empty());
}

// #1196, with nothing declared: a call waits, the stop comes, makes the call of
// its hook, and is cleared. The call from before it is not sent.
TEST_F(EstopFaultHookTest, ACallFromBeforeTheStopIsRefusedAfterTheClearAndTheStopsHookIsSent) {
    RegisterActuator();
    auto controller = make_controller();
    Wire(*controller);
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));
    mock_provider->while_waiting_for_session = [&] {
        mock_provider->while_waiting_for_session = nullptr;
        const auto stop = controller->trigger("test");
        EXPECT_TRUE(stop.fault_ok);
        EXPECT_TRUE(stop.failed_hook_calls.empty());
        EXPECT_EQ(controller->clear(), std::nullopt);
    };

    control::CallRequest late;
    late.device_handle = "sim0/heater";
    late.function_name = "set_output";
    late.args["pwm"] = 1.0;
    const auto result = call_router->execute_call(late, *provider_registry);
    EXPECT_FALSE(result.success);
    EXPECT_FALSE(result.may_have_been_written);
    EXPECT_THAT(result.error_message, HasSubstr("from before a stop, or from while it held"));

    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));
    EXPECT_TRUE(call_router->execute_call(late, *provider_registry).success) << "made after the clear";
}

// Each stop counts, observed or not, and also one that finds the latch held.
TEST_F(SafeStateTest, EachStopIsCountedAndAClearIsNot) {
    auto controller = make_controller();
    EXPECT_EQ(controller->stops(), 0U);
    controller->trigger("test");
    EXPECT_EQ(controller->stops(), 1U);
    controller->trigger("again");
    controller->hold("observed while latched");
    EXPECT_EQ(controller->stops(), 3U);
    EXPECT_EQ(controller->clear(), std::nullopt);
    EXPECT_EQ(controller->stops(), 3U);
    controller->hold("observed");
    EXPECT_EQ(controller->stops(), 4U);
}

// A clear that was sent before a stop does not release it, however long it
// waited to be handled (#1196).
TEST_F(SafeStateTest, AClearSentBeforeAStopIsRefusedWhenItIsHandledAfterIt) {
    auto controller = make_controller();
    controller->trigger("first");
    const auto sent = controller->mark();
    controller->trigger("second");
    const auto refusal = controller->clear(sent);
    ASSERT_TRUE(refusal.has_value());
    EXPECT_THAT(*refusal, HasSubstr("a stop was engaged after this clear arrived"));
    EXPECT_TRUE(controller->is_engaged());
    EXPECT_EQ(controller->clear(controller->mark()), std::nullopt);
}

// A mark goes stale with the next stop, and with the clear of one that held.
TEST_F(SafeStateTest, AMarkIsStaleAfterAStopAndAfterTheClearOfOneThatHeld) {
    auto controller = make_controller();
    const auto free = controller->mark();
    EXPECT_FALSE(controller->is_stale(free));
    controller->trigger("test");
    EXPECT_TRUE(controller->is_stale(free));
    const auto held = controller->mark();
    EXPECT_FALSE(controller->is_stale(held)) << "that is for the latch to refuse";
    EXPECT_EQ(controller->clear(), std::nullopt);
    EXPECT_TRUE(controller->is_stale(free));
    EXPECT_TRUE(controller->is_stale(held));
    EXPECT_FALSE(controller->is_stale(controller->mark()));
}

// Whoever reads a stop's count and then finds the latch free knows that the stop
// has been cleared. Counted before the latch is set, a call that arrives in
// between would hold the new count, find no latch, and pass after the clear.
TEST_F(SafeStateTest, AStopIsCountedOnlyOnceTheLatchHolds) {
    auto controller = make_controller();
    std::atomic<std::uint64_t> clearing{0};  // the last stop whose clear has begun
    std::atomic<bool> done{false};
    std::uint64_t too_early = 0;
    std::thread reader([&] {
        while (!done) {
            const auto counted = controller->stops();
            const bool engaged = controller->is_engaged();
            if (!engaged && clearing < counted) {
                ++too_early;
            }
        }
    });
    for (std::uint64_t stop = 1; stop <= 20000; ++stop) {
        if (stop % 2 == 0) {
            controller->trigger("test");
        } else {
            controller->hold("test");
        }
        clearing = stop;
        controller->clear();
    }
    done = true;
    reader.join();
    EXPECT_EQ(too_early, 0U);
}

TEST_F(EstopFaultHookTest, RungHooksMakesACallTheHookMakesTooOnce) {
    RegisterActuator();
    safety.safe_state.hooks.push_back(make_call("sim0/heater", "set_output"));
    TriggerUnderRungAndExpectOneCall(control::SafeStateKind::Hooks);
}

TEST_F(EstopFaultHookTest, RungSetpointsMakesACallTheHookMakesTooOnce) {
    RegisterActuator();
    safety.safe_state.setpoints.push_back(make_call("sim0/heater", "set_output"));
    TriggerUnderRungAndExpectOneCall(control::SafeStateKind::Setpoints);
}

// A declared plan that drives no actuating output leaves those actuators as
// they were, as rung none does, so the e-stop's FAULT entry runs the hooks
// (#251). Here the only setpoint cannot dispatch and there is no zero.
TEST_F(EstopFaultHookTest, APlanThatDrivesNoOutputRunsTheFaultEntryHooks) {
    RegisterActuator(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE, 0.0);
    auto setpoint = make_call("sim0/heater", "set_output");
    setpoint.args["pwm"] = automation::ParameterValue{-5.0};
    safety.safe_state.setpoints.push_back(setpoint);
    auto controller = make_controller();
    Wire(*controller);
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));

    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::Setpoints);
    EXPECT_FALSE(result.safe_state_achieved);
    EXPECT_TRUE(result.failed_hook_calls.empty());
}

TEST_F(EstopFaultHookTest, RungZeroMakesACallTheHookMakesTooOnce) {
    RegisterActuator();
    safety.safe_state.zero_is_safe = true;
    TriggerUnderRungAndExpectOneCall(control::SafeStateKind::Zero);
}

// Only the stop's own calls pass. A later entry into FAULT while the latch is
// still engaged has its hooks refused.
TEST_F(EstopFaultHookTest, LaterFaultEntryWhileLatchedStillRefusesHooks) {
    RegisterActuator();
    auto controller = make_controller();
    Wire(*controller);
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));

    controller->trigger("test");
    std::string err;
    ASSERT_TRUE(mode.set_mode(automation::RuntimeMode::MANUAL, err)) << err;
    ASSERT_TRUE(mode.set_mode(automation::RuntimeMode::FAULT, err)) << err;

    ASSERT_EQ(hook_results.size(), 2u);  // FAULT->MANUAL, MANUAL->FAULT
    EXPECT_FALSE(hook_results[1].success);
    EXPECT_THAT(hook_results[1].error_message, HasSubstr("Actuation latched by e-stop"));
}

// No e-stop: an ordinary entry into FAULT runs the hook, as it always has.
TEST_F(EstopFaultHookTest, OrdinaryFaultEntryRunsTheHooks) {
    RegisterActuator();
    auto controller = make_controller();
    Wire(*controller);
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));

    std::string err;
    ASSERT_TRUE(mode.set_mode(automation::RuntimeMode::FAULT, err)) << err;
    ASSERT_EQ(hook_results.size(), 1u);
    EXPECT_TRUE(hook_results[0].success) << hook_results[0].error_message;
}

// The stop's own calls are the only hook calls that pass. A tagged call from
// another thread during its FAULT entry is refused by the latch.
TEST_F(EstopFaultHookTest, TaggedCallFromAnotherThreadDuringTheStopIsRefused) {
    RegisterActuator();
    auto controller = make_controller();
    call_router->set_mode_manager(&mode, "BLOCK");
    call_router->set_actuation_latch(controller.get());
    controller->set_mode_manager(&mode);
    control::CallResult other;
    mode.on_before_mode_change([&](automation::RuntimeMode, automation::RuntimeMode next, std::string&) {
        std::thread thread([&] { other = call_router->execute_call(HookRequest(next), *provider_registry); });
        thread.join();
        return true;
    });
    // StrictMock: no call() expected -- the other thread's call must not land.

    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::None);
    EXPECT_FALSE(other.success);
    EXPECT_THAT(other.error_message, HasSubstr("Actuation latched by e-stop"));
}

// A hook that throws something set_mode does not catch unwinds out of
// trigger(). The mark must go with it, or the hooks of a later transition on this
// thread would not run.
TEST_F(EstopFaultHookTest, HookThrowingNonStdExceptionStillWithdrawsTheMark) {
    RegisterActuator();
    auto controller = make_controller();
    call_router->set_mode_manager(&mode, "BLOCK");
    call_router->set_actuation_latch(controller.get());
    controller->set_mode_manager(&mode);
    mode.on_before_mode_change([](automation::RuntimeMode, automation::RuntimeMode, std::string&) -> bool {
        throw 42;  // not a std::exception, so set_mode does not catch it
    });

    EXPECT_ANY_THROW(controller->trigger("test"));
    EXPECT_TRUE(controller->is_engaged());
    EXPECT_FALSE(controller->entering_fault_on_this_thread());
    const auto later = call_router->execute_call(HookRequest(automation::RuntimeMode::FAULT), *provider_registry);
    EXPECT_FALSE(later.success);
    EXPECT_THAT(later.error_message, HasSubstr("Actuation latched by e-stop"));
}

TEST_F(EstopFaultHookTest, RungNoneRunsAfterTransitionFaultHooks) {
    RegisterActuator();
    auto controller = make_controller();
    Wire(*controller, Site::After);
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));

    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::None);
    EXPECT_FALSE(result.safe_state_achieved);
    EXPECT_TRUE(hook_results.empty()) << "the FAULT entry made the call a second time";
}

// Pressed in IDLE. The stop's own calls pass the IDLE gate, as its ladder's do.
TEST_F(EstopFaultHookTest, PressedInIdleRunsTheHooksOfBothSites) {
    RegisterActuator();
    std::string err;
    ASSERT_TRUE(mode.set_mode(automation::RuntimeMode::IDLE, err)) << err;
    auto controller = make_controller();
    Wire(*controller, Site::Before);
    hooks.after_transition = hooks.before_transition;
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).Times(2).WillRepeatedly(Return(true));

    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::None);
    EXPECT_TRUE(result.failed_hook_calls.empty());
    EXPECT_EQ(mode.current_mode(), automation::RuntimeMode::FAULT);
}

// #1207: without a stop, that before_transition hook passes the IDLE gate too.
TEST_F(EstopFaultHookTest, AnOrdinaryFaultEntryFromIdleMakesItsBeforeHook) {
    RegisterActuator();
    std::string err;
    ASSERT_TRUE(mode.set_mode(automation::RuntimeMode::IDLE, err)) << err;
    auto controller = make_controller();
    Wire(*controller, Site::Before);
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));

    ASSERT_TRUE(mode.set_mode(automation::RuntimeMode::FAULT, err)) << err;
    ASSERT_EQ(hook_results.size(), 1u);
    EXPECT_TRUE(hook_results[0].success) << hook_results[0].error_message;
}

// One for leaving IDLE to any mode may switch an output on, and stays refused.
TEST_F(EstopFaultHookTest, AnOrdinaryFaultEntryFromIdleHasItsLeavingHookRefused) {
    RegisterActuator();
    hook_from = "IDLE";
    hook_to = "";
    std::string err;
    ASSERT_TRUE(mode.set_mode(automation::RuntimeMode::IDLE, err)) << err;
    auto controller = make_controller();
    Wire(*controller, Site::Before);
    // StrictMock: no call() expected.

    ASSERT_TRUE(mode.set_mode(automation::RuntimeMode::FAULT, err)) << err;
    ASSERT_EQ(hook_results.size(), 1u);
    EXPECT_FALSE(hook_results[0].success);
    EXPECT_THAT(hook_results[0].error_message, HasSubstr("blocked in IDLE mode"));
}

// #1207: FAULT is left for MANUAL and then IDLE while its after-hooks still run.
// The gate reads IDLE then, whatever the mode the change came from.
TEST_F(EstopFaultHookTest, AFaultHookIsMadeWhenIdleIsEnteredBeforeIt) {
    RegisterActuator();
    std::string err;
    mode.on_mode_change([&](automation::RuntimeMode, automation::RuntimeMode next) {
        if (next == automation::RuntimeMode::FAULT) {
            ASSERT_TRUE(mode.set_mode(automation::RuntimeMode::MANUAL, err)) << err;
            ASSERT_TRUE(mode.set_mode(automation::RuntimeMode::IDLE, err)) << err;
            hook_results.clear();  // of those two changes
        }
    });
    auto controller = make_controller();
    Wire(*controller, Site::After);
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).Times(2).WillRepeatedly(Return(true));

    ASSERT_TRUE(mode.set_mode(automation::RuntimeMode::FAULT, err)) << err;
    EXPECT_EQ(mode.current_mode(), automation::RuntimeMode::IDLE);
    ASSERT_EQ(hook_results.size(), 1u);
    EXPECT_TRUE(hook_results[0].success) << hook_results[0].error_message;
}

// The per-output plan on an inventory shaped like provider-sim's (#640): two
// relays whose only argument is a bool, a motor whose index starts at 1, and a
// temperature setpoint whose zero is in range. Every function is ACTUATE.
class SafeStateInventoryTest : public SafeStateTest {
protected:
    void SetUp() override {
        SafeStateTest::SetUp();
        EXPECT_CALL(*mock_provider, list_devices(_)).WillOnce(Invoke([](std::vector<Device>& devices) {
            for (const char* id : {"relay0", "motor0", "temp0"}) {
                Device dev;
                dev.set_device_id(id);
                devices.push_back(dev);
            }
            return true;
        }));
        EXPECT_CALL(*mock_provider, describe_device(_, _))
            .WillRepeatedly(Invoke([](const std::string& id, DescribeDeviceResponse& response) {
                using anolis::deviceprovider::v1::VALUE_TYPE_BOOL;
                using anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE;
                using anolis::deviceprovider::v1::VALUE_TYPE_INT64;
                response.mutable_device()->set_device_id(id);
                auto* caps = response.mutable_capabilities();
                uint32_t next_id = 1;
                const auto add_function = [&](const char* name) {
                    auto* fn = caps->add_functions();
                    fn->set_name(name);
                    fn->set_function_id(next_id++);
                    fn->mutable_policy()->set_category(
                        anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_ACTUATE);
                    return fn;
                };
                const auto add_arg = [](anolis::deviceprovider::v1::FunctionSpec* fn, const char* name,
                                        anolis::deviceprovider::v1::ValueType type) {
                    auto* arg = fn->add_args();
                    arg->set_name(name);
                    arg->set_type(type);
                    arg->set_required(true);
                    return arg;
                };
                if (id == "relay0") {
                    add_arg(add_function("set_relay_ch1"), "enabled", VALUE_TYPE_BOOL);
                    add_arg(add_function("set_relay_ch2"), "enabled", VALUE_TYPE_BOOL);
                } else if (id == "motor0") {
                    auto* fn = add_function("set_motor_duty");
                    auto* index = add_arg(fn, "motor_index", VALUE_TYPE_INT64);
                    index->set_min_int64(1);
                    index->set_max_int64(2);
                    auto* duty = add_arg(fn, "duty", VALUE_TYPE_DOUBLE);
                    duty->set_min_double(0.0);
                    duty->set_max_double(1.0);
                } else {
                    auto* value = add_arg(add_function("set_setpoint"), "value", VALUE_TYPE_DOUBLE);
                    value->set_min_double(-50.0);
                    value->set_max_double(400.0);
                    // A CONFIG function: not an output the plan drives.
                    auto* units = add_function("set_units");
                    units->mutable_policy()->set_category(
                        anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_CONFIG);
                    add_arg(units, "units", anolis::deviceprovider::v1::VALUE_TYPE_STRING);
                    add_function("read_id")->mutable_policy()->set_category(
                        anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_READ);
                }
                return true;
            }));
        registry->discover_provider("sim0", *mock_provider);
    }

    static runtime::ModeTransitionCallConfig relay(const char* function) {
        runtime::ModeTransitionCallConfig call;
        call.device_handle = "sim0/relay0";
        call.function_name = function;
        call.args["enabled"] = automation::ParameterValue{false};
        return call;
    }

    static runtime::ModeTransitionCallConfig motor(double duty, int64_t index = 1) {
        runtime::ModeTransitionCallConfig call;
        call.device_handle = "sim0/motor0";
        call.function_name = "set_motor_duty";
        call.args["motor_index"] = automation::ParameterValue{index};
        call.args["duty"] = automation::ParameterValue{duty};
        return call;
    }

    static runtime::ModeTransitionCallConfig temp(double value) {
        runtime::ModeTransitionCallConfig call;
        call.device_handle = "sim0/temp0";
        call.function_name = "set_setpoint";
        call.args["value"] = automation::ParameterValue{value};
        return call;
    }

    // "<device>/<function>" of each action, and whether it succeeded.
    static std::vector<std::string> outcomes(const control::EstopResult& result) {
        std::vector<std::string> out;
        for (const auto& action : result.actions) {
            out.push_back(action.device_handle + "/" + action.function + (action.success ? " ok" : " FAIL"));
        }
        return out;
    }
};

// Setpoints for both relays, a stale motor setpoint (duty below 0), none for
// the temperature, and zero_is_safe. The relays get their setpoints, the
// temperature its zero, and the motor nothing: its setpoint does not dispatch
// and neither does its zero (motor_index 0 is below 1).
TEST_F(SafeStateInventoryTest, MixedPlanDrivesEachOutputItCan) {
    safety.safe_state.setpoints = {relay("set_relay_ch1"), relay("set_relay_ch2"), motor(-5.0)};
    safety.safe_state.zero_is_safe = true;
    auto controller = make_controller();

    const auto cap = controller->capability();
    EXPECT_EQ(cap.software_safe_state, control::SafeStateKind::Mixed);
    EXPECT_EQ(cap.uncovered_functions, std::vector<std::string>{"sim0/motor0/set_motor_duty"});

    EXPECT_CALL(*mock_provider, call("relay0", _, "set_relay_ch1", _, _)).WillOnce(Return(true));
    EXPECT_CALL(*mock_provider, call("relay0", _, "set_relay_ch2", _, _)).WillOnce(Return(true));
    EXPECT_CALL(*mock_provider,
                call("temp0", _, "set_setpoint",
                     Truly([](const ValueMap& args) { return args.at("value").double_value() == 0.0; }), _))
        .WillOnce(Return(true));
    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::Mixed);
    EXPECT_THAT(outcomes(result),
                UnorderedElementsAre("sim0/relay0/set_relay_ch1 ok", "sim0/relay0/set_relay_ch2 ok",
                                     "sim0/temp0/set_setpoint ok", "sim0/motor0/set_motor_duty FAIL"));
    for (const auto& action : result.actions) {
        if (!action.success) {
            EXPECT_EQ(action.cause, control::FailureCause::Config);
            EXPECT_THAT(action.error, HasSubstr("Argument 'duty': Value -5 below minimum 0"));
            EXPECT_THAT(action.error, HasSubstr("Argument 'motor_index': Value 0 below minimum 1"));
        }
    }
    EXPECT_FALSE(result.safe_state_achieved);
}

// The same setpoints without zero_is_safe: the relays are still driven. The
// motor and the temperature are reported not driven, without a call.
TEST_F(SafeStateInventoryTest, WithoutZeroTheSetpointsThatDispatchAreStillDriven) {
    safety.safe_state.setpoints = {relay("set_relay_ch1"), relay("set_relay_ch2"), motor(-5.0)};
    auto controller = make_controller();

    const auto cap = controller->capability();
    EXPECT_EQ(cap.software_safe_state, control::SafeStateKind::Setpoints);
    EXPECT_THAT(cap.uncovered_functions, UnorderedElementsAre("sim0/motor0/set_motor_duty", "sim0/temp0/set_setpoint"));

    EXPECT_CALL(*mock_provider, call("relay0", _, "set_relay_ch1", _, _)).WillOnce(Return(true));
    EXPECT_CALL(*mock_provider, call("relay0", _, "set_relay_ch2", _, _)).WillOnce(Return(true));
    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::Setpoints);
    EXPECT_THAT(outcomes(result),
                UnorderedElementsAre("sim0/relay0/set_relay_ch1 ok", "sim0/relay0/set_relay_ch2 ok",
                                     "sim0/motor0/set_motor_duty FAIL", "sim0/temp0/set_setpoint FAIL"));
    EXPECT_FALSE(result.safe_state_achieved);
}

// zero_is_safe alone: a bool argument has no zero, so the relays are reported
// not driven; the motor's zero is out of range; only the temperature is
// zeroed. A uniform plan keeps the kind `zero`.
TEST_F(SafeStateInventoryTest, ZeroAloneReportsTheOutputsItCannotZero) {
    safety.safe_state.zero_is_safe = true;
    auto controller = make_controller();

    EXPECT_CALL(*mock_provider, call("temp0", _, "set_setpoint", _, _)).WillOnce(Return(true));
    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::Zero);
    EXPECT_THAT(outcomes(result),
                UnorderedElementsAre("sim0/relay0/set_relay_ch1 FAIL", "sim0/relay0/set_relay_ch2 FAIL",
                                     "sim0/motor0/set_motor_duty FAIL", "sim0/temp0/set_setpoint ok"));
    for (const auto& action : result.actions) {
        if (action.function.starts_with("set_relay")) {
            EXPECT_THAT(action.error, HasSubstr("cannot zero required non-numeric argument 'enabled'"));
        }
    }
}

// One setpoint per motor index, as the e2e configs declare them: motor 1's is
// good, motor 2's duty is out of range. Motor 1 is driven; motor 2's setpoint
// is not sent and is reported not driven, with or without zero_is_safe (a
// sibling setpoint drives the function, so its zero is not used). The stop is
// not achieved.
TEST_F(SafeStateInventoryTest, ABadSetpointForOneIndexIsReportedWhileAnotherIndexIsDriven) {
    safety.safe_state.setpoints = {relay("set_relay_ch1"), relay("set_relay_ch2"), motor(0.0, 1), motor(-5.0, 2),
                                   temp(20.0)};
    EXPECT_CALL(*mock_provider, call("relay0", _, "set_relay_ch1", _, _)).Times(2).WillRepeatedly(Return(true));
    EXPECT_CALL(*mock_provider, call("relay0", _, "set_relay_ch2", _, _)).Times(2).WillRepeatedly(Return(true));
    EXPECT_CALL(*mock_provider,
                call("motor0", _, "set_motor_duty",
                     Truly([](const ValueMap& args) { return args.at("motor_index").int64_value() == 1; }), _))
        .Times(2)
        .WillRepeatedly(Return(true));
    EXPECT_CALL(*mock_provider, call("temp0", _, "set_setpoint", _, _)).Times(2).WillRepeatedly(Return(true));
    for (const bool zero_is_safe : {false, true}) {
        SCOPED_TRACE(zero_is_safe ? "zero_is_safe" : "no zero");
        safety.safe_state.zero_is_safe = zero_is_safe;
        auto controller = make_controller();

        const auto result = controller->trigger("test");
        EXPECT_EQ(result.kind, control::SafeStateKind::Setpoints);
        EXPECT_THAT(outcomes(result),
                    UnorderedElementsAre("sim0/relay0/set_relay_ch1 ok", "sim0/relay0/set_relay_ch2 ok",
                                         "sim0/motor0/set_motor_duty ok", "sim0/temp0/set_setpoint ok",
                                         "sim0/motor0/set_motor_duty FAIL"));
        for (const auto& action : result.actions) {
            if (!action.success) {
                EXPECT_EQ(action.cause, control::FailureCause::Config);
                EXPECT_EQ(action.error, "setpoint: Argument 'duty': Value -5 below minimum 0");
            }
        }
        EXPECT_FALSE(result.safe_state_achieved);
    }
}

// A setpoint for a CONFIG function is sent, but it drives no output, so it
// does not make the kind `mixed`: every output that is driven gets its zero.
TEST_F(SafeStateInventoryTest, ASetpointForANonActuatingFunctionDoesNotMakeThePlanMixed) {
    runtime::ModeTransitionCallConfig units;
    units.device_handle = "sim0/temp0";
    units.function_name = "set_units";
    units.args["units"] = automation::ParameterValue{std::string("C")};
    safety.safe_state.setpoints = {units};
    safety.safe_state.zero_is_safe = true;
    auto controller = make_controller();

    EXPECT_EQ(controller->capability().software_safe_state, control::SafeStateKind::Zero);
    EXPECT_CALL(*mock_provider, call("temp0", _, "set_units", _, _)).WillOnce(Return(true));
    EXPECT_CALL(*mock_provider, call("temp0", _, "set_setpoint", _, _)).WillOnce(Return(true));
    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::Zero);
    EXPECT_THAT(
        outcomes(result),
        UnorderedElementsAre("sim0/temp0/set_units ok", "sim0/temp0/set_setpoint ok", "sim0/relay0/set_relay_ch1 FAIL",
                             "sim0/relay0/set_relay_ch2 FAIL", "sim0/motor0/set_motor_duty FAIL"));
}

// #1198: calls to several devices, in the order the provider gets them.
class EstopHookOrderTest : public SafeStateInventoryTest {
protected:
    void Prepare(std::vector<runtime::ModeTransitionCallConfig> hook_calls) {
        hooks.before_transition.push_back({"", "FAULT", true, std::move(hook_calls)});
        controller = make_controller();
        controller->set_mode_manager(&mode);
        controller->set_transition_hooks(&hooks);
        controller->set_unreachable_probe(
            [this](const std::string& handle) { return probe ? probe(handle) : handle == lost; });
        EXPECT_CALL(*mock_provider, last_status_code())
            .WillRepeatedly(Return(anolis::deviceprovider::v1::Status_Code_CODE_INTERNAL));
        EXPECT_CALL(*mock_provider, last_error()).WillRepeatedly(Return("no"));
        EXPECT_CALL(*mock_provider, call(_, _, _, _, _))
            .WillRepeatedly(
                [this](const std::string& device, uint32_t, const std::string& function, const auto&, auto&) {
                    got.push_back(device + "/" + function);
                    return !fails || !fails(got);
                });
    }

    std::vector<std::string> Press(std::vector<runtime::ModeTransitionCallConfig> hook_calls) {
        Prepare(std::move(hook_calls));
        result = controller->trigger("test");
        return got;
    }

    automation::ModeManager mode{automation::RuntimeMode::MANUAL};
    runtime::ModeTransitionHooksConfig hooks;
    std::unique_ptr<control::SafeStateController> controller;
    std::string lost;
    std::function<bool(const std::string&)> probe;
    std::function<bool(const std::vector<std::string>&)> fails;
    std::vector<std::string> got;
    control::EstopResult result;
};

// A stop whose first call does not end until it is let go.
class EstopThatWaitsTest : public SafeStateInventoryTest {
protected:
    void SetUp() override {
        SafeStateInventoryTest::SetUp();
        safety.safe_state.hooks = {relay("set_relay_ch1"), motor(0.0)};
        controller = make_controller();
        controller->set_mode_manager(&mode);
        EXPECT_CALL(*mock_provider, call(_, _, _, _, _))
            .WillRepeatedly([this](const std::string& device, uint32_t, const std::string&, const auto&, auto&) {
                std::unique_lock<std::mutex> lock(mutex);
                got.push_back(device);
                changed.notify_all();
                changed.wait(lock, [this] { return let_go; });
                return device != fails_for;
            });
    }

    std::future<control::EstopResult> press(const std::string& reason = "test") {
        const auto before = controller->stops();
        auto stop = std::async(std::launch::async, [this, reason] { return controller->trigger(reason); });
        EXPECT_TRUE(soon([&] { return controller->stops() > before; })) << "the stop was not counted at once";
        return stop;
    }

    void wait_for_the_first_call() {
        std::unique_lock<std::mutex> lock(mutex);
        EXPECT_TRUE(changed.wait_for(lock, std::chrono::seconds(5), [this] { return !got.empty(); }));
    }

    void go_on() {
        std::lock_guard<std::mutex> lock(mutex);
        let_go = true;
        changed.notify_all();
    }

    static bool soon(const std::function<bool()>& holds) {
        for (int i = 0; i < 300 && !holds(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return holds();
    }

    // Whether `step` returns while the call waits. If not, the call is let go, so that the test ends.
    bool returns_meanwhile(const std::function<void()>& step) {
        auto done = std::async(std::launch::async, step);
        const bool returned = done.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
        if (!returned) {
            go_on();
        }
        done.get();
        return returned;
    }

    static bool is_running(const std::future<control::EstopResult>& stop) {
        return stop.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout;
    }

    automation::ModeManager mode{automation::RuntimeMode::MANUAL};
    std::unique_ptr<control::SafeStateController> controller;
    std::mutex mutex;
    std::condition_variable changed;
    bool let_go = false;
    std::vector<std::string> got;
    std::string fails_for;  // the device whose calls fail
};

TEST_F(EstopThatWaitsTest, TheStatusIsReadWhileAStopMakesItsCalls) {
    auto stop = press();
    wait_for_the_first_call();
    control::EstopCapability status;
    EXPECT_TRUE(returns_meanwhile([&] {
        status = controller->capability();
        (void)controller->startup_report();
    }));
    EXPECT_TRUE(is_running(stop)) << "control";
    EXPECT_TRUE(status.latched);
    EXPECT_TRUE(status.latched_at_epoch_ms.has_value());
    go_on();
    stop.get();
}

// It runs on the main loop, which also watches the providers.
TEST_F(EstopThatWaitsTest, AHoldCountsAndEntersFaultWhileAStopMakesItsCalls) {
    auto stop = press();
    wait_for_the_first_call();
    EXPECT_TRUE(returns_meanwhile([&] { controller->hold("observed"); }));
    EXPECT_TRUE(is_running(stop)) << "control";
    EXPECT_EQ(controller->stops(), 2u);
    EXPECT_EQ(mode.current_mode(), automation::RuntimeMode::FAULT);
    go_on();
    EXPECT_TRUE(stop.get().safe_state_achieved);
}

TEST_F(EstopThatWaitsTest, TwoStopsDoNotMixTheirCalls) {
    auto first = press();
    wait_for_the_first_call();
    auto second = press();
    EXPECT_TRUE(is_running(first) && is_running(second)) << "control";
    go_on();
    first.get();
    second.get();
    EXPECT_EQ(got, (std::vector<std::string>{"relay0", "motor0", "relay0", "motor0"}));
}

// The latch on disk ends as the newest press's, as the status shows it. Between two
// turns it is that of the press before, which latches a restart as well.
TEST_F(EstopThatWaitsTest, WaitingStopsSaveTheLatchInTheOrderTheyCame) {
    const auto dir = std::filesystem::path(::testing::TempDir()) / "anolis-1197-waiting-stops";
    std::filesystem::remove_all(dir);
    std::atomic<int> failures{0};
    controller->attach_latch_store(std::make_unique<control::LatchStore>(
        dir, "cfg", [&](const std::filesystem::path&, bool) { return failures.exchange(0) == 0; }));
    controller->start_latch_writer();
    const auto on_disk = [&] { return control::LatchStore(dir, "cfg").load(); };
    for (int round = 0; round < 10; ++round) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            let_go = false;
            got.clear();
        }
        std::vector<std::future<control::EstopResult>> stops;
        stops.push_back(press("press 0"));
        wait_for_the_first_call();
        for (int i = 1; i < 5; ++i) {
            stops.push_back(press("press " + std::to_string(i)));
        }
        EXPECT_THAT(on_disk().detail, HasSubstr("press 0")) << "what a crash now would leave";
        // One of those that wait cannot save. Later ones do so all the same.
        failures = round % 2;
        go_on();
        for (auto& stop : stops) {
            stop.get();
        }
        const auto file = on_disk();
        EXPECT_THAT(file.detail, HasSubstr("press 4"));
        EXPECT_EQ(file.latched_at_epoch_ms, controller->capability().latched_at_epoch_ms);
        EXPECT_EQ(controller->clear(), std::nullopt);
    }
    controller.reset();
}

// Not only for the one that makes its calls now. Many clears wait, as any of them
// could be first when that one ends.
TEST_F(EstopThatWaitsTest, AClearWaitsForEveryStopThatHasCome) {
    for (int round = 0; round < 10; ++round) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            let_go = false;
            got.clear();
        }
        auto first = press();
        wait_for_the_first_call();
        auto second = press();
        std::vector<std::future<std::size_t>> clears;
        for (int i = 0; i < 8; ++i) {
            clears.push_back(std::async(std::launch::async, [this, asked = controller->mark()] {
                EXPECT_EQ(controller->clear(asked), std::nullopt);
                std::lock_guard<std::mutex> lock(mutex);
                return got.size();
            }));
        }
        EXPECT_EQ(clears.front().wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);
        EXPECT_TRUE(controller->is_engaged());
        go_on();
        for (auto& clear : clears) {
            EXPECT_EQ(clear.get(), 4u) << "a clear came between two stops";
        }
        first.get();
        second.get();
        EXPECT_FALSE(controller->is_engaged());
    }
}

// A clear that waits is outdated by a stop that comes meanwhile.
TEST_F(EstopThatWaitsTest, AClearThatWaitsDoesNotReleaseAStopThatComesMeanwhile) {
    auto first = press();
    wait_for_the_first_call();
    auto clear =
        std::async(std::launch::async, [this, asked = controller->mark()] { return controller->clear(asked); });
    EXPECT_TRUE(returns_meanwhile([&] { controller->hold("observed"); }));
    go_on();
    first.get();
    EXPECT_THAT(clear.get().value_or(""), HasSubstr("a stop was engaged after this clear arrived"));
    EXPECT_TRUE(controller->is_engaged());
}

// The calls of an observed stop (#1197). Its scope is one of the two devices the safe
// state drives, sim0/motor0 unless the test says otherwise.
class ObservedStopCallsTest : public EstopThatWaitsTest {
protected:
    using State = control::BackgroundCalls::State;
    using Calls = std::vector<std::string>;

    void SetUp() override {
        EstopThatWaitsTest::SetUp();
        EXPECT_CALL(*mock_provider, last_status_code())
            .WillRepeatedly(Return(anolis::deviceprovider::v1::Status_Code_CODE_INTERNAL));
        EXPECT_CALL(*mock_provider, last_error()).WillRepeatedly(Return("no"));
        controller->start_background_calls([this](const std::string& device) { return device == scope; },
                                           [this] { return in_force_probe ? in_force_probe() : in_force.load(); });
    }

    Calls calls() {
        std::lock_guard<std::mutex> lock(mutex);
        return got;
    }

    control::BackgroundCalls report() { return controller->capability().background_calls.value_or(none); }

    bool ends_as(State state) {
        return soon([&] { return report().state == state && !report().of.empty(); });
    }

    // A clear waits for every call that is due, so this shows that there is none left.
    void clear() { EXPECT_EQ(controller->clear(), std::nullopt); }

    const control::BackgroundCalls none{};
    std::string scope = "sim0/motor0";
    std::atomic<bool> in_force{true};
    std::function<bool()> in_force_probe;
};

TEST_F(ObservedStopCallsTest, TheHoldDoesNotWaitAndTheScopeOfAStopInForceIsLeftOut) {
    EXPECT_TRUE(returns_meanwhile([&] { controller->hold("observed"); }));
    EXPECT_EQ(mode.current_mode(), automation::RuntimeMode::FAULT);
    wait_for_the_first_call();
    EXPECT_EQ(report().state, State::Running);
    go_on();
    ASSERT_TRUE(ends_as(State::Done));
    EXPECT_EQ(report().of, "observed_stop");
    EXPECT_GT(report().started_epoch_ms, 0);
    EXPECT_THAT(report().skipped_devices, ElementsAre("sim0/motor0"));
    EXPECT_THAT(report().failed_actions, IsEmpty());
    clear();
    EXPECT_EQ(calls(), (Calls{"relay0"}));
}

TEST_F(ObservedStopCallsTest, TheScopeComesLastWhileTheStatusIsUnknown) {
    scope = "sim0/relay0";
    in_force = false;
    go_on();
    controller->hold("unknown");
    ASSERT_TRUE(ends_as(State::Done));
    EXPECT_EQ(calls(), (Calls{"motor0", "relay0"})) << "the safe state has the relay first";
    EXPECT_THAT(report().skipped_devices, IsEmpty());
}

TEST_F(ObservedStopCallsTest, TheScopeIsLeftOutOnceTheStatusReadsInForce) {
    in_force = false;
    controller->hold("unknown");
    wait_for_the_first_call();
    in_force = true;
    go_on();
    ASSERT_TRUE(ends_as(State::Done));
    EXPECT_EQ(calls(), (Calls{"relay0"}));
    EXPECT_THAT(report().skipped_devices, ElementsAre("sim0/motor0"));
}

TEST_F(ObservedStopCallsTest, ADeviceGetsItsCallsOnceUntilTheClear) {
    fails_for = "relay0";
    go_on();
    controller->hold("in force");
    ASSERT_TRUE(ends_as(State::Done));
    controller->hold("in force again");
    in_force = false;
    controller->hold("unknown");
    ASSERT_TRUE(soon([&] { return calls().size() == 2; })) << "the scope is due now";
    controller->hold("unknown again");
    in_force = true;
    controller->hold("in force");
    ASSERT_TRUE(ends_as(State::Done));
    ASSERT_EQ(report().failed_actions.size(), 1u) << "what failed before is still so";
    EXPECT_EQ(report().failed_actions[0].device_handle, "sim0/relay0");
    clear();
    EXPECT_EQ(calls(), (Calls{"relay0", "motor0"}));

    let_go = false;
    controller->hold("the next stop");
    EXPECT_EQ(report().state, State::Running) << "the status shows the latch with the calls of the stop before";
    EXPECT_THAT(report().failed_actions, IsEmpty());
    go_on();
    ASSERT_TRUE(ends_as(State::Done));
    clear();
    EXPECT_EQ(calls(), (Calls{"relay0", "motor0", "relay0"}));
}

TEST_F(ObservedStopCallsTest, APressTakesTheRestOver) {
    in_force = false;
    controller->hold("unknown");
    wait_for_the_first_call();
    controller->hold("the status has changed");  // which makes more calls due
    auto stop = press();
    EXPECT_TRUE(is_running(stop)) << "control";
    go_on();
    EXPECT_TRUE(stop.get().safe_state_achieved);
    EXPECT_EQ(calls(), (Calls{"relay0", "relay0", "motor0"}));
    EXPECT_EQ(report().state, State::TakenOver);
    controller->hold("unknown again");
    clear();
    EXPECT_EQ(calls().size(), 3u) << "the press has made them all";
    EXPECT_EQ(report().state, State::TakenOver);
}

// What a press has done since is in its reply, so the failure is no longer shown.
TEST_F(ObservedStopCallsTest, APressAfterTheCallsReplacesTheirReport) {
    fails_for = "relay0";
    go_on();
    controller->hold("in force");
    ASSERT_TRUE(ends_as(State::Done));
    ASSERT_EQ(report().failed_actions.size(), 1u);
    fails_for.clear();
    scope = "none";  // so that the press leaves no calls of its own
    EXPECT_TRUE(controller->trigger("test").safe_state_achieved);
    for (int i = 0; i < 2; ++i) {
        EXPECT_EQ(report().state, State::TakenOver);
        EXPECT_THAT(report().failed_actions, IsEmpty());
        EXPECT_THAT(report().skipped_devices, IsEmpty());
        clear();
    }
}

TEST_F(ObservedStopCallsTest, AnOutputThatNothingDrivesIsNotAFailedCall) {
    safety.safe_state.hooks.clear();
    safety.safe_state.setpoints = {relay("set_relay_ch1")};
    controller = make_controller();
    controller->start_background_calls([](const std::string&) { return false; }, [] { return true; });
    go_on();
    controller->hold("in force");
    ASSERT_TRUE(ends_as(State::Done));
    EXPECT_EQ(calls(), (Calls{"relay0"}));
    EXPECT_THAT(report().failed_actions, IsEmpty());
    EXPECT_GT(controller->capability().uncovered_functions.size(), 0u) << "control: one is not driven";
}

// One that the config declares for an output, and that is refused, is. The status does
// not name it as uncovered, as another setpoint drives the same function.
TEST_F(ObservedStopCallsTest, ARefusedSetpointIsAFailedCall) {
    safety.safe_state.hooks.clear();
    safety.safe_state.setpoints = {motor(0.0), motor(99.0, 2)};
    controller = make_controller();
    controller->start_background_calls([](const std::string&) { return false; }, [] { return true; });
    go_on();
    controller->hold("in force");
    ASSERT_TRUE(ends_as(State::Done));
    ASSERT_EQ(report().failed_actions.size(), 1u);
    EXPECT_EQ(report().failed_actions[0].device_handle, "sim0/motor0");
    EXPECT_EQ(report().failed_actions[0].cause, control::FailureCause::Config);
    EXPECT_THAT(controller->capability().uncovered_functions, Not(Contains("sim0/motor0/set_motor_duty")));
    EXPECT_EQ(calls(), (Calls{"motor0"}));
}

TEST_F(ObservedStopCallsTest, WithoutAPlanTheNextChangeOfTheStatusTriesAgain) {
    if (!registry::check::enabled()) {
        GTEST_SKIP() << "only a build with ANOLIS_CHECK_INVENTORY can make the plan throw";
    }
    go_on();
    controller->prepare_plan();
    const auto declared = safety.safe_state.hooks;
    safety.safe_state.hooks.pop_back();  // no longer the plan that is kept
    std::atomic<int> without{0};
    const auto previous =
        registry::check::set_difference_handler([&](const char*, const std::string&, const std::string&) {
            ++without;
            throw std::runtime_error("no plan");
        });
    controller->hold("in force");
    EXPECT_TRUE(soon([&] { return without == 2; })) << "the devices outside the scope, and those in it";
    // The status works out the plan too, and must not throw here.
    registry::check::set_difference_handler([](const char*, const std::string&, const std::string&) {});
    EXPECT_TRUE(ends_as(State::Dropped));
    EXPECT_THAT(calls(), IsEmpty());
    safety.safe_state.hooks = declared;
    registry::check::set_difference_handler(previous);
    controller->hold("in force");
    ASSERT_TRUE(ends_as(State::Done));
    EXPECT_EQ(calls(), (Calls{"relay0"}));
}

TEST_F(ObservedStopCallsTest, AfterAPressWithoutAPlanTheNextChangeOfTheStatusMakesTheCalls) {
    if (!registry::check::enabled()) {
        GTEST_SKIP() << "only a build with ANOLIS_CHECK_INVENTORY can make the plan throw";
    }
    go_on();
    controller->prepare_plan();
    const auto declared = safety.safe_state.hooks;
    safety.safe_state.hooks.pop_back();  // no longer the plan that is kept
    const auto previous = registry::check::set_difference_handler(
        [](const char*, const std::string&, const std::string&) { throw std::runtime_error("no plan"); });
    EXPECT_TRUE(controller->trigger("test").no_plan);
    registry::check::set_difference_handler(previous);
    safety.safe_state.hooks = declared;
    controller->hold("in force");
    ASSERT_TRUE(ends_as(State::Done));
    EXPECT_EQ(calls(), (Calls{"relay0"}));
}

TEST_F(ObservedStopCallsTest, AStopObservedDuringAPressAddsNoCalls) {
    in_force = false;
    auto stop = press();
    wait_for_the_first_call();
    controller->hold("unknown");
    go_on();
    stop.get();
    clear();
    EXPECT_EQ(calls(), (Calls{"relay0", "motor0"}));
    EXPECT_FALSE(controller->capability().background_calls.has_value());
}

TEST_F(ObservedStopCallsTest, AClearWaitsForTheCalls) {
    in_force = false;
    controller->hold("unknown");
    wait_for_the_first_call();
    auto cleared = std::async(std::launch::async, [this] {
        clear();
        return calls().size();
    });
    EXPECT_EQ(cleared.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout);
    EXPECT_TRUE(controller->is_engaged());
    go_on();
    EXPECT_EQ(cleared.get(), 2u);
    EXPECT_FALSE(controller->is_engaged());
}

TEST_F(ObservedStopCallsTest, AShutdownStillCallsTheDevicesOutsideTheScope) {
    scope = "none";
    controller->hold("in force");
    wait_for_the_first_call();
    auto finished = std::async(std::launch::async, [this] { controller->finish_background_calls(); });
    EXPECT_EQ(finished.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout);
    go_on();
    finished.get();
    EXPECT_EQ(calls(), (Calls{"relay0", "motor0"}));
    EXPECT_EQ(report().state, State::Done);
}

// Nobody would make them, and a clear would wait for ever.
TEST_F(ObservedStopCallsTest, AStopObservedAfterTheShutdownLeavesNoCallsDue) {
    go_on();
    controller->hold("in force");
    ASSERT_TRUE(ends_as(State::Done));
    controller->finish_background_calls();
    in_force = false;
    controller->hold("unknown, so the motor would be due");
    ASSERT_EQ(report().state, State::Done);
    clear();
    EXPECT_EQ(calls(), (Calls{"relay0"}));
}

TEST_F(ObservedStopCallsTest, AShutdownDropsTheCallsToTheScope) {
    in_force = false;
    controller->hold("unknown");
    wait_for_the_first_call();
    auto finished = std::async(std::launch::async, [this] { controller->finish_background_calls(); });
    EXPECT_EQ(finished.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout);
    go_on();
    finished.get();
    EXPECT_EQ(calls(), (Calls{"relay0"}));
    EXPECT_EQ(report().state, State::Dropped);
}

TEST_F(ObservedStopCallsTest, TheDestructorWaitsForOneCallAtMost) {
    in_force = false;
    controller->hold("unknown");
    wait_for_the_first_call();
    auto gone = std::async(std::launch::async, [this] { controller.reset(); });
    EXPECT_EQ(gone.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout);
    go_on();
    gone.get();
    EXPECT_EQ(calls(), (Calls{"relay0"}));
}

TEST_F(ObservedStopCallsTest, CallsThatEndInAnErrorHoldUpNoLaterStop) {
    go_on();
    in_force_probe = [this, here = std::this_thread::get_id()]() -> bool {
        if (std::this_thread::get_id() != here && !in_force) {
            throw 7;
        }
        return in_force;
    };
    controller->hold("in force");
    ASSERT_TRUE(ends_as(State::Done));
    in_force = false;
    controller->hold("unknown");
    ASSERT_TRUE(ends_as(State::Dropped));
    EXPECT_TRUE(controller->trigger("test").safe_state_achieved);
    clear();
    EXPECT_EQ(calls(), (Calls{"relay0", "relay0", "motor0"}));
}

TEST_F(EstopHookOrderTest, AnOutputThePlanLeavesUndrivenGetsTheFaultHook) {
    safety.safe_state.setpoints = {relay("set_relay_ch1"), relay("set_relay_ch2")};
    EXPECT_EQ(Press({motor(0.0), relay("set_relay_ch1")}),
              (std::vector<std::string>{"relay0/set_relay_ch1", "relay0/set_relay_ch2", "motor0/set_motor_duty"}));
    EXPECT_FALSE(result.safe_state_achieved) << "the plan does not drive the motor";
    EXPECT_THAT(outcomes(result), Contains("sim0/motor0/set_motor_duty FAIL"));
    EXPECT_THAT(controller->capability().uncovered_functions,
                UnorderedElementsAre("sim0/motor0/set_motor_duty", "sim0/temp0/set_setpoint"));
}

// The safe state, then a device both drive, then one only the hooks name.
TEST_F(EstopHookOrderTest, DevicesOnlyTheHooksNameComeAfterThoseBothDrive) {
    safety.safe_state.hooks = {relay("set_relay_ch1"), temp(20.0)};
    EXPECT_EQ(Press({motor(0.0), relay("set_relay_ch2")}),
              (std::vector<std::string>{"relay0/set_relay_ch1", "temp0/set_setpoint", "relay0/set_relay_ch2",
                                        "relay0/set_relay_ch1", "motor0/set_motor_duty"}));
}

// A lost device is called, as a change to FAULT does, but holds up nothing else.
// The hook's call may have worked, and the device may never count as returned, so
// the safe state's follows it all the same.
TEST_F(EstopHookOrderTest, ALostDeviceComesLast) {
    lost = "sim0/relay0";
    safety.safe_state.hooks = {relay("set_relay_ch1"), temp(20.0)};
    EXPECT_EQ(Press({relay("set_relay_ch2"), motor(0.0)}),
              (std::vector<std::string>{"temp0/set_setpoint", "motor0/set_motor_duty", "relay0/set_relay_ch2",
                                        "relay0/set_relay_ch1"}));
    EXPECT_THAT(outcomes(result), Contains("sim0/relay0/set_relay_ch1 ok"));
}

TEST_F(EstopHookOrderTest, ALostDeviceThatTheHookDidNotReachIsLeftToItsReturn) {
    lost = "sim0/relay0";
    safety.safe_state.hooks = {relay("set_relay_ch1")};
    EXPECT_THAT(Press({relay("no_such_function")}), IsEmpty());
    EXPECT_EQ(result.actions.at(0).error,
              "not called: sim0/relay0 is unreachable; its return re-asserts the safe state");
}

// The entry of a repeated call tells how the output was left.
TEST_F(EstopHookOrderTest, ARepeatThatSucceedsMakesUpForAFirstCallThatFailed) {
    safety.safe_state.hooks = {relay("set_relay_ch1")};
    fails = [](const auto& calls) { return calls.size() == 1; };
    EXPECT_EQ(Press({relay("set_relay_ch2")}).size(), 3u);
    EXPECT_THAT(outcomes(result), ElementsAre("sim0/relay0/set_relay_ch1 ok"));
    EXPECT_TRUE(result.safe_state_achieved);
}

TEST_F(EstopHookOrderTest, ARepeatThatFailsMeansTheSafeStateIsNotAchieved) {
    safety.safe_state.hooks = {relay("set_relay_ch1")};
    fails = [](const auto& calls) { return calls.size() == 3; };
    EXPECT_EQ(Press({relay("set_relay_ch2")}).size(), 3u);
    EXPECT_THAT(outcomes(result), ElementsAre("sim0/relay0/set_relay_ch1 FAIL"));
    EXPECT_THAT(result.actions.at(0).error, StartsWith("sent again after the calls of a FAULT hook: "));
    EXPECT_FALSE(result.safe_state_achieved);
}

TEST_F(EstopHookOrderTest, ALostDeviceWhoseSafeStateFailsSaysThatTheHookCameFirst) {
    lost = "sim0/relay0";
    safety.safe_state.hooks = {relay("set_relay_ch1")};
    fails = [](const auto& calls) { return calls.size() == 2; };
    EXPECT_EQ(Press({relay("set_relay_ch2")}).size(), 2u);
    EXPECT_THAT(result.actions.at(0).error, StartsWith("sent after the calls of a FAULT hook: "));
    EXPECT_FALSE(result.safe_state_achieved);
}

// The hook's value must not stay, also when the status of an observed stop turns to
// in_force right after the hook's call (#1197).
TEST_F(EstopHookOrderTest, AnObservedStopEndsWithTheSafeStateWhereAHookWasSent) {
    safety.safe_state.hooks = {relay("set_relay_ch1")};
    Prepare({relay("set_relay_ch2"), motor(0.0)});
    std::atomic<bool> in_force{false};
    fails = [&](const auto& calls) {
        in_force = in_force || calls.back() == "relay0/set_relay_ch2";
        return false;
    };
    controller->start_background_calls([](const std::string&) { return true; }, [&] { return in_force.load(); });
    controller->hold("unknown");
    EXPECT_EQ(controller->clear(), std::nullopt);
    EXPECT_EQ(got, (std::vector<std::string>{"relay0/set_relay_ch1", "relay0/set_relay_ch2", "relay0/set_relay_ch1"}));
    EXPECT_THAT(controller->capability().background_calls.value().skipped_devices, ElementsAre("sim0/motor0"));
    controller.reset();
}

// Also when a press has come: it may set the device aside, and a clear cancel its calls.
TEST_F(EstopHookOrderTest, AnObservedStopMakesTheRepeatBeforeAPress) {
    safety.safe_state.hooks = {relay("set_relay_ch1")};
    Prepare({relay("set_relay_ch2")});
    std::future<control::EstopResult> press;
    std::promise<void> pressed;
    fails = [&](const auto& calls) {
        if (calls.size() == 2) {
            const auto before = controller->stops();
            press = std::async(std::launch::async, [this] { return controller->trigger("test"); });
            while (controller->stops() == before) {
                std::this_thread::yield();
            }
            (void)controller->capability();  // waits until the press has counted itself
            pressed.set_value();
        }
        return false;
    };
    controller->start_background_calls([](const std::string&) { return false; }, [] { return true; });
    controller->hold("in force");
    pressed.get_future().wait();
    EXPECT_TRUE(press.get().safe_state_achieved);
    EXPECT_EQ(got, (std::vector<std::string>{"relay0/set_relay_ch1", "relay0/set_relay_ch2", "relay0/set_relay_ch1",
                                             "relay0/set_relay_ch1", "relay0/set_relay_ch2", "relay0/set_relay_ch1"}));
    controller.reset();
}

// What goes wrong while the calls are compared and ordered costs none of them.
TEST_F(EstopHookOrderTest, AHookCallThatCannotBeComparedIsMade) {
    probe = [](const std::string&) -> bool { throw 7; };
    EXPECT_EQ(Press({relay("set_relay_ch1"), motor(0.0)}),
              (std::vector<std::string>{"relay0/set_relay_ch1", "motor0/set_motor_duty"}));
    EXPECT_EQ(mode.current_mode(), automation::RuntimeMode::FAULT);
}

// A stop never makes the calls of the first two, so nothing contradicts.
TEST_F(EstopHookOrderTest, TheStartupWarningLeavesOutHooksAStopNeverMakes) {
    safety.safe_state.hooks = {motor(0.0)};
    controller = make_controller();
    runtime::ModeTransitionHooksConfig declared;
    declared.before_transition = {{"IDLE", "", true, {motor(1.0)}}, {"FAULT", "", true, {motor(1.0)}}};
    EXPECT_THAT(controller->hooks_unlike_safe_state(declared), IsEmpty());
    declared.after_transition = {{"IDLE", "", true, {motor(1.0)}}};
    EXPECT_THAT(controller->hooks_unlike_safe_state(declared),
                ElementsAre("sim0/motor0/set_motor_duty with different arguments"));
}

// An argument that only one side gives: what the provider takes for it is not known.
TEST_F(EstopHookOrderTest, AnArgumentOnlyOneSideGivesMakesTheCallsDiffer) {
    auto without = relay("set_relay_ch1");
    without.args.clear();
    safety.safe_state.hooks = {relay("set_relay_ch1")};
    Press({without});
    EXPECT_THAT(controller->hooks_unlike_safe_state(hooks),
                ElementsAre("sim0/relay0/set_relay_ch1 with different arguments"));
    ASSERT_EQ(result.failed_hook_calls.size(), 1u) << "not taken for the safe state's call";
    EXPECT_EQ(got.size(), 1u) << "nothing of the hook was sent, so nothing is repeated";
}

// The devices that a stop sets aside and calls after FAULT (#1221). relay0, motor0 and
// temp0 are in the safe state, in that order. The test can stop the provider at a call.
class SetAsideTest : public SafeStateInventoryTest {
protected:
    using State = control::BackgroundCalls::State;
    using Calls = std::vector<std::string>;

    void SetUp() override {
        SafeStateInventoryTest::SetUp();
        safety.safe_state.hooks = {relay("set_relay_ch1"), motor(0.0), temp(20.0)};
        EXPECT_CALL(*mock_provider, last_status_code()).WillRepeatedly([this] { return code.load(); });
        EXPECT_CALL(*mock_provider, last_error()).WillRepeatedly(Return("no"));
        EXPECT_CALL(*mock_provider, call(_, _, _, _, _))
            .WillRepeatedly(
                [this](const std::string& device, uint32_t, const std::string& function, const auto&, auto&) {
                    const auto made = device + "/" + function;
                    std::unique_lock<std::mutex> lock(mutex);
                    got.push_back(made);
                    fault_by_then.push_back(mode.current_mode() == automation::RuntimeMode::FAULT);
                    making_safe.push_back(turns.for_id("sim0")->making_safe());
                    made_at.push_back(std::chrono::steady_clock::now());
                    counted.push_back(!provider::LateCalls::on_this_thread());
                    if (returns_at == made) {
                        lost.erase("sim0/" + device);
                    }
                    if (on_call) {
                        std::this_thread::sleep_for(on_call(device));
                    }
                    changed.notify_all();
                    changed.wait_for(lock, std::chrono::seconds(10),
                                     [&, nth = got.size()] { return stops_at != made && stops_at_call != nth; });
                    return !fails.contains(made) && !(unanswered_from > 0 && got.size() >= unanswered_from);
                });
        start();
    }

    void TearDown() override {
        go_on();
        controller.reset();
    }

    void start(bool worker = true) {
        controller.reset();
        controller = make_controller();
        controller->set_mode_manager(&mode);
        controller->set_transition_hooks(&hooks);
        controller->set_provider_turns(&turns);
        controller->set_unreachable_probe([this](const std::string& handle) {
            if (lost_throws) {
                throw std::runtime_error("not known");
            }
            if (lost_asked) {
                return lost_asked(handle);
            }
            std::lock_guard<std::mutex> lock(mutex);
            return lost.contains(handle);
        });
        controller->set_clear_guard([this] { return guard ? guard() : std::nullopt; });
        if (pause_clock) {
            controller->set_pause_clock(pause_clock);
        }
        if (worker) {
            controller->start_background_calls(
                [this](const std::string& device) { return scope.find(device) != std::string::npos; },
                [this] {
                    if (in_force_throws) {
                        throw std::runtime_error("not known");
                    }
                    const auto asked = in_force_asked;
                    return asked ? asked() : in_force.load();
                });
        }
    }

    void hook(std::vector<runtime::ModeTransitionCallConfig> calls, const std::string& from = "",
              const std::string& to = "FAULT") {
        hooks.before_transition.push_back({from, to, true, std::move(calls)});
    }

    void stop_at(const std::string& call) {
        std::lock_guard<std::mutex> lock(mutex);
        stops_at = call;
        changed.notify_all();
    }

    void go_on() {
        std::lock_guard<std::mutex> lock(mutex);
        stops_at.clear();
        stops_at_call = 0;
        changed.notify_all();
    }

    void await_calls(std::size_t count) {
        std::unique_lock<std::mutex> lock(mutex);
        ASSERT_TRUE(changed.wait_for(lock, std::chrono::seconds(10), [&] { return got.size() >= count; }));
    }

    // Returns when `call` has been made `times` times, which then waits if it is the one to stop at.
    void await(const std::string& call, int times = 1) {
        std::unique_lock<std::mutex> lock(mutex);
        ASSERT_TRUE(changed.wait_for(lock, std::chrono::seconds(10),
                                     [&] { return std::count(got.begin(), got.end(), call) >= times; }))
            << call << " was not made";
    }

    static void until(const std::function<bool()>& holds) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!holds()) {
            ASSERT_LT(std::chrono::steady_clock::now(), deadline);
            std::this_thread::yield();
        }
    }

    void ends_as(State state) {
        until([&] { return report().state == state && !report().of.empty(); });
    }

    std::future<std::optional<std::string>> clear_that_waits() {
        auto clear = std::async(std::launch::async, [this] { return controller->clear(); });
        until([this] { return controller->clears_waiting() == 1; });
        return clear;
    }

    std::future<control::EstopResult> press_that_waits() {
        const auto before = controller->stops();
        auto press = std::async(std::launch::async, [this] { return controller->trigger("test"); });
        until([&] { return controller->stops() > before; });
        (void)controller->capability();  // waits until the press has counted itself
        return press;
    }

    Calls calls() {
        std::lock_guard<std::mutex> lock(mutex);
        return got;
    }

    control::BackgroundCalls report() {
        return controller->capability().background_calls.value_or(control::BackgroundCalls{});
    }

    // "<device>/<function>: <error>" of each failed call in the status.
    Calls failed() {
        Calls out;
        for (const auto& call : report().failed_actions) {
            out.push_back(call.device_handle + "/" + call.function + ": " + call.error);
        }
        return out;
    }

    const std::string relay_call = "relay0/set_relay_ch1";
    const std::string relay_hook = "relay0/set_relay_ch2";
    const std::string motor_call = "motor0/set_motor_duty";
    const std::string temp_call = "temp0/set_setpoint";
    const std::set<std::string> all = {"sim0/relay0", "sim0/motor0", "sim0/temp0"};

    automation::ModeManager mode{automation::RuntimeMode::MANUAL};
    runtime::ModeTransitionHooksConfig hooks;
    provider::ProviderTurns turns;
    std::unique_ptr<control::SafeStateController> controller;
    std::function<std::optional<std::string>()> guard;
    std::string scope = "none";  // one device or more
    std::atomic<bool> in_force{false};
    std::atomic<bool> in_force_throws{false};
    std::function<bool()> in_force_asked;  // instead of in_force
    std::function<std::chrono::steady_clock::time_point()> pause_clock;
    std::atomic<bool> lost_throws{false};
    std::function<bool(const std::string&)> lost_asked;  // instead of lost
    std::atomic<anolis::deviceprovider::v1::Status_Code> code{anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE};
    std::mutex mutex;  // guards the rest
    std::condition_variable changed;
    std::set<std::string> lost;
    std::string stops_at;
    std::size_t stops_at_call = 0;    // the same by its number, from 1
    std::size_t unanswered_from = 0;  // and the first of those that are not answered
    std::function<std::chrono::microseconds(const std::string& device)> on_call;  // how long it takes
    std::string returns_at;  // the call after which its device counts as returned
    std::set<std::string> fails;
    Calls got;
    std::vector<bool> fault_by_then;
    std::vector<bool> making_safe;
    std::vector<std::chrono::steady_clock::time_point> made_at;
    std::vector<bool> counted;  // whether a timeout would count towards the end of the session
};

TEST_F(SetAsideTest, ALostDeviceIsCalledAfterFaultAndTheStatusHasTheOutcome) {
    lost = {"sim0/relay0"};
    stops_at = relay_call;
    const auto result = controller->trigger("test");
    EXPECT_TRUE(result.fault_ok);
    EXPECT_FALSE(result.safe_state_achieved);
    EXPECT_THAT(result.called_later, ElementsAre("sim0/relay0"));
    ASSERT_EQ(result.actions.size(), 3u);
    EXPECT_FALSE(result.actions[0].sent);
    EXPECT_THAT(result.actions[0].error, HasSubstr("is unreachable; its return re-asserts the safe state"));
    EXPECT_THAT(result.actions[0].error, HasSubstr("estop.background_calls"));
    // From the reply on, whether the worker has begun or not.
    EXPECT_EQ(report().of, "pressed_stop");
    EXPECT_EQ(report().state, State::Running);
    EXPECT_GT(report().started_epoch_ms, 0);
    go_on();
    ends_as(State::Done);
    EXPECT_THAT(failed(), IsEmpty());
    EXPECT_EQ(calls(), (Calls{motor_call, temp_call, relay_call}));
    EXPECT_THAT(fault_by_then, ElementsAre(false, false, true));
}

// #679: the press does not wait for any of them.
TEST_F(SetAsideTest, WithEveryDeviceLostAStopCallsNoneOfThemBeforeItReturns) {
    lost = all;
    hook({relay("set_relay_ch2"), motor(1.0), temp(5.0)});
    fails = {relay_call, motor_call, temp_call};
    stops_at = relay_call;
    const auto result = controller->trigger("test");
    EXPECT_TRUE(result.fault_ok);
    EXPECT_EQ(result.called_later.size(), 3u);
    // The one hook call that the safe state does not make. It makes the motor's and the heater's
    // functions too, but with other values.
    EXPECT_EQ(result.failed_hook_calls.size(), 3u);
    go_on();
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{relay_call, motor_call, temp_call})) << "one call each, as none is answered";
    EXPECT_THAT(fault_by_then, Each(true));
}

TEST_F(SetAsideTest, ALostDeviceGetsTheHooksCallsAndThenTheSafeStateAgain) {
    lost = {"sim0/relay0"};
    hook({relay("set_relay_ch2"), motor(0.0)});
    EXPECT_THAT(controller->trigger("test").called_later, ElementsAre("sim0/relay0"));
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{motor_call, temp_call, relay_call, relay_hook, relay_call}));
}

// Not one that the safe state makes too, whose entry is in `actions`, nor those of a device whose
// hooks it covers.
TEST_F(SetAsideTest, TheReplyListsEachCallThatComesLaterOnce) {
    lost = {"sim0/relay0", "sim0/motor0"};
    hook({relay("set_relay_ch1"), relay("set_relay_ch2"), motor(0.0)});
    const auto result = controller->trigger("test");
    EXPECT_THAT(outcomes(result),
                UnorderedElementsAre("sim0/relay0/set_relay_ch1 FAIL", "sim0/motor0/set_motor_duty FAIL",
                                     "sim0/temp0/set_setpoint ok"));
    ASSERT_EQ(result.failed_hook_calls.size(), 1u);
    EXPECT_EQ(result.failed_hook_calls[0].function, "set_relay_ch2");
    EXPECT_EQ(result.failed_hook_calls[0].error, result.actions.at(0).error) << "in the same words";
    ends_as(State::Done);
}

// A device that only the hooks call is lost during its first call. What was made is not "not called
// yet", and has one entry if it failed.
TEST_F(SetAsideTest, TheReplyDoesNotListACallThatWasMadeAsOneThatComesLater) {
    safety.safe_state.hooks = {motor(0.0)};
    start();
    hook({relay("set_relay_ch1"), relay("set_relay_ch2"), relay("set_relay_ch1")});
    for (const bool answered : {true, false}) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            got.clear();
            lost.clear();
            fails = answered ? std::set<std::string>{} : std::set<std::string>{relay_call};
        }
        lost_asked = [this](const std::string& device) { return device == "sim0/relay0" && calls().size() > 1; };
        const auto result = controller->trigger("test");
        EXPECT_THAT(result.called_later, ElementsAre("sim0/relay0"));
        std::vector<std::string> entries;
        for (const auto& call : result.failed_hook_calls) {
            entries.push_back(call.function + (call.error.starts_with("not called yet") ? " later" : " made") +
                              (call.may_have_run ? ", may have run" : ""));
        }
        Calls expected{"set_relay_ch2 later", "set_relay_ch1 later, may have run"};
        if (!answered) {
            expected.insert(expected.begin(), "set_relay_ch1 made, may have run");
        }
        EXPECT_EQ(entries, expected);
        ends_as(State::Done);
        EXPECT_EQ(controller->clear(), std::nullopt);
    }
}

// The hook adds nothing here but a call that only reads, and a stop leaves that out.
TEST_F(SetAsideTest, ACallThatIsNeverMadeIsNotAnnounced) {
    lost = {"sim0/temp0"};
    auto reads = temp(20.0);
    reads.function_name = "read_id";
    reads.args.clear();
    hook({temp(20.0), reads});
    stops_at = motor_call;
    auto press = press_that_waits();
    await(motor_call);
    auto cleared = clear_that_waits();
    go_on();
    EXPECT_THAT(press.get().failed_hook_calls, IsEmpty());
    EXPECT_EQ(cleared.get(), std::nullopt);
    EXPECT_THAT(failed(), ElementsAre("sim0/temp0/set_setpoint: not called: the stop was cleared first"));
}

TEST_F(SetAsideTest, WithoutADeclaredSafeStateTheHooksCallsToALostDeviceFollowToo) {
    safety.safe_state.hooks.clear();
    hook({relay("set_relay_ch2"), motor(0.0)});
    start();
    lost = {"sim0/relay0"};
    code = anolis::deviceprovider::v1::Status_Code_CODE_INTERNAL;
    fails = {relay_hook};
    const auto result = controller->trigger("test");
    EXPECT_THAT(result.called_later, ElementsAre("sim0/relay0"));
    ASSERT_EQ(result.failed_hook_calls.size(), 1u) << "not made yet, and the status has its outcome";
    EXPECT_EQ(result.failed_hook_calls[0].function, "set_relay_ch2");
    EXPECT_FALSE(result.failed_hook_calls[0].may_have_run);
    EXPECT_THAT(result.failed_hook_calls[0].error,
                StartsWith("not called yet: sim0/relay0 is unreachable. Its calls follow after this reply"));
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{motor_call, relay_hook}));
    EXPECT_THAT(fault_by_then, ElementsAre(false, true));
    EXPECT_THAT(failed(), ElementsAre(StartsWith("sim0/relay0/set_relay_ch2: Provider call failed")));
}

TEST_F(SetAsideTest, ADeviceIsGivenUpAtItsFirstCallThatIsNotAnswered) {
    safety.safe_state.hooks = {relay("set_relay_ch1"), relay("set_relay_ch2"), motor(0.0)};
    hook({relay("no_such_function"), temp(1.0)});
    start();
    lost = {"sim0/relay0", "sim0/temp0"};
    fails = {relay_call, temp_call};
    controller->trigger("test");
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{motor_call, relay_call, temp_call}));
    EXPECT_THAT(failed(), ElementsAre(StartsWith("sim0/relay0/set_relay_ch1: Provider call failed"),
                                      "sim0/relay0/set_relay_ch2: not called: the call before was not answered",
                                      "sim0/relay0/no_such_function: not called: the call before was not answered",
                                      StartsWith("sim0/temp0/set_setpoint: Provider call failed")));
}

TEST_F(SetAsideTest, ACallThatIsRefusedOrAnsweredWithAnErrorIsFollowedByTheNext) {
    safety.safe_state.hooks = {relay("no_such_function"), relay("set_relay_ch1"), relay("set_relay_ch2")};
    start();
    lost = {"sim0/relay0"};
    code = anolis::deviceprovider::v1::Status_Code_CODE_INTERNAL;
    fails = {relay_call};
    controller->trigger("test");
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{relay_call, relay_hook}));
    EXPECT_EQ(report().failed_actions.size(), 2u);
}

// The hook's value may be on the output.
TEST_F(SetAsideTest, TheSafeStateFollowsAHooksCallThatIsNotAnswered) {
    safety.safe_state.hooks = {relay("set_relay_ch1"), relay("set_relay_ch1")};
    hook({relay("set_relay_ch2"), relay("set_relay_ch2")});
    start();
    lost = {"sim0/relay0"};
    fails = {relay_hook};
    controller->trigger("test");
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{relay_call, relay_call, relay_hook, relay_call, relay_call}));
}

// One that hangs must not end the session of the devices beside it (#986).
TEST_F(SetAsideTest, OnlyTheCallsBeforeFaultGiveAProviderUpAtOneTimeout) {
    lost = {"sim0/relay0"};
    hook({relay("set_relay_ch2")});
    controller->trigger("test");
    ends_as(State::Done);
    EXPECT_THAT(making_safe, ElementsAre(true, true, false, false, false));
    EXPECT_THAT(counted, ElementsAre(true, true, false, false, false));
}

// A clear does not wait for every board without power. Many rounds, as the worker and the
// clear race for the turn.
TEST_F(SetAsideTest, AClearWaitsForOneDeviceAndTheOthersGetNoCalls) {
    for (int round = 0; round < 50; ++round) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            got.clear();
            lost = all;
            fails = {relay_call, motor_call, temp_call};
        }
        stop_at(relay_call);
        controller->trigger("test");
        await(relay_call);
        auto clear = clear_that_waits();
        EXPECT_TRUE(controller->is_engaged());
        go_on();
        EXPECT_EQ(clear.get(), std::nullopt);
        EXPECT_FALSE(controller->is_engaged());
        EXPECT_EQ(report().state, State::Dropped);
        EXPECT_THAT(failed(), ElementsAre(StartsWith("sim0/relay0/set_relay_ch1: Provider call failed"),
                                          "sim0/motor0/set_motor_duty: not called: the stop was cleared first",
                                          "sim0/temp0/set_setpoint: not called: the stop was cleared first"));
        ASSERT_EQ(calls(), (Calls{relay_call}));
    }
    controller.reset();  // ends the worker
    EXPECT_EQ(calls(), (Calls{relay_call}));
}

// Whichever device it is, and whoever has set it aside. Else a call of the stop would go out, or end,
// after the release.
TEST_F(SetAsideTest, AClearWaitsForALaterDeviceAndForOneOfAnObservedStopToo) {
    for (const bool pressed : {true, false}) {
        for (const auto& called : {relay_call, motor_call}) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                got.clear();
                lost = {"sim0/relay0", "sim0/motor0"};
            }
            stop_at(called);
            if (pressed) {
                controller->trigger("test");
            } else {
                controller->hold("unknown");
            }
            await(called);
            auto cleared = std::async(std::launch::async, [this] { return controller->clear(); });
            EXPECT_EQ(cleared.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout) << called;
            EXPECT_TRUE(controller->is_engaged()) << called;
            go_on();
            EXPECT_EQ(cleared.get(), std::nullopt);
        }
    }
}

// A clear that comes while the press still makes its own calls waits for none of them. Many
// rounds, as the end of the press wakes both the worker and the clear.
TEST_F(SetAsideTest, AClearThatWaitsForThePressCancelsWhatItSetsAside) {
    for (int round = 0; round < 200; ++round) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            got.clear();
            lost = {"sim0/relay0"};
        }
        stop_at(temp_call);
        auto press = press_that_waits();
        await(temp_call);
        auto clear = clear_that_waits();
        go_on();
        EXPECT_EQ(clear.get(), std::nullopt);
        EXPECT_THAT(press.get().called_later, ElementsAre("sim0/relay0"));
        EXPECT_EQ(report().state, State::Dropped);
        ASSERT_EQ(calls(), (Calls{motor_call, temp_call}));
    }
}

// Without a seam: whoever comes first, no call is made after the clear.
TEST_F(SetAsideTest, NoCallIsMadeAfterAClear) {
    for (int round = 0; round < 200; ++round) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            lost = all;
        }
        controller->trigger("test");
        EXPECT_EQ(controller->clear(), std::nullopt);
        const auto by_then = calls();
        std::this_thread::yield();
        ASSERT_EQ(calls(), by_then);
        ASSERT_NE(report().state, State::Running);
    }
    const auto by_then = calls();
    controller.reset();
    EXPECT_EQ(calls(), by_then);
}

TEST_F(SetAsideTest, AClearThatIsRefusedAfterItsWaitDropsNothing) {
    lost = all;
    stops_at = relay_call;
    controller->trigger("test");
    await(relay_call);
    auto clear = clear_that_waits();
    controller->hold("another stop");
    go_on();
    EXPECT_THAT(clear.get().value_or(""), HasSubstr("a stop was engaged after this clear arrived"));
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{relay_call, motor_call, temp_call}));
    EXPECT_THAT(failed(), IsEmpty());
}

// Once its turn has begun, whether the clear is refused then or not.
TEST_F(SetAsideTest, AClearWaitsForAllCallsOfTheDeviceBeingCalled) {
    safety.safe_state.hooks = {relay("set_relay_ch1"), relay("set_relay_ch2"), motor(0.0)};
    for (const bool refused : {false, true}) {
        start();
        got.clear();
        lost = {"sim0/relay0", "sim0/motor0"};
        stop_at(relay_call);
        controller->trigger("test");
        await(relay_call);
        auto clear = clear_that_waits();
        if (refused) {
            controller->hold("another stop");
        }
        stop_at(relay_hook);
        await(relay_hook);
        EXPECT_TRUE(controller->is_engaged());
        EXPECT_EQ(clear.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
        go_on();
        EXPECT_EQ(clear.get().has_value(), refused);
        ends_as(refused ? State::Done : State::Dropped);
        EXPECT_EQ(calls(), refused ? (Calls{relay_call, relay_hook, motor_call}) : (Calls{relay_call, relay_hook}));
        EXPECT_EQ(failed(),
                  refused ? Calls{} : Calls{"sim0/motor0/set_motor_duty: not called: the stop was cleared first"});
    }
}

// The hook's value is on the output by then, or may be, and must not stay.
TEST_F(SetAsideTest, AClearWaitsForTheSafeStateThatFollowsAHooksCall) {
    for (const bool answered : {true, false}) {
        lost = {"sim0/relay0"};
        hooks = {};
        hook({relay("set_relay_ch2"), relay("set_relay_ch2")});
        got.clear();
        fails = answered ? std::set<std::string>{} : std::set<std::string>{relay_hook};
        stop_at(relay_hook);
        controller->trigger("test");
        await(relay_hook);
        auto clear = clear_that_waits();
        bool held = false;
        stop_at(relay_call);
        await(relay_call, 2);
        held = controller->is_engaged();
        EXPECT_EQ(clear.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
        go_on();
        EXPECT_EQ(clear.get(), std::nullopt);
        EXPECT_TRUE(held) << "the safe state was sent after the clear";
        EXPECT_EQ(calls(), answered ? (Calls{motor_call, temp_call, relay_call, relay_hook, relay_hook, relay_call})
                                    : (Calls{motor_call, temp_call, relay_call, relay_hook, relay_call}));
    }
}

// It makes or sets aside every call itself. A device that has not answered comes last, so
// that pressing again and again reaches them all.
TEST_F(SetAsideTest, ASecondPressTakesOverAndCallsTheDevicesNotYetTriedFirst) {
    for (int round = 0; round < 50; ++round) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            got.clear();
            lost = all;
            fails = {relay_call};
        }
        stop_at(relay_call);
        controller->trigger("first");
        await(relay_call);
        auto second = press_that_waits();
        EXPECT_EQ(report().state, State::TakenOver);
        go_on();
        const auto result = second.get();
        EXPECT_EQ(result.called_later.size(), 3u);
        ends_as(State::Done);
        ASSERT_EQ(calls(), (Calls{relay_call, motor_call, temp_call, relay_call}));
        EXPECT_THAT(failed(), ElementsAre(StartsWith("sim0/relay0/set_relay_ch1: Provider call failed")));
        EXPECT_EQ(controller->clear(), std::nullopt);
    }
}

// The hook's too, and the safe state's after them.
TEST_F(SetAsideTest, APressWaitsForAllCallsOfTheDeviceBeingCalled) {
    safety.safe_state.hooks = {relay("set_relay_ch1"), relay("set_relay_ch1"), motor(0.0)};
    start();
    lost = {"sim0/relay0", "sim0/motor0"};
    hook({relay("set_relay_ch2"), relay("set_relay_ch2")});
    stops_at = relay_call;
    controller->trigger("first");
    await(relay_call);
    auto second = press_that_waits();
    go_on();
    EXPECT_EQ(second.get().called_later.size(), 2u);
    ends_as(State::Done);
    const Calls relays{relay_call, relay_call, relay_hook, relay_hook, relay_call, relay_call};
    Calls expected = relays;
    expected.push_back(motor_call);
    expected.insert(expected.end(), relays.begin(), relays.end());
    EXPECT_EQ(calls(), expected);
}

// The press sets the device aside again, and the clear cancels those calls. What the device
// got last has to be the safe state's all the same, and the status must not say that the
// hook's function was never called.
TEST_F(SetAsideTest, AHooksValueDoesNotStayAfterAPressAndAClear) {
    for (const bool answered : {true, false}) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            got.clear();
            lost = {"sim0/relay0"};
            fails = answered ? std::set<std::string>{} : std::set<std::string>{relay_hook};
        }
        hooks = {};
        hook({relay("set_relay_ch2")});
        stop_at(relay_hook);
        controller->trigger("first");
        await(relay_hook);
        auto second = press_that_waits();
        auto cleared = clear_that_waits();
        go_on();
        EXPECT_THAT(second.get().called_later, ElementsAre("sim0/relay0"));
        EXPECT_EQ(cleared.get(), std::nullopt);
        EXPECT_EQ(calls(), (Calls{motor_call, temp_call, relay_call, relay_hook, relay_call, motor_call, temp_call}));
        EXPECT_EQ(report().state, State::Dropped);
        ASSERT_EQ(report().failed_actions.size(), 2u);
        for (const auto& call : report().failed_actions) {
            EXPECT_EQ(call.error, "not called: the stop was cleared first");
            EXPECT_TRUE(call.may_have_run) << call.function << " went out in the press before";
        }
    }
    // That goes for one stop, not for the next.
    hooks = {};
    stop_at(temp_call);
    auto press = press_that_waits();
    await(temp_call, 3);
    auto cleared = clear_that_waits();
    go_on();
    press.get();
    cleared.get();
    ASSERT_EQ(report().failed_actions.size(), 1u);
    EXPECT_FALSE(report().failed_actions[0].may_have_run);
}

// From the hook's call on nothing is answered. That says nothing of the calls for the other
// outputs, and the hook's own output is the last of them here.
TEST_F(SetAsideTest, AllTheSafeStatesCallsFollowAHooksCallThoughNoneIsAnswered) {
    safety.safe_state.hooks = {relay("set_relay_ch1"), relay("set_relay_ch2")};
    start();
    lost = {"sim0/relay0"};
    auto on = relay("set_relay_ch2");
    on.args["enabled"] = automation::ParameterValue{true};
    hook({on});
    enum class Waits { Nobody, APress, AClear };
    for (const auto waits : {Waits::Nobody, Waits::APress, Waits::AClear}) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            got.clear();
            stops_at_call = 3;
            unanswered_from = 3;
        }
        controller->trigger("first");
        await_calls(3);  // the hook's
        std::future<control::EstopResult> press;
        std::future<std::optional<std::string>> cleared;
        if (waits == Waits::APress) {
            press = press_that_waits();
        } else if (waits == Waits::AClear) {
            cleared = clear_that_waits();
        }
        go_on();
        await_calls(5);
        Calls expected{relay_call, relay_hook, relay_hook, relay_call, relay_hook};
        if (waits == Waits::APress) {
            EXPECT_THAT(press.get().called_later, ElementsAre("sim0/relay0"));
            expected.push_back(relay_call);  // the press's own, which is not answered
        }
        if (waits != Waits::AClear) {
            ends_as(State::Done);
        }
        EXPECT_EQ(waits == Waits::AClear ? cleared.get() : controller->clear(), std::nullopt);
        EXPECT_EQ(calls(), expected);
    }
}

// What the status says was sent is that of the whole stop: a job's calls and a press's count.
TEST_F(SetAsideTest, CallsToADeviceBeforeItWasLostCountAsMadeInTheSameStop) {
    for (const bool pressed : {false, true}) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            lost.clear();
        }
        if (pressed) {
            controller->trigger("first");
        } else {
            controller->hold("unknown");
            ends_as(State::Done);
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            lost = {"sim0/relay0"};
            got.clear();
        }
        stop_at(temp_call);
        auto press = press_that_waits();
        await(temp_call);
        auto cleared = clear_that_waits();
        go_on();
        press.get();
        EXPECT_EQ(cleared.get(), std::nullopt);
        ASSERT_EQ(report().failed_actions.size(), 1u);
        EXPECT_TRUE(report().failed_actions[0].may_have_run) << (pressed ? "a press's" : "a job's");
    }
}

// Whether the config names the function by its id or by its name.
TEST_F(SetAsideTest, TheStatusKnowsAFunctionByItsIdAndByItsName) {
    lost = {"sim0/relay0"};
    auto by_id = relay("");
    by_id.function_id = 2;
    hook({by_id, relay("set_relay_ch2")});
    fails = {relay_hook};
    stops_at = relay_hook;
    controller->trigger("first");
    await(relay_hook);
    auto second = press_that_waits();
    auto cleared = clear_that_waits();
    go_on();
    second.get();
    EXPECT_EQ(cleared.get(), std::nullopt);
    ASSERT_EQ(std::ranges::count(calls(), relay_hook), 1) << "control: only by its id";
    for (const auto& call : report().failed_actions) {
        EXPECT_TRUE(call.may_have_run) << call.function;
    }
    EXPECT_THAT(failed(), Contains(StartsWith("sim0/relay0/set_relay_ch2")));
}

// The same where the hook's call was that of an observed stop, to a device that is lost since.
TEST_F(SetAsideTest, AHooksValueOfAnObservedStopDoesNotStayAfterAPressAndAClear) {
    hook({relay("set_relay_ch2")});
    stops_at = relay_hook;
    controller->hold("unknown");
    await(relay_hook);
    {
        std::lock_guard<std::mutex> lock(mutex);
        lost = {"sim0/relay0"};
        fails = {relay_hook};
    }
    auto press = press_that_waits();
    auto cleared = clear_that_waits();
    go_on();
    press.get();
    EXPECT_EQ(cleared.get(), std::nullopt);
    EXPECT_EQ(calls(), (Calls{relay_call, motor_call, temp_call, relay_hook, relay_call, motor_call, temp_call}));
}

// Nor when the stop comes in force after the hook's call.
TEST_F(SetAsideTest, AHooksValueDoesNotStayWhenTheStopComesInForce) {
    lost = {"sim0/relay0"};
    scope = "sim0/relay0";
    hook({relay("set_relay_ch2"), relay("set_relay_ch2")});
    stops_at = relay_hook;
    controller->hold("unknown");
    await(relay_hook);
    in_force = true;
    go_on();
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{motor_call, temp_call, relay_call, relay_hook, relay_call}));
}

TEST_F(SetAsideTest, ADeviceSetAsideGetsItsCallsBetweenTwoPresses) {
    lost = {"sim0/relay0"};
    stops_at = motor_call;
    auto first = press_that_waits();
    await(motor_call);
    auto second = press_that_waits();
    go_on();
    first.get();
    second.get();
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{motor_call, temp_call, relay_call, motor_call, temp_call, relay_call}));
}

// Presses that overlap: one waits whenever another is done. One device goes between two of them, each
// time the next.
TEST_F(SetAsideTest, PressesThatOverlapLetEachDeviceHaveItsTurn) {
    lost = {"sim0/relay0", "sim0/temp0"};
    stops_at = motor_call;
    auto first = press_that_waits();
    await(motor_call);
    auto second = press_that_waits();
    auto third = press_that_waits();
    go_on();
    first.get();
    second.get();
    third.get();
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{motor_call, relay_call, motor_call, temp_call, motor_call, relay_call, temp_call}));
}

// Or the next comes just after the reply, before the worker has looked.
TEST_F(SetAsideTest, PressesRightAfterEachOtherLetEachDeviceHaveItsTurn) {
    lost = {"sim0/relay0", "sim0/temp0"};
    for (int press = 0; press < 3; ++press) {
        controller->trigger("test");
    }
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{motor_call, relay_call, motor_call, temp_call, motor_call, relay_call, temp_call}));
}

// Each press would wait out its timeout again. It gets its next turn when no press waits any more.
TEST_F(SetAsideTest, ADeviceThatDidNotAnswerHoldsUpOnlyOneOfThePressesThatOverlap) {
    lost = {"sim0/relay0", "sim0/temp0"};
    fails = {relay_call, temp_call};
    stops_at = motor_call;
    std::vector<std::future<control::EstopResult>> presses;
    presses.push_back(press_that_waits());
    await(motor_call);
    for (int more = 0; more < 4; ++more) {
        presses.push_back(press_that_waits());
    }
    go_on();
    for (auto& press : presses) {
        EXPECT_EQ(press.get().called_later.size(), 2u);
    }
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{motor_call, relay_call, motor_call, temp_call, motor_call, motor_call, motor_call,
                              relay_call, temp_call}));
}

// The device's turn is due, and the worker ends before it has looked. The press would wait for ever.
TEST_F(SetAsideTest, AShutdownAtAnyMomentBetweenPressesHoldsNoneUp) {
    lost = {"sim0/relay0", "sim0/temp0"};
    for (unsigned round = 0; round < 500; ++round) {
        start();
        auto presses = std::async(std::launch::async, [this] {
            for (int press = 0; press < 4; ++press) {
                controller->trigger("test");
            }
        });
        std::this_thread::sleep_for(std::chrono::microseconds(round % 100));
        controller->finish_background_calls();
        ASSERT_EQ(presses.wait_for(std::chrono::seconds(20)), std::future_status::ready) << "in round " << round;
        EXPECT_TRUE(report().of.empty() || report().state != State::Running) << "in round " << round;
    }
}

// The clear waits for the presses before it, and so for the device between them. After the last one it
// comes first.
TEST_F(SetAsideTest, AClearThatWaitsForTwoPressesComesBeforeTheDevicesThatAreLeft) {
    lost = {"sim0/relay0", "sim0/temp0"};
    stops_at = motor_call;
    auto first = press_that_waits();
    await(motor_call);
    auto second = press_that_waits();
    auto cleared = clear_that_waits();
    go_on();
    EXPECT_EQ(cleared.get(), std::nullopt);
    EXPECT_EQ(first.get().called_later.size(), 2u);
    EXPECT_EQ(second.get().called_later.size(), 2u);
    EXPECT_EQ(calls(), (Calls{motor_call, relay_call, motor_call}));
    EXPECT_EQ(report().state, State::Dropped);
}

// It makes no call then, and the press goes on.
TEST_F(SetAsideTest, AShutdownBetweenTwoPressesHoldsNeitherUp) {
    lost = {"sim0/relay0", "sim0/temp0"};
    controller->trigger("before");  // so that there is a report
    ends_as(State::Done);
    got.clear();
    stop_at(motor_call);
    auto first = press_that_waits();
    await(motor_call);
    auto second = press_that_waits();
    stop_at(relay_call);
    await(relay_call);
    auto finished = std::async(std::launch::async, [this] { controller->finish_background_calls(); });
    EXPECT_EQ(finished.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);
    go_on();
    finished.get();
    first.get();
    EXPECT_THAT(second.get().called_later, IsEmpty());
    EXPECT_EQ(calls(), (Calls{motor_call, relay_call, motor_call}));
    EXPECT_THAT(failed(), IsEmpty()) << "the second press replies with what it did not call";
}

// It had a turn before the lost one, and that counts first.
TEST_F(SetAsideTest, ALostDeviceNotYetCalledComesBeforeOneThatHadItsTurn) {
    lost = {"sim0/motor0"};
    scope = "sim0/relay0";
    in_force = true;
    stops_at = relay_call;
    controller->trigger("first");
    await(relay_call);
    auto second = press_that_waits();
    go_on();
    second.get();
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{temp_call, relay_call, temp_call, motor_call, relay_call}));
}

// The press that waits has emptied the report, and calls the device itself.
TEST_F(SetAsideTest, AFailureIsNotReportedOnceAPressHasTakenOver) {
    lost = {"sim0/relay0"};
    fails = {relay_call};
    stops_at = relay_call;
    controller->trigger("first");
    await(relay_call);
    auto second = press_that_waits();
    {
        std::lock_guard<std::mutex> lock(mutex);
        lost.clear();
        fails.clear();
    }
    go_on();
    EXPECT_TRUE(second.get().safe_state_achieved);
    EXPECT_EQ(report().state, State::TakenOver);
    EXPECT_THAT(failed(), IsEmpty());
}

// The stop comes in force before its first call. That was no turn.
TEST_F(SetAsideTest, ADeviceThatWasLeftOutKeepsItsPlace) {
    lost = all;
    scope = "sim0/relay0 sim0/motor0 sim0/temp0";
    std::atomic<int> asked{0};  // the job whether it is lost, and then the worker as its turn begins
    std::atomic<bool> cut_off{false};
    lost_asked = [&](const std::string& device) {
        cut_off = device == "sim0/relay0" && ++asked == 2;
        return true;
    };
    in_force_asked = [&] { return cut_off.load(); };
    stops_at = motor_call;
    controller->hold("unknown");
    await(motor_call);
    auto press = press_that_waits();
    go_on();
    press.get();
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{motor_call, relay_call, temp_call, motor_call}));
    controller.reset();  // it asks the locals
}

// Whoever waits for the end of the calls must not take the calls before the last change of the status
// for all. `later`: the change comes while the worker calls a device set aside, else during a job.
TEST_F(SetAsideTest, TheStatusIsNotDoneWhileAJobWaits) {
    scope = "sim0/temp0";
    for (int round = 0; round < 400; ++round) {
        const bool later = round % 2 == 0;
        std::atomic<bool> reads_in_force{true};
        in_force_asked = [&, here = std::this_thread::get_id()] {
            if (std::this_thread::get_id() == here) {
                return !later || reads_in_force;
            }
            return later ? reads_in_force.load() : reads_in_force.exchange(false);
        };
        {
            std::lock_guard<std::mutex> lock(mutex);
            got.clear();
            lost = later ? std::set<std::string>{"sim0/motor0"} : std::set<std::string>{};
        }
        stop_at(motor_call);
        controller->hold("in force");
        await(motor_call);
        if (later) {
            reads_in_force = false;
        }
        controller->hold("unknown");
        go_on();
        ends_as(State::Done);
        ASSERT_EQ(calls(), (Calls{relay_call, motor_call, temp_call})) << "in round " << round;
        EXPECT_EQ(controller->clear(), std::nullopt);
    }
    controller.reset();  // it asks the locals
}

// A shutdown cuts a device short, and the job that waits finds nothing to do. That does not complete
// the calls.
TEST_F(SetAsideTest, AJobThatMakesNoCallsDoesNotHideThatSomeWereDropped) {
    safety.safe_state.hooks = {relay("set_relay_ch1"), relay("set_relay_ch2"), temp(20.0)};
    start();
    lost = {"sim0/relay0"};
    scope = "sim0/temp0";
    in_force = true;
    stops_at = relay_call;
    controller->hold("in force");
    await(relay_call);
    in_force = false;
    controller->hold("unknown");
    in_force = true;  // again, before the job has begun
    auto finished = std::async(std::launch::async, [this] { controller->finish_background_calls(); });
    EXPECT_EQ(finished.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);
    go_on();
    finished.get();
    EXPECT_EQ(calls(), (Calls{relay_call}));
    EXPECT_EQ(report().state, State::Dropped);
}

// Two calls to one function are two entries, as in the reply.
TEST_F(SetAsideTest, TheStatusNamesEachCallThatAClearCancels) {
    lost = {"sim0/relay0"};
    hook({relay("set_relay_ch2"), relay("set_relay_ch2")});
    stops_at = temp_call;
    auto press = press_that_waits();
    await(temp_call);
    auto cleared = clear_that_waits();
    go_on();
    EXPECT_EQ(press.get().failed_hook_calls.size(), 2u);
    EXPECT_EQ(cleared.get(), std::nullopt);
    EXPECT_EQ(report().failed_actions.size(), 3u);
}

// What the press before had set aside is not called, nor shown as due, when this one has
// called it.
TEST_F(SetAsideTest, APressLeavesNothingOfThePressBeforeIt) {
    lost = {"sim0/relay0"};
    stops_at = motor_call;
    auto first = press_that_waits();
    await(motor_call);
    auto second = press_that_waits();
    {
        std::lock_guard<std::mutex> lock(mutex);
        lost.clear();
    }
    go_on();
    first.get();
    EXPECT_TRUE(second.get().safe_state_achieved);
    EXPECT_FALSE(controller->capability().background_calls.has_value());
    EXPECT_EQ(controller->clear(), std::nullopt);

    // And from the list that the worker has begun.
    got.clear();
    scope = "sim0/relay0 sim0/temp0";
    in_force = true;
    stop_at(relay_call);
    controller->trigger("third");
    await(relay_call);
    auto fourth = press_that_waits();
    in_force = false;
    go_on();
    EXPECT_TRUE(fourth.get().safe_state_achieved);
    EXPECT_EQ(controller->clear(), std::nullopt);
    EXPECT_EQ(calls(), (Calls{motor_call, relay_call, relay_call, motor_call, temp_call}));
}

// Which may switch something on. It was not due in the stop, pressed in FAULT.
TEST_F(SetAsideTest, ARecoveryMeanwhileDoesNotAddTheHooksForLeavingManual) {
    std::string error;
    ASSERT_TRUE(mode.set_mode(automation::RuntimeMode::FAULT, error));
    lost = {"sim0/motor0", "sim0/relay0"};
    hook({relay("set_relay_ch2")}, "MANUAL", "");
    safety.safe_state.hooks = {motor(0.0), relay("set_relay_ch1")};
    start();
    stops_at = motor_call;
    controller->trigger("test");
    await(motor_call);
    ASSERT_TRUE(mode.set_mode(automation::RuntimeMode::MANUAL, error)) << error;
    go_on();
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{motor_call, relay_call}));
    EXPECT_EQ(mode.current_mode(), automation::RuntimeMode::MANUAL) << "control";
}

// Whether a device is lost may not be known. It is then called, not left to a re-assert.
TEST_F(SetAsideTest, ADeviceIsCalledWhenItCannotBeToldWhetherItHasReturned) {
    safety.safe_state.hooks = {relay("set_relay_ch1"), relay("set_relay_ch2"), motor(0.0)};
    start();
    lost = {"sim0/relay0", "sim0/motor0"};
    stops_at = relay_call;
    controller->trigger("test");
    await(relay_call);
    lost_throws = true;
    go_on();
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{relay_call, relay_hook, motor_call}));
    EXPECT_THAT(report().left_to_reassert, IsEmpty());
}

// Its re-assert makes the plan's calls, but not a hook's. The status says so, as the
// outcome is not in it.
TEST_F(SetAsideTest, ADeviceThatHasReturnedIsLeftToItsReassert) {
    for (const bool with_hook : {false, true}) {
        if (with_hook) {
            hook({motor(1.0)});
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            got.clear();
            lost = {"sim0/relay0", "sim0/motor0"};
        }
        stop_at(relay_call);
        controller->trigger("test");
        await(relay_call);
        {
            std::lock_guard<std::mutex> lock(mutex);
            lost.erase("sim0/motor0");
        }
        go_on();
        ends_as(State::Done);
        EXPECT_EQ(calls(),
                  with_hook ? (Calls{temp_call, relay_call, motor_call, motor_call}) : (Calls{temp_call, relay_call}));
        EXPECT_THAT(failed(), IsEmpty());
        EXPECT_EQ(report().left_to_reassert, with_hook ? Calls{} : Calls{"sim0/motor0"});
    }
}

TEST_F(SetAsideTest, ADeviceThatACallBringsBackGetsTheRestFromItsReassert) {
    safety.safe_state.hooks = {relay("set_relay_ch1"), relay("set_relay_ch2")};
    start();
    lost = {"sim0/relay0"};
    returns_at = relay_call;
    controller->trigger("test");
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{relay_call}));
    EXPECT_THAT(report().left_to_reassert, ElementsAre("sim0/relay0"));
    controller->trigger("again");
    EXPECT_THAT(report().left_to_reassert, IsEmpty()) << "the press has called it";
}

// A shutdown comes before the hook's call that is left.
TEST_F(SetAsideTest, ADeviceLeftToItsReassertIsNamedWhenItsOtherCallsAreDropped) {
    safety.safe_state.hooks = {relay("set_relay_ch1"), relay("set_relay_ch1")};
    start();
    hook({relay("set_relay_ch2")});
    lost = {"sim0/relay0"};
    returns_at = relay_call;
    stops_at = relay_call;
    controller->trigger("test");
    await(relay_call);
    auto finished = std::async(std::launch::async, [this] { controller->finish_background_calls(); });
    EXPECT_EQ(finished.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);
    go_on();
    finished.get();
    EXPECT_EQ(calls(), (Calls{relay_call}));
    EXPECT_EQ(report().state, State::Dropped);
    EXPECT_THAT(failed(), ElementsAre("sim0/relay0/set_relay_ch2: not called: the runtime shuts down"));
    EXPECT_THAT(report().left_to_reassert, ElementsAre("sim0/relay0"));
}

// Also behind one that has just had its calls.
TEST_F(SetAsideTest, ADeviceThatDidNotAnswerComesLastInTheNextPress) {
    safety.safe_state.hooks = {motor(0.0), relay("set_relay_ch1"), relay("set_relay_ch2")};
    start();
    lost = {"sim0/relay0", "sim0/motor0"};
    fails = {motor_call};
    stops_at = relay_call;
    controller->trigger("first");
    await(relay_call);
    auto second = press_that_waits();
    go_on();
    second.get();
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{motor_call, relay_call, relay_hook, relay_call, relay_hook, motor_call}));
}

// A press that comes as the turn begins, before its first call.
TEST_F(SetAsideTest, ATurnThatHasBegunMakesItsCallsBeforeAPress) {
    safety.safe_state.hooks = {relay("set_relay_ch1"), motor(0.0), temp(20.0)};
    start();
    lost = all;
    std::future<control::EstopResult> second;
    std::atomic<int> asked{0};  // the first press asks for the relay, and then the worker as its turn begins
    std::atomic<bool> waits{false};
    lost_asked = [&](const std::string& device) {
        if (device == "sim0/relay0" && ++asked == 2) {
            second = press_that_waits();
            waits = true;
        }
        return true;
    };
    controller->trigger("first");
    until([&] { return waits.load(); });
    second.get();
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{relay_call, motor_call, temp_call, relay_call}));
    controller.reset();  // it asks the locals
}

// Somebody presses again during every device's turn. Each gets all its calls, and has its turn
// before another has its second.
TEST_F(SetAsideTest, PressingAgainAndAgainKeepsNoDeviceWaiting) {
    safety.safe_state.hooks = {relay("set_relay_ch1"), relay("set_relay_ch2"), motor(0.0), temp(20.0)};
    start();
    lost = all;
    const Calls round{relay_call, relay_hook, motor_call, temp_call};
    const auto begins = [](std::size_t turn) {
        return turn / 3 * 4 + std::array<std::size_t, 3>{1, 3, 4}.at(turn % 3);
    };
    stops_at_call = begins(0);
    controller->trigger("first");
    for (std::size_t turn = 0; turn < 20; ++turn) {
        await_calls(begins(turn));
        auto next = press_that_waits();
        {
            std::lock_guard<std::mutex> lock(mutex);
            stops_at_call = begins(turn + 1);
            changed.notify_all();
        }
        next.get();
    }
    await_calls(begins(20));
    const auto by_then = calls();
    for (std::size_t i = 0; i < by_then.size(); ++i) {
        EXPECT_EQ(by_then[i], round[i % 4]) << i;
    }
    go_on();
    ends_as(State::Done);
    EXPECT_EQ(controller->clear(), std::nullopt);

    // That order ends with the stop.
    got.clear();
    controller->trigger("the next stop");
    ends_as(State::Done);
    EXPECT_EQ(calls(), round);
}

// The pause is for the polls. What a press sets aside may have power, so it does not wait for
// the end of the one before.
TEST_F(SetAsideTest, APressDoesNotWaitOutThePauseOfThePressBefore) {
    lost = {"sim0/relay0", "sim0/motor0"};
    stops_at = relay_call;
    controller->trigger("first");
    await(relay_call);
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    auto second = press_that_waits();
    go_on();
    second.get();
    await(relay_call, 2);
    EXPECT_LT(made_at.at(3) - made_at.at(2), std::chrono::milliseconds(500)) << "after the press's own last call";
}

// The pause ends right after the worker has asked whether it has. If it asked again to choose how
// to wait, it would sleep with nobody to wake it.
TEST_F(SetAsideTest, NoDeviceIsLeftWhenAPauseEndsAsTheWorkerLooks) {
    using Clock = std::chrono::steady_clock;
    controller.reset();
    std::atomic<int> looks{0};
    pause_clock = [&] { return ++looks % 2 == 1 ? Clock::time_point::min() : Clock::time_point::max(); };
    start();
    lost = all;
    controller->trigger("test");
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{relay_call, motor_call, temp_call}));
    EXPECT_GE(looks, 4) << "control";
    controller.reset();  // it asks the locals
}

// The same by chance: each turn is so short that the pause ends at any point of that.
TEST_F(SetAsideTest, NoDeviceIsLeftAfterManyShortTurns) {
    fails = {relay_call, motor_call, temp_call};
    for (int round = 0; round < 3000; ++round) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            lost = all;
        }
        controller->trigger("test");
        ends_as(State::Done);
        if (HasFatalFailure()) {
            FAIL() << "the devices that were left got no calls, in round " << round;
        }
        EXPECT_EQ(controller->clear(), std::nullopt);
    }
}

// It is asked once. A device that is lost between two questions would get no calls and not be
// set aside either.
TEST_F(SetAsideTest, ADeviceThatIsLostJustAfterItWasAskedAboutIsCalled) {
    std::atomic<int> asked{0};
    lost_asked = [&](const std::string& handle) { return handle == "sim0/relay0" && ++asked > 1; };
    const auto result = controller->trigger("test");
    EXPECT_TRUE(result.safe_state_achieved);
    EXPECT_EQ(calls(), (Calls{relay_call, motor_call, temp_call}));
    controller.reset();  // it asks the locals
}

// Its hooks are one sequence, with the safe state's calls after the last. Without the worker,
// where lost devices are called last.
TEST_F(SetAsideTest, ADeviceThatIsLostBetweenTwoOfItsHooksKeepsItsSequence) {
    start(false);
    hook({relay("set_relay_ch2"), relay("set_relay_ch2"), motor(1.0)});
    std::atomic<int> asked{0};
    lost_asked = [&](const std::string& handle) { return handle == "sim0/relay0" && ++asked > 2; };
    controller->trigger("test");
    EXPECT_EQ(calls(),
              (Calls{relay_call, motor_call, temp_call, relay_hook, relay_hook, relay_call, motor_call, motor_call}));
    controller.reset();  // it asks the locals
}

// The status is lost, comes in force and is lost again: the devices of the scope get their
// calls again, and the status says how these went.
TEST_F(SetAsideTest, TheReportOfADeviceIsThatOfItsLastCalls) {
    scope = "sim0/relay0 sim0/motor0 sim0/temp0";
    lost = {"sim0/relay0", "sim0/motor0", "sim0/temp0"};
    fails = {relay_call};
    stops_at = relay_call;
    std::atomic<bool> again{false};
    in_force_asked = [&] {  // from the first call on
        std::lock_guard<std::mutex> lock(mutex);
        return !again && !got.empty();
    };
    controller->hold("unknown");
    await(relay_call);
    {
        std::lock_guard<std::mutex> lock(mutex);
        lost.erase("sim0/motor0");
    }
    go_on();
    ends_as(State::Done);
    EXPECT_THAT(failed(), ElementsAre(StartsWith("sim0/relay0/set_relay_ch1: Provider call failed")));
    EXPECT_THAT(report().left_to_reassert, ElementsAre("sim0/motor0"));
    EXPECT_THAT(report().skipped_devices, ElementsAre("sim0/temp0")) << "the relay has had its calls";
    {
        std::lock_guard<std::mutex> lock(mutex);
        fails.clear();
    }
    again = true;
    controller->hold("unknown again");
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{relay_call, motor_call, temp_call, relay_call}));
    EXPECT_THAT(failed(), IsEmpty());
    EXPECT_THAT(report().left_to_reassert, IsEmpty());
    EXPECT_THAT(report().skipped_devices, IsEmpty());
    controller.reset();  // it asks the locals
}

// The same when it is back by then, and the job of the stop calls it itself.
TEST_F(SetAsideTest, AFailureGoesWhenALaterJobCallsTheDevice) {
    scope = "sim0/relay0 sim0/motor0";
    lost = {"sim0/relay0", "sim0/motor0"};
    fails = {relay_call};
    std::atomic<bool> again{false};
    in_force_asked = [&] {  // so that the motor is left out
        std::lock_guard<std::mutex> lock(mutex);
        return !again && std::ranges::count(got, relay_call) > 0;
    };
    controller->hold("unknown");
    ends_as(State::Done);
    EXPECT_EQ(report().failed_actions.size(), 1u);
    {
        std::lock_guard<std::mutex> lock(mutex);
        fails.clear();
        lost.clear();
    }
    again = true;
    controller->hold("unknown again");
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{temp_call, relay_call, relay_call, motor_call}));
    EXPECT_THAT(failed(), IsEmpty());
    controller.reset();  // it asks the locals
}

// It got none this time, so what was said of its calls before is still so.
TEST_F(SetAsideTest, AFailureStaysWhenTheDeviceIsLeftOutTheNextTime) {
    scope = "sim0/relay0 sim0/motor0";
    lost = {"sim0/relay0", "sim0/motor0"};
    fails = {relay_call};
    std::atomic<bool> again{false};
    in_force_asked = [&] {  // from the first call to the relay on, and then from that to the motor on
        std::lock_guard<std::mutex> lock(mutex);
        return std::ranges::count(got, again ? motor_call : relay_call) > 0;
    };
    controller->hold("unknown");
    ends_as(State::Done);
    EXPECT_THAT(report().skipped_devices, ElementsAre("sim0/motor0"));
    again = true;
    controller->hold("unknown again");
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{temp_call, relay_call, motor_call}));
    EXPECT_THAT(failed(), ElementsAre(StartsWith("sim0/relay0/set_relay_ch1: Provider call failed")));
    EXPECT_THAT(report().skipped_devices, ElementsAre("sim0/relay0"));
    controller.reset();  // it asks the locals
}

TEST_F(SetAsideTest, AnObservedStopCallsALostDeviceLastToo) {
    lost = {"sim0/relay0"};
    scope = "sim0/temp0";
    in_force = true;
    hook({relay("set_relay_ch2")});
    stops_at = relay_call;
    controller->hold("in force");
    await(relay_call);
    EXPECT_EQ(report().of, "observed_stop");
    EXPECT_EQ(report().state, State::Running);
    EXPECT_THAT(failed(), IsEmpty());
    go_on();
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{motor_call, relay_call, relay_hook, relay_call}));
    EXPECT_THAT(report().skipped_devices, ElementsAre("sim0/temp0"));
}

// #1230: the stop in force cuts it off. When the signal is lost again, it may have power.
TEST_F(SetAsideTest, ALostDeviceOfTheScopeFollowsTheStatusUntilItsTurn) {
    lost = {"sim0/relay0", "sim0/motor0"};
    scope = "sim0/motor0";
    stops_at = relay_call;
    controller->hold("unknown");
    await(relay_call);
    in_force = true;
    controller->hold("in force");
    go_on();
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{temp_call, relay_call}));
    EXPECT_THAT(report().skipped_devices, ElementsAre("sim0/motor0"));
    in_force = false;
    controller->hold("unknown");
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{temp_call, relay_call, motor_call}));
    EXPECT_THAT(report().skipped_devices, IsEmpty());
}

// It may turn while the device's turn ends: the hold for it finds no call due yet.
TEST_F(SetAsideTest, AStatusThatTurnsBackAsADeviceIsLeftOutMakesItsCallsDue) {
    lost = {"sim0/relay0", "sim0/motor0"};
    scope = "sim0/motor0";
    stops_at = relay_call;
    controller->hold("unknown");
    await(relay_call);  // so the job has ended
    in_force_asked = [this, here = std::this_thread::get_id()] {
        if (std::this_thread::get_id() != here && in_force) {
            in_force_asked = nullptr;
            in_force = false;
            std::async(std::launch::async, [this] { controller->hold("unknown again"); }).get();
            return true;  // as it was when asked
        }
        return in_force.load();
    };
    in_force = true;
    go_on();
    await(motor_call);
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{temp_call, relay_call, motor_call}));
}

// The stop is released while the device's turn ends, so no hold follows. One that came before that
// turn does not count: it was for a status that the device's turn has seen.
TEST_F(SetAsideTest, AReleaseAsADeviceIsLeftOutMakesNoCallsDue) {
    lost = {"sim0/relay0", "sim0/motor0"};
    scope = "sim0/motor0";
    stops_at = relay_call;
    controller->hold("unknown");
    await(relay_call);  // so the job has ended
    std::atomic<bool> released{false};
    in_force_asked = [&, here = std::this_thread::get_id()] {
        return std::this_thread::get_id() == here ? !released : !released.exchange(true);
    };
    controller->hold("in force");
    go_on();
    ends_as(State::Done);
    EXPECT_EQ(controller->clear(), std::nullopt);
    EXPECT_TRUE(released) << "control: the motor was asked about";
    EXPECT_EQ(calls(), (Calls{temp_call, relay_call}));
    EXPECT_THAT(report().skipped_devices, ElementsAre("sim0/motor0"));
    controller.reset();  // it asks the locals
}

// A job that has nothing to do says nothing of the devices that are left.
TEST_F(SetAsideTest, TheStatusIsRunningWhileDevicesAreLeft) {
    safety.safe_state.hooks = {relay("set_relay_ch1"), relay("set_relay_ch2"), motor(0.0), temp(20.0)};
    start();
    lost = {"sim0/relay0", "sim0/motor0"};
    scope = "sim0/temp0";
    in_force = true;
    stops_at = relay_call;
    controller->hold("in force");
    await(relay_call);
    in_force = false;
    controller->hold("unknown");
    in_force = true;  // before the job has begun
    {
        std::lock_guard<std::mutex> lock(mutex);
        stops_at = motor_call;
        changed.notify_all();
    }
    await(motor_call);
    EXPECT_EQ(report().state, State::Running);
    go_on();
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{relay_call, relay_hook, motor_call}));
}

// What was dropped is no longer said of the stop after it.
TEST_F(SetAsideTest, AStopAfterOneWhoseCallsWereDroppedEndsAsDone) {
    scope = "sim0/temp0";
    in_force = true;
    controller->hold("in force");
    ends_as(State::Done);
    in_force = false;
    in_force_asked = [here = std::this_thread::get_id()]() -> bool {
        if (std::this_thread::get_id() != here) {
            throw std::runtime_error("not known");
        }
        return false;
    };
    controller->hold("unknown, and the job fails");
    ends_as(State::Dropped);
    in_force_asked = nullptr;
    lost = {"sim0/relay0"};
    controller->trigger("test");
    ends_as(State::Done);
}

// The job of an observed stop goes ahead of the devices that are left.
TEST_F(SetAsideTest, AChangeOfTheStatusMakesItsCallsBeforeTheNextDeviceSetAside) {
    lost = {"sim0/relay0", "sim0/motor0"};
    scope = "sim0/temp0";
    in_force = true;
    stops_at = relay_call;
    controller->hold("in force");
    await(relay_call);
    in_force = false;
    controller->hold("unknown");
    go_on();
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{relay_call, temp_call, motor_call}));
}

TEST_F(SetAsideTest, AStopObservedWhileAPressesDevicesAreCalledAddsNoCalls) {
    lost = {"sim0/relay0"};
    stops_at = relay_call;
    controller->trigger("test");
    await(relay_call);
    controller->hold("unknown");
    go_on();
    ends_as(State::Done);
    EXPECT_EQ(report().of, "pressed_stop");
    EXPECT_EQ(calls(), (Calls{motor_call, temp_call, relay_call}));
}

TEST_F(SetAsideTest, AShutdownDropsThemAfterTheCallInProgress) {
    safety.safe_state.hooks = {relay("set_relay_ch1"), relay("set_relay_ch2"), temp(20.0)};
    start();
    lost = all;
    stops_at = relay_call;
    controller->trigger("test");
    await(relay_call);
    std::promise<void> begun;
    auto finished = std::async(std::launch::async, [&] {
        begun.set_value();
        controller->finish_background_calls();
    });
    begun.get_future().wait();
    EXPECT_EQ(finished.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);
    go_on();
    finished.get();
    EXPECT_EQ(calls(), (Calls{relay_call}));
    EXPECT_EQ(report().state, State::Dropped);
    EXPECT_THAT(failed(), Contains("sim0/temp0/set_setpoint: not called: the runtime shuts down"));
    EXPECT_EQ(controller->clear(), std::nullopt) << "a clear waits for nothing";
    // Nobody is there to call them now.
    EXPECT_THAT(controller->trigger("test").called_later, IsEmpty());
    EXPECT_EQ(controller->clear(), std::nullopt);
}

// No more of the hook's, but the safe state's, as the hook's value may be on any of its outputs.
TEST_F(SetAsideTest, AShutdownWaitsForTheSafeStateThatFollowsAHooksCall) {
    safety.safe_state.hooks = {relay("set_relay_ch1"), relay("set_relay_ch1"), temp(20.0)};
    start();
    hook({relay("set_relay_ch2"), relay("set_relay_ch2")});
    lost = all;
    stops_at = relay_hook;
    controller->trigger("test");
    await(relay_hook);
    auto finished = std::async(std::launch::async, [this] { controller->finish_background_calls(); });
    EXPECT_EQ(finished.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);
    go_on();
    finished.get();
    EXPECT_EQ(calls(), (Calls{relay_call, relay_call, relay_hook, relay_call, relay_call}));
    EXPECT_EQ(report().state, State::Dropped);
    EXPECT_THAT(failed(), ElementsAre("sim0/relay0/set_relay_ch2: not called: the runtime shuts down",
                                      "sim0/temp0/set_setpoint: not called: the runtime shuts down"));
}

TEST_F(SetAsideTest, TheDestructorWaitsForOneCallAtMost) {
    safety.safe_state.hooks = {relay("set_relay_ch1"), relay("set_relay_ch2"), temp(20.0)};
    start();
    lost = all;
    stops_at = relay_call;
    controller->trigger("test");
    await(relay_call);
    auto gone = std::async(std::launch::async, [this] { controller.reset(); });
    EXPECT_EQ(gone.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);
    go_on();
    gone.get();
    EXPECT_EQ(calls(), (Calls{relay_call}));
}

// #1231: the emergency stop in force may have cut their power, and then the press would
// wait for each. One that still has power is turned off all the same.
TEST_F(SetAsideTest, APressInForceCallsTheDevicesOfTheScopeAfterFault) {
    scope = "sim0/relay0";
    in_force = true;
    hook({relay("set_relay_ch2")});
    stops_at = relay_call;
    const auto result = controller->trigger("test");
    EXPECT_TRUE(result.fault_ok);
    EXPECT_FALSE(result.safe_state_achieved) << "not known yet";
    EXPECT_THAT(result.called_later, ElementsAre("sim0/relay0"));
    EXPECT_THAT(result.actions.at(0).error, HasSubstr("the emergency stop in force may have cut the power of"));
    in_force = false;  // it is called whatever the status by then
    go_on();
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{motor_call, temp_call, relay_call, relay_hook, relay_call}));
    EXPECT_THAT(fault_by_then, ElementsAre(false, false, true, true, true));
    EXPECT_THAT(failed(), IsEmpty());
    EXPECT_THAT(report().skipped_devices, IsEmpty());

    // An observed stop sends them nothing, as before (#1230).
    EXPECT_EQ(controller->clear(), std::nullopt);
    in_force = true;
    controller->hold("in force");
    ends_as(State::Done);
    EXPECT_EQ(calls().size(), 7u);
    EXPECT_THAT(report().skipped_devices, ElementsAre("sim0/relay0"));
}

TEST_F(SetAsideTest, APressCallsTheScopeAtOnceUnlessTheStopReadsInForce) {
    scope = "sim0/relay0";
    EXPECT_TRUE(controller->trigger("unknown").safe_state_achieved);
    in_force_throws = true;
    EXPECT_TRUE(controller->trigger("it cannot be told").safe_state_achieved);
    EXPECT_THAT(fault_by_then, ElementsAre(false, false, false, true, true, true));
    EXPECT_FALSE(controller->capability().background_calls.has_value());
}

// Its calls are then made again from the first, as the hooks' are due.
TEST_F(SetAsideTest, ADeviceIsSetAsideWhenTheStopComesInForceDuringThePress) {
    scope = "sim0/relay0";
    hook({relay("set_relay_ch2")});
    stops_at = motor_call;
    auto press = press_that_waits();
    await(motor_call);
    in_force = true;
    go_on();
    const auto result = press.get();
    EXPECT_THAT(result.called_later, ElementsAre("sim0/relay0"));
    EXPECT_TRUE(result.actions.at(0).success);
    EXPECT_FALSE(result.safe_state_achieved) << "a hook's call and the safe state's again are to come";
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{relay_call, motor_call, temp_call, relay_call, relay_hook, relay_call}));
}

// So that the clear that cancels the rest finds them done.
TEST_F(SetAsideTest, DevicesWhoseReadsStillWorkComeBeforeLostOnes) {
    lost = {"sim0/relay0", "sim0/motor0"};
    scope = "sim0/temp0";
    in_force = true;
    EXPECT_THAT(controller->trigger("test").called_later, ElementsAre("sim0/relay0", "sim0/motor0", "sim0/temp0"));
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{temp_call, relay_call, motor_call}));
}

// The worker has gone by the time the press ends.
TEST_F(SetAsideTest, AShutdownDuringAPressDropsWhatItSetsAside) {
    lost = {"sim0/relay0"};
    stops_at = motor_call;
    auto press = press_that_waits();
    await(motor_call);
    controller->finish_background_calls();
    go_on();
    EXPECT_THAT(press.get().called_later, ElementsAre("sim0/relay0"));
    EXPECT_EQ(report().state, State::Dropped);
    EXPECT_THAT(failed(), ElementsAre("sim0/relay0/set_relay_ch1: not called: the runtime shuts down"));
}

// Nobody waits for them, so the polls that do go first, and the devices on one provider do
// not follow each other at once.
TEST_F(SetAsideTest, TheCallsAfterFaultDoNotGoAheadOfThePolls) {
    lost = {"sim0/relay0", "sim0/motor0"};
    hook({relay("set_relay_ch2")});
    stops_at = relay_call;
    controller->trigger("test");
    await(relay_call);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    go_on();
    ends_as(State::Done);
    EXPECT_EQ(calls(), (Calls{temp_call, relay_call, relay_hook, relay_call, motor_call}));
    using provider::Priority;
    EXPECT_THAT(mock_provider->priorities,
                ElementsAre(Priority::Stop, Priority::Rest, Priority::Rest, Priority::Rest, Priority::Rest));
    EXPECT_GE(made_at.at(4) - made_at.at(3), std::chrono::milliseconds(50))
        << "the pause is as long as the calls to the device before took";
}

// Without a plan for the devices that are left, or for the calls before them.
TEST_F(SetAsideTest, CallsLeftOutForWantOfAPlanAreNotDone) {
    if (!registry::check::enabled()) {
        GTEST_SKIP() << "only a build with ANOLIS_CHECK_INVENTORY can make the plan throw";
    }
    lost = {"sim0/relay0"};
    hook({relay("set_relay_ch2")});
    for (const int without : {1, 2}) {  // the press has the first; or the hold, in both its passes
        controller->prepare_plan();
        // No longer the plan that is kept, as the motor is not driven with this.
        auto& duty = safety.safe_state.hooks.at(1).args.at("duty");
        duty = automation::ParameterValue{99.0};
        std::atomic<int> asked{0};
        const auto previous =
            registry::check::set_difference_handler([&](const char*, const std::string&, const std::string&) {
                const int nth = ++asked;
                if (without == 1 ? nth > 1 : nth <= 2) {
                    throw std::runtime_error("no plan");
                }
            });
        stop_at(relay_hook);
        if (without == 1) {
            controller->trigger("test");
        } else {
            controller->hold("unknown");
        }
        await(relay_hook);
        registry::check::set_difference_handler([](const char*, const std::string&, const std::string&) {});
        go_on();
        ends_as(State::Dropped);
        duty = automation::ParameterValue{0.0};
        registry::check::set_difference_handler(previous);
        EXPECT_EQ(controller->clear(), std::nullopt);
        std::lock_guard<std::mutex> lock(mutex);
        got.clear();
    }
}

// Presses, observed stops and clears at once, with devices that are lost or do not answer. In
// whatever order they come, the safe state follows a hook's call, and the worker comes to rest.
TEST_F(SetAsideTest, InAnyOrderNoHooksValueStaysAndTheWorkerComesToRest) {
    hook({relay("set_relay_ch2")});
    int hooks_called = 0;
    for (unsigned round = 0; round < 300; ++round) {
        std::mt19937 random(round);
        const auto some = [&](const std::set<std::string>& of) {
            std::set<std::string> chosen;
            std::ranges::copy_if(of, std::inserter(chosen, chosen.end()),
                                 [&](const auto&) { return random() % 2 == 0; });
            return chosen;
        };
        {
            std::lock_guard<std::mutex> lock(mutex);
            got.clear();
            lost = some(all);
            fails = some({relay_call, relay_hook, motor_call});
        }
        scope = random() % 2 == 0 ? "sim0/relay0" : "sim0/motor0 sim0/temp0";
        in_force = false;
        const auto thrice = [&](const std::function<void(unsigned)>& step) {
            return std::async(std::launch::async, [step, own = std::mt19937(random())]() mutable {
                for (int i = 0; i < 3; ++i) {
                    std::this_thread::sleep_for(std::chrono::microseconds(own() % 200));
                    step(own());
                }
            });
        };
        auto presses = thrice([&](unsigned) { controller->trigger("test"); });
        auto holds = thrice([&](unsigned number) {
            in_force = number % 2 == 0;
            controller->hold("observed");
        });
        auto clears = thrice([&](unsigned) { controller->clear(); });
        presses.get();
        holds.get();
        clears.get();
        until([&] { return report().state != State::Running || report().of.empty(); });
        ASSERT_FALSE(HasFatalFailure()) << "a device was forgotten in round " << round;
        EXPECT_EQ(controller->clear(), std::nullopt);
        const auto made = calls();
        const auto hook_call = std::find(made.rbegin(), made.rend(), relay_hook);
        hooks_called += hook_call != made.rend() ? 1 : 0;
        ASSERT_TRUE(hook_call == made.rend() || std::find(made.rbegin(), hook_call, relay_call) != hook_call)
            << "the hook's value stayed in round " << round;
    }
    EXPECT_GT(hooks_called, 100) << "control";
}

// The same with somebody who presses at any moment, and devices that answer, fail or do not answer.
// None begins for the second time while another has not begun, and the relay gets its second call
// unless the first was not answered.
TEST_F(SetAsideTest, AtAnyPaceOfPressingEachDeviceHasItsTurn) {
    safety.safe_state.hooks = {relay("set_relay_ch1"), relay("set_relay_ch2"), motor(0.0), temp(20.0)};
    start();
    int second_turns = 0;
    for (unsigned round = 0; round < 200; ++round) {
        std::mt19937 random(round);
        {
            std::lock_guard<std::mutex> lock(mutex);
            got.clear();
            lost = all;
            fails.clear();
            for (const auto& call : {relay_call, relay_hook, motor_call}) {
                if (random() % 3 == 0) {
                    fails.insert(call);
                }
            }
            on_call = [own = std::mt19937(random())](const std::string&) mutable {
                return std::chrono::microseconds(own() % 200);
            };
        }
        code = random() % 2 == 0 ? anolis::deviceprovider::v1::Status_Code_CODE_INTERNAL
                                 : anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE;
        for (int i = 0; i < 8; ++i) {
            controller->trigger("test");
            std::this_thread::sleep_for(std::chrono::microseconds(random() % 200));
        }
        ends_as(State::Done);
        ASSERT_FALSE(HasFatalFailure());
        EXPECT_EQ(controller->clear(), std::nullopt);

        std::map<std::string, int> begun;  // by the first call of a device's turn
        const auto made = calls();
        const bool goes_on =
            !fails.contains(relay_call) || code == anolis::deviceprovider::v1::Status_Code_CODE_INTERNAL;
        for (std::size_t i = 0; i < made.size(); ++i) {
            if (made[i] == relay_call) {
                ASSERT_EQ(i + 1 < made.size() && made[i + 1] == relay_hook, goes_on) << "in round " << round;
            }
            if (made[i] != relay_hook && ++begun[made[i]] > 1) {
                ASSERT_EQ(begun.size(), 3u) << made[i] << " begins again in round " << round;
                ++second_turns;
            }
        }
    }
    EXPECT_GT(second_turns, 100) << "control";
}

// A press that comes before the worker leaves it nothing, or a clear would wait for ever.
TEST_F(SetAsideTest, WithoutTheWorkerAStopSetsNothingAside) {
    start(false);
    lost = {"sim0/relay0", "sim0/motor0"};
    hook({motor(1.0)});
    const auto result = controller->trigger("test");
    EXPECT_THAT(result.called_later, IsEmpty());
    EXPECT_EQ(calls(), (Calls{temp_call, motor_call, motor_call}));
    EXPECT_EQ(controller->clear(), std::nullopt);
    EXPECT_FALSE(controller->capability().background_calls.has_value());
}

// Setpoints that all dispatch win over zero_is_safe for every output: a
// uniform plan keeps the kind `setpoints`, and no zero is sent.
TEST_F(SafeStateInventoryTest, DispatchableSetpointsDriveEveryOutputAndZeroIsUnused) {
    safety.safe_state.setpoints = {relay("set_relay_ch1"), relay("set_relay_ch2"), motor(0.0), temp(20.0)};
    safety.safe_state.zero_is_safe = true;
    auto controller = make_controller();

    EXPECT_CALL(*mock_provider, call("relay0", _, "set_relay_ch1", _, _)).WillOnce(Return(true));
    EXPECT_CALL(*mock_provider, call("relay0", _, "set_relay_ch2", _, _)).WillOnce(Return(true));
    EXPECT_CALL(*mock_provider, call("motor0", _, "set_motor_duty", _, _)).WillOnce(Return(true));
    EXPECT_CALL(*mock_provider,
                call("temp0", _, "set_setpoint",
                     Truly([](const ValueMap& args) { return args.at("value").double_value() == 20.0; }), _))
        .WillOnce(Return(true));
    const auto result = controller->trigger("test");
    EXPECT_EQ(result.kind, control::SafeStateKind::Setpoints);
    EXPECT_EQ(result.actions.size(), 4u);
    EXPECT_TRUE(result.safe_state_achieved);
    EXPECT_TRUE(controller->capability().uncovered_functions.empty());
}

TEST(ModeHookRequestTest, TagsOnlyTransitionsIntoFault) {
    runtime::ModeTransitionCallConfig call;
    call.device_handle = "sim0/heater";
    call.function_name = "set_output";
    EXPECT_TRUE(runtime::mode_hook_request(call, automation::RuntimeMode::FAULT).fault_entry_hook);
    EXPECT_TRUE(runtime::mode_hook_request(call, automation::RuntimeMode::FAULT).makes_safe);
    for (auto next : {automation::RuntimeMode::MANUAL, automation::RuntimeMode::AUTO, automation::RuntimeMode::IDLE}) {
        const auto request = runtime::mode_hook_request(call, next);
        EXPECT_FALSE(request.fault_entry_hook);
        EXPECT_TRUE(request.is_automated);
        EXPECT_FALSE(request.safe_state);
    }
}

// #1201, #1207: a call on a change to FAULT, unless its hook leaves IDLE or MANUAL for any mode.
TEST(ModeHookRequestTest, WhichHookCallsAreSentInAnyMode) {
    using automation::RuntimeMode;
    const automation::ModeManager mode(RuntimeMode::MANUAL);
    const auto passes = [&mode](const char* from, const char* to, RuntimeMode prev, RuntimeMode next) {
        runtime::ModeTransitionHookConfig hook;
        hook.from = from;
        hook.to = to;
        return runtime::mode_hook_request(hook, {}, prev, next, mode).sent_in_any_mode;
    };
    for (const auto prev : {RuntimeMode::IDLE, RuntimeMode::MANUAL, RuntimeMode::AUTO}) {
        const char* leaving = automation::mode_to_string(prev);
        for (const char* from : {"", "*", leaving}) {
            EXPECT_TRUE(passes(from, "FAULT", prev, RuntimeMode::FAULT)) << leaving << " from: " << from;
        }
        for (const char* to : {"", "*"}) {
            EXPECT_TRUE(passes("", to, prev, RuntimeMode::FAULT)) << leaving;
            EXPECT_TRUE(passes("*", to, prev, RuntimeMode::FAULT)) << leaving;
            EXPECT_EQ(passes(leaving, to, prev, RuntimeMode::FAULT), prev == RuntimeMode::AUTO) << leaving;
        }
    }
    EXPECT_FALSE(passes("", "", RuntimeMode::MANUAL, RuntimeMode::AUTO));
    EXPECT_FALSE(passes("", "", RuntimeMode::AUTO, RuntimeMode::MANUAL));
}

// #1201, #1212: into FAULT or out of AUTO. MANUAL -> IDLE and the changes toward
// actuation are neither.
TEST(ModeHookRequestTest, WhichHookCallsPassTheMinimumInterval) {
    using automation::RuntimeMode;
    const automation::ModeManager mode(RuntimeMode::MANUAL);
    const auto passes = [&mode](RuntimeMode prev, RuntimeMode next) {
        return runtime::mode_hook_request({}, prev, next, mode).passes_min_interval;
    };
    EXPECT_TRUE(passes(RuntimeMode::AUTO, RuntimeMode::MANUAL));
    EXPECT_TRUE(passes(RuntimeMode::AUTO, RuntimeMode::FAULT));
    EXPECT_TRUE(passes(RuntimeMode::MANUAL, RuntimeMode::FAULT));
    EXPECT_TRUE(passes(RuntimeMode::IDLE, RuntimeMode::FAULT));
    EXPECT_FALSE(passes(RuntimeMode::MANUAL, RuntimeMode::IDLE));
    EXPECT_FALSE(passes(RuntimeMode::MANUAL, RuntimeMode::AUTO));
    EXPECT_FALSE(passes(RuntimeMode::IDLE, RuntimeMode::MANUAL));
    EXPECT_FALSE(passes(RuntimeMode::FAULT, RuntimeMode::MANUAL));
}

// #1196: a hook of a change toward actuation carries when the change was asked
// for. The others, which make outputs safe by convention, pass a cleared stop.
TEST(ModeHookRequestTest, OnlyAHookTowardActuationCarriesWhenItsChangeWasAskedFor) {
    using automation::RuntimeMode;
    runtime::ModeTransitionCallConfig call;
    call.device_handle = "sim0/heater";
    call.function_name = "set_output";
    automation::ModeManager mode(RuntimeMode::MANUAL);
    std::vector<control::CallRequest> made;
    mode.on_before_mode_change([&](RuntimeMode prev, RuntimeMode next, std::string&) {
        made.push_back(runtime::mode_hook_request(call, prev, next, mode));
        return true;
    });
    std::string error;
    for (const auto& [next, toward] : std::vector<std::pair<RuntimeMode, bool>>{{RuntimeMode::AUTO, true},
                                                                                {RuntimeMode::MANUAL, false},
                                                                                {RuntimeMode::IDLE, false},
                                                                                {RuntimeMode::MANUAL, true},
                                                                                {RuntimeMode::FAULT, false},
                                                                                {RuntimeMode::MANUAL, true}}) {
        ASSERT_TRUE(mode.set_mode(next, error, nullptr, control::StopMark{7, false})) << error;
        EXPECT_EQ(made.back().makes_safe, !toward) << automation::mode_to_string(next);
        ASSERT_EQ(made.back().asked.has_value(), toward) << automation::mode_to_string(next);
        if (toward) {
            EXPECT_EQ(made.back().asked->stops, 7U);
        }
    }
    EXPECT_FALSE(mode.stop_mark_at_current_transition().has_value()) << "it must not outlive the change";
}

// anolishq/anolis#461: at startup, a call to a device its provider reports
// missing is skipped with the provider's reason. A handle no provider reports
// (here a typo) is still issued and fails, so a wrong hook stays visible.
TEST_F(SafeStateTest, StartupRunSkipsOnlyDevicesTheirProviderReportsMissing) {
    RegisterActuator();
    safety.safe_state.hooks.push_back(make_call("sim0/heater", "set_output"));
    safety.safe_state.hooks.push_back(make_call("sim0/rlht0", "set_output"));
    safety.safe_state.hooks.push_back(make_call("sim0/heatr", "set_output"));
    auto controller = make_controller();

    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(Return(true));

    const auto result = controller->drive_safe_state({{"sim0/rlht0", "probe failed (version_read_failed)"}});
    ASSERT_EQ(result.skipped.size(), 1u);
    EXPECT_EQ(result.skipped[0].device_handle, "sim0/rlht0");
    EXPECT_EQ(result.skipped[0].function, "set_output");
    EXPECT_EQ(result.skipped[0].reason, "probe failed (version_read_failed)");
    ASSERT_EQ(result.actions.size(), 2u);
    EXPECT_TRUE(result.actions[0].success);
    EXPECT_EQ(result.actions[1].device_handle, "sim0/heatr");
    EXPECT_FALSE(result.actions[1].success);
    EXPECT_FALSE(result.safe_state_achieved);

    const auto report = controller->startup_report();
    ASSERT_EQ(report.skipped_actions.size(), 1u);
    ASSERT_EQ(report.failed_actions.size(), 1u);
    EXPECT_EQ(report.failed_actions[0].device_handle, "sim0/heatr");
}

// The 2026-10-23 boot: every hook's device is missing. Nothing is issued,
// nothing fails, and the safe state is not reported achieved.
TEST_F(SafeStateTest, AStartupRunWithEveryDeviceAbsentSkipsAllAndIsNotAchieved) {
    safety.safe_state.hooks.push_back(make_call("sim0/rlht0", "set_output"));
    safety.safe_state.hooks.push_back(make_call("sim0/dcmt0", "set_output"));
    safety.safe_state.hooks.push_back(make_call("sim0/dcmt1", "set_output"));
    auto controller = make_controller();

    // StrictMock: no call() expected.
    const auto result =
        controller->drive_safe_state({{"sim0/rlht0", "missing"}, {"sim0/dcmt0", "missing"}, {"sim0/dcmt1", "missing"}});
    EXPECT_EQ(result.kind, control::SafeStateKind::Hooks);
    EXPECT_TRUE(result.actions.empty());
    EXPECT_EQ(result.skipped.size(), 3u);
    EXPECT_FALSE(result.safe_state_achieved);

    const auto report = controller->startup_report();
    EXPECT_TRUE(report.ran);
    EXPECT_FALSE(report.safe_state_achieved);
    EXPECT_TRUE(report.failed_actions.empty());
    EXPECT_EQ(report.skipped_actions.size(), 3u);
}

// --- #481: AUTO waits for the latch to be cleared ----------------------------

TEST_F(SafeStateTest, AutoIsRefusedAfterAStopUntilTheLatchIsCleared) {
    // A stop latches and enters FAULT; FAULT -> MANUAL is the recovery path,
    // and MANUAL -> AUTO used to succeed with the latch still engaged.
    auto controller = make_controller();
    automation::ModeManager mode(automation::RuntimeMode::MANUAL);
    runtime::install_estop_auto_gate(mode, *controller);
    controller->set_mode_manager(&mode);

    controller->trigger("operator");
    ASSERT_TRUE(controller->is_engaged());
    ASSERT_EQ(mode.current_mode(), automation::RuntimeMode::FAULT);

    std::string error;
    ASSERT_TRUE(mode.set_mode(automation::RuntimeMode::MANUAL, error)) << error;
    EXPECT_FALSE(mode.set_mode(automation::RuntimeMode::AUTO, error));
    EXPECT_THAT(error, HasSubstr("the software stop's latch is engaged"));
    EXPECT_EQ(mode.current_mode(), automation::RuntimeMode::MANUAL);
    EXPECT_TRUE(mode.set_mode(automation::RuntimeMode::IDLE, error)) << error;
    ASSERT_TRUE(mode.set_mode(automation::RuntimeMode::MANUAL, error)) << error;

    controller->clear();
    EXPECT_TRUE(mode.set_mode(automation::RuntimeMode::AUTO, error)) << error;
}

// #547: an observed stop going in_force or unknown enters FAULT on an
// automation machine whether or not the latch is already held, and leaves an
// existing latch's timestamp alone.
TEST_F(SafeStateTest, HoldWhileLatchedAfterRecoveryStillEntersFault) {
    auto controller = make_controller();
    automation::ModeManager mode(automation::RuntimeMode::MANUAL);
    controller->set_mode_manager(&mode);
    std::string error;

    controller->trigger("operator");
    ASSERT_EQ(mode.current_mode(), automation::RuntimeMode::FAULT);
    ASSERT_TRUE(mode.set_mode(automation::RuntimeMode::MANUAL, error)) << error;
    const auto latched_at = controller->capability().latched_at_epoch_ms;
    ASSERT_TRUE(latched_at.has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(5));

    controller->hold("emergency stop in_force: gpio0/estop/chain_open reads true");

    EXPECT_EQ(mode.current_mode(), automation::RuntimeMode::FAULT);
    EXPECT_TRUE(controller->is_engaged());
    EXPECT_EQ(controller->capability().latched_at_epoch_ms, latched_at);
}

TEST_F(SafeStateTest, HoldOnARestoredLatchEntersFaultAndKeepsTheFile) {
    const auto data_dir = std::filesystem::path(::testing::TempDir()) / "anolis-547-restored";
    std::filesystem::remove_all(data_dir);
    std::string error;
    ASSERT_TRUE(control::LatchStore(data_dir, "cfg").save(1234, "operator", error)) << error;
    const auto file = control::LatchStore::path_for(data_dir, "cfg");
    const auto read_file = [&file] {
        std::ifstream in(file);
        std::stringstream out;
        out << in.rdbuf();
        return out.str();
    };
    const std::string before = read_file();

    auto controller = make_controller();
    controller->attach_latch_store(std::make_unique<control::LatchStore>(data_dir, "cfg"));
    ASSERT_TRUE(controller->is_engaged());
    automation::ModeManager mode(automation::RuntimeMode::MANUAL);
    controller->set_mode_manager(&mode);

    controller->hold("emergency stop unknown: gpio0/estop/chain_open is stale");

    EXPECT_EQ(mode.current_mode(), automation::RuntimeMode::FAULT);
    EXPECT_EQ(controller->capability().latched_at_epoch_ms, std::optional<int64_t>(1234));
    EXPECT_EQ(read_file(), before);
}

// #1077: a store that is not there starts latched, says why, records nothing,
// and refuses the clear, also when the stop chain's own guard would allow it.
TEST_F(SafeStateTest, AMissingStoreStartsLatchedRefusesTheClearAndCreatesNothing) {
    const auto data_dir = std::filesystem::path(::testing::TempDir()) / "anolis-1077-controller";
    std::filesystem::remove_all(data_dir);
    auto store = std::make_unique<control::LatchStore>(data_dir, "cfg");
    const auto why = control::LatchStore::missing_store(data_dir);
    ASSERT_TRUE(why.has_value());
    store->mark_unavailable(*why);

    auto controller = make_controller();
    controller->set_clear_guard([] { return std::optional<std::string>(); });
    controller->attach_latch_store(std::move(store));
    ASSERT_TRUE(controller->is_engaged());
    const auto restored = controller->capability().restored_reason;
    ASSERT_TRUE(restored.has_value());
    EXPECT_NE(restored->find("the data store is not there"), std::string::npos) << *restored;

    automation::ModeManager mode(automation::RuntimeMode::MANUAL);
    controller->set_mode_manager(&mode);
    controller->hold("emergency stop chain open");
    (void)controller->trigger("operator");
    const auto after_stop = controller->capability().restored_reason;
    ASSERT_TRUE(after_stop.has_value());
    EXPECT_NE(after_stop->find("the data store is not there"), std::string::npos) << *after_stop;

    const auto refusal = controller->clear();
    ASSERT_TRUE(refusal.has_value());
    EXPECT_NE(refusal->find("the data store is not there"), std::string::npos) << *refusal;
    EXPECT_TRUE(controller->is_engaged());
    EXPECT_FALSE(std::filesystem::exists(data_dir));
}

// #910: a disk can take seconds to sync. These run a controller on a store
// whose syncs wait while the disk is stalled, or fail when told to.
class SlowDiskTest : public SafeStateTest {
protected:
    void SetUp() override {
        SafeStateTest::SetUp();
        data_dir = std::filesystem::path(::testing::TempDir()) / "anolis-910-slow-disk";
        std::filesystem::remove_all(data_dir);
        controller = make_controller();
        controller->set_mode_manager(&mode);
    }

    void TearDown() override {
        stall(false);
        controller.reset();
    }

    void attach() {
        controller->attach_latch_store(std::make_unique<control::LatchStore>(
            data_dir, "cfg", [this](const std::filesystem::path&, bool) { return sync(); }));
        controller->start_latch_writer();
    }

    bool sync() {
        std::unique_lock<std::mutex> lock(mutex);
        ++syncs;
        changed.notify_all();
        changed.wait(lock, [this] { return !stalled; });
        if (failures == 0) {
            return true;
        }
        --failures;
        return false;
    }

    void stall(bool on) {
        std::lock_guard<std::mutex> lock(mutex);
        stalled = on;
        changed.notify_all();
    }

    // Waits until a write has reached the stalled disk. If none does, the disk
    // is let go, so a failing test ends instead of waiting for a stalled step.
    bool write_is_stalled(int after) {
        std::unique_lock<std::mutex> lock(mutex);
        const bool reached = changed.wait_for(lock, std::chrono::seconds(5), [&] { return syncs > after; });
        if (!reached) {
            stalled = false;
            changed.notify_all();
        }
        return reached;
    }

    // Waits until `count` clears or more have asked the guard, so have arrived.
    bool clears_have_arrived(int count) {
        for (int i = 0; i < 500 && guard_calls < count; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return guard_calls >= count;
    }

    void observe_the_stop_chain() {
        controller->set_clear_guard([this]() -> std::optional<std::string> {
            const bool refused = in_force;
            ++guard_calls;
            return refused ? std::optional<std::string>("the stop is in force") : std::nullopt;
        });
    }

    int writes_reaching_disk() {
        std::lock_guard<std::mutex> lock(mutex);
        return syncs;
    }

    // Whether `step` returns while the disk is stalled. If not, the disk is let go.
    bool returns_while_stalled(const std::function<void()>& step) {
        auto done = std::async(std::launch::async, step);
        const bool returned = done.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
        if (!returned) {
            stall(false);
        }
        done.get();
        return returned;
    }

    std::string latch_file() const {
        std::ifstream in(control::LatchStore::path_for(data_dir, "cfg"));
        std::stringstream out;
        out << in.rdbuf();
        return out.str();
    }

    std::filesystem::path data_dir;
    std::mutex mutex;
    std::condition_variable changed;
    bool stalled = false;
    int failures = 0;  // this many syncs fail
    int syncs = 0;
    std::atomic<bool> in_force{false};
    std::atomic<int> guard_calls{0};
    automation::ModeManager mode{automation::RuntimeMode::MANUAL};
    std::unique_ptr<control::SafeStateController> controller;
};

TEST_F(SlowDiskTest, AHoldNeitherWaitsForTheDiskNorMakesAnotherHoldOrAStatusReadWait) {
    attach();
    stall(true);
    ASSERT_TRUE(returns_while_stalled([this] { controller->hold("first"); })) << "a hold waited for the disk";
    EXPECT_TRUE(controller->is_engaged());
    EXPECT_EQ(mode.current_mode(), automation::RuntimeMode::FAULT);
    ASSERT_TRUE(write_is_stalled(0));

    std::optional<int64_t> latched_at;
    ASSERT_TRUE(returns_while_stalled([&] { latched_at = controller->capability().latched_at_epoch_ms; }))
        << "a status read waited for the disk";
    EXPECT_TRUE(latched_at.has_value());
    ASSERT_TRUE(returns_while_stalled([this] { controller->hold("second"); })) << "a second hold waited for the disk";
    EXPECT_EQ(controller->capability().latched_at_epoch_ms, latched_at);
    EXPECT_EQ(latch_file(), "");

    stall(false);
    controller.reset();
    EXPECT_THAT(latch_file(), HasSubstr("first"));
}

TEST_F(SlowDiskTest, AClearWaitsForTheSaveOfAHoldAndErasesAfterIt) {
    attach();
    stall(true);
    ASSERT_TRUE(returns_while_stalled([this] { controller->hold("stop chain"); }));
    ASSERT_TRUE(write_is_stalled(0));

    auto cleared = std::async(std::launch::async, [this] { return controller->clear(); });
    EXPECT_EQ(cleared.wait_for(std::chrono::milliseconds(200)), std::future_status::timeout);
    EXPECT_TRUE(controller->is_engaged()) << "cleared with the save still pending";
    stall(false);
    EXPECT_FALSE(cleared.get().has_value());
    EXPECT_FALSE(controller->is_engaged());
    EXPECT_EQ(latch_file(), "") << "the clear answered before its erase";
    controller.reset();
    EXPECT_EQ(latch_file(), "") << "a save landed after the clear that followed it";
}

// Releasing a stop must not perform a clear that was sent while it was in force.
TEST_F(SlowDiskTest, AClearSentWhileTheStopIsInForceIsRefusedWithoutWaiting) {
    observe_the_stop_chain();
    attach();
    stall(true);
    in_force = true;
    ASSERT_TRUE(returns_while_stalled([this] { controller->hold("stop chain"); }));
    ASSERT_TRUE(write_is_stalled(0));

    auto cleared = std::async(std::launch::async, [this] { return controller->clear(); });
    EXPECT_EQ(cleared.wait_for(std::chrono::seconds(2)), std::future_status::ready) << "the refusal waited";
    in_force = false;
    stall(false);
    EXPECT_EQ(cleared.get(), std::optional<std::string>("the stop is in force"));
    EXPECT_TRUE(controller->is_engaged()) << "releasing the stop performed the clear";
    EXPECT_FALSE(controller->clear().has_value());
}

// Nor may a clear release a stop that came, and was released, after it was sent.
TEST_F(SlowDiskTest, AClearDoesNotReleaseAStopObservedWhileItWaited) {
    observe_the_stop_chain();
    attach();
    stall(true);
    ASSERT_TRUE(returns_while_stalled([this] { controller->hold("first"); }));
    ASSERT_TRUE(write_is_stalled(0));
    auto cleared = std::async(std::launch::async, [this] { return controller->clear(); });
    EXPECT_TRUE(clears_have_arrived(1));

    in_force = true;
    EXPECT_TRUE(returns_while_stalled([this] { controller->hold("second"); }));
    in_force = false;
    stall(false);
    const auto refusal = cleared.get();
    ASSERT_TRUE(refusal.has_value()) << "the clear released a stop that came after it";
    EXPECT_THAT(*refusal, HasSubstr("a stop was engaged after this clear arrived"));
    EXPECT_THAT(*refusal, HasSubstr("then clear again"));
    EXPECT_TRUE(controller->is_engaged());
    EXPECT_NE(latch_file(), "");
    EXPECT_FALSE(controller->clear().has_value());
    EXPECT_FALSE(controller->is_engaged());
}

// The runtime reads the stop in force a moment before it holds for it.
TEST_F(SlowDiskTest, AClearIsJudgedAgainAfterItsWait) {
    observe_the_stop_chain();
    attach();
    stall(true);
    ASSERT_TRUE(returns_while_stalled([this] { controller->hold("first"); }));
    ASSERT_TRUE(write_is_stalled(0));
    auto cleared = std::async(std::launch::async, [this] { return controller->clear(); });
    EXPECT_TRUE(clears_have_arrived(1));

    in_force = true;
    stall(false);
    EXPECT_EQ(cleared.get(), std::optional<std::string>("the stop is in force"));
    EXPECT_TRUE(controller->is_engaged());
}

TEST_F(SlowDiskTest, AClearDoesNotReleaseASoftwareStopSentWhileItWaited) {
    observe_the_stop_chain();
    attach();
    stall(true);
    ASSERT_TRUE(returns_while_stalled([this] { controller->hold("first"); }));
    ASSERT_TRUE(write_is_stalled(0));
    auto cleared = std::async(std::launch::async, [this] { return controller->clear(); });
    EXPECT_TRUE(clears_have_arrived(1));

    auto stopped = std::async(std::launch::async, [this] { controller->trigger("operator"); });
    for (int i = 0; i < 500 && controller->stops() < 2; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(controller->stops(), 2u);
    stall(false);
    stopped.get();
    EXPECT_TRUE(cleared.get().has_value()) << "the clear released a stop that came after it";
    EXPECT_TRUE(controller->is_engaged());
    EXPECT_THAT(latch_file(), HasSubstr("operator"));
}

// The runtime started latched for another project's stop, so a hold saves too. One
// that comes during a press must not replace the press's record.
TEST_F(SlowDiskTest, AHoldDuringAPressLeavesThePressOnDisk) {
    std::string error;
    ASSERT_TRUE(control::LatchStore(data_dir, "/no/such/project").save(1, "before a move", error)) << error;
    attach();
    ASSERT_TRUE(controller->is_engaged());
    const int before = writes_reaching_disk();
    stall(true);
    auto stopped = std::async(std::launch::async, [this] { controller->trigger("operator"); });
    ASSERT_TRUE(write_is_stalled(before));
    EXPECT_TRUE(returns_while_stalled([this] { controller->hold("observed"); }));
    stall(false);
    stopped.get();
    controller.reset();  // finishes what is queued
    EXPECT_THAT(latch_file(), HasSubstr("operator"));
}

// The HTTP server is up before the thread that writes the latch.
TEST_F(SlowDiskTest, AHoldAfterTheWriterStartsWaitsForAPressThatSavesSinceBefore) {
    std::string error;
    ASSERT_TRUE(control::LatchStore(data_dir, "/no/such/project").save(1, "before a move", error)) << error;
    controller->attach_latch_store(std::make_unique<control::LatchStore>(
        data_dir, "cfg", [this](const std::filesystem::path&, bool) { return sync(); }));
    ASSERT_TRUE(controller->is_engaged());
    const int before = writes_reaching_disk();
    stall(true);
    auto stopped = std::async(std::launch::async, [this] { controller->trigger("operator"); });
    ASSERT_TRUE(write_is_stalled(before));
    controller->start_latch_writer();
    EXPECT_TRUE(returns_while_stalled([this] { controller->hold("observed"); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_EQ(writes_reaching_disk(), before + 1) << "two saves at once";
    stall(false);
    stopped.get();
    controller.reset();
    EXPECT_THAT(latch_file(), HasSubstr("operator"));
}

TEST_F(SlowDiskTest, AHoldDuringAClearLatchesAtOnceAndIsSavedAfterTheErase) {
    attach();
    controller->hold("before");
    controller->clear();
    controller->hold("before");
    controller->trigger("operator");  // so that nothing of the hold is pending
    const int before = writes_reaching_disk();
    stall(true);
    auto cleared = std::async(std::launch::async, [this] { return controller->clear(); });
    ASSERT_TRUE(write_is_stalled(before));

    ASSERT_TRUE(returns_while_stalled([this] { controller->hold("after"); })) << "a hold waited for the erase";
    EXPECT_TRUE(controller->is_engaged());
    EXPECT_EQ(cleared.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout)
        << "the clear answered before its erase had finished";
    EXPECT_EQ(writes_reaching_disk(), before + 1) << "the hold's save did not wait for the erase";
    stall(false);
    EXPECT_FALSE(cleared.get().has_value());
    controller.reset();
    EXPECT_THAT(latch_file(), HasSubstr("after"));
}

TEST_F(SlowDiskTest, AStopSavesAfterAPendingHoldAndBeforeItsLadder) {
    RegisterActuator();
    safety.safe_state.hooks.push_back(make_call("sim0/heater", "set_output"));
    std::atomic<bool> called{false};
    std::string file_at_call;
    EXPECT_CALL(*mock_provider, call("heater", _, "set_output", _, _)).WillOnce(InvokeWithoutArgs([&] {
        file_at_call = latch_file();
        called = true;
        return true;
    }));
    attach();
    stall(true);
    ASSERT_TRUE(returns_while_stalled([this] { controller->hold("stop chain"); }));
    ASSERT_TRUE(write_is_stalled(0));

    auto stopped = std::async(std::launch::async, [this] { controller->trigger("operator"); });
    EXPECT_EQ(stopped.wait_for(std::chrono::milliseconds(200)), std::future_status::timeout);
    EXPECT_FALSE(called) << "the ladder ran before its save";
    EXPECT_EQ(writes_reaching_disk(), 1) << "the stop's save did not wait for the hold's";
    stall(false);
    stopped.get();
    EXPECT_THAT(file_at_call, HasSubstr("operator"));
    controller.reset();
    EXPECT_THAT(latch_file(), HasSubstr("operator")) << "the hold's save landed after the stop's";
}

TEST_F(SlowDiskTest, AHoldWhoseSaveFailedIsLoggedAndSavedByTheNext) {
    // Latched for a project that is gone, so its own file says only that.
    std::string error;
    ASSERT_TRUE(control::LatchStore(data_dir, (data_dir / "gone").string()).save(1, "operator", error)) << error;
    attach();
    ASSERT_TRUE(control::LatchStore(data_dir, "cfg").load().found_only);

    std::ostringstream captured;
    std::streambuf* old = std::cerr.rdbuf(captured.rdbuf());
    const int before = writes_reaching_disk();
    failures = 1;
    stall(true);
    const bool reached = returns_while_stalled([this] { controller->hold("first"); }) && write_is_stalled(before);
    const auto latched_at = controller->capability().latched_at_epoch_ms;
    // More holds while the save that will fail is pending, each at a later time.
    bool returned = true;
    for (const std::string reason : {"second", "third"}) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        returned = returns_while_stalled([&] { controller->hold(reason); }) && returned;
    }
    EXPECT_EQ(controller->capability().latched_at_epoch_ms, latched_at) << "a later hold moved the latch's time";
    stall(false);
    controller.reset();
    std::cerr.rdbuf(old);

    ASSERT_TRUE(reached);
    EXPECT_TRUE(returned) << "a hold waited for the disk";
    EXPECT_THAT(captured.str(), HasSubstr("E-stop latch not persisted (cannot sync"));
    EXPECT_THAT(captured.str(), HasSubstr("; a restart would come back unlatched"));
    const auto loaded = control::LatchStore(data_dir, "cfg").load();
    EXPECT_FALSE(loaded.found_only) << "the next hold did not save the stop";
    EXPECT_EQ(loaded.latched_at_epoch_ms, latched_at);
    EXPECT_THAT(latch_file(), HasSubstr("second")) << "saved again once it was on disk";
}

TEST_F(SlowDiskTest, AClearWhoseEraseFailedSaysSo) {
    attach();
    controller->trigger("operator");
    std::ostringstream captured;
    std::streambuf* old = std::cerr.rdbuf(captured.rdbuf());
    failures = 1;
    const auto refusal = controller->clear();
    std::cerr.rdbuf(old);
    EXPECT_FALSE(refusal.has_value());
    EXPECT_THAT(captured.str(), HasSubstr("E-stop clear not stored (removed "));
}

TEST_F(SlowDiskTest, DestroyingTheControllerFinishesAPendingSave) {
    attach();
    stall(true);
    ASSERT_TRUE(returns_while_stalled([this] { controller->hold("stop chain"); }));
    ASSERT_TRUE(write_is_stalled(0));
    auto destroyed = std::async(std::launch::async, [this] { controller.reset(); });
    EXPECT_EQ(destroyed.wait_for(std::chrono::milliseconds(200)), std::future_status::timeout);
    stall(false);
    destroyed.get();
    EXPECT_THAT(latch_file(), HasSubstr("stop chain"));
}
