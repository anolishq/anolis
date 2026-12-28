// The one value type and its one codec (kernel RFC, D3; #1098).

#include "provider/value_codec.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <vector>

#include "events/event_types.hpp"
#include "provider/device_codec.hpp"
#include "provider/health_codec.hpp"
#include "values/parameter_types.hpp"
#include "values/status.hpp"
#include "values/value.hpp"

namespace adpp = anolis::deviceprovider::v1;
using anolis::provider::to_proto_quality;
using anolis::provider::to_proto_status;
using anolis::provider::to_proto_value;
using anolis::provider::to_proto_value_type;
using anolis::provider::to_quality;
using anolis::provider::to_status;
using anolis::provider::to_value;
using anolis::provider::to_value_type;
namespace values = anolis::values;
namespace events = anolis::events;

namespace {
// A quality no enum value names is the point of these two (#526).
// NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
const auto kUnnamedWireQuality = static_cast<adpp::SignalValue_Quality>(99);
// NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
const auto kUnnamedQuality = static_cast<values::Quality>(99);
// A status code no enum value names, likewise.
// NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
const auto kUnnamedWireStatus = static_cast<adpp::Status_Code>(99);
}  // namespace

TEST(ValueCodecTest, EveryValueTypeRoundTripsAndDeclaresWhatItHolds) {
    const std::vector<std::pair<values::Value, adpp::ValueType>> cases = {
        {values::Value{2.5}, adpp::VALUE_TYPE_DOUBLE},
        {values::Value{int64_t{-7}}, adpp::VALUE_TYPE_INT64},
        {values::Value{uint64_t{std::numeric_limits<uint64_t>::max()}}, adpp::VALUE_TYPE_UINT64},
        {values::Value{true}, adpp::VALUE_TYPE_BOOL},
        {values::Value{std::string("on")}, adpp::VALUE_TYPE_STRING},
        {values::Value{values::BytesValue{std::string("\xFF\x00", 2)}}, adpp::VALUE_TYPE_BYTES},
    };
    for (const auto &[value, declared] : cases) {
        const adpp::Value wire = to_proto_value(value);
        EXPECT_EQ(wire.type(), declared);
        EXPECT_EQ(to_value(wire), value);
        EXPECT_EQ(to_value_type(wire.type()), values::type_of(value));
    }
}

// The held value wins over the declared type (D3): a provider declaring int64
// and holding 2.5 reads as 2.5.
TEST(ValueCodecTest, TheHeldValueWinsOverTheDeclaredType) {
    adpp::Value wire;
    wire.set_type(adpp::VALUE_TYPE_INT64);
    wire.set_double_value(2.5);
    EXPECT_EQ(to_value(wire), values::Value{2.5});
}

TEST(ValueCodecTest, AValueHoldingNothingIsNoneBothWays) {
    for (int raw = 0; raw <= 6; ++raw) {
        adpp::Value declared_only;
        declared_only.set_type(static_cast<adpp::ValueType>(raw));
        EXPECT_TRUE(std::holds_alternative<std::monostate>(to_value(declared_only))) << raw;
    }

    const adpp::Value wire = to_proto_value(values::Value{std::monostate{}});
    EXPECT_EQ(wire.type(), adpp::VALUE_TYPE_UNSPECIFIED);
    EXPECT_EQ(wire.kind_case(), adpp::Value::KIND_NOT_SET);
}

TEST(ValueCodecTest, EveryValueTypeConvertsBothWays) {
    for (int raw = 0; raw <= 6; ++raw) {
        const auto type = static_cast<adpp::ValueType>(raw);
        EXPECT_EQ(to_proto_value_type(to_value_type(type)), type) << raw;
        EXPECT_EQ(static_cast<int>(to_value_type(type)), raw);
    }
    EXPECT_STREQ(values::value_type_name(values::ValueType::Unspecified), "unknown");
}

