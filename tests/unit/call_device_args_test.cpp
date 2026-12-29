// CallDevice's args (#806): an args port that is present but cannot be read
// is a failed call, reported and counted, never a call with no arguments; and
// literal args that are not a JSON object refuse the tree when it is built.

#include <behaviortree_cpp/blackboard.h>
#include <behaviortree_cpp/bt_factory.h>
#include <gtest/gtest.h>

#include <format>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "automation/bt_nodes.hpp"
#include "automation/bt_services.hpp"
#include "control/call_router.hpp"
#include "mocks/mock_provider_handle.hpp"
#include "registry/device_registry.hpp"
#include "registry/provider_registry.hpp"
#include "state/state_cache.hpp"

namespace {

struct Reported {
    bool success;
    std::string error;
};

// No provider is registered, so a call that reaches the router is refused
// with "Provider not found": that error is how a test sees a dispatch.
class CallDeviceArgsTest : public ::testing::Test {
protected:
    void SetUp() override { factory_.registerNodeType<anolis::automation::CallDeviceNode>("CallDevice"); }

    BT::Tree build(const std::string &args_attribute) {
        blackboard_ = BT::Blackboard::create();
        anolis::automation::BTServiceContext services;
        services.state_cache = &state_cache_;
        services.call_router = &call_router_;
        services.provider_registry = &provider_registry_;
        services.on_call_result = [this](const std::string &, const std::string &, bool success,
                                         const std::string &error) {
            reported_.push_back({success, error});
            return std::string();
        };
        blackboard_->set(anolis::automation::kBTServiceContextKey, services);
        const std::string xml =
            "<root BTCPP_format=\"4\"><BehaviorTree ID=\"Main\">"
            "<CallDevice device_handle=\"ghost0/dev1\" function_name=\"set_opt\" " +
            args_attribute + "/></BehaviorTree></root>";
        return factory_.createTreeFromText(xml, blackboard_);
    }

    BT::BehaviorTreeFactory factory_;
    BT::Blackboard::Ptr blackboard_;
    anolis::registry::DeviceRegistry registry_;
    anolis::state::StateCache state_cache_{registry_, 100};
    anolis::control::CallRouter call_router_{registry_, state_cache_};
    anolis::registry::ProviderRegistry provider_registry_{registry_};
    std::vector<Reported> reported_;
};

TEST_F(CallDeviceArgsTest, PrefixedJsonArgsReachTheRouter) {
    auto tree = build(R"(args='json:{"value":25.0}')");
    EXPECT_EQ(BT::NodeStatus::FAILURE, tree.tickOnce());
    ASSERT_EQ(1u, reported_.size());
    EXPECT_NE(reported_[0].error.find("Provider not found"), std::string::npos) << reported_[0].error;
}

TEST_F(CallDeviceArgsTest, AbsentArgsStillMeanNoArguments) {
    auto tree = build("");
    EXPECT_EQ(BT::NodeStatus::FAILURE, tree.tickOnce());
    ASSERT_EQ(1u, reported_.size());
    EXPECT_NE(reported_[0].error.find("Provider not found"), std::string::npos) << reported_[0].error;
}

TEST_F(CallDeviceArgsTest, AnEmptyLiteralStillMeansNoArguments) {
    auto tree = build(R"(args="")");
    EXPECT_EQ(BT::NodeStatus::FAILURE, tree.tickOnce());
    ASSERT_EQ(1u, reported_.size());
    EXPECT_NE(reported_[0].error.find("Provider not found"), std::string::npos) << reported_[0].error;
}

TEST_F(CallDeviceArgsTest, UnprefixedJsonRefusesTheTree) {
    EXPECT_THROW((void)build(R"(args='{"value":25.0}')"), BT::RuntimeError);
}

TEST_F(CallDeviceArgsTest, LiteralArgsThatAreNotAJsonObjectRefuseTheTree) {
    EXPECT_THROW((void)build(R"(args='json:{"value":')"), BT::RuntimeError);
    EXPECT_THROW((void)build(R"(args='json:[1,2]')"), BT::RuntimeError);
}

TEST_F(CallDeviceArgsTest, ANeverWrittenKeyIsACountedFailureNotACallWithNoArguments) {
    auto tree = build(R"(args="{never_written}")");
    EXPECT_EQ(BT::NodeStatus::FAILURE, tree.tickOnce());
    ASSERT_EQ(1u, reported_.size());
    EXPECT_FALSE(reported_[0].success);
    EXPECT_NE(reported_[0].error.find("args could not be read"), std::string::npos) << reported_[0].error;
    EXPECT_EQ(reported_[0].error.find("Provider not found"), std::string::npos) << "the call was dispatched";
}

TEST_F(CallDeviceArgsTest, AKeyWrittenUnderAnotherNameIsACountedFailure) {
    auto tree = build(R"(args="{wanted}")");
    blackboard_->set("written", std::string(R"({"value":25.0})"));
    EXPECT_EQ(BT::NodeStatus::FAILURE, tree.tickOnce());
    ASSERT_EQ(1u, reported_.size());
    EXPECT_NE(reported_[0].error.find("args could not be read"), std::string::npos) << reported_[0].error;
}

TEST_F(CallDeviceArgsTest, AnEmptyValueFromTheBlackboardIsACountedFailure) {
    // What a refused BuildArgsJson leaves in its `json` output (#941).
    auto tree = build(R"(args="{json}")");
    blackboard_->set("json", std::string());
    EXPECT_EQ(BT::NodeStatus::FAILURE, tree.tickOnce());
    ASSERT_EQ(1u, reported_.size());
    EXPECT_NE(reported_[0].error.find("args is empty"), std::string::npos) << reported_[0].error;
    EXPECT_EQ(reported_[0].error.find("Provider not found"), std::string::npos) << "the call was dispatched";
}

TEST_F(CallDeviceArgsTest, APrefixWithNothingAfterItIsACountedFailure) {
    auto tree = build(R"(args="{json}")");
    blackboard_->set("json", std::string("json:"));
    EXPECT_EQ(BT::NodeStatus::FAILURE, tree.tickOnce());
    ASSERT_EQ(1u, reported_.size());
    EXPECT_NE(reported_[0].error.find("args is empty"), std::string::npos) << reported_[0].error;
}

TEST_F(CallDeviceArgsTest, BadJsonFromTheBlackboardIsACountedFailure) {
    auto tree = build(R"(args="{args}")");
    blackboard_->set("args", std::string(R"({"value":)"));
    EXPECT_EQ(BT::NodeStatus::FAILURE, tree.tickOnce());
    ASSERT_EQ(1u, reported_.size());
    EXPECT_NE(reported_[0].error.find("JSON parse error"), std::string::npos) << reported_[0].error;
}

}  // namespace

