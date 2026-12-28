#include "control/call_router.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <latch>
#include <limits>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "control/i_actuation_latch.hpp"
#include "control/i_device_loss_latch.hpp"
#include "control/mode_manager.hpp"
#include "control/safe_state.hpp"
#include "mocks/mock_provider_handle.hpp"
#include "provider/provider_handle.hpp"
#include "provider/value_codec.hpp"
#include "registry/device_registry.hpp"
#include "registry/provider_registry.hpp"
#include "runtime/config.hpp"
#include "state/state_cache.hpp"

using namespace anolis;
using namespace testing;
using namespace anolis::tests;

// Test double for the e-stop latch so CallRouter's refusal logic can be
// exercised without constructing a full SafeStateController.
struct StubLatch : anolis::control::IActuationLatch {
    std::atomic<bool> engaged{false};
    bool is_engaged() const override { return engaged.load(); }
};

// Test double for the per-device loss latch (#285).
struct StubDeviceLossLatch : anolis::control::IDeviceLossLatch {
    std::set<std::string> handles;
    bool is_latched(const std::string& device_handle) const override { return handles.count(device_handle) != 0; }
    std::vector<std::string> latched() const override { return {handles.begin(), handles.end()}; }
};

class CallRouterTest : public Test {
protected:
    void SetUp() override {
        registry = std::make_unique<registry::DeviceRegistry>();
        state_cache = std::make_unique<state::StateCache>(*registry, 100);
        router = std::make_unique<control::CallRouter>(*registry, *state_cache);
        mode_manager = std::make_unique<automation::ModeManager>();
        provider_registry = std::make_unique<registry::ProviderRegistry>(*registry);

        // Default: Connect router to mode manager with NO blocking
        router->set_mode_manager(mode_manager.get(), "OVERRIDE");

        // Set mode to MANUAL for tests (IDLE is the safe default, but tests need to test functionality)
        std::string err;
        mode_manager->set_mode(automation::RuntimeMode::MANUAL, err);

        mock_provider = std::make_shared<StrictMock<MockProviderHandle>>();
        mock_provider->_id = "sim0";
        EXPECT_CALL(*mock_provider, is_available()).WillRepeatedly(Return(true));

        provider_registry->add_provider("sim0", mock_provider);
    }

    // ... existing RegisterMockDevice ...
    void RegisterMockDevice() {
        // Setup mock provider behavior for discovery
        // Note: The registry will call list_devices then describe_device
        EXPECT_CALL(*mock_provider, list_devices(_)).WillOnce(Invoke([](std::vector<Device>& devices) {
            Device dev;
            dev.set_device_id("dev1");
            devices.push_back(dev);
            return true;
        }));

        EXPECT_CALL(*mock_provider, describe_device("dev1", _))
            .WillOnce(Invoke([](const std::string&, DescribeDeviceResponse& response) {
                auto* device = response.mutable_device();
                device->set_device_id("dev1");

                auto* caps = response.mutable_capabilities();
                auto* fn = caps->add_functions();
                fn->set_name("reset");
                fn->set_function_id(1);
                return true;
            }));

        registry->discover_provider("sim0", *mock_provider);
    }

    // Device with an untagged (fail-closed actuating) "reset" and an explicitly
    // read-only "read_val" function, for exercising the actuation latch.
    void RegisterMockDeviceWithReadAndActuate() {
        EXPECT_CALL(*mock_provider, list_devices(_)).WillOnce(Invoke([](std::vector<Device>& devices) {
            Device dev;
            dev.set_device_id("dev1");
            devices.push_back(dev);
            return true;
        }));

        EXPECT_CALL(*mock_provider, describe_device("dev1", _))
            .WillOnce(Invoke([](const std::string&, DescribeDeviceResponse& response) {
                response.mutable_device()->set_device_id("dev1");
                auto* caps = response.mutable_capabilities();

                auto* actuate = caps->add_functions();  // untagged -> actuating (fail closed)
                actuate->set_name("reset");
                actuate->set_function_id(1);

                auto* read = caps->add_functions();
                read->set_name("read_val");
                read->set_function_id(2);
                read->mutable_policy()->set_category(anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_READ);
                return true;
            }));

        registry->discover_provider("sim0", *mock_provider);
    }

    // Device whose functions declare FunctionPolicy restrictions (#566):
    // "calibrate" MANUAL-only, "pulse" at most once per 200 ms, "lease_fn"
    // requires a lease, "auto_only" AUTO-only.
    void RegisterMockDeviceWithPolicies() {
        EXPECT_CALL(*mock_provider, list_devices(_)).WillOnce(Invoke([](std::vector<Device>& devices) {
            Device dev;
            dev.set_device_id("dev1");
            devices.push_back(dev);
            return true;
        }));

        EXPECT_CALL(*mock_provider, describe_device("dev1", _))
            .WillOnce(Invoke([](const std::string&, DescribeDeviceResponse& response) {
                response.mutable_device()->set_device_id("dev1");
                auto* caps = response.mutable_capabilities();

                auto* calibrate = caps->add_functions();
                calibrate->set_name("calibrate");
                calibrate->set_function_id(1);
                calibrate->mutable_policy()->add_allowed_modes("MANUAL");

                auto* pulse = caps->add_functions();
                pulse->set_name("pulse");
                pulse->set_function_id(2);
                pulse->mutable_policy()->set_min_interval_ms(200);

                auto* leased = caps->add_functions();
                leased->set_name("lease_fn");
                leased->set_function_id(3);
                leased->mutable_policy()->set_requires_lease(true);

                auto* auto_only = caps->add_functions();
                auto_only->set_name("auto_only");
                auto_only->set_function_id(4);
                auto_only->mutable_policy()->add_allowed_modes("AUTO");
                return true;
            }));

        registry->discover_provider("sim0", *mock_provider);
    }

    // Device carrying a uint64 argument with a 0..100 bound, mirroring the real
    // bread RLHT `set_open_duty_pct` that exposed #252 on hardware, plus an int64
    // argument for the reverse direction.
    void RegisterMockDeviceWithUnsignedArg() {
        EXPECT_CALL(*mock_provider, list_devices(_)).WillOnce(Invoke([](std::vector<Device>& devices) {
            Device dev;
            dev.set_device_id("dev1");
            devices.push_back(dev);
            return true;
        }));

        EXPECT_CALL(*mock_provider, describe_device("dev1", _))
            .WillOnce(Invoke([](const std::string&, DescribeDeviceResponse& response) {
                response.mutable_device()->set_device_id("dev1");
                auto* caps = response.mutable_capabilities();

                auto* duty = caps->add_functions();
                duty->set_name("set_duty");
                duty->set_function_id(1);
                auto* duty_arg = duty->add_args();
                duty_arg->set_name("pct");
                duty_arg->set_type(anolis::deviceprovider::v1::VALUE_TYPE_UINT64);
                duty_arg->set_required(true);
                duty_arg->set_min_uint64(0);
                duty_arg->set_max_uint64(100);

                auto* offset = caps->add_functions();
                offset->set_name("set_offset");
                offset->set_function_id(2);
                auto* offset_arg = offset->add_args();
                offset_arg->set_name("delta");
                offset_arg->set_type(anolis::deviceprovider::v1::VALUE_TYPE_INT64);
                offset_arg->set_required(true);

                // Mirrors bread RLHT's double setpoints, which sit on the SAME
                // device as its uint64 duty: the asymmetry review S1/S5 flagged.
                auto* temp = caps->add_functions();
                temp->set_name("set_temp");
                temp->set_function_id(3);
                auto* temp_arg = temp->add_args();
                temp_arg->set_name("celsius");
                temp_arg->set_type(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE);
                temp_arg->set_required(true);
                return true;
            }));

        registry->discover_provider("sim0", *mock_provider);
    }

    static anolis::deviceprovider::v1::Value Int64Value(int64_t v) {
        anolis::deviceprovider::v1::Value value;
        value.set_type(anolis::deviceprovider::v1::VALUE_TYPE_INT64);
        value.set_int64_value(v);
        return value;
    }

    static anolis::deviceprovider::v1::Value Uint64Value(uint64_t v) {
        anolis::deviceprovider::v1::Value value;
        value.set_type(anolis::deviceprovider::v1::VALUE_TYPE_UINT64);
        value.set_uint64_value(v);
        return value;
    }

    std::unique_ptr<registry::DeviceRegistry> registry;
    std::unique_ptr<state::StateCache> state_cache;
    std::unique_ptr<control::CallRouter> router;
    std::unique_ptr<automation::ModeManager> mode_manager;
    std::unique_ptr<registry::ProviderRegistry> provider_registry;
    std::shared_ptr<MockProviderHandle> mock_provider;
};

// --- #252: a config-authored argument carries no declared type -------------
// Every YAML integer reaches CallRouter as int64, so without coercion a uint64
// parameter is uncallable from any hook. On the reference machine that left the
// heater with no expressible safe state.

TEST_F(CallRouterTest, CoercesInRangeInt64IntoUnsignedParameter) {
    RegisterMockDeviceWithUnsignedArg();

    // The provider must receive a genuinely unsigned value, not merely be reached.
    EXPECT_CALL(*mock_provider, call("dev1", 1, _, _, _))
        .WillOnce(Invoke([](const std::string&, uint32_t, const std::string&,
                            const std::map<std::string, anolis::deviceprovider::v1::Value>& args,
                            anolis::deviceprovider::v1::CallResponse&) {
            EXPECT_TRUE(args.at("pct").has_uint64_value());
            EXPECT_EQ(args.at("pct").uint64_value(), 42u);
            return true;
        }));

    control::CallRequest request;
    request.device_handle = "sim0/dev1";
    request.function_id = 1;
    request.args["pct"] = provider::to_value(Int64Value(42));

    const auto result = router->execute_call(request, *provider_registry);
    EXPECT_TRUE(result.success) << result.error_message;
}

TEST_F(CallRouterTest, RefusesNegativeIntoUnsignedParameterRatherThanWrapping) {
    RegisterMockDeviceWithUnsignedArg();
    EXPECT_CALL(*mock_provider, call(_, _, _, _, _)).Times(0);

    control::CallRequest request;
    request.device_handle = "sim0/dev1";
    request.function_id = 1;
    request.args["pct"] = provider::to_value(Int64Value(-5));

    const auto result = router->execute_call(request, *provider_registry);
    ASSERT_FALSE(result.success);
    // A wrap would have produced a colossal duty cycle that still satisfies the
    // type check; the message must name the real problem.
    EXPECT_THAT(result.error_message, HasSubstr("negative"));
    EXPECT_THAT(result.error_message, HasSubstr("uint64"));
}