TEST(ValueCodecTest, QualitiesKeepTheirNumberAndName) {
    const std::vector<std::pair<adpp::SignalValue_Quality, std::string>> named = {
        {adpp::SignalValue_Quality_QUALITY_UNSPECIFIED, "QUALITY_UNSPECIFIED"},
        {adpp::SignalValue_Quality_QUALITY_OK, "QUALITY_OK"},
        {adpp::SignalValue_Quality_QUALITY_STALE, "QUALITY_STALE"},
        {adpp::SignalValue_Quality_QUALITY_FAULT, "QUALITY_FAULT"},
        {adpp::SignalValue_Quality_QUALITY_UNKNOWN, "QUALITY_UNKNOWN"},
    };
    for (const auto &[wire, name] : named) {
        EXPECT_EQ(values::quality_name(to_quality(wire)), name);
        EXPECT_EQ(adpp::SignalValue_Quality_Name(wire), name);
        EXPECT_EQ(to_proto_quality(to_quality(wire)), wire);
    }
    // A number the protocol does not name keeps it, and prints it (#526).
    EXPECT_EQ(values::quality_name(to_quality(kUnnamedWireQuality)), "99");
    EXPECT_EQ(to_proto_quality(to_quality(kUnnamedWireQuality)), kUnnamedWireQuality);
}

TEST(ValueCodecTest, TheApiReportsFourQualities) {
    EXPECT_EQ(events::to_event_quality(values::Quality::Ok), events::Quality::OK);
    EXPECT_EQ(events::to_event_quality(values::Quality::Stale), events::Quality::STALE);
    EXPECT_EQ(events::to_event_quality(values::Quality::Fault), events::Quality::FAULT);
    EXPECT_EQ(events::to_event_quality(values::Quality::Unspecified), events::Quality::UNAVAILABLE);
    EXPECT_EQ(events::to_event_quality(values::Quality::Unknown), events::Quality::UNAVAILABLE);
    EXPECT_EQ(events::to_event_quality(kUnnamedQuality), events::Quality::UNAVAILABLE);
}

// A device's quality folds worse() over its signals from Ok, so an unspecified
// signal never makes it worse than Ok (#524), as the protobuf order did.
TEST(ValueCodecTest, TheWorstPickFollowsTheProtocolOrder) {
    using Q = values::Quality;
    EXPECT_EQ(values::worse(Q::Ok, Q::Unspecified), Q::Ok);
    EXPECT_EQ(values::worse(Q::Ok, Q::Stale), Q::Stale);
    EXPECT_EQ(values::worse(Q::Stale, Q::Fault), Q::Fault);
    EXPECT_EQ(values::worse(Q::Fault, Q::Unknown), Q::Unknown);
    EXPECT_EQ(values::worse(Q::Unknown, kUnnamedQuality), kUnnamedQuality);
    EXPECT_EQ(values::worse(Q::Fault, Q::Stale), Q::Fault);
}

TEST(ValueCodecTest, ChangeDetectionComparesDoublesBitwise) {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    EXPECT_FALSE(values::value_changed(values::Value{nan}, values::Value{nan}));
    EXPECT_TRUE(values::value_changed(values::Value{0.0}, values::Value{-0.0}));
    EXPECT_FALSE(values::value_changed(values::Value{1.5}, values::Value{1.5}));
    EXPECT_TRUE(values::value_changed(values::Value{1.5}, values::Value{int64_t{1}}));
    EXPECT_FALSE(values::value_changed(values::Value{std::string("a")}, values::Value{std::string("a")}));
    // A reading with no value is always a change, as one of no declared type was.
    EXPECT_TRUE(values::value_changed(values::Value{std::monostate{}}, values::Value{std::monostate{}}));
}

TEST(ValueCodecTest, AParameterIsAValueOfTheSameAlternative) {
    using anolis::automation::parameter_to_value;
    using anolis::automation::ParameterValue;
    EXPECT_EQ(parameter_to_value(ParameterValue{2.5}), values::Value{2.5});
    EXPECT_EQ(parameter_to_value(ParameterValue{int64_t{3}}), values::Value{int64_t{3}});
    EXPECT_EQ(parameter_to_value(ParameterValue{true}), values::Value{true});
    EXPECT_EQ(parameter_to_value(ParameterValue{std::string("x")}), values::Value{std::string("x")});
}

