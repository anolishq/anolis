// The one value type and its one codec (kernel RFC, D3; #1098).

#include "provider/value_codec.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "events/event_types.hpp"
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
    adpp::Value declared_only;
    declared_only.set_type(adpp::VALUE_TYPE_DOUBLE);
    EXPECT_TRUE(std::holds_alternative<std::monostate>(to_value(declared_only)));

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