// #805: the allowed precondition does what it says on the call it guards, the
// behaviour the refusal of a misspelt one protects.
TEST_F(CallDeviceArgsTest, ATrueSkipIfMakesNoCall) {
    auto tree = build(R"(_skipIf="true")");
    (void)tree.tickOnce();
    EXPECT_TRUE(reported_.empty());
}

TEST_F(CallDeviceArgsTest, AFalseSkipIfStillMakesTheCall) {
    auto tree = build(R"(_skipIf="false")");
    (void)tree.tickOnce();
    EXPECT_EQ(1U, reported_.size());
}

namespace {

std::string wire_text(const anolis::tests::ProtoValue &value) {
    using ProtoValue = anolis::tests::ProtoValue;
    switch (value.kind_case()) {
        case ProtoValue::kDoubleValue:
            return "double:" + std::format("{}", value.double_value());
        case ProtoValue::kInt64Value:
            return "int64:" + std::to_string(value.int64_value());
        case ProtoValue::kUint64Value:
            return "uint64:" + std::to_string(value.uint64_value());
        case ProtoValue::kBoolValue:
            return value.bool_value() ? "bool:true" : "bool:false";
        case ProtoValue::kStringValue:
            return "string:" + value.string_value();
        default:
            return "other";
    }
}

// What a CallDevice does with one args text, in one line: "refused" when the
// tree does not build, "sent" and the arguments the provider got, or the
// failure it reports. `value`, when given, is put under the key `in`.
std::string outcome_of(const std::string &attribute, const std::function<void(BT::Blackboard &)> &write = {}) {
    using anolis::values::ArgSpec;
    using anolis::values::ValueType;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry(registry);

    std::string outcome = "nothing reported";
    auto provider = std::make_shared<::testing::NiceMock<anolis::tests::MockProviderHandle>>();
    ON_CALL(*provider, is_available()).WillByDefault(::testing::Return(true));
    ON_CALL(*provider, call(::testing::_, ::testing::_, ::testing::_, ::testing::_, ::testing::_))
        .WillByDefault([&outcome](const std::string &, uint32_t, const std::string &,
                                  const anolis::tests::ValueMap &args, anolis::tests::CallResponse &) {
            outcome = "sent";
            for (const auto &[name, value] : args) {
                outcome += " " + name + "=" + wire_text(value);
            }
            return true;
        });

    anolis::registry::RegisteredDevice device;
    device.provider_id = "p0";
    device.device_id = "dev1";
    anolis::values::FunctionSpec function;
    function.function_id = 1;
    function.function_name = "set";
    for (const auto &[name, type] : std::map<std::string, ValueType>{{"d", ValueType::Double},
                                                                     {"i", ValueType::Int64},
                                                                     {"u", ValueType::Uint64},
                                                                     {"b", ValueType::Bool},
                                                                     {"s", ValueType::String},
                                                                     {"i10", ValueType::Int64},
                                                                     {"u10", ValueType::Uint64}}) {
        ArgSpec arg;
        arg.name = name;
        arg.type = type;
        if (name == "i10") {
            arg.min_int64 = -10;
            arg.max_int64 = 10;
        } else if (name == "u10") {
            arg.min_uint64 = 0;
            arg.max_uint64 = 10;
        }
        function.args.push_back(arg);
    }
    device.capabilities.functions_by_id["set"] = function;
    registry.publish_provider("p0", provider, {device});

    anolis::automation::BTServiceContext services;
    services.state_cache = &state_cache;
    services.call_router = &call_router;
    services.provider_registry = &provider_registry;
    services.on_call_result = [&outcome](const std::string &, const std::string &, bool success,
                                         const std::string &error) {
        if (!success) {
            outcome = error;
        }
        return std::string();
    };
    auto blackboard = BT::Blackboard::create();
    blackboard->set(anolis::automation::kBTServiceContextKey, services);
    BT::BehaviorTreeFactory factory;
    factory.registerNodeType<anolis::automation::CallDeviceNode>("CallDevice");
    const std::string xml = R"(<root BTCPP_format="4"><BehaviorTree ID="Main"><CallDevice device_handle="p0/dev1" )"
                            R"(function_name="set" )" +
                            attribute + "/></BehaviorTree></root>";
    BT::Tree tree;
    try {
        tree = factory.createTreeFromText(xml, blackboard);
    } catch (const BT::RuntimeError &) {
        return "refused";
    }
    if (write) {
        write(*blackboard);
    }
    (void)tree.tickOnce();
    return outcome;
}

std::string literal(const std::string &args) { return outcome_of("args='" + args + "'"); }

std::string written(const std::string &args) {
    return outcome_of("args='{in}'", [&args](BT::Blackboard &blackboard) { blackboard.set("in", args); });
}

// Whether `outcome` starts with `expected`: a JSON parse error goes on with
// text that is the JSON library's own.
void expect_forms(const std::vector<std::pair<std::string, std::string>> &forms,
                  const std::function<std::string(const std::string &)> &outcome) {
    for (const auto &[args, expected] : forms) {
        const std::string got = outcome(args);
        const bool matches =
            expected.ends_with("...") ? got.starts_with(expected.substr(0, expected.size() - 3)) : got == expected;
        EXPECT_TRUE(matches) << "args: '" << args << "'\n got: " << got << "\nwant: " << expected;
    }
}

}  // namespace

