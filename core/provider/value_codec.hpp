#pragma once

/**
 * @file value_codec.hpp
 * @brief Every conversion between protobuf values and the runtime's own (kernel RFC, D3).
 *
 * Nothing outside provider/ converts a value. A protobuf value can declare one
 * type and hold another; the held value wins, as value.proto requires them to
 * agree and as the router and the stop chain have always read it.
 */

#include <vector>

#include "anolis/deviceprovider/v1/call.pb.h"
#include "anolis/deviceprovider/v1/status.pb.h"
#include "anolis/deviceprovider/v1/telemetry.pb.h"
#include "anolis/deviceprovider/v1/value.pb.h"
#include "provider/provider_session.hpp"
#include "values/status.hpp"
#include "values/value.hpp"

namespace anolis {
namespace provider {

/** @brief The value a protobuf value holds; none when it holds nothing. */
values::Value to_value(const anolis::deviceprovider::v1::Value &value);

/** @brief A protobuf value declaring the type it holds; none declares Unspecified. */
anolis::deviceprovider::v1::Value to_proto_value(const values::Value &value);

values::Quality to_quality(anolis::deviceprovider::v1::SignalValue_Quality quality);
anolis::deviceprovider::v1::SignalValue_Quality to_proto_quality(values::Quality quality);

values::ValueType to_value_type(anolis::deviceprovider::v1::ValueType type);
anolis::deviceprovider::v1::ValueType to_proto_value_type(values::ValueType type);
/** @brief Converts by number, so a code the protocol does not name keeps it. */
values::Status to_status(anolis::deviceprovider::v1::Status_Code code);
/** @brief The readings in a ReadSignals reply, in its order; a timestamp only when the provider gave one. */
std::vector<Sample> to_samples(const anolis::deviceprovider::v1::ReadSignalsResponse &response);
/** @brief The values a call returned, by name; one the provider left unset holds none. */
Done to_done(const anolis::deviceprovider::v1::CallResponse &response);
anolis::deviceprovider::v1::Status_Code to_proto_status(values::Status status);

}  // namespace provider
}  // namespace anolis
