// What an automation definition names, checked against the devices the
// providers reported (#824): which uses are taken from a loaded tree, what each
// is judged to be, and what is reported as not checked.

#include "automation/definition_check.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "automation/bt_runtime.hpp"
#include "control/call_router.hpp"
#include "control/mode_manager.hpp"
#include "registry/device_registry.hpp"
#include "registry/provider_registry.hpp"
#include "state/state_cache.hpp"

namespace {

namespace fs = std::filesystem;
using anolis::automation::check_definition;
using anolis::automation::DeclaredUse;
using anolis::automation::DefinitionCheck;
using anolis::automation::MissingReport;
using anolis::automation::MissingReports;
using anolis::automation::UseCounts;

// p0 lists dev1, with set(value: double 0..10, required; count: int64 -10..10), stop(),
// the signal temp and the signal altitude, which has no poll hint.
class DefinitionCheckTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        dir_ = fs::path(::testing::TempDir()) / ("anolis-824-" + std::to_string(nonce));
        fs::create_directories(dir_);
        publish();
        missing_["p0"] = MissingReport{generation(), {}, ""};
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    void publish(const std::vector<std::string> &stop_modes = {},
                 const std::map<std::string, std::string> &unregistered = {}) {
        anolis::registry::RegisteredDevice device;
        device.provider_id = "p0";
        device.device_id = "dev1";
        anolis::values::FunctionSpec set;
        set.function_id = 1;
        set.function_name = "set";
        anolis::values::ArgSpec value;
        value.name = "value";
        value.type = anolis::values::ValueType::Double;
        value.required = true;
        value.min_double = 0.0;
        value.max_double = 10.0;
        set.args.push_back(value);
        anolis::values::ArgSpec count;
        count.name = "count";
        count.type = anolis::values::ValueType::Int64;
        count.min_int64 = -10;
        count.max_int64 = 10;
        set.args.push_back(count);
        anolis::values::FunctionSpec stop;
        stop.function_id = 2;
        stop.function_name = "stop";
        stop.allowed_modes = stop_modes;
        device.capabilities.functions_by_id = {{"set", set}, {"stop", stop}};
        for (const std::string id : {"temp", "altitude"}) {
            auto &signal = device.capabilities.signals_by_id[id];
            signal.signal_id = id;
            signal.is_polled = id == "temp";
        }
        registry_.publish_provider("p0", nullptr, {device}, unregistered);
    }

    std::uint64_t generation() const { return registry_.inventory()->find_provider("p0")->generation; }

    std::vector<DeclaredUse> uses_of_file(const std::string &xml) {
        const auto path = dir_ / "main.xml";
        std::ofstream(path) << xml;
        anolis::automation::BTRuntime runtime(state_cache_, call_router_, provider_registry_, mode_manager_, nullptr);
        const auto outcome = runtime.load(anolis::automation::AutomationDefinitionRef{path.string()});
        EXPECT_TRUE(outcome.ok) << outcome.error;
        return runtime.declared_uses();
    }

    // `nodes` in the main tree, with `more` beside it.
    DefinitionCheck check(const std::string &nodes, const std::string &more = "") {
        return check_definition(
            *registry_.inventory(), call_router_,
            uses_of_file(R"(<root BTCPP_format="4" main_tree_to_execute="Main">)" + more +
                         R"(<BehaviorTree ID="Main"><Sequence>)" + nodes + "</Sequence></BehaviorTree></root>"),
            missing_);
    }

    fs::path dir_;
    anolis::registry::DeviceRegistry registry_;
    anolis::state::StateCache state_cache_{registry_, 100};
    anolis::control::CallRouter call_router_{registry_, state_cache_};
    anolis::registry::ProviderRegistry provider_registry_{registry_};
    anolis::automation::ModeManager mode_manager_{anolis::automation::RuntimeMode::MANUAL};
    MissingReports missing_;
};

std::string text(const UseCounts &counts) {
    return std::to_string(counts.calls) + " calls, " + std::to_string(counts.call_arguments) + " args, " +
           std::to_string(counts.signals) + " signals";
}

// Each finding as "cause device function signal: message".
std::vector<std::string> lines(const DefinitionCheck &check) {
    std::vector<std::string> out;
    for (const auto &finding : check.findings) {
        out.push_back(std::string(to_string(finding.cause)) + " " + finding.device_handle + " " +
                      finding.function.value_or("-") + " " + finding.signal_id.value_or("-") + ": " + finding.message);
    }
    return out;
}

using Lines = std::vector<std::string>;