// Every status code keeps its number and its protocol name both ways; one the
// protocol does not name keeps its number, and its name is empty, as
// Status_Code_Name gives it (#1098).
TEST(ValueCodecTest, EveryStatusCodeKeepsItsNumberAndName) {
    int named = 0;
    for (int raw = 0; raw <= adpp::Status_Code_Code_MAX; ++raw) {
        if (!adpp::Status_Code_IsValid(raw)) {
            continue;
        }
        ++named;
        const auto wire = static_cast<adpp::Status_Code>(raw);
        EXPECT_EQ(static_cast<int>(to_status(wire)), raw);
        EXPECT_EQ(to_proto_status(to_status(wire)), wire);
        EXPECT_EQ(values::status_name(to_status(wire)), adpp::Status_Code_Name(wire)) << raw;
    }
    EXPECT_EQ(named, 12);
    EXPECT_EQ(to_status(adpp::Status_Code_CODE_UNAVAILABLE), values::Status::Unavailable);
    EXPECT_EQ(to_status(adpp::Status_Code_CODE_DEADLINE_EXCEEDED), values::Status::DeadlineExceeded);

    EXPECT_EQ(static_cast<int>(to_status(kUnnamedWireStatus)), 99);
    EXPECT_EQ(to_proto_status(to_status(kUnnamedWireStatus)), kUnnamedWireStatus);
    EXPECT_EQ(values::status_name(to_status(kUnnamedWireStatus)), adpp::Status_Code_Name(kUnnamedWireStatus));
    EXPECT_EQ(values::status_name(to_status(kUnnamedWireStatus)), "");
}

// The description keeps the provider's order, a duplicate id included: the
// registry's rules run on these lists (#1101).
TEST(DeviceCodecTest, TheDescriptionKeepsTheProvidersOrder) {
    adpp::DescribeDeviceResponse response;
    response.mutable_device()->set_label("Pump");
    for (const char *id : {"flow", "pressure", "flow", "level"}) {
        auto *signal = response.mutable_capabilities()->add_signals();
        signal->set_signal_id(id);
        signal->set_value_type(adpp::VALUE_TYPE_DOUBLE);
    }
    // A value type the protocol does not name is the point of this one.
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
    response.mutable_capabilities()->mutable_signals(1)->set_value_type(static_cast<adpp::ValueType>(42));
    for (const char *name : {"stop", "run"}) {
        auto *function = response.mutable_capabilities()->add_functions();
        function->set_name(name);
        for (const char *arg : {"b", "a"}) {
            function->add_args()->set_name(arg);
        }
    }

    const auto described = anolis::provider::to_described_device(response);

    EXPECT_EQ(described.description.label, "Pump");
    ASSERT_EQ(described.signals.size(), 4u);
    EXPECT_EQ(described.signals[0].signal_id, "flow");
    EXPECT_EQ(described.signals[1].signal_id, "pressure");
    EXPECT_EQ(described.signals[2].signal_id, "flow");
    EXPECT_EQ(described.signals[3].signal_id, "level");
    EXPECT_EQ(described.signals[0].type, values::ValueType::Double);
    EXPECT_EQ(described.signals[1].type, values::ValueType::Unspecified);
    ASSERT_EQ(described.functions.size(), 2u);
    EXPECT_EQ(described.functions[0].function_name, "stop");
    EXPECT_EQ(described.functions[1].function_name, "run");
    ASSERT_EQ(described.functions[1].args.size(), 2u);
    EXPECT_EQ(described.functions[1].args[0].name, "b");
    EXPECT_EQ(described.functions[1].args[1].name, "a");
}