// Every form of args as text in the tree, and what the call does with it.
TEST(CallDeviceArgFormsTest, LiteralForms) {
    EXPECT_EQ("sent", outcome_of(""));
    expect_forms(
        {
            {"", "sent"},
            {"{}", "sent"},
            {"json:{}", "sent"},
            {"json: { } ", "sent"},
            {R"(json:{"d":1.5,"i":3,"b":true,"s":"x"})",
             "sent b=bool:true d=double:1.5 "
             "i=int64:3 s=string:x"},
            {R"(json: {"i":-1})", "sent i=int64:-1"},
            {R"(json:{"d":2})", "sent d=double:2"},
            {R"(json:{"d":1e2})", "sent d=double:100"},
            {R"(json:{"i":1,"i":2})", "sent i=int64:2"},
            {R"(json:{"s":""})", "sent s=string:"},
            {R"(json:{"i":1.0})", "Argument 'i': Type mismatch..."},
            {R"(json:{"x":1})", "Unknown argument: x"},
            {R"(json:{"s":null})", "Unsupported JSON type for arg 's'"},
            {R"(json:{"s":[1]})", "Unsupported JSON type for arg 's'"},
            {R"(json:{"s":{}})", "Unsupported JSON type for arg 's'"},
            {"json:", "refused"},
            {"json:null", "refused"},
            {"json:[1]", "refused"},
            {"json:json:{}", "refused"},
            {" json:{}", "refused"},
            {" {}", "refused"},
            {" ", "refused"},
            {"=", "refused"},
            {"text", "refused"},
            {R"({"i":1})", "refused"},
            {"{never_written}", "args could not be read: ..."},
            {"{=}", "args could not be read: ..."},
        },
        literal);
}