TEST_F(DefinitionCheckTest, NamesTheMachineHasGiveNoFinding) {
    const auto result = check(R"(
        <CheckQuality device_handle="p0/dev1" signal_id="temp"/>
        <ReadSignal device_handle="p0/dev1" signal_id="temp" value="{t}"/>
        <CallDevice device_handle="p0/dev1" function_name="set" args='json:{"value":2}'/>
        <CallDevice device_handle="p0/dev1" function_name="stop"/>)");
    EXPECT_EQ(Lines{}, lines(result));
    EXPECT_EQ("2 calls, 2 args, 2 signals", text(result.checked));
    EXPECT_EQ("0 calls, 0 args, 0 signals", text(result.not_checked));
    EXPECT_TRUE(result.unchecked.empty());
}

TEST_F(DefinitionCheckTest, EachNameTheMachineLacksIsFound) {
    const auto result = check(R"(
        <CheckQuality device_handle="p0/dev1" signal_id="tmep"/>
        <ReadSignal device_handle="p0/dev2" signal_id="temp" value="{t}"/>
        <CallDevice device_handle="p0/dev1" function_name="sett" args='json:{"value":2}'/>
        <CallDevice device_handle="p0/dev1" function_name="" args='json:{"value":2}'/>
        <CallDevice device_handle="p0/dev3" function_name="stop"/>)");
    EXPECT_EQ((Lines{
                  "unknown_signal p0/dev1 - tmep: Signal not found: tmep on device p0/dev1",
                  "unknown_function p0/dev1  -: Function not found: (no name given) on device p0/dev1",
                  "unknown_function p0/dev1 sett -: Function not found: sett on device p0/dev1",
                  "unknown_device p0/dev2 - temp: p0 lists no device 'dev2'",
                  "unknown_device p0/dev3 stop -: p0 lists no device 'dev3'",
              }),
              lines(result));
    EXPECT_EQ("3 calls, 0 args, 2 signals", text(result.checked));
    EXPECT_EQ("0 calls, 3 args, 0 signals", text(result.not_checked)) << "nothing to check these arguments against";
}

// #1173: the signal is there, but the runtime does not ask for it.
TEST_F(DefinitionCheckTest, ASignalThatIsNotPolledIsFound) {
    const std::string message = "p0/dev1/altitude is not polled: its provider gives it no poll_hint_hz";
    const Lines expected{"signal_not_polled p0/dev1 - altitude: " + message};
    const std::string read = R"(<ReadSignal device_handle="p0/dev1" signal_id="altitude" value="{a}"/>)";
    const std::string quality = R"(<CheckQuality device_handle="p0/dev1" signal_id="altitude"/>)";
    EXPECT_EQ(expected, lines(check(read)));
    EXPECT_EQ(expected, lines(check(quality)));
    const auto both = check(read + quality);
    EXPECT_EQ(expected, lines(both));
    ASSERT_EQ(1U, both.findings.size());
    EXPECT_EQ(2U, both.findings[0].where.size());
    EXPECT_EQ("0 calls, 0 args, 2 signals", text(both.checked));
}

TEST_F(DefinitionCheckTest, LiteralArgumentsAreValidated) {
    const auto found = [&](const std::string &args) {
        const auto result = check(R"(<CallDevice device_handle="p0/dev1" function_name="set" )" + args + "/>");
        EXPECT_EQ("1 calls, 1 args, 0 signals", text(result.checked)) << args;
        return lines(result);
    };
    const std::string at = "invalid_arguments p0/dev1 set -: ";
    // No args, an empty one and {} all send no arguments.
    for (const std::string none : {"", R"(args="")", R"(args="{}")", R"(args="json:{}")"}) {
        EXPECT_EQ(Lines{at + "Missing required argument: value"}, found(none)) << none;
    }
    EXPECT_EQ(Lines{at + "Unknown argument: x"}, found(R"(args='json:{"value":1,"x":1}')"));
    EXPECT_EQ(Lines{at + "Unsupported JSON type for arg 'value'"}, found(R"(args='json:{"value":null}')"));
    ASSERT_EQ(1U, found(R"(args='json:{"value":"2"}')").size());
    EXPECT_NE(std::string::npos, found(R"(args='json:{"value":"2"}')")[0].find("Type mismatch"));
    ASSERT_EQ(1U, found(R"(args='json:{"value":11}')").size());
    EXPECT_NE(std::string::npos, found(R"(args='json:{"value":11}')")[0].find("Argument 'value'"));
    EXPECT_EQ(Lines{}, found(R"(args='json:{"value":10}')"));
    // Judged as the number in the tree, as at the call, not as -1 (#1183).
    EXPECT_EQ(Lines{at + "Argument 'count': 18446744073709551615 exceeds the maximum of an int64 parameter"},
              found(R"(args='json:{"value":1,"count":18446744073709551615}')"));
    EXPECT_EQ(Lines{at + "Argument 'value': 18446744073709551615 cannot be represented exactly as a double"},
              found(R"(args='json:{"value":18446744073709551615}')"));
}

