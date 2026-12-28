#pragma once

/**
 * @file provider_report.hpp
 * @brief A provider's own report of its health, in the runtime's own types (#1101).
 */

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace anolis {
namespace provider {

/**
 * @brief The provider's state as it reports it.
 *
 * Numbered as the provider protocol numbers them; a number it does not name
 * is kept, and its name is empty, as the protocol's State_Name gives it.
 */
enum class ProviderState {
    Unspecified = 0,
    Ok = 1,
    Degraded = 2,
    Fault = 3,
};

/** @brief A device's state as its provider reports it, numbered as ProviderState is. */
enum class DeviceState {
    Unspecified = 0,
    Ok = 1,
    Stale = 2,
    Unreachable = 3,
    Fault = 4,
};

/** @brief The state's name as the provider protocol prints it, e.g. "STATE_OK"; empty if it has none. */
inline std::string provider_state_name(ProviderState state) {
    switch (state) {
        case ProviderState::Unspecified:
            return "STATE_UNSPECIFIED";
        case ProviderState::Ok:
            return "STATE_OK";
        case ProviderState::Degraded:
            return "STATE_DEGRADED";
        case ProviderState::Fault:
            return "STATE_FAULT";
    }
    return {};
}

/** @brief The state's name as the provider protocol prints it, e.g. "STATE_UNREACHABLE"; empty if it has none. */
inline std::string device_state_name(DeviceState state) {
    switch (state) {
        case DeviceState::Unspecified:
            return "STATE_UNSPECIFIED";
        case DeviceState::Ok:
            return "STATE_OK";
        case DeviceState::Stale:
            return "STATE_STALE";
        case DeviceState::Unreachable:
            return "STATE_UNREACHABLE";
        case DeviceState::Fault:
            return "STATE_FAULT";
    }
    return {};
}

/** @brief One device in a provider's report. */
struct DeviceReport {
    std::string device_id;
    DeviceState state = DeviceState::Unspecified;
    std::string message;
    std::map<std::string, std::string> metrics;
    /** When the provider last heard from the device, if it said; to the millisecond. */
    std::optional<int64_t> last_seen_epoch_ms;
};

/**
 * @brief What a provider reports of itself and its devices.
 *
 * The devices stay a list in the order reported, a device reported twice kept
 * twice: the health snapshot counts every entry, and a lookup by id lets the
 * last copy win.
 */
struct ProviderReport {
    ProviderState state = ProviderState::Unspecified;
    std::string message;
    std::map<std::string, std::string> metrics;
    std::vector<DeviceReport> devices;
};

}  // namespace provider
}  // namespace anolis