// The same for text a node finds on the blackboard, where the prefix is optional.
TEST(CallDeviceArgFormsTest, BlackboardForms) {
    expect_forms(
        {
            {"", "args is empty"},
            {"json:", "args is empty"},
            {"{}", "sent"},
            {"json:{}", "sent"},
            {" { } ", "sent"},
            {R"({"i":1})", "sent i=int64:1"},
            {R"(json:{"i":1})", "sent i=int64:1"},
            {R"({"b":null})", "Unsupported JSON type for arg 'b'"},
            {"null", "args must be a JSON object, got: null"},
            {"json:[1]", "args must be a JSON object, got: [1]"},
            {R"("x")", R"(args must be a JSON object, got: "x")"},
            {" ", "JSON parse error: ..."},
            {" json:{}", "JSON parse error: ..."},
            {"json:json:{}", "JSON parse error: ..."},
            {R"({"i":1)", "JSON parse error: ..."},
            {"{in}", "JSON parse error: ..."},
        },
        written);
    // The port's own name as the key.
    EXPECT_EQ("sent i=int64:1", outcome_of("args='{=}'", [](BT::Blackboard &blackboard) {
                  blackboard.set("args", std::string(R"({"i":1})"));
              }));
}

// A whole number arrives as it is in the tree, or the call is refused and the
// message has that number (#1183).
TEST(CallDeviceArgFormsTest, WholeNumbersAreSentUnchangedOrRefused) {
    const std::string over_int64 = " exceeds the maximum of an int64 parameter";
    const std::string not_exact = " cannot be represented exactly as a double";
    const std::vector<std::pair<std::string, std::string>> forms = {
        {R"({"i":9223372036854775807})", "sent i=int64:9223372036854775807"},
        {R"({"i":-9223372036854775808})", "sent i=int64:-9223372036854775808"},
        {R"({"i":9223372036854775808})", "Argument 'i': 9223372036854775808" + over_int64},
        {R"({"i":18446744073709551615})", "Argument 'i': 18446744073709551615" + over_int64},
        {R"({"i":18446744073709551616})", "Argument 'i': Type mismatch: expected int64, got double"},
        {R"({"i":-9223372036854775809})", "Argument 'i': Type mismatch: expected int64, got double"},

        // As an int64 these were -1 and -10, inside the declared limits.
        {R"({"i10":18446744073709551615})", "Argument 'i10': 18446744073709551615" + over_int64},
        {R"({"i10":18446744073709551606})", "Argument 'i10': 18446744073709551606" + over_int64},
        {R"({"i10":11})", "Argument 'i10': Value 11 above maximum 10"},

        {R"({"u":0})", "sent u=uint64:0"},
        {R"({"u":9223372036854775807})", "sent u=uint64:9223372036854775807"},
        {R"({"u":9223372036854775808})", "sent u=uint64:9223372036854775808"},
        {R"({"u":18446744073709551615})", "sent u=uint64:18446744073709551615"},
        {R"({"u":18446744073709551616})", "Argument 'u': Type mismatch: expected uint64, got double"},
        {R"({"u":-1})", "Argument 'u': -1 is negative but the parameter is uint64"},
        {R"({"u10":18446744073709551615})", "Argument 'u10': Value 18446744073709551615 above maximum 10"},

        {R"({"d":9007199254740992})", "sent d=double:9007199254740992"},
        {R"({"d":9007199254740993})", "Argument 'd': 9007199254740993" + not_exact},
        {R"({"d":18446744073709551615})", "Argument 'd': 18446744073709551615" + not_exact},

        {R"({"s":18446744073709551615})", "Argument 's': Type mismatch: expected string, got uint64"},
        {R"({"b":18446744073709551615})", "Argument 'b': Type mismatch: expected bool, got uint64"},
        {R"({"b":1})", "Argument 'b': Type mismatch: expected bool, got int64"},
    };
    expect_forms(forms, written);
    expect_forms(forms, [](const std::string &args) { return literal("json:" + args); });
}