// With `args` from the blackboard, "Missing required argument" would be false.
TEST_F(DefinitionCheckTest, WhatTheBlackboardGivesIsNotChecked) {
    const auto result = check(R"(
        <CallDevice device_handle="p0/dev1" function_name="set" args="{a}"/>
        <CallDevice device_handle="p0/dev1" function_name="set" args="{=}"/>
        <CallDevice device_handle="{d}" function_name="nope"/>
        <CallDevice device_handle="p0/dev1" function_name="{f}" args='json:{"value":99}'/>
        <ReadSignal device_handle="p0/dev1" signal_id="=" value="{t}"/>
        <ReadSignal device_handle="p0/dev1" signal_id=" {s} " value="{t}"/>)");
    EXPECT_EQ(Lines{}, lines(result));
    EXPECT_EQ("2 calls, 0 args, 0 signals", text(result.checked));
    EXPECT_EQ("2 calls, 4 args, 2 signals", text(result.not_checked));
    EXPECT_EQ((Lines{"the arguments of p0/dev1/set", "(device set while running)/nope",
                     "the arguments of (device set while running)/nope", "p0/dev1/(function set while running)",
                     "the arguments of p0/dev1/(function set while running)", "p0/dev1/(signal set while running)"}),
              result.unchecked);
}

// The device is still looked up when only the function comes from the blackboard.
TEST_F(DefinitionCheckTest, AMissingDeviceIsFoundWithoutItsFunction) {
    const auto result = check(R"(<CallDevice device_handle="p0/dev2" function_name="{f}"/>)");
    EXPECT_EQ(Lines{"unknown_device p0/dev2 - -: p0 lists no device 'dev2'"}, lines(result));
    EXPECT_EQ("1 calls, 0 args, 0 signals", text(result.checked));
}

// A port left out names nothing, so there is nothing to find.
TEST_F(DefinitionCheckTest, APortLeftOutIsNotChecked) {
    const auto result = check(R"(<CallDevice device_handle="p0/dev1"/><ReadSignal signal_id="temp" value="{t}"/>)");
    EXPECT_EQ(Lines{}, lines(result));
    EXPECT_EQ("1 calls, 1 args, 1 signals", text(result.not_checked));
    EXPECT_EQ((Lines{"p0/dev1/(no function given)", "the arguments of p0/dev1/(no function given)",
                     "(no device given)/temp"}),
              result.unchecked);
}

// The router refuses such a call at every tick, whatever its arguments.
TEST_F(DefinitionCheckTest, AFunctionNotAllowedInAutoIsFound) {
    const std::string node = R"(<CallDevice device_handle="p0/dev1" function_name="stop" args="{a}"/>)";
    publish({"MANUAL", "idle"});
    const auto result = check(node);
    EXPECT_EQ(
        Lines{"not_allowed_in_auto p0/dev1 stop -: stop is allowed only in MANUAL, idle; automation runs in AUTO"},
        lines(result));
    EXPECT_EQ("1 calls, 0 args, 0 signals", text(result.checked));
    publish({"MANUAL", "auto"});
    EXPECT_EQ(Lines{}, lines(check(node))) << "in any case, as the router reads it";
}

// A listed device the runtime could not register is a fault of the machine, not
// a wrong name. Its provider's word that it is unreachable comes first, as for hooks.
TEST_F(DefinitionCheckTest, AListedDeviceThatIsNotRegisteredIsUnverified) {
    const std::string node = R"(<CallDevice device_handle="p0/dev2" function_name="stop"/>)";
    publish({}, {{"dev2", "DescribeDevice failed: bus error"}});
    const Lines expected{
        "device_unverified p0/dev2 stop -: p0 lists device 'dev2', but it could not be registered: "
        "DescribeDevice failed: bus error"};
    EXPECT_EQ(expected, lines(check(node))) << "with no health read";
    missing_["p0"] = MissingReport{generation(), {}, ""};
    const auto result = check(node);
    EXPECT_EQ(expected, lines(result));
    EXPECT_EQ("1 calls, 1 args, 0 signals", text(result.not_checked));
    missing_["p0"].absent["p0/dev2"] = "no answer";
    EXPECT_EQ(Lines{"device_absent p0/dev2 stop -: p0 reports device 'dev2' missing: no answer"}, lines(check(node)));
}