TEST_F(CallRouterTest, RangeBoundsStillApplyAfterCoercion) {
    RegisterMockDeviceWithUnsignedArg();
    EXPECT_CALL(*mock_provider, call(_, _, _, _, _)).Times(0);

    control::CallRequest request;
    request.device_handle = "sim0/dev1";
    request.function_id = 1;
    request.args["pct"] = provider::to_value(Int64Value(200));  // within uint64, outside the declared 0..100

    const auto result = router->execute_call(request, *provider_registry);
    ASSERT_FALSE(result.success);
    EXPECT_THAT(result.error_message, HasSubstr("above maximum"));
}

TEST_F(CallRouterTest, CoercesUnsignedIntoSignedParameter) {
    RegisterMockDeviceWithUnsignedArg();

    EXPECT_CALL(*mock_provider, call("dev1", 2, _, _, _))
        .WillOnce(Invoke([](const std::string&, uint32_t, const std::string&,
                            const std::map<std::string, anolis::deviceprovider::v1::Value>& args,
                            anolis::deviceprovider::v1::CallResponse&) {
            EXPECT_TRUE(args.at("delta").has_int64_value());
            EXPECT_EQ(args.at("delta").int64_value(), 7);
            return true;
        }));

    control::CallRequest request;
    request.device_handle = "sim0/dev1";
    request.function_id = 2;
    request.args["delta"] = provider::to_value(Uint64Value(7));

    const auto result = router->execute_call(request, *provider_registry);
    EXPECT_TRUE(result.success) << result.error_message;
}

TEST_F(CallRouterTest, RefusesUnsignedAboveInt64MaxRatherThanWrapping) {
    RegisterMockDeviceWithUnsignedArg();
    EXPECT_CALL(*mock_provider, call(_, _, _, _, _)).Times(0);

    control::CallRequest request;
    request.device_handle = "sim0/dev1";
    request.function_id = 2;
    request.args["delta"] =
        provider::to_value(Uint64Value(static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1));

    const auto result = router->execute_call(request, *provider_registry);
    ASSERT_FALSE(result.success);
    EXPECT_THAT(result.error_message, HasSubstr("exceeds the maximum"));
}

TEST_F(CallRouterTest, ValidateCallAcceptsWhatExecuteCallWouldDispatch) {
    RegisterMockDeviceWithUnsignedArg();
    EXPECT_CALL(*mock_provider, call(_, _, _, _, _)).Times(0);

    // The startup preflight validates via validate_call, so a divergence here
    // would let an undispatchable hook pass preflight, or flag a good one.
    control::CallRequest ok;
    ok.device_handle = "sim0/dev1";
    ok.function_id = 1;
    ok.args["pct"] = provider::to_value(Int64Value(42));
    std::string error;
    EXPECT_TRUE(router->validate_call(ok, error)) << error;

    control::CallRequest bad;
    bad.device_handle = "sim0/dev1";
    bad.function_id = 1;
    bad.args["pct"] = provider::to_value(Int64Value(-5));
    EXPECT_FALSE(router->validate_call(bad, error));
    EXPECT_THAT(error, HasSubstr("negative"));
}

// The protocol does not forbid two ArgSpecs with one name, and the capabilities
// response shows only the last of them (#731). Pin what validation does with
// such a function, as docs/http-api.md states it: every duplicate's `required`
// is enforced, and each duplicate converts the value in declared order before
// the last one's type and range are checked. A call that matches the shown arg
// can still be refused.
// #741: a function that declares two args with one name is left out at
// registration, so capabilities never shows one arg while calls are checked
// against another. The device and its other functions are kept: dropping the
// whole device took a working device off a running machine on a provider
// restart (review of #885).
TEST_F(CallRouterTest, AFunctionDeclaringTwoArgsWithOneNameIsLeftOutAndTheDeviceKept) {
    EXPECT_CALL(*mock_provider, list_devices(_)).WillOnce(Invoke([](std::vector<Device>& devices) {
        Device dev;
        dev.set_device_id("dev1");
        devices.push_back(dev);
        return true;
    }));
    EXPECT_CALL(*mock_provider, describe_device("dev1", _))
        .WillOnce(Invoke([](const std::string&, DescribeDeviceResponse& response) {
            response.mutable_device()->set_device_id("dev1");
            auto* fn = response.mutable_capabilities()->add_functions();
            fn->set_name("f");
            fn->set_function_id(1);
            auto* first = fn->add_args();  // required double
            first->set_name("x");
            first->set_type(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE);
            first->set_required(true);
            auto* last = fn->add_args();  // optional int64, 0..10: what the capabilities response shows
            last->set_name("x");
            last->set_type(anolis::deviceprovider::v1::VALUE_TYPE_INT64);
            last->set_required(false);
            last->set_min_int64(0);
            last->set_max_int64(10);
            auto* good = response.mutable_capabilities()->add_functions();
            good->set_name("g");
            good->set_function_id(2);
            auto* y = good->add_args();
            y->set_name("y");
            y->set_type(anolis::deviceprovider::v1::VALUE_TYPE_INT64);
            y->set_required(true);
            return true;
        }));
    registry->discover_provider("sim0", *mock_provider);

    const auto device = registry->get_device_copy("sim0", "dev1");
    ASSERT_TRUE(device.has_value());
    if (!device.has_value()) {
        return;  // ASSERT_TRUE has failed; the check above is for clang-tidy's flow analysis
    }
    EXPECT_EQ(device->capabilities.functions_by_id.count("f"), 0u);
    EXPECT_EQ(device->capabilities.functions_by_id.count("g"), 1u);

    std::string error;
    control::CallRequest bad;
    bad.device_handle = "sim0/dev1";
    bad.function_id = 1;
    bad.args["x"] = provider::to_value(Int64Value(3));
    EXPECT_FALSE(router->validate_call(bad, error));

    control::CallRequest ok;
    ok.device_handle = "sim0/dev1";
    ok.function_name = "g";
    ok.args["y"] = provider::to_value(Int64Value(3));
    EXPECT_TRUE(router->validate_call(ok, error)) << error;
}

TEST_F(CallRouterTest, ExecuteCallSuccess) {
    RegisterMockDevice();

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "reset";

    // Successful call
    EXPECT_CALL(*mock_provider, call("dev1", _, "reset", _, _)).WillOnce(Return(true));

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_TRUE(result.success);
    EXPECT_EQ(result.status_code, anolis::values::Status::Ok);
}

TEST_F(CallRouterTest, ExecuteCallSuccessByFunctionId) {
    RegisterMockDevice();

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_id = 1;  // Resolve by ID (HTTP-style path)

    EXPECT_CALL(*mock_provider, call("dev1", 1, "reset", _, _)).WillOnce(Return(true));

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_TRUE(result.success);
    EXPECT_EQ(result.status_code, anolis::values::Status::Ok);
}

TEST_F(CallRouterTest, ProviderUnavailable) {
    RegisterMockDevice();

    // Override is_available to false for the call check
    // Note: poll_once or other valid calls usually check this.
    // CallRouter checks it explicitly.
    EXPECT_CALL(*mock_provider, is_available()).WillRepeatedly(Return(false));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "reset";

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.status_code, anolis::values::Status::Unavailable);
}

TEST_F(CallRouterTest, InvalidFunction) {
    RegisterMockDevice();  // Has "reset"

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "explode";  // Not registered

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.status_code, anolis::values::Status::NotFound);
}

TEST_F(CallRouterTest, InvalidFunctionId) {
    RegisterMockDevice();  // Has function ID 1

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_id = 999;  // Not registered

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.status_code, anolis::values::Status::NotFound);
    EXPECT_THAT(result.error_message, HasSubstr("Function ID not found"));
}

TEST_F(CallRouterTest, PreconditionFailure) {
    RegisterMockDevice();

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "reset";

    // Setup CallResult response object (reference param) with status embedded inside it
    // Wait, mock_provider call signature: (const string&, uint32_t, const string&, const ValueMap&, CallResponse&)
    // The CallResponse is the 5th arg.

    EXPECT_CALL(*mock_provider, call("dev1", _, "reset", _, _))
        .WillOnce(Invoke([](const std::string&, uint32_t, const std::string&, const ValueMap&, CallResponse&) {
            // The status is in the reply's envelope, not in CallResponse; the
            // mock reports it as the call's own error, from last_status_code().
            return false;  // Provider indicates failure
        }));

    // If call returns false, Router should check provider->last_status_code()
    EXPECT_CALL(*mock_provider, last_status_code())
        .WillRepeatedly(Return(anolis::deviceprovider::v1::Status_Code_CODE_FAILED_PRECONDITION));

    // Router also retrieves error message
    EXPECT_CALL(*mock_provider, last_error()).WillRepeatedly(ReturnPointee(&mock_provider->_err));
    mock_provider->_err = "Precondition failed";

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.status_code, anolis::values::Status::FailedPrecondition);
}

// #950: the provider's shared last error and code can already describe
// another exchange (a poll's read) by the time a failed call looks; the
// router reports the call's own.
TEST_F(CallRouterTest, AFailedCallReportsItsOwnErrorNotTheLastExchanges) {
    RegisterMockDevice();

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "reset";

    EXPECT_CALL(*mock_provider, call("dev1", _, "reset", _, _)).WillOnce(Return(false));
    mock_provider->own_failure = provider::ExchangeError{anolis::values::Status::FailedPrecondition, "reset refused"};
    EXPECT_CALL(*mock_provider, last_status_code())
        .WillRepeatedly(Return(anolis::deviceprovider::v1::Status_Code_CODE_OK));
    EXPECT_CALL(*mock_provider, last_error()).WillRepeatedly(Return("dev2 read timed out"));

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.status_code, anolis::values::Status::FailedPrecondition);
    EXPECT_THAT(result.error_message, HasSubstr("reset refused"));
    EXPECT_THAT(result.error_message, Not(HasSubstr("dev2")));
}

TEST_F(CallRouterTest, PolicyBlockInAuto) {
    RegisterMockDevice();

    // 1. Set policy to BLOCK
    router->set_mode_manager(mode_manager.get(), "BLOCK");

    std::string err;
    ASSERT_TRUE(mode_manager->set_mode(automation::RuntimeMode::AUTO, err));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "reset";
    req.is_automated = false;  // Explicitly mark as manual call

    // Expect NO CALL to provider (manual calls blocked in AUTO mode)
    EXPECT_CALL(*mock_provider, call(_, _, _, _, _)).Times(0);

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.status_code, anolis::values::Status::FailedPrecondition);
    EXPECT_THAT(result.error_message, HasSubstr("blocked in AUTO"));
}

