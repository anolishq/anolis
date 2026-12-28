#pragma once

/**
 * @file device_codec.hpp
 * @brief A provider's device description, converted to the runtime's own types (#1101).
 */

#include "anolis/deviceprovider/v1/inventory.pb.h"
#include "provider/provider_lifecycle.hpp"

namespace anolis {
namespace provider {

/**
 * @brief The description, signals and functions in a DescribeDevice reply.
 *
 * Each list keeps the provider's order. A value type the protocol does not
 * name becomes Unspecified, as value_codec converts it; a function category it
 * does not name keeps its number, and fails closed to actuating.
 */
DescribedDevice to_described_device(const anolis::deviceprovider::v1::DescribeDeviceResponse &response);

}  // namespace provider
}  // namespace anolis