TEST_F(DefinitionCheckTest, SubTreesAreCheckedWhereTheyAreUsed) {
    const std::string inner = R"(<BehaviorTree ID="Inner"><Sequence>
            <CallDevice device_handle="{pump}" function_name="set" args="{a}"/>
            <CallDevice device_handle="p0/dev1" function_name="nope"/>
        </Sequence></BehaviorTree>
        <BehaviorTree ID="Unused"><CallDevice device_handle="p0/gone" function_name="nope"/></BehaviorTree>)";
    const auto result = check(R"(<SubTree ID="Inner" pump="p0/ghost"/><SubTree ID="Inner" pump="p0/dev1"/>)", inner);
    // The literal on a SubTree port is not followed, and Unused never runs.
    EXPECT_EQ(Lines{"unknown_function p0/dev1 nope -: Function not found: nope on device p0/dev1"}, lines(result));
    ASSERT_EQ(1U, result.findings.size());
    EXPECT_EQ(2U, result.findings[0].where.size()) << "one finding, from both uses of Inner";
    EXPECT_EQ("2 calls, 0 args, 0 signals", text(result.checked));
    EXPECT_EQ("2 calls, 4 args, 0 signals", text(result.not_checked));
}

TEST_F(DefinitionCheckTest, AnIncludedFileIsChecked) {
    std::ofstream(dir_ / "inner.xml") << R"(<root BTCPP_format="4"><BehaviorTree ID="Inner">
        <CallDevice device_handle="p0/dev1" function_name="nope"/></BehaviorTree></root>)";
    EXPECT_EQ(1U, check(R"(<SubTree ID="Inner"/>)", R"(<include path="inner.xml"/>)").findings.size());
}

// Whether a branch runs cannot be known; the name is missing either way.
TEST_F(DefinitionCheckTest, ABranchThatNeverRunsIsCheckedToo) {
    EXPECT_EQ(1U,
              check(R"(<CallDevice device_handle="p0/dev1" function_name="nope" _skipIf="true"/>)").findings.size());
    EXPECT_EQ(1U, check(R"(<Fallback><AlwaysSuccess/>
        <CallDevice device_handle="p0/dev1" function_name="nope"/></Fallback>)")
                      .findings.size());
}

// #465, #995: a missing device is judged by what its provider's health said.
TEST_F(DefinitionCheckTest, AMissingDeviceIsJudgedByItsProvidersHealth) {
    const std::string node = R"(<CallDevice device_handle="p0/dev2" function_name="stop"/>)";
    missing_["p0"].absent["p0/dev2"] = "no answer at 0x20";
    auto result = check(node);
    EXPECT_EQ(Lines{"device_absent p0/dev2 stop -: p0 reports device 'dev2' missing: no answer at 0x20"},
              lines(result));
    EXPECT_EQ("0 calls, 0 args, 0 signals", text(result.checked));
    EXPECT_EQ("1 calls, 1 args, 0 signals", text(result.not_checked)) << "its functions are not known";

    missing_["p0"] = MissingReport{generation(), {}, "get_health failed"};
    EXPECT_EQ(Lines{"device_unverified p0/dev2 stop -: p0 lists no device 'dev2', and its health could not be read "
                    "(get_health failed), so whether it is missing or misspelt is unknown"},
              lines(check(node)));

    missing_.clear();
    const Lines not_read{
        "device_unverified p0/dev2 stop -: p0 lists no device 'dev2', and its health has not been "
        "read since a restart began, so whether it is missing or misspelt is unknown"};
    EXPECT_EQ(not_read, lines(check(node)));
}

// Health read under one generation says nothing of the next.
TEST_F(DefinitionCheckTest, AReportFromBeforeAWithdrawOrAPublishIsNotUsed) {
    const std::string node = R"(<CallDevice device_handle="p0/dev2" function_name="stop"/>)";
    missing_["p0"].absent["p0/dev2"] = "no answer";
    ASSERT_EQ("device_absent", std::string(to_string(check(node).findings.at(0).cause)));
    registry_.withdraw_provider("p0");
    EXPECT_EQ("device_unverified", std::string(to_string(check(node).findings.at(0).cause)));
    missing_["p0"].generation = generation();
    ASSERT_EQ("device_absent", std::string(to_string(check(node).findings.at(0).cause)));
    publish();
    EXPECT_EQ("device_unverified", std::string(to_string(check(node).findings.at(0).cause)));
}

}  // namespace