TEST_F(CallRouterTest, AutomatedCallsBypassBlock) {
    RegisterMockDevice();

    // 1. Set policy to BLOCK
    router->set_mode_manager(mode_manager.get(), "BLOCK");

    std::string err;
    ASSERT_TRUE(mode_manager->set_mode(automation::RuntimeMode::AUTO, err));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "reset";
    req.is_automated = true;  // Mark as automated (BT) call

    // Expect CALL to provider (automated calls bypass blocking)
    EXPECT_CALL(*mock_provider, call("dev1", _, "reset", _, _)).WillOnce(Return(true));

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_TRUE(result.success);
    EXPECT_EQ(result.status_code, anolis::values::Status::Ok);
}

TEST_F(CallRouterTest, PolicyOverrideInAuto) {
    RegisterMockDevice();

    // 1. Set policy to OVERRIDE (Explicitly allow)
    router->set_mode_manager(mode_manager.get(), "OVERRIDE");

    // 2. Set mode to AUTO
    std::string err;
    ASSERT_TRUE(mode_manager->set_mode(automation::RuntimeMode::AUTO, err));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "reset";
    req.is_automated = false;  // Manual call, but with OVERRIDE policy

    // Expect CALL to provider (OVERRIDE policy allows manual calls)
    EXPECT_CALL(*mock_provider, call("dev1", _, "reset", _, _)).WillOnce(Return(true));

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_TRUE(result.success);
}

TEST_F(CallRouterTest, IdleModeBlocksControlOperations) {
    RegisterMockDevice();

    // Transition to IDLE mode
    std::string err;
    ASSERT_TRUE(mode_manager->set_mode(automation::RuntimeMode::IDLE, err));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "reset";
    req.is_automated = false;

    // Expect NO CALL to provider (control operations blocked in IDLE)
    EXPECT_CALL(*mock_provider, call(_, _, _, _, _)).Times(0);

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.status_code, anolis::values::Status::FailedPrecondition);
    EXPECT_THAT(result.error_message, HasSubstr("blocked in IDLE"));
}

// With automation.enabled: false the runtime wires no ModeManager into the
// router (runtime.cpp), so there is no IDLE gate: a manual call is dispatched
// from the first request (anolishq/anolis#569, docs/safety.md).
TEST_F(CallRouterTest, WithoutAModeManagerAManualCallIsDispatchedAtStartup) {
    RegisterMockDevice();
    control::CallRouter no_automation(*registry, *state_cache);

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "reset";
    req.is_automated = false;

    EXPECT_CALL(*mock_provider, call("dev1", _, "reset", _, _)).WillOnce(Return(true));

    auto result = no_automation.execute_call(req, *provider_registry);
    EXPECT_TRUE(result.success);
    EXPECT_EQ(result.status_code, anolis::values::Status::Ok);
}

TEST_F(CallRouterTest, IdleModeBlocksAutomatedCalls) {
    RegisterMockDevice();

    // Transition to IDLE mode
    std::string err;
    ASSERT_TRUE(mode_manager->set_mode(automation::RuntimeMode::IDLE, err));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "reset";
    req.is_automated = true;  // Even automated calls blocked in IDLE

    // Expect NO CALL to provider
    EXPECT_CALL(*mock_provider, call(_, _, _, _, _)).Times(0);

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.status_code, anolis::values::Status::FailedPrecondition);
    EXPECT_THAT(result.error_message, HasSubstr("blocked in IDLE"));
}

TEST_F(CallRouterTest, ManualModeAllowsCalls) {
    RegisterMockDevice();

    // Start in MANUAL mode
    std::string err;
    ASSERT_TRUE(mode_manager->set_mode(automation::RuntimeMode::MANUAL, err));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "reset";

    // Calls should succeed in MANUAL mode
    EXPECT_CALL(*mock_provider, call("dev1", _, "reset", _, _)).WillOnce(Return(true));

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_TRUE(result.success);
}

TEST_F(CallRouterTest, InvalidArgumentPropagation) {
    RegisterMockDevice();

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "reset";

    // Setup provider to return failure
    EXPECT_CALL(*mock_provider, call("dev1", _, "reset", _, _)).WillOnce(Return(false));

    // Consistently return the error info
    // (Note: we use WillRepeatedly to be safe if called multiple times or order varies slightly)
    EXPECT_CALL(*mock_provider, last_status_code())
        .WillRepeatedly(Return(anolis::deviceprovider::v1::Status_Code_CODE_INVALID_ARGUMENT));

    mock_provider->_err = "Invalid voltage";
    EXPECT_CALL(*mock_provider, last_error()).WillRepeatedly(ReturnPointee(&mock_provider->_err));

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.status_code, anolis::values::Status::InvalidArgument);
    EXPECT_THAT(result.error_message, HasSubstr("Invalid voltage"));
}

// --- #623: every call that reaches a provider leaves a record ---------------

namespace {

// Captures what the logger writes to std::cerr while it is alive.
class CerrCapture {
public:
    CerrCapture() : old_(std::cerr.rdbuf(buffer_.rdbuf())) {}
    ~CerrCapture() { std::cerr.rdbuf(old_); }
    std::string text() const { return buffer_.str(); }
    size_t count(const std::string& needle) const {
        const std::string all = buffer_.str();
        size_t found = 0;
        for (size_t at = all.find(needle); at != std::string::npos; at = all.find(needle, at + 1)) {
            ++found;
        }
        return found;
    }

private:
    std::ostringstream buffer_;
    std::streambuf* old_;
};

}  // namespace

TEST_F(CallRouterTest, EachCallSourceIsLoggedWithItsArgumentsAndResult) {
    RegisterMockDeviceWithUnsignedArg();
    EXPECT_CALL(*mock_provider, call("dev1", 1, "set_duty", _, _)).Times(3).WillRepeatedly(Return(true));

    const std::vector<std::pair<std::string, std::function<void(control::CallRequest&)>>> sources = {
        {"HTTP", [](control::CallRequest&) {}},
        {"hook", [](control::CallRequest& r) { r.is_automated = true; }},
        {"safe-state", [](control::CallRequest& r) { r.safe_state = true; }},
    };
    for (const auto& [source, mark] : sources) {
        SCOPED_TRACE(source);
        control::CallRequest req;
        req.device_handle = "sim0/dev1";
        req.function_name = "set_duty";
        req.args["pct"] = provider::to_value(Uint64Value(40));
        mark(req);
        CerrCapture log;
        ASSERT_TRUE(router->execute_call(req, *provider_registry).success);
        EXPECT_THAT(log.text(), HasSubstr("[INFO]"));
        EXPECT_THAT(log.text(), HasSubstr("call sim0/dev1 set_duty(pct=40) from " + source + ": OK"));
    }
}

TEST_F(CallRouterTest, AProviderFailureIsLoggedWithItsCode) {
    RegisterMockDeviceWithUnsignedArg();
    EXPECT_CALL(*mock_provider, call("dev1", 1, "set_duty", _, _)).WillOnce(Return(false));
    EXPECT_CALL(*mock_provider, last_status_code())
        .WillRepeatedly(Return(anolis::deviceprovider::v1::Status_Code_CODE_FAILED_PRECONDITION));
    mock_provider->_err = "brake engaged";
    EXPECT_CALL(*mock_provider, last_error()).WillRepeatedly(ReturnPointee(&mock_provider->_err));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "set_duty";
    req.args["pct"] = provider::to_value(Uint64Value(40));
    CerrCapture log;
    EXPECT_FALSE(router->execute_call(req, *provider_registry).success);
    EXPECT_THAT(log.text(), HasSubstr("call sim0/dev1 set_duty(pct=40) from HTTP: CODE_FAILED_PRECONDITION"));
}

TEST_F(CallRouterTest, ABehaviorTreeCallIsLoggedOnlyWhenItChanges) {
    RegisterMockDeviceWithUnsignedArg();
    EXPECT_CALL(*mock_provider, call("dev1", 1, "set_duty", _, _)).Times(4).WillRepeatedly(Return(true));

    std::string mode_error;
    ASSERT_TRUE(mode_manager->set_mode(automation::RuntimeMode::AUTO, mode_error)) << mode_error;
    auto tree_call = [&](uint64_t pct) {
        control::CallRequest req;
        req.device_handle = "sim0/dev1";
        req.function_name = "set_duty";
        req.args["pct"] = provider::to_value(Uint64Value(pct));
        req.is_automated = true;
        req.is_behavior_tree = true;
        return router->execute_call(req, *provider_registry).success;
    };
    CerrCapture log;
    ASSERT_TRUE(tree_call(40));
    ASSERT_TRUE(tree_call(40));  // the tree's keepalive: same call, same result
    ASSERT_TRUE(tree_call(40));
    ASSERT_TRUE(tree_call(55));
    EXPECT_EQ(log.count("set_duty(pct=40) from behavior tree: OK"), 1u) << log.text();
    EXPECT_EQ(log.count("set_duty(pct=55) from behavior tree: OK"), 1u) << log.text();
}

// ============================================================================
// Validation Tests - Test argument validation
// ============================================================================

class CallRouterValidationTest : public Test {
protected:
    using ValueType = anolis::deviceprovider::v1::ValueType;
    using ArgSpec = anolis::deviceprovider::v1::ArgSpec;
    using Value = anolis::deviceprovider::v1::Value;

    void SetUp() override {
        registry = std::make_unique<registry::DeviceRegistry>();
        state_cache = std::make_unique<state::StateCache>(*registry, 100);
        router = std::make_unique<control::CallRouter>(*registry, *state_cache);

        mock_provider = std::make_shared<StrictMock<MockProviderHandle>>();
        mock_provider->_id = "sim0";
        EXPECT_CALL(*mock_provider, is_available()).WillRepeatedly(Return(true));

        providers["sim0"] = mock_provider;

        // Register device with function specs for validation testing
        RegisterValidationDevice();
    }

