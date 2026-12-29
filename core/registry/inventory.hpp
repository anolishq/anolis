#pragma once

/**
 * @file inventory.hpp
 * @brief The published inventory: every provider's session and devices, as one
 *        immutable value (#1131).
 */

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "provider/provider_session.hpp"
#include "values/device.hpp"

namespace anolis {
namespace registry {

/**
 * @brief Immutable capability snapshot for a discovered device.
 *
 * Holds the device's description plus lookup maps keyed by signal ID and
 * function name, converted once from the provider's reply.
 *
 * The distinct name avoids the Windows `DeviceCapabilities` macro collision.
 */
struct DeviceCapabilitySet {
    values::DeviceDescription description;
    std::unordered_map<std::string, values::SignalSpec> signals_by_id;
    std::unordered_map<std::string, values::FunctionSpec> functions_by_id;
};

/**
 * @brief Registry entry for a single discovered device.
 */
struct RegisteredDevice {
    std::string provider_id;  // Configured name (e.g., "sim0")
    std::string device_id;    // Provider-local ID (e.g., "tempctl0")
    DeviceCapabilitySet capabilities;

    /** @brief Return the canonical `provider_id/device_id` handle. */
    std::string get_handle() const { return provider_id + "/" + device_id; }
};

/** @brief One provider as published. */
struct PublishedProvider {
    // Null when the provider's devices were published without a session, as
    // discovery alone does.
    std::shared_ptr<provider::Provider> session;
    // Changes each time this provider's session or devices are published, and
    // when it is withdrawn.
    std::uint64_t generation = 0;
    // Withdrawn for a restart (#1131): no call is admitted to it until it is
    // published again. Its stopped session and its devices stay, so status and
    // supervision still find them.
    bool withdrawn = false;
    // Devices it listed that could not be registered, by device id, with why.
    std::map<std::string, std::string> unregistered;
};

/**
 * @brief Every provider's session and devices, published together.
 *
 * Never changed once published: `DeviceRegistry` builds the next one and swaps
 * it in, so a reader that holds one sees a session, its devices and their
 * generation from one publish for as long as it holds it.
 */
class Inventory {
public:
    /** @brief The device with this `provider/device` handle, or null. */
    const RegisteredDevice *find_device(const std::string &handle) const {
        const auto it = by_handle_.find(handle);
        return it == by_handle_.end() ? nullptr : &devices_[it->second];
    }

    /** @brief The device with these ids, or null. */
    const RegisteredDevice *find_device(const std::string &provider_id, const std::string &device_id) const {
        return find_device(provider_id + "/" + device_id);
    }

    /** @brief Every device, in the order published. */
    const std::vector<RegisteredDevice> &devices() const { return devices_; }

    /** @brief The provider with this id, or null if nothing was published for it. */
    const PublishedProvider *find_provider(const std::string &provider_id) const {
        const auto it = providers_.find(provider_id);
        return it == providers_.end() ? nullptr : &it->second;
    }

    /** @brief Every provider anything was published for, by id. */
    const std::map<std::string, PublishedProvider> &providers() const { return providers_; }

private:
    friend class DeviceRegistry;

    std::vector<RegisteredDevice> devices_;
    std::unordered_map<std::string, size_t> by_handle_;  // "provider/device" -> index
    std::map<std::string, PublishedProvider> providers_;
};

}  // namespace registry
}  // namespace anolis