// Every field of the description, a signal and a function converts (#1101).
TEST(DeviceCodecTest, EveryFieldConverts) {
    adpp::DescribeDeviceResponse response;
    auto *device = response.mutable_device();
    device->set_label("Heater");
    device->set_type_id("sim.heater");
    device->set_type_version("3");
    (*device->mutable_tags())["zone"] = "a";
    auto *signal = response.mutable_capabilities()->add_signals();
    signal->set_signal_id("temp");
    signal->set_name("Temperature");
    signal->set_unit("C");
    signal->set_description("Block temperature");
    signal->set_value_type(adpp::VALUE_TYPE_DOUBLE);
    signal->set_poll_hint_hz(2.5);
    signal->set_stale_after_ms(1500);
    auto *unhinted = response.mutable_capabilities()->add_signals();
    unhinted->set_signal_id("setpoint");
    unhinted->set_value_type(adpp::VALUE_TYPE_INT64);
    auto *function = response.mutable_capabilities()->add_functions();
    function->set_function_id(7);
    function->set_name("set_duty");
    function->set_description("Set the duty cycle");
    function->mutable_policy()->set_category(adpp::FunctionPolicy_Category_CATEGORY_ACTUATE);
    function->mutable_policy()->add_allowed_modes("MANUAL");
    function->mutable_policy()->add_allowed_modes("AUTO");
    function->mutable_policy()->set_min_interval_ms(250);
    function->mutable_policy()->set_requires_lease(true);
    auto *arg = function->add_args();
    arg->set_name("duty");
    arg->set_type(adpp::VALUE_TYPE_UINT64);
    arg->set_required(true);
    arg->set_max_uint64(100);

    const auto described = anolis::provider::to_described_device(response);

    EXPECT_EQ(described.description.label, "Heater");
    EXPECT_EQ(described.description.type_id, "sim.heater");
    EXPECT_EQ(described.description.type_version, "3");
    EXPECT_EQ(described.description.tags, (std::map<std::string, std::string>{{"zone", "a"}}));
    ASSERT_EQ(described.signals.size(), 2u);
    const auto &temp = described.signals[0];
    EXPECT_EQ(temp.signal_id, "temp");
    EXPECT_EQ(temp.label, "Temperature");
    EXPECT_EQ(temp.unit, "C");
    EXPECT_EQ(temp.description, "Block temperature");
    EXPECT_EQ(temp.type, values::ValueType::Double);
    EXPECT_DOUBLE_EQ(temp.poll_hint_hz, 2.5);
    EXPECT_TRUE(temp.is_polled);
    EXPECT_EQ(temp.stale_after_ms, 1500u);
    EXPECT_TRUE(temp.readable);
    EXPECT_FALSE(temp.writable);
    EXPECT_FALSE(described.signals[1].is_polled);
    EXPECT_DOUBLE_EQ(described.signals[1].poll_hint_hz, 0.0);
    ASSERT_EQ(described.functions.size(), 1u);
    const auto &set = described.functions[0];
    EXPECT_EQ(set.function_id, 7u);
    EXPECT_EQ(set.function_name, "set_duty");
    EXPECT_EQ(set.label, "Set the duty cycle");
    EXPECT_EQ(set.category, values::FunctionCategory::Actuate);
    EXPECT_EQ(set.allowed_modes, (std::vector<std::string>{"MANUAL", "AUTO"}));
    EXPECT_EQ(set.min_interval_ms, 250u);
    EXPECT_TRUE(set.requires_lease);
    ASSERT_EQ(set.args.size(), 1u);
    EXPECT_EQ(set.args[0].name, "duty");
    EXPECT_EQ(set.args[0].type, values::ValueType::Uint64);
    EXPECT_TRUE(set.args[0].required);
    EXPECT_EQ(set.args[0].max_uint64, 100u);
    EXPECT_FALSE(set.args[0].min_uint64.has_value());
}

// Both state enums convert by number and print as the protocol's State_Name,
// an unnamed state included (#1101).
TEST(HealthCodecTest, StatesKeepTheirNumberAndName) {
    for (int raw = 0; raw <= 9; ++raw) {
        adpp::GetHealthResponse response;
        // Numbers past the named ones are the point of this test.
        // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
        response.mutable_provider()->set_state(static_cast<adpp::ProviderHealth::State>(raw));
        auto *device = response.add_devices();
        // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
        device->set_state(static_cast<adpp::DeviceHealth::State>(raw));

        const auto report = anolis::provider::to_provider_report(response);

        EXPECT_EQ(static_cast<int>(report.state), raw);
        EXPECT_EQ(anolis::provider::provider_state_name(report.state),
                  adpp::ProviderHealth::State_Name(response.provider().state()))
            << raw;
        ASSERT_EQ(report.devices.size(), 1u);
        EXPECT_EQ(static_cast<int>(report.devices[0].state), raw);
        EXPECT_EQ(anolis::provider::device_state_name(report.devices[0].state),
                  adpp::DeviceHealth::State_Name(device->state()))
            << raw;
    }
    EXPECT_EQ(anolis::provider::device_state_name(anolis::provider::DeviceState::Unreachable), "STATE_UNREACHABLE");
    EXPECT_EQ(anolis::provider::provider_state_name(anolis::provider::ProviderState::Degraded), "STATE_DEGRADED");
}