    void RegisterValidationDevice() {
        EXPECT_CALL(*mock_provider, list_devices(_)).WillOnce(Invoke([](std::vector<Device>& devices) {
            Device dev;
            dev.set_device_id("testdev");
            devices.push_back(dev);
            return true;
        }));

        EXPECT_CALL(*mock_provider, describe_device("testdev", _))
            .WillOnce(Invoke([](const std::string&, DescribeDeviceResponse& response) {
                auto* device = response.mutable_device();
                device->set_device_id("testdev");

                auto* caps = response.mutable_capabilities();

                // Function: set_temperature(value: double[0.0-100.0] required, unit: string optional)
                auto* fn1 = caps->add_functions();
                fn1->set_name("set_temperature");
                fn1->set_function_id(1);

                auto* arg1 = fn1->add_args();
                arg1->set_name("value");
                arg1->set_type(ValueType::VALUE_TYPE_DOUBLE);
                arg1->set_required(true);
                arg1->set_min_double(0.0);
                arg1->set_max_double(100.0);
                arg1->set_description("Temperature value");
                arg1->set_unit("C");

                auto* arg2 = fn1->add_args();
                arg2->set_name("unit");
                arg2->set_type(ValueType::VALUE_TYPE_STRING);
                arg2->set_required(false);
                arg2->set_description("Temperature unit");

                // Function: set_index(index: int64[1-10] required)
                auto* fn2 = caps->add_functions();
                fn2->set_name("set_index");
                fn2->set_function_id(2);

                auto* arg3 = fn2->add_args();
                arg3->set_name("index");
                arg3->set_type(ValueType::VALUE_TYPE_INT64);
                arg3->set_required(true);
                arg3->set_min_int64(1);
                arg3->set_max_int64(10);

                // Function: set_flag(enabled: bool required)
                auto* fn3 = caps->add_functions();
                fn3->set_name("set_flag");
                fn3->set_function_id(3);

                auto* arg4 = fn3->add_args();
                arg4->set_name("enabled");
                arg4->set_type(ValueType::VALUE_TYPE_BOOL);
                arg4->set_required(true);

                // Function: set_mode(mode: string in {open_loop, closed_speed} required)
                auto* fn4 = caps->add_functions();
                fn4->set_name("set_mode");
                fn4->set_function_id(4);

                auto* arg5 = fn4->add_args();
                arg5->set_name("mode");
                arg5->set_type(ValueType::VALUE_TYPE_STRING);
                arg5->set_required(true);
                arg5->add_allowed_values("open_loop");
                arg5->add_allowed_values("closed_speed");

                return true;
            }));

        registry->discover_provider("sim0", *mock_provider);
    }

    Value make_double(double val) {
        Value v;
        v.set_type(ValueType::VALUE_TYPE_DOUBLE);
        v.set_double_value(val);
        return v;
    }

    Value make_int64(int64_t val) {
        Value v;
        v.set_type(ValueType::VALUE_TYPE_INT64);
        v.set_int64_value(val);
        return v;
    }

    Value make_string(const std::string& val) {
        Value v;
        v.set_type(ValueType::VALUE_TYPE_STRING);
        v.set_string_value(val);
        return v;
    }

    Value make_bool(bool val) {
        Value v;
        v.set_type(ValueType::VALUE_TYPE_BOOL);
        v.set_bool_value(val);
        return v;
    }

    std::unique_ptr<registry::DeviceRegistry> registry;
    std::unique_ptr<state::StateCache> state_cache;
    std::unique_ptr<control::CallRouter> router;
    std::shared_ptr<MockProviderHandle> mock_provider;
    std::unordered_map<std::string, std::shared_ptr<provider::Provider>> providers;
};

TEST_F(CallRouterValidationTest, ValidCallWithRequiredArgs) {
    control::CallRequest req;
    req.device_handle = "sim0/testdev";
    req.function_name = "set_temperature";
    req.args["value"] = provider::to_value(make_double(50.0));

    std::string error;
    EXPECT_TRUE(router->validate_call(req, error)) << "Error: " << error;
}

TEST_F(CallRouterValidationTest, ValidCallWithOptionalArgs) {
    control::CallRequest req;
    req.device_handle = "sim0/testdev";
    req.function_name = "set_temperature";
    req.args["value"] = provider::to_value(make_double(50.0));
    req.args["unit"] = provider::to_value(make_string("C"));

    std::string error;
    EXPECT_TRUE(router->validate_call(req, error)) << "Error: " << error;
}

TEST_F(CallRouterValidationTest, MissingRequiredArgument) {
    control::CallRequest req;
    req.device_handle = "sim0/testdev";
    req.function_name = "set_temperature";
    // Missing required "value" argument

    std::string error;
    EXPECT_FALSE(router->validate_call(req, error));
    EXPECT_THAT(error, HasSubstr("Missing required argument: value"));
}

TEST_F(CallRouterValidationTest, TypeMismatchDouble) {
    control::CallRequest req;
    req.device_handle = "sim0/testdev";
    req.function_name = "set_temperature";
    req.args["value"] = provider::to_value(make_string("not a number"));  // Wrong type

    std::string error;
    EXPECT_FALSE(router->validate_call(req, error));
    EXPECT_THAT(error, HasSubstr("Type mismatch"));
    EXPECT_THAT(error, HasSubstr("double"));
}

TEST_F(CallRouterValidationTest, TypeMismatchInt64) {
    control::CallRequest req;
    req.device_handle = "sim0/testdev";
    req.function_name = "set_index";
    req.args["index"] = provider::to_value(make_double(5.0));  // Wrong type (double instead of int64)

    std::string error;
    EXPECT_FALSE(router->validate_call(req, error));
    EXPECT_THAT(error, HasSubstr("Type mismatch"));
    EXPECT_THAT(error, HasSubstr("int64"));
}

TEST_F(CallRouterValidationTest, TypeMismatchBool) {
    control::CallRequest req;
    req.device_handle = "sim0/testdev";
    req.function_name = "set_flag";
    req.args["enabled"] = provider::to_value(make_int64(1));  // Wrong type (int instead of bool)

    std::string error;
    EXPECT_FALSE(router->validate_call(req, error));
    EXPECT_THAT(error, HasSubstr("Type mismatch"));
    EXPECT_THAT(error, HasSubstr("bool"));
}

TEST_F(CallRouterValidationTest, DoubleOutOfRangeTooLow) {
    control::CallRequest req;
    req.device_handle = "sim0/testdev";
    req.function_name = "set_temperature";
    req.args["value"] = provider::to_value(make_double(-10.0));  // Below min (0.0)

    std::string error;
    EXPECT_FALSE(router->validate_call(req, error));
    EXPECT_THAT(error, HasSubstr("below minimum"));
}

TEST_F(CallRouterValidationTest, DoubleOutOfRangeTooHigh) {
    control::CallRequest req;
    req.device_handle = "sim0/testdev";
    req.function_name = "set_temperature";
    req.args["value"] = provider::to_value(make_double(150.0));  // Above max (100.0)

    std::string error;
    EXPECT_FALSE(router->validate_call(req, error));
    EXPECT_THAT(error, HasSubstr("above maximum"));
}

TEST_F(CallRouterValidationTest, DoubleAtBoundaries) {
    control::CallRequest req;
    req.device_handle = "sim0/testdev";
    req.function_name = "set_temperature";

    // Test min boundary
    req.args["value"] = provider::to_value(make_double(0.0));
    std::string error;
    EXPECT_TRUE(router->validate_call(req, error)) << "Error: " << error;

    // Test max boundary
    req.args["value"] = provider::to_value(make_double(100.0));
    EXPECT_TRUE(router->validate_call(req, error)) << "Error: " << error;
}

TEST_F(CallRouterValidationTest, Int64OutOfRangeTooLow) {
    control::CallRequest req;
    req.device_handle = "sim0/testdev";
    req.function_name = "set_index";
    req.args["index"] = provider::to_value(make_int64(0));  // Below min (1)

    std::string error;
    EXPECT_FALSE(router->validate_call(req, error));
    EXPECT_THAT(error, HasSubstr("below minimum"));
}

TEST_F(CallRouterValidationTest, Int64OutOfRangeTooHigh) {
    control::CallRequest req;
    req.device_handle = "sim0/testdev";
    req.function_name = "set_index";
    req.args["index"] = provider::to_value(make_int64(20));  // Above max (10)

    std::string error;
    EXPECT_FALSE(router->validate_call(req, error));
    EXPECT_THAT(error, HasSubstr("above maximum"));
}

TEST_F(CallRouterValidationTest, Int64AtBoundaries) {
    control::CallRequest req;
    req.device_handle = "sim0/testdev";
    req.function_name = "set_index";

    // Test min boundary
    req.args["index"] = provider::to_value(make_int64(1));
    std::string error;
    EXPECT_TRUE(router->validate_call(req, error)) << "Error: " << error;

    // Test max boundary
    req.args["index"] = provider::to_value(make_int64(10));
    EXPECT_TRUE(router->validate_call(req, error)) << "Error: " << error;
}

TEST_F(CallRouterValidationTest, UnknownArgument) {
    control::CallRequest req;
    req.device_handle = "sim0/testdev";
    req.function_name = "set_temperature";
    req.args["value"] = provider::to_value(make_double(50.0));
    req.args["unknown_param"] = provider::to_value(make_string("oops"));  // Not in function spec

    std::string error;
    EXPECT_FALSE(router->validate_call(req, error));
    EXPECT_THAT(error, HasSubstr("Unknown argument: unknown_param"));
}

TEST_F(CallRouterValidationTest, StringInAllowedValues) {
    control::CallRequest req;
    req.device_handle = "sim0/testdev";
    req.function_name = "set_mode";

    std::string error;
    req.args["mode"] = provider::to_value(make_string("open_loop"));
    EXPECT_TRUE(router->validate_call(req, error)) << "Error: " << error;
    req.args["mode"] = provider::to_value(make_string("closed_speed"));
    EXPECT_TRUE(router->validate_call(req, error)) << "Error: " << error;
}

TEST_F(CallRouterValidationTest, StringOutsideAllowedValues) {
    control::CallRequest req;
    req.device_handle = "sim0/testdev";
    req.function_name = "set_mode";
    req.args["mode"] = provider::to_value(make_string("Open_Loop"));  // Exact match only

    std::string error;
    EXPECT_FALSE(router->validate_call(req, error));
    EXPECT_EQ(error, "Argument 'mode': Value 'Open_Loop' not in allowed values: open_loop, closed_speed");
}

TEST_F(CallRouterValidationTest, StringWithoutAllowedValuesIsUnconstrained) {
    control::CallRequest req;
    req.device_handle = "sim0/testdev";
    req.function_name = "set_temperature";
    req.args["value"] = provider::to_value(make_double(50.0));
    req.args["unit"] = provider::to_value(make_string("anything at all"));

    std::string error;
    EXPECT_TRUE(router->validate_call(req, error)) << "Error: " << error;
}

TEST_F(CallRouterValidationTest, OptionalArgumentCanBeOmitted) {
    control::CallRequest req;
    req.device_handle = "sim0/testdev";
    req.function_name = "set_temperature";
    req.args["value"] = provider::to_value(make_double(50.0));
    // Omit optional "unit" argument

    std::string error;
    EXPECT_TRUE(router->validate_call(req, error)) << "Error: " << error;
}

// =======================
// Concurrency Tests
// =======================

