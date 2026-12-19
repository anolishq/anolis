#pragma once

/**
 * @file min_rate_check.hpp
 * @brief Finds `polling.min_rates` entries that name a signal nobody samples (#981).
 *
 * Config validation compares each declared rate with `polling.interval_ms`.
 * Whether the signal exists and is polled is known only once its provider has
 * reported its devices.
 */

#include <string>
#include <vector>

#include "registry/device_registry.hpp"
#include "runtime/config.hpp"

namespace anolis {
namespace runtime {

/** @brief `polling.min_rates` entries that the discovered devices do not serve. */
struct UnsampledMinRates {
    std::vector<std::string> unsampled;               ///< one line per signal its device lacks or does not have polled
    std::vector<MinRateConfig> unregistered_devices;  ///< entries whose device is not registered
};

/** @brief Check each declared signal against the devices the providers reported. */
UnsampledMinRates find_unsampled_min_rates(const std::vector<MinRateConfig> &min_rates,
                                           const std::vector<registry::RegisteredDevice> &devices);

}  // namespace runtime
}  // namespace anolis