// The report keeps every field, the devices in order with a duplicate kept,
// and last-seen to the millisecond as the health snapshot computed it (#1101).
TEST(HealthCodecTest, EveryFieldConverts) {
    adpp::GetHealthResponse response;
    response.mutable_provider()->set_state(adpp::ProviderHealth::STATE_DEGRADED);
    response.mutable_provider()->set_message("bus slow");
    (*response.mutable_provider()->mutable_metrics())["queue_depth"] = "4";
    auto *seen = response.add_devices();
    seen->set_device_id("pump0");
    seen->set_state(adpp::DeviceHealth::STATE_STALE);
    seen->set_message("late");
    (*seen->mutable_metrics())["watchdog_armed"] = "true";
    seen->mutable_last_seen()->set_seconds(1700000000);
    seen->mutable_last_seen()->set_nanos(987654321);
    auto *unseen = response.add_devices();
    unseen->set_device_id("valve0");
    unseen->set_state(adpp::DeviceHealth::STATE_UNREACHABLE);
    response.add_devices()->set_device_id("pump0");

    const auto report = anolis::provider::to_provider_report(response);

    EXPECT_EQ(report.state, anolis::provider::ProviderState::Degraded);
    EXPECT_EQ(report.message, "bus slow");
    EXPECT_EQ(report.metrics, (std::map<std::string, std::string>{{"queue_depth", "4"}}));
    ASSERT_EQ(report.devices.size(), 3u);
    EXPECT_EQ(report.devices[0].device_id, "pump0");
    EXPECT_EQ(report.devices[0].state, anolis::provider::DeviceState::Stale);
    EXPECT_EQ(report.devices[0].message, "late");
    EXPECT_EQ(report.devices[0].metrics, (std::map<std::string, std::string>{{"watchdog_armed", "true"}}));
    EXPECT_EQ(report.devices[0].last_seen_epoch_ms, int64_t{1700000000987});
    EXPECT_EQ(report.devices[1].device_id, "valve0");
    EXPECT_EQ(report.devices[1].state, anolis::provider::DeviceState::Unreachable);
    EXPECT_FALSE(report.devices[1].last_seen_epoch_ms.has_value());
    EXPECT_EQ(report.devices[2].device_id, "pump0");
}

// A reading keeps its value, quality and the provider's timestamp, and has no
// timestamp when the provider gave none: the state cache stamps those itself
// (#1101).
TEST(ValueCodecTest, SamplesKeepTheProvidersTimestampOnlyWhenGiven) {
    adpp::ReadSignalsResponse response;
    auto *stamped = response.add_values();
    stamped->set_signal_id("temp");
    stamped->mutable_value()->set_type(adpp::VALUE_TYPE_DOUBLE);
    stamped->mutable_value()->set_double_value(21.5);
    stamped->set_quality(adpp::SignalValue_Quality_QUALITY_OK);
    stamped->mutable_timestamp()->set_seconds(1700000000);
    stamped->mutable_timestamp()->set_nanos(250000000);
    auto *unstamped = response.add_values();
    unstamped->set_signal_id("count");
    unstamped->mutable_value()->set_type(adpp::VALUE_TYPE_INT64);
    unstamped->mutable_value()->set_int64_value(3);
    unstamped->set_quality(adpp::SignalValue_Quality_QUALITY_STALE);

    const auto samples = anolis::provider::to_samples(response);

    ASSERT_EQ(samples.size(), 2u);
    EXPECT_EQ(samples[0].signal_id, "temp");
    EXPECT_EQ(samples[0].value, values::Value{21.5});
    EXPECT_EQ(samples[0].quality, values::Quality::Ok);
    ASSERT_TRUE(samples[0].timestamp.has_value());
    EXPECT_EQ(std::chrono::duration_cast<std::chrono::milliseconds>(samples[0].timestamp->time_since_epoch()).count(),
              int64_t{1700000000250});
    EXPECT_EQ(samples[1].signal_id, "count");
    EXPECT_EQ(samples[1].value, values::Value{int64_t{3}});
    EXPECT_EQ(samples[1].quality, values::Quality::Stale);
    EXPECT_FALSE(samples[1].timestamp.has_value());
}