TEST_F(CallRouterTest, ConcurrentCallsSameProvider) {
    // Multiple threads calling the same provider concurrently should not crash.
    // Written for the router's lock table (removed in #1117); it now exercises
    // the provider's turn.

    RegisterMockDevice();

    // Mock provider will be called multiple times
    EXPECT_CALL(*mock_provider, call("dev1", 1, "reset", _, _)).Times(10).WillRepeatedly(Return(true));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "reset";

    std::vector<std::thread> threads;
    threads.reserve(10);
    std::vector<control::CallResult> results(10);

    // Launch 10 threads calling the same provider concurrently
    for (int i = 0; i < 10; ++i) {
        threads.emplace_back(
            [this, req, &results, i]() { results[i] = router->execute_call(req, *provider_registry); });
    }

    // Wait for all threads
    for (auto& t : threads) {
        t.join();
    }

    // All calls should succeed
    for (const auto& result : results) {
        EXPECT_TRUE(result.success) << "Error: " << result.error_message;
    }
}

TEST_F(CallRouterTest, ConcurrentCallsMultipleProviders) {
    // Concurrent calls to different providers, which take different turns.

    // Register devices on multiple providers
    RegisterMockDevice();  // sim0/dev1

    auto mock_provider2 = std::make_shared<StrictMock<MockProviderHandle>>();
    mock_provider2->_id = "sim1";
    EXPECT_CALL(*mock_provider2, is_available()).WillRepeatedly(Return(true));
    provider_registry->add_provider("sim1", mock_provider2);

    EXPECT_CALL(*mock_provider2, list_devices(_)).WillOnce(Invoke([](std::vector<Device>& devices) {
        Device dev;
        dev.set_device_id("dev2");
        devices.push_back(dev);
        return true;
    }));

    EXPECT_CALL(*mock_provider2, describe_device("dev2", _))
        .WillOnce(Invoke([](const std::string&, DescribeDeviceResponse& response) {
            auto* device = response.mutable_device();
            device->set_device_id("dev2");
            auto* caps = response.mutable_capabilities();
            auto* fn = caps->add_functions();
            fn->set_name("start");
            fn->set_function_id(2);
            return true;
        }));

    registry->discover_provider("sim1", *mock_provider2);

    // Mock calls
    EXPECT_CALL(*mock_provider, call("dev1", 1, "reset", _, _)).Times(5).WillRepeatedly(Return(true));

    EXPECT_CALL(*mock_provider2, call("dev2", 2, "start", _, _)).Times(5).WillRepeatedly(Return(true));

    std::vector<std::thread> threads;
    threads.reserve(10);
    std::vector<control::CallResult> results(10);

    // Launch threads alternating between providers
    for (int i = 0; i < 10; ++i) {
        threads.emplace_back([this, &results, i]() {
            control::CallRequest req;
            if (i % 2 == 0) {
                req.device_handle = "sim0/dev1";
                req.function_name = "reset";
            } else {
                req.device_handle = "sim1/dev2";
                req.function_name = "start";
            }
            results[i] = router->execute_call(req, *provider_registry);
        });
    }

    for (auto& t : threads) {
        t.join();
    }

    // All calls should succeed
    for (const auto& result : results) {
        EXPECT_TRUE(result.success) << "Error: " << result.error_message;
    }
}

// =======================
// Range Validation Bug Tests (F1)
// =======================
// These tests expose two defects in validate_argument_range():
//
//   Bug 1 — copy-paste: has_min and has_max are computed with identical || expressions,
//            so a one-sided bound (min set, max unset, or vice versa) is silently
//            expanded into a two-sided bound. A provider declaring only min=5.0 gets a
//            phantom max=0.0 enforced; a provider declaring only max=50.0 gets a phantom
//            min=0.0 enforced.
//
//   Bug 2 — zero heuristic: the presence check "field != 0" makes zero indistinguishable
//            from "not set". A provider declaring min=0.0 has that constraint silently
//            dropped; values below zero are accepted without complaint.
//
// Tests marked CURRENTLY FAILS are RED on main and go GREEN after the fix.
// Tests marked REGRESSION GUARD currently produce correct output (possibly for the
// wrong internal reason) and must remain GREEN through and after the fix.

class CallRouterRangeBugTest : public Test {
protected:
    using ValueType = anolis::deviceprovider::v1::ValueType;
    using Value = anolis::deviceprovider::v1::Value;

    void SetUp() override {
        registry = std::make_unique<registry::DeviceRegistry>();
        state_cache = std::make_unique<state::StateCache>(*registry, 100);
        router = std::make_unique<control::CallRouter>(*registry, *state_cache);

        mock_provider = std::make_shared<StrictMock<MockProviderHandle>>();
        mock_provider->_id = "sim0";
        EXPECT_CALL(*mock_provider, is_available()).WillRepeatedly(Return(true));

        providers["sim0"] = mock_provider;

        RegisterRangeTestDevice();
    }

    void RegisterRangeTestDevice() {
        EXPECT_CALL(*mock_provider, list_devices(_)).WillOnce(Invoke([](std::vector<Device>& devices) {
            Device dev;
            dev.set_device_id("rangedev");
            devices.push_back(dev);
            return true;
        }));

        EXPECT_CALL(*mock_provider, describe_device("rangedev", _))
            .WillOnce(Invoke([](const std::string&, DescribeDeviceResponse& response) {
                auto* device = response.mutable_device();
                device->set_device_id("rangedev");

                auto* caps = response.mutable_capabilities();

                // fn 1: "min_only_double" — val: double, min=5.0, no max
                // Bug 1: current code gives this a phantom max=0.0.
                {
                    auto* fn = caps->add_functions();
                    fn->set_name("min_only_double");
                    fn->set_function_id(1);
                    auto* arg = fn->add_args();
                    arg->set_name("val");
                    arg->set_type(ValueType::VALUE_TYPE_DOUBLE);
                    arg->set_required(true);
                    arg->set_min_double(5.0);
                    // intentionally no set_max_double()
                }

                // fn 2: "max_only_double" — val: double, no min, max=50.0
                // Bug 1: current code gives this a phantom min=0.0.
                {
                    auto* fn = caps->add_functions();
                    fn->set_name("max_only_double");
                    fn->set_function_id(2);
                    auto* arg = fn->add_args();
                    arg->set_name("val");
                    arg->set_type(ValueType::VALUE_TYPE_DOUBLE);
                    arg->set_required(true);
                    arg->set_max_double(50.0);
                    // intentionally no set_min_double()
                }

                // fn 3: "zero_min_double" — val: double, min=0.0, no max
                // Bug 2: current code treats min=0.0 as "not set" via != 0 heuristic.
                {
                    auto* fn = caps->add_functions();
                    fn->set_name("zero_min_double");
                    fn->set_function_id(3);
                    auto* arg = fn->add_args();
                    arg->set_name("val");
                    arg->set_type(ValueType::VALUE_TYPE_DOUBLE);
                    arg->set_required(true);
                    arg->set_min_double(0.0);
                    // intentionally no set_max_double()
                }

                // fn 4: "min_only_int64" — idx: int64, min=1, no max
                // Bug 1: current code gives this a phantom max=0.
                {
                    auto* fn = caps->add_functions();
                    fn->set_name("min_only_int64");
                    fn->set_function_id(4);
                    auto* arg = fn->add_args();
                    arg->set_name("idx");
                    arg->set_type(ValueType::VALUE_TYPE_INT64);
                    arg->set_required(true);
                    arg->set_min_int64(1);
                    // intentionally no set_max_int64()
                }

                // fn 5: "max_only_int64" — idx: int64, no min, max=10
                // Bug 1: current code gives this a phantom min=0.
                {
                    auto* fn = caps->add_functions();
                    fn->set_name("max_only_int64");
                    fn->set_function_id(5);
                    auto* arg = fn->add_args();
                    arg->set_name("idx");
                    arg->set_type(ValueType::VALUE_TYPE_INT64);
                    arg->set_required(true);
                    arg->set_max_int64(10);
                    // intentionally no set_min_int64()
                }

                return true;
            }));

        registry->discover_provider("sim0", *mock_provider);
    }

    Value make_double(double v) {
        Value val;
        val.set_type(ValueType::VALUE_TYPE_DOUBLE);
        val.set_double_value(v);
        return val;
    }

    Value make_int64(int64_t v) {
        Value val;
        val.set_type(ValueType::VALUE_TYPE_INT64);
        val.set_int64_value(v);
        return val;
    }

    std::unique_ptr<registry::DeviceRegistry> registry;
    std::unique_ptr<state::StateCache> state_cache;
    std::unique_ptr<control::CallRouter> router;
    std::shared_ptr<MockProviderHandle> mock_provider;
    std::unordered_map<std::string, std::shared_ptr<provider::Provider>> providers;
};

// ---- Bug 1: one-sided double bounds ----

// CURRENTLY FAILS: phantom max=0.0 causes "above maximum 0.000000" for val=10.0.
TEST_F(CallRouterRangeBugTest, MinOnlyDouble_InRangeValuePasses) {
    control::CallRequest req;
    req.device_handle = "sim0/rangedev";
    req.function_name = "min_only_double";
    req.args["val"] = provider::to_value(make_double(10.0));  // above min=5.0, no upper bound

    std::string error;
    EXPECT_TRUE(router->validate_call(req, error)) << "Error: " << error;
}

// REGRESSION GUARD: below min should always be rejected.
TEST_F(CallRouterRangeBugTest, MinOnlyDouble_BelowMinFails) {
    control::CallRequest req;
    req.device_handle = "sim0/rangedev";
    req.function_name = "min_only_double";
    req.args["val"] = provider::to_value(make_double(4.9));  // below min=5.0

    std::string error;
    EXPECT_FALSE(router->validate_call(req, error));
    EXPECT_THAT(error, HasSubstr("below minimum"));
}

// CURRENTLY FAILS: phantom min=0.0 causes "below minimum 0.000000" for val=-10.0.
TEST_F(CallRouterRangeBugTest, MaxOnlyDouble_InRangeNegativeValuePasses) {
    control::CallRequest req;
    req.device_handle = "sim0/rangedev";
    req.function_name = "max_only_double";
    req.args["val"] = provider::to_value(make_double(-10.0));  // below max=50.0, no lower bound

    std::string error;
    EXPECT_TRUE(router->validate_call(req, error)) << "Error: " << error;
}

// REGRESSION GUARD: above max should always be rejected.
TEST_F(CallRouterRangeBugTest, MaxOnlyDouble_AboveMaxFails) {
    control::CallRequest req;
    req.device_handle = "sim0/rangedev";
    req.function_name = "max_only_double";
    req.args["val"] = provider::to_value(make_double(51.0));  // above max=50.0

    std::string error;
    EXPECT_FALSE(router->validate_call(req, error));
    EXPECT_THAT(error, HasSubstr("above maximum"));
}

// ---- Bug 2: zero-valued minimum ----

// CURRENTLY FAILS: zero heuristic treats min=0.0 as "not set", so -1.0 passes
// when it should be rejected.
TEST_F(CallRouterRangeBugTest, ZeroMinDouble_BelowZeroFails) {
    control::CallRequest req;
    req.device_handle = "sim0/rangedev";
    req.function_name = "zero_min_double";
    req.args["val"] = provider::to_value(make_double(-1.0));  // below min=0.0

    std::string error;
    EXPECT_FALSE(router->validate_call(req, error));
    EXPECT_THAT(error, HasSubstr("below minimum"));
}

// REGRESSION GUARD: value exactly at the zero minimum should pass.
TEST_F(CallRouterRangeBugTest, ZeroMinDouble_AtZeroPasses) {
    control::CallRequest req;
    req.device_handle = "sim0/rangedev";
    req.function_name = "zero_min_double";
    req.args["val"] = provider::to_value(make_double(0.0));  // exactly at min=0.0

    std::string error;
    EXPECT_TRUE(router->validate_call(req, error)) << "Error: " << error;
}

// ---- Bug 1: one-sided int64 bounds ----

// CURRENTLY FAILS: phantom max=0 causes "above maximum 0" for val=5.
TEST_F(CallRouterRangeBugTest, MinOnlyInt64_InRangeValuePasses) {
    control::CallRequest req;
    req.device_handle = "sim0/rangedev";
    req.function_name = "min_only_int64";
    req.args["idx"] = provider::to_value(make_int64(5));  // above min=1, no upper bound

    std::string error;
    EXPECT_TRUE(router->validate_call(req, error)) << "Error: " << error;
}

// REGRESSION GUARD: below min should always be rejected.
TEST_F(CallRouterRangeBugTest, MinOnlyInt64_BelowMinFails) {
    control::CallRequest req;
    req.device_handle = "sim0/rangedev";
    req.function_name = "min_only_int64";
    req.args["idx"] = provider::to_value(make_int64(0));  // below min=1

    std::string error;
    EXPECT_FALSE(router->validate_call(req, error));
    EXPECT_THAT(error, HasSubstr("below minimum"));
}

// CURRENTLY FAILS: phantom min=0 causes "below minimum 0" for val=-5.
TEST_F(CallRouterRangeBugTest, MaxOnlyInt64_InRangeNegativeValuePasses) {
    control::CallRequest req;
    req.device_handle = "sim0/rangedev";
    req.function_name = "max_only_int64";
    req.args["idx"] = provider::to_value(make_int64(-5));  // below max=10, no lower bound

    std::string error;
    EXPECT_TRUE(router->validate_call(req, error)) << "Error: " << error;
}

// REGRESSION GUARD: above max should always be rejected.
TEST_F(CallRouterRangeBugTest, MaxOnlyInt64_AboveMaxFails) {
    control::CallRequest req;
    req.device_handle = "sim0/rangedev";
    req.function_name = "max_only_int64";
    req.args["idx"] = provider::to_value(make_int64(11));  // above max=10

    std::string error;
    EXPECT_FALSE(router->validate_call(req, error));
    EXPECT_THAT(error, HasSubstr("above maximum"));
}

//=============================================================================
// Device-loss latch (#285)
//=============================================================================

TEST_F(CallRouterTest, DeviceLossLatchBlocksBehaviorTreeActuation) {
    RegisterMockDeviceWithReadAndActuate();
    StubDeviceLossLatch loss;
    loss.handles.insert("sim0/dev1");
    router->set_device_loss_latch(&loss);
    std::string mode_error;
    ASSERT_TRUE(mode_manager->set_mode(automation::RuntimeMode::AUTO, mode_error)) << mode_error;

    // StrictMock: no call() expectation, so dispatching would fail the test.
    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "reset";  // untagged -> actuating (fail closed)
    req.is_automated = true;
    req.is_behavior_tree = true;

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.status_code, anolis::values::Status::FailedPrecondition);
    EXPECT_THAT(result.error_message, HasSubstr("re-armed"));
}

// The load-bearing exemption. Mode-transition hooks also set is_automated, and
// AUTO -> MANUAL is fail_on_error: true, so refusing them fails the
// before-callback and VETOES the transition -- stranding the operator in AUTO
// with no way to re-arm. That is #251's shape: a latch suppressing the hooks
// that would clear it.
TEST_F(CallRouterTest, DeviceLossLatchDoesNotBlockModeTransitionHooks) {
    RegisterMockDeviceWithReadAndActuate();
    StubDeviceLossLatch loss;
    loss.handles.insert("sim0/dev1");
    router->set_device_loss_latch(&loss);

    EXPECT_CALL(*mock_provider, call("dev1", _, "reset", _, _)).WillOnce(Return(true));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "reset";
    req.is_automated = true;       // a hook sets this too ...
    req.is_behavior_tree = false;  // ... but is not the control loop

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_TRUE(result.success) << result.error_message;
}

// An operator commanding a device they can see is deliberate -- which is what
// "permit restarting" means.
TEST_F(CallRouterTest, DeviceLossLatchDoesNotBlockManualCalls) {
    RegisterMockDeviceWithReadAndActuate();
    StubDeviceLossLatch loss;
    loss.handles.insert("sim0/dev1");
    router->set_device_loss_latch(&loss);

    EXPECT_CALL(*mock_provider, call("dev1", _, "reset", _, _)).WillOnce(Return(true));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "reset";  // is_automated defaults false -> manual

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_TRUE(result.success) << result.error_message;
}

// Step 4: a returning latched device gets its safe state re-asserted, and that
// re-issue must not be refused by the latch that prompted it.
TEST_F(CallRouterTest, DeviceLossLatchDoesNotBlockSafeStateReissue) {
    RegisterMockDeviceWithReadAndActuate();
    StubDeviceLossLatch loss;
    loss.handles.insert("sim0/dev1");
    router->set_device_loss_latch(&loss);

    EXPECT_CALL(*mock_provider, call("dev1", _, "reset", _, _)).WillOnce(Return(true));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "reset";
    req.is_automated = true;
    req.is_behavior_tree = true;
    req.safe_state = true;  // ... but exempt

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_TRUE(result.success) << result.error_message;
}

TEST_F(CallRouterTest, DeviceLossLatchIsPerDevice) {
    RegisterMockDeviceWithReadAndActuate();
    StubDeviceLossLatch loss;
    loss.handles.insert("sim0/other");  // a different device
    router->set_device_loss_latch(&loss);
    std::string mode_error;
    ASSERT_TRUE(mode_manager->set_mode(automation::RuntimeMode::AUTO, mode_error)) << mode_error;

    EXPECT_CALL(*mock_provider, call("dev1", _, "reset", _, _)).WillOnce(Return(true));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "reset";
    req.is_automated = true;
    req.is_behavior_tree = true;

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_TRUE(result.success) << result.error_message;
}

//=============================================================================
// Actuation latch (e-stop) tests
//=============================================================================

TEST_F(CallRouterTest, LatchBlocksActuatingCall) {
    RegisterMockDeviceWithReadAndActuate();
    StubLatch latch;
    latch.engaged = true;
    router->set_actuation_latch(&latch);

    // StrictMock: no call() expectation set, so a dispatched provider call fails the test.
    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "reset";  // untagged -> actuating (fail closed)

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.status_code, anolis::values::Status::FailedPrecondition);
    EXPECT_THAT(result.error_message, HasSubstr("latched"));
}

TEST_F(CallRouterTest, LatchAllowsReadOnlyCall) {
    RegisterMockDeviceWithReadAndActuate();
    StubLatch latch;
    latch.engaged = true;
    router->set_actuation_latch(&latch);

    // A CATEGORY_READ function is not actuation, so it proceeds while latched.
    EXPECT_CALL(*mock_provider, call("dev1", _, "read_val", _, _)).WillOnce(Return(true));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "read_val";

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_TRUE(result.success);
}

TEST_F(CallRouterTest, SafeStateBypassesLatch) {
    RegisterMockDeviceWithReadAndActuate();
    StubLatch latch;
    latch.engaged = true;
    router->set_actuation_latch(&latch);

    // safe_state requests are the e-stop ladder itself; they must still actuate.
    EXPECT_CALL(*mock_provider, call("dev1", _, "reset", _, _)).WillOnce(Return(true));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "reset";
    req.safe_state = true;

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_TRUE(result.success);
}

// latch_refuses answers what execute_call's e-stop latch check would, without
// dispatching anything, so a FAULT-entry hook can skip a call the latch holds
// instead of logging its refusal (#648).
struct AdmittingLatch : StubLatch {
    bool admits_fault_entry_hooks() const override { return true; }
};

TEST_F(CallRouterTest, LatchRefusesAnswersAsExecuteCallWould) {
    RegisterMockDeviceWithReadAndActuate();
    StubLatch latch;
    router->set_actuation_latch(&latch);

    control::CallRequest actuate;
    actuate.device_handle = "sim0/dev1";
    actuate.function_name = "reset";  // untagged -> actuating (fail closed)
    control::CallRequest read = actuate;
    read.function_name = "read_val";
    control::CallRequest safe = actuate;
    safe.safe_state = true;
    control::CallRequest unknown = actuate;
    unknown.device_handle = "sim0/nope";

    EXPECT_FALSE(router->latch_refuses(actuate));  // not engaged
    latch.engaged = true;
    EXPECT_TRUE(router->latch_refuses(actuate));
    EXPECT_FALSE(router->latch_refuses(read));
    EXPECT_FALSE(router->latch_refuses(safe));
    // Left for execute_call to report.
    EXPECT_FALSE(router->latch_refuses(unknown));
}

TEST_F(CallRouterTest, LatchRefusesLetsAFaultEntryHookThroughWhenTheLatchAdmitsOne) {
    RegisterMockDeviceWithReadAndActuate();
    AdmittingLatch latch;
    latch.engaged = true;
    router->set_actuation_latch(&latch);

    control::CallRequest hook;
    hook.device_handle = "sim0/dev1";
    hook.function_name = "reset";
    EXPECT_TRUE(router->latch_refuses(hook));
    hook.fault_entry_hook = true;
    EXPECT_FALSE(router->latch_refuses(hook));
}

TEST_F(CallRouterTest, SafeStateBypassesIdleGating) {
    RegisterMockDeviceWithReadAndActuate();
    std::string err;
    mode_manager->set_mode(automation::RuntimeMode::IDLE, err);

    // Normally IDLE blocks all control; safe_state must bypass it.
    EXPECT_CALL(*mock_provider, call("dev1", _, "reset", _, _)).WillOnce(Return(true));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "reset";
    req.safe_state = true;

    auto result = router->execute_call(req, *provider_registry);
    EXPECT_TRUE(result.success);
}

TEST_F(CallRouterTest, CoercesInt64IntoDoubleParameter) {
    RegisterMockDeviceWithUnsignedArg();

    // `setpoint1_c: 0` is how an author naturally writes a safe temperature.
    EXPECT_CALL(*mock_provider, call("dev1", 3, _, _, _))
        .WillOnce(Invoke([](const std::string&, uint32_t, const std::string&,
                            const std::map<std::string, anolis::deviceprovider::v1::Value>& args,
                            anolis::deviceprovider::v1::CallResponse&) {
            EXPECT_TRUE(args.at("celsius").has_double_value());
            EXPECT_DOUBLE_EQ(args.at("celsius").double_value(), 0.0);
            return true;
        }));

    control::CallRequest request;
    request.device_handle = "sim0/dev1";
    request.function_id = 3;
    request.args["celsius"] = provider::to_value(Int64Value(0));

    const auto result = router->execute_call(request, *provider_registry);
    EXPECT_TRUE(result.success) << result.error_message;
}

TEST_F(CallRouterTest, RefusesInt64ThatCannotBeRepresentedExactlyAsDouble) {
    RegisterMockDeviceWithUnsignedArg();
    EXPECT_CALL(*mock_provider, call(_, _, _, _, _)).Times(0);

    control::CallRequest request;
    request.device_handle = "sim0/dev1";
    request.function_id = 3;
    // 2^53 + 1: the first integer a double cannot hold. Silently rounding it
    // would send the hardware a different number than the operator wrote.
    request.args["celsius"] = provider::to_value(Int64Value((1LL << 53) + 1));

    const auto result = router->execute_call(request, *provider_registry);
    ASSERT_FALSE(result.success);
    EXPECT_THAT(result.error_message, HasSubstr("cannot be represented exactly as a double"));
}

TEST_F(CallRouterTest, AcceptsUnsignedExactlyAtInt64Max) {
    RegisterMockDeviceWithUnsignedArg();

    // The boundary the guard is written around: INT64_MAX must round-trip, only
    // INT64_MAX+1 may be refused.
    EXPECT_CALL(*mock_provider, call("dev1", 2, _, _, _))
        .WillOnce(Invoke([](const std::string&, uint32_t, const std::string&,
                            const std::map<std::string, anolis::deviceprovider::v1::Value>& args,
                            anolis::deviceprovider::v1::CallResponse&) {
            EXPECT_TRUE(args.at("delta").has_int64_value());
            EXPECT_EQ(args.at("delta").int64_value(), std::numeric_limits<int64_t>::max());
            return true;
        }));

    control::CallRequest request;
    request.device_handle = "sim0/dev1";
    request.function_id = 2;
    request.args["delta"] = provider::to_value(Uint64Value(static_cast<uint64_t>(std::numeric_limits<int64_t>::max())));

    const auto result = router->execute_call(request, *provider_registry);
    EXPECT_TRUE(result.success) << result.error_message;
}

TEST_F(CallRouterTest, DoesNotNarrowDoubleIntoIntegerParameter) {
    RegisterMockDeviceWithUnsignedArg();
    EXPECT_CALL(*mock_provider, call(_, _, _, _, _)).Times(0);

    // Narrowing would discard a fractional part the author wrote deliberately.
    anolis::deviceprovider::v1::Value fractional;
    fractional.set_type(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE);
    fractional.set_double_value(2.5);

    control::CallRequest request;
    request.device_handle = "sim0/dev1";
    request.function_id = 2;
    request.args["delta"] = provider::to_value(fractional);

    const auto result = router->execute_call(request, *provider_registry);
    ASSERT_FALSE(result.success);
    EXPECT_THAT(result.error_message, HasSubstr("Type mismatch"));
}

// #566: the runtime enforces a function's declared allowed_modes for manual,
// behaviour-tree and mode-hook calls alike. Safe-state calls are exempt.
TEST_F(CallRouterTest, AllowedModesRefusesABehaviourTreeCallOutsideThem) {
    RegisterMockDeviceWithPolicies();
    std::string err;
    ASSERT_TRUE(mode_manager->set_mode(automation::RuntimeMode::AUTO, err)) << err;
    EXPECT_CALL(*mock_provider, call(_, _, _, _, _)).Times(0);

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "calibrate";
    req.is_automated = true;
    req.is_behavior_tree = true;

    const auto result = router->execute_call(req, *provider_registry);
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.status_code, anolis::values::Status::FailedPrecondition);
    EXPECT_THAT(result.error_message, HasSubstr("allowed only in MANUAL"));
    EXPECT_THAT(result.error_message, HasSubstr("AUTO"));
}

TEST_F(CallRouterTest, AllowedModesRefusesAModeHookCallOutsideThem) {
    RegisterMockDeviceWithPolicies();
    std::string err;
    ASSERT_TRUE(mode_manager->set_mode(automation::RuntimeMode::AUTO, err)) << err;
    EXPECT_CALL(*mock_provider, call(_, _, _, _, _)).Times(0);

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "calibrate";
    req.is_automated = true;  // a mode-transition hook: automated, not the tree

    const auto result = router->execute_call(req, *provider_registry);
    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.status_code, anolis::values::Status::FailedPrecondition);
}

TEST_F(CallRouterTest, AllowedModesAdmitsAManualCallInAnAllowedMode) {
    RegisterMockDeviceWithPolicies();
    EXPECT_CALL(*mock_provider, call("dev1", _, "calibrate", _, _)).WillOnce(Return(true));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "calibrate";

    const auto result = router->execute_call(req, *provider_registry);
    EXPECT_TRUE(result.success) << result.error_message;
}

TEST_F(CallRouterTest, AllowedModesExemptSafeStateCalls) {
    RegisterMockDeviceWithPolicies();
    std::string err;
    ASSERT_TRUE(mode_manager->set_mode(automation::RuntimeMode::AUTO, err)) << err;
    EXPECT_CALL(*mock_provider, call("dev1", _, "calibrate", _, _)).WillOnce(Return(true));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "calibrate";
    req.safe_state = true;

    const auto result = router->execute_call(req, *provider_registry);
    EXPECT_TRUE(result.success) << result.error_message;
}

// Without automation there is no mode manager; the runtime is under manual
// control, so allowed_modes is judged as MANUAL.
TEST_F(CallRouterTest, AllowedModesWithoutAModeManagerJudgeTheCallAsManual) {
    RegisterMockDeviceWithPolicies();
    control::CallRouter no_automation(*registry, *state_cache);
    EXPECT_CALL(*mock_provider, call("dev1", _, "calibrate", _, _)).WillOnce(Return(true));

    control::CallRequest manual_only;
    manual_only.device_handle = "sim0/dev1";
    manual_only.function_name = "calibrate";
    EXPECT_TRUE(no_automation.execute_call(manual_only, *provider_registry).success);

    control::CallRequest auto_only;
    auto_only.device_handle = "sim0/dev1";
    auto_only.function_name = "auto_only";
    const auto refused = no_automation.execute_call(auto_only, *provider_registry);
    EXPECT_FALSE(refused.success);
    EXPECT_EQ(refused.status_code, anolis::values::Status::FailedPrecondition);
    EXPECT_THAT(refused.error_message, HasSubstr("allowed only in AUTO"));
}

// #566: a call sooner than min_interval_ms after the last one is refused with the
// time remaining, not deferred. Safe-state calls are exempt.
TEST_F(CallRouterTest, MinIntervalRefusesACallThatArrivesTooSoon) {
    RegisterMockDeviceWithPolicies();
    EXPECT_CALL(*mock_provider, call("dev1", _, "pulse", _, _)).Times(2).WillRepeatedly(Return(true));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "pulse";

    ASSERT_TRUE(router->execute_call(req, *provider_registry).success);
    const auto too_soon = router->execute_call(req, *provider_registry);
    EXPECT_FALSE(too_soon.success);
    EXPECT_EQ(too_soon.status_code, anolis::values::Status::FailedPrecondition);
    EXPECT_THAT(too_soon.error_message, HasSubstr("once every 200 ms"));
    EXPECT_THAT(too_soon.error_message, HasSubstr("retry in"));

    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    EXPECT_TRUE(router->execute_call(req, *provider_registry).success);
}

// #1004: a call can wait for the session behind a poll after the router's own
// checks. Each thing that can withdraw its permission is checked again there.
TEST_F(CallRouterTest, ACallIsRefusedWhenTheStopLatchesWhileItWaitsForTheSession) {
    RegisterMockDeviceWithPolicies();
    StubLatch latch;
    router->set_actuation_latch(&latch);
    mock_provider->while_waiting_for_session = [&] { latch.engaged = true; };
    EXPECT_CALL(*mock_provider, call(_, _, _, _, _)).Times(0);

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "pulse";
    const auto result = router->execute_call(req, *provider_registry);

    EXPECT_FALSE(result.success);
    EXPECT_FALSE(result.dispatched);
    EXPECT_EQ(result.status_code, anolis::values::Status::FailedPrecondition);
    EXPECT_THAT(result.error_message, HasSubstr("latched by e-stop"));
}

TEST_F(CallRouterTest, ATreeCallIsRefusedWhenAutoEndsWhileItWaitsForTheSession) {
    RegisterMockDeviceWithPolicies();
    std::string err;
    ASSERT_TRUE(mode_manager->set_mode(automation::RuntimeMode::AUTO, err)) << err;
    mock_provider->while_waiting_for_session = [&] {
        ASSERT_TRUE(mode_manager->set_mode(automation::RuntimeMode::MANUAL, err)) << err;
    };
    EXPECT_CALL(*mock_provider, call(_, _, _, _, _)).Times(0);

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "pulse";
    req.is_automated = true;
    req.is_behavior_tree = true;
    const auto result = router->execute_call(req, *provider_registry);

    EXPECT_FALSE(result.success);
    EXPECT_FALSE(result.dispatched);
    EXPECT_TRUE(result.automation_stopped) << "or the tree counts it as a failed call";
}

TEST_F(CallRouterTest, ATreeCallIsRefusedWhenItsDeviceIsLostWhileItWaitsForTheSession) {
    RegisterMockDeviceWithPolicies();
    std::string err;
    ASSERT_TRUE(mode_manager->set_mode(automation::RuntimeMode::AUTO, err)) << err;
    StubDeviceLossLatch loss;
    router->set_device_loss_latch(&loss);
    mock_provider->while_waiting_for_session = [&] { loss.handles.insert("sim0/dev1"); };
    EXPECT_CALL(*mock_provider, call(_, _, _, _, _)).Times(0);

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "pulse";
    req.is_automated = true;
    req.is_behavior_tree = true;
    const auto result = router->execute_call(req, *provider_registry);

    EXPECT_FALSE(result.success);
    EXPECT_FALSE(result.dispatched);
    EXPECT_THAT(result.error_message, HasSubstr("has not been re-armed"));
}

// A call whose permission went after its first checks is refused by the check
// just before it waits for the provider's turn (#1117), so it does not queue
// behind the exchanges ahead of it.
TEST_F(CallRouterTest, ACallRefusedBeforeItWaitsForTheTurnDoesNotWait) {
    RegisterMockDeviceWithPolicies();
    struct : control::IActuationLatch {
        mutable int asked = 0;
        bool is_engaged() const override { return ++asked > 1; }  // engages after the first check
    } latch;
    router->set_actuation_latch(&latch);
    bool waited = false;
    mock_provider->while_waiting_for_session = [&] { waited = true; };
    EXPECT_CALL(*mock_provider, call(_, _, _, _, _)).Times(0);

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "pulse";
    const auto result = router->execute_call(req, *provider_registry);

    EXPECT_FALSE(result.success);
    EXPECT_FALSE(waited);
    EXPECT_THAT(result.error_message, HasSubstr("latched by e-stop"));
}

// The stop's own calls wait their turn too, with the latch already engaged.
TEST_F(CallRouterTest, ASafeStateCallIsSentThoughTheStopLatchesWhileItWaits) {
    RegisterMockDeviceWithPolicies();
    StubLatch latch;
    router->set_actuation_latch(&latch);
    mock_provider->while_waiting_for_session = [&] { latch.engaged = true; };
    EXPECT_CALL(*mock_provider, call("dev1", _, "pulse", _, _)).WillOnce(Return(true));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "pulse";
    req.safe_state = true;
    EXPECT_TRUE(router->execute_call(req, *provider_registry).success);
}

// A call refused at the session was not sent, so it does not start the
// function's minimum interval.
TEST_F(CallRouterTest, ACallRefusedAtTheSessionDoesNotCountForTheMinInterval) {
    RegisterMockDeviceWithPolicies();
    StubLatch latch;
    router->set_actuation_latch(&latch);
    mock_provider->while_waiting_for_session = [&] { latch.engaged = true; };
    EXPECT_CALL(*mock_provider, call("dev1", _, "pulse", _, _)).WillOnce(Return(true));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "pulse";
    ASSERT_FALSE(router->execute_call(req, *provider_registry).success);

    latch.engaged = false;
    mock_provider->while_waiting_for_session = nullptr;
    const auto result = router->execute_call(req, *provider_registry);
    EXPECT_TRUE(result.success) << result.error_message;
}

// #1117, #566: two calls racing one min_interval_ms window, from two threads
// against the real session: the interval is checked and recorded together once
// a call has the provider's turn, so the provider receives one of them.
TEST(CallRouterSessionTest, TwoCallsRacingOneMinimumIntervalSendOne) {
    namespace fs = std::filesystem;
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path dir = fs::temp_directory_path() / ("anolis_interval_race_test-" + std::to_string(nonce));
    fs::create_directories(dir);
    auto handle = std::make_shared<provider::ProviderHandle>(
        "p0", PROVIDER_EMPTY_INVENTORY_HELPER_PATH,
        std::vector<std::string>{"--stop-chain", dir.string(), "--min-interval-ms", "60000"}, 5000, 1000, 1000, 1000);
    const auto started = handle->start(std::nullopt);
    ASSERT_TRUE(started.ok()) << started.error().message;
    registry::DeviceRegistry devices;
    registry::ProviderRegistry providers{devices};
    std::vector<registry::RegisteredDevice> discovered;
    ASSERT_TRUE(devices.inspect_provider_devices("p0", *handle, discovered)) << devices.last_error();
    devices.publish_provider("p0", handle, std::move(discovered));
    state::StateCache cache(devices, 500);
    ASSERT_TRUE(cache.initialize());
    control::CallRouter calls(devices, cache);

    control::CallRequest req;
    req.device_handle = "p0/motor0";
    req.function_name = "set_pwm";
    req.args["pwm"] = int64_t{50};
    std::latch go(2);
    const auto race = [&] {
        go.arrive_and_wait();
        return calls.execute_call(req, providers);
    };
    auto first = std::async(std::launch::async, race);
    auto second = std::async(std::launch::async, race);
    const auto a = first.get();
    const auto b = second.get();
    handle->stop();

    EXPECT_EQ(int(a.success) + int(b.success), 1) << a.error_message << " | " << b.error_message;
    const auto& refused = a.success ? b : a;
    EXPECT_THAT(refused.error_message, HasSubstr("may be called once every"));
    EXPECT_FALSE(refused.dispatched);
    std::ifstream sent(dir / "calls");
    int lines = 0;
    for (std::string line; std::getline(sent, line);) {
        ++lines;
    }
    EXPECT_EQ(lines, 1) << "the provider received both calls";
    std::error_code ec;
    fs::remove_all(dir, ec);
}

// #1004 as it happened, with the real session: a call waits behind a poll while
// the stop chain takes the latch, and must not reach the provider afterwards.
TEST(CallRouterSessionTest, ACallBehindAPollIsNotSentAfterAStopChainHold) {
    namespace fs = std::filesystem;
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path dir = fs::temp_directory_path() / ("anolis_late_call_test-" + std::to_string(nonce));
    fs::create_directories(dir);

    auto handle = std::make_shared<provider::ProviderHandle>("p0", PROVIDER_EMPTY_INVENTORY_HELPER_PATH,
                                                             std::vector<std::string>{"--stop-chain", dir.string()},
                                                             15000, 1000, 1000, 1000);
    const auto started = handle->start(std::nullopt);
    ASSERT_TRUE(started.ok()) << started.error().message;
    registry::DeviceRegistry devices;
    registry::ProviderRegistry providers{devices};
    std::vector<registry::RegisteredDevice> discovered;
    ASSERT_TRUE(devices.inspect_provider_devices("p0", *handle, discovered)) << devices.last_error();
    devices.publish_provider("p0", handle, std::move(discovered));
    state::StateCache cache(devices, 500);
    ASSERT_TRUE(cache.initialize());
    control::CallRouter calls(devices, cache);
    const runtime::SafetyConfig safety;
    control::SafeStateController stop(devices, calls, providers, safety);
    calls.set_actuation_latch(&stop);

    std::ofstream(dir / "hold_read") << "1";
    auto poll = std::async(std::launch::async, [&] { cache.poll_once(providers); });
    for (int i = 0; i < 500 && !fs::exists(dir / "reading"); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(fs::exists(dir / "reading")) << "control: the poll must hold the session";

    control::CallRequest req;
    req.device_handle = "p0/motor0";
    req.function_name = "set_pwm";
    req.args["pwm"] = int64_t{50};
    auto call = std::async(std::launch::async, [&] { return calls.execute_call(req, providers); });
    // Long enough for the call to pass the router's checks. On a slower host it
    // is refused there instead, and the test still holds.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    stop.hold("stop chain in force");
    fs::remove(dir / "hold_read");

    const auto result = call.get();
    poll.get();
    EXPECT_FALSE(result.success);
    EXPECT_FALSE(result.dispatched);
    EXPECT_THAT(result.error_message, HasSubstr("latched by e-stop"));
    EXPECT_FALSE(fs::exists(dir / "calls")) << "sent after the stop chain took the latch";
    handle->stop();
    fs::remove_all(dir);
}

// #1117: a session that fails a call without asking the dispatch check (one no
// longer healthy) is reported as a failed send, not taken for a refusal, and
// the call was not dispatched, so it does not count for the interval.
TEST_F(CallRouterTest, ACallFailedBeforeTheDispatchCheckIsAFailedSendThatDoesNotCount) {
    RegisterMockDeviceWithPolicies();
    mock_provider->fails_before_dispatch =
        provider::ExchangeError{anolis::values::Status::Unavailable, "Provider session not healthy"};
    EXPECT_CALL(*mock_provider, call("dev1", _, "pulse", _, _)).WillOnce(Return(true));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "pulse";
    CerrCapture log;
    const auto failed = router->execute_call(req, *provider_registry);
    EXPECT_FALSE(failed.success);
    EXPECT_FALSE(failed.dispatched);
    EXPECT_EQ(failed.status_code, anolis::values::Status::Unavailable);
    EXPECT_EQ(failed.error_message, "Provider call failed: Provider session not healthy");
    EXPECT_EQ(log.count("pulse() from"), 1u) << "no call record: " << log.text();
    EXPECT_EQ(log.count(": CODE_UNAVAILABLE"), 1u) << log.text();

    mock_provider->fails_before_dispatch.reset();
    const auto sent = router->execute_call(req, *provider_registry);
    EXPECT_TRUE(sent.success) << "refused for an interval the failed call did not start: " << sent.error_message;
}

// #1117: the interval is measured when the call has its turn, not when it
// arrived. A call that arrives too soon but whose turn comes after the interval
// has passed is sent.
TEST_F(CallRouterTest, ACallWhoseTurnComesAfterTheIntervalIsSent) {
    RegisterMockDeviceWithPolicies();
    EXPECT_CALL(*mock_provider, call("dev1", _, "pulse", _, _)).Times(2).WillRepeatedly(Return(true));

    control::CallRequest req;
    req.device_handle = "sim0/dev1";
    req.function_name = "pulse";
    ASSERT_TRUE(router->execute_call(req, *provider_registry).success);

    // Arrives at once, inside the 200 ms interval, and waits 300 ms for its turn.
    mock_provider->while_waiting_for_session = [] { std::this_thread::sleep_for(std::chrono::milliseconds(300)); };
    const auto late = router->execute_call(req, *provider_registry);
    EXPECT_TRUE(late.success) << "refused for an interval that had passed by its turn: " << late.error_message;
}

TEST_F(CallRouterTest, MinIntervalExemptsSafeStateCalls) {
    RegisterMockDeviceWithPolicies();
    EXPECT_CALL(*mock_provider, call("dev1", _, "pulse", _, _)).Times(2).WillRepeatedly(Return(true));

    control::CallRequest manual;
    manual.device_handle = "sim0/dev1";
    manual.function_name = "pulse";
    ASSERT_TRUE(router->execute_call(manual, *provider_registry).success);

    control::CallRequest safe = manual;
    safe.safe_state = true;
    EXPECT_TRUE(router->execute_call(safe, *provider_registry).success);
}
