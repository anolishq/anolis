/**
 * @file device_registry.cpp
 * @brief Discovery and publication logic for the runtime device registry.
 *
 * Discovery is intentionally split into an inspection phase that talks to the
 * provider without holding the registry lock and a commit phase that swaps the
 * resulting snapshot into the published inventory.
 */

#include "device_registry.hpp"

#include <algorithm>
#include <iostream>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "logging/logger.hpp"

namespace anolis {
namespace registry {

namespace {

// The first (function, arg) whose arg name repeats within that function.
// Removes each function that declares two args with one name and returns
// (function, argument) for each. Capabilities would show only the last of the
// two while a call is checked against every one (#741), so the function is
// left out. The device and its other functions are kept: a restart must not
// take a working device off a running machine (review of #885).
// The id of the first signal whose value type is unset or not one the runtime
// knows, if any (#499).
std::optional<std::string> signal_without_value_type(const std::vector<SignalSpec> &signals) {
    // A type the protocol does not name converts to Unspecified too.
    for (const auto &signal : signals) {
        if (signal.type == values::ValueType::Unspecified) {
            return signal.signal_id;
        }
    }
    return std::nullopt;
}

std::vector<std::pair<std::string, std::string>> remove_functions_with_duplicate_args(DeviceCapabilitySet &caps) {
    std::vector<std::pair<std::string, std::string>> removed;
    for (auto it = caps.functions_by_id.begin(); it != caps.functions_by_id.end();) {
        std::unordered_set<std::string> seen;
        const std::string *duplicate = nullptr;
        for (const auto &arg : it->second.args) {
            if (!seen.insert(arg.name).second) {
                duplicate = &arg.name;
                break;
            }
        }
        if (duplicate != nullptr) {
            removed.emplace_back(it->second.function_name, *duplicate);
            it = caps.functions_by_id.erase(it);
        } else {
            ++it;
        }
    }
    return removed;
}

}  // namespace

bool DeviceRegistry::discover_provider(const std::string &provider_id, anolis::provider::ProviderLifecycle &provider,
                                       bool replace_existing) {
    LOG_INFO("[Registry] Discovering provider: " << provider_id);

    std::vector<RegisteredDevice> new_devices;
    if (!inspect_provider_devices(provider_id, provider, new_devices)) {
        return false;
    }

    commit_provider_devices(provider_id, std::move(new_devices), replace_existing);
    return true;
}

bool DeviceRegistry::inspect_provider_devices(const std::string &provider_id,
                                              anolis::provider::ProviderLifecycle &provider,
                                              std::vector<RegisteredDevice> &discovered_devices,
                                              std::map<std::string, std::string> *unregistered) {
    discovered_devices.clear();
    const auto skipped = [unregistered](const std::string &device_id, std::string why) {
        if (unregistered != nullptr) {
            unregistered->emplace(device_id, std::move(why));
        }
    };

    // Step 1: ListDevices
    auto listed = provider.list_devices();
    if (!listed) {
        error_ = "ListDevices failed: " + listed.error().message;
        LOG_ERROR("[Registry] " << error_);
        return false;
    }
    const std::vector<std::string> &device_list = listed.value();

    LOG_INFO("[Registry] Found " << device_list.size() << " devices");

    // A provider that answers and lists nothing is up with no devices, not a
    // failed discovery: bread started on an unpowered bus reports its expected
    // devices missing and lists none (anolishq/anolis#461). The runtime runs
    // with it AVAILABLE and devices that join later come in through a restart.
    if (device_list.empty()) {
        LOG_WARN("[Registry] Provider " << provider_id << " lists no devices; it is up with none registered");
        return true;
    }

    // Build devices outside lock (discovery is network I/O)
    discovered_devices.reserve(device_list.size());
    // Handles are unique (#558): a device_id listed twice keeps its first copy.
    std::unordered_set<std::string> seen_ids;

    // The registry only publishes devices that survive both ListDevices and an
    // individual DescribeDevice/capability parsing round-trip.
    for (const auto &device_id : device_list) {
        if (!seen_ids.insert(device_id).second) {
            LOG_WARN("[Registry] Provider " << provider_id << " lists device " << device_id
                                            << " more than once; registering the first copy only");
            continue;
        }
        LOG_INFO("[Registry] Describing device: " << device_id);

        auto described = provider.describe_device(device_id);
        if (!described) {
            // Device unavailable - log warning and continue with other devices
            LOG_WARN("[Registry] Device " << device_id << " unavailable: " << described.error().message);
            skipped(device_id, "DescribeDevice failed: " + described.error().message);
            continue;  // Skip this device, don't fail entire provider
        }

        // A signal needs a value type the runtime knows: one without was
        // registered and reported to HTTP as "unknown", outside the API's
        // value types (#499). Such a device is not registered.
        if (const auto untyped = signal_without_value_type(described.value().signals)) {
            LOG_ERROR("[Registry] " << provider_id << "/" << device_id << ": signal '" << *untyped
                                    << "' declares no value type the runtime knows; the device is not registered");
            skipped(device_id, "signal '" + *untyped + "' declares no value type the runtime knows");
            continue;
        }

        // Build capabilities
        RegisteredDevice reg_device;
        reg_device.provider_id = provider_id;
        reg_device.device_id = device_id;

        build_capabilities(device_id, described.value(), reg_device.capabilities);

        // Two args with one name: that function is left out (#741), the device
        // is kept.
        for (const auto &[function, argument] : remove_functions_with_duplicate_args(reg_device.capabilities)) {
            LOG_ERROR("[Registry] " << provider_id << "/" << device_id << ": function '" << function
                                    << "' declares more than one argument named '" << argument
                                    << "'; it is left out, and calls to it are refused as an unknown function");
        }

        // Log BEFORE the move
        std::string handle = reg_device.get_handle();
        for (const auto &[name, spec] : reg_device.capabilities.functions_by_id) {
            if (spec.requires_lease) {
                LOG_WARN("[Registry] " << handle << "/" << name
                                       << " declares requires_lease; protocol v1 leases are not implemented, so it is "
                                          "called without one");
            }
        }
        LOG_INFO("[Registry] Registered: " << handle << " (" << reg_device.capabilities.signals_by_id.size()
                                           << " signals, " << reg_device.capabilities.functions_by_id.size()
                                           << " functions)");

        discovered_devices.push_back(std::move(reg_device));
    }

    // Listed devices of which none could be registered leave the provider up
    // with none, like a partial registration leaves it up with some
    // (anolishq/anolis#461).
    if (discovered_devices.empty()) {
        LOG_WARN("[Registry] No devices could be registered from provider " << provider_id << " (" << device_list.size()
                                                                            << " listed); it is up with none");
        return true;
    }

    // Log summary
    LOG_INFO("[Registry] Provider " << provider_id << " registered " << discovered_devices.size() << "/"
                                    << device_list.size() << " devices");

    return true;
}

namespace {

// Re-index after the device list changed.
void reindex(const std::vector<RegisteredDevice> &devices, std::unordered_map<std::string, size_t> &by_handle) {
    by_handle.clear();
    by_handle.reserve(devices.size());
    for (size_t i = 0; i < devices.size(); ++i) {
        by_handle[devices[i].get_handle()] = i;
    }
}

}  // namespace

template <typename Change>
void DeviceRegistry::publish(Change &&change) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    auto next = std::make_shared<Inventory>(*current_);
    change(*next);
    current_ = std::move(next);
}

void DeviceRegistry::commit_provider_devices(const std::string &provider_id,
                                             std::vector<RegisteredDevice> discovered_devices, bool replace_existing) {
    publish([&](Inventory &next) {
        auto &devices = next.devices_;
        // A replacement swaps one provider's published devices whole, so a
        // reader never sees them half cleared, half rebuilt.
        if (replace_existing) {
            devices.erase(std::remove_if(devices.begin(), devices.end(),
                                         [&provider_id](const RegisteredDevice &device) {
                                             return device.provider_id == provider_id;
                                         }),
                          devices.end());
        }

        // A device whose handle is already published replaces that entry, so a
        // handle is never held twice (#558).
        for (auto &device : discovered_devices) {
            const std::string handle = device.get_handle();
            auto existing = std::find_if(devices.begin(), devices.end(),
                                         [&handle](const RegisteredDevice &d) { return d.get_handle() == handle; });
            if (existing != devices.end()) {
                *existing = std::move(device);
            } else {
                devices.push_back(std::move(device));
            }
        }
        reindex(devices, next.by_handle_);
        ++next.providers_[provider_id].generation;
    });
}

void DeviceRegistry::publish_provider(const std::string &provider_id, std::shared_ptr<provider::Provider> session,
                                      std::vector<RegisteredDevice> discovered_devices,
                                      std::map<std::string, std::string> unregistered) {
    publish([&](Inventory &next) {
        auto &devices = next.devices_;
        devices.erase(std::remove_if(
                          devices.begin(), devices.end(),
                          [&provider_id](const RegisteredDevice &device) { return device.provider_id == provider_id; }),
                      devices.end());
        for (auto &device : discovered_devices) {
            devices.push_back(std::move(device));
        }
        reindex(devices, next.by_handle_);
        auto &published = next.providers_[provider_id];
        published.session = std::move(session);
        published.unregistered = std::move(unregistered);
        published.withdrawn = false;
        ++published.generation;
    });
}

void DeviceRegistry::withdraw_provider(const std::string &provider_id) {
    publish([&](Inventory &next) {
        auto &published = next.providers_[provider_id];
        published.withdrawn = true;
        ++published.generation;
    });
}

void DeviceRegistry::publish_session(const std::string &provider_id, std::shared_ptr<provider::Provider> session) {
    publish([&](Inventory &next) {
        auto &published = next.providers_[provider_id];
        published.session = std::move(session);
        ++published.generation;
    });
}

void DeviceRegistry::clear_sessions() {
    publish([](Inventory &next) {
        for (auto &[id, published] : next.providers_) {
            (void)id;
            if (published.session != nullptr) {
                published.session = nullptr;
                ++published.generation;
            }
        }
    });
}

std::shared_ptr<const Inventory> DeviceRegistry::inventory() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return current_;
}

std::optional<RegisteredDevice> DeviceRegistry::get_device_copy(const std::string &provider_id,
                                                                const std::string &device_id) const {
    return get_device_by_handle_copy(provider_id + "/" + device_id);
}

std::optional<RegisteredDevice> DeviceRegistry::get_device_by_handle_copy(const std::string &handle) const {
    const auto published = inventory();
    const RegisteredDevice *device = published->find_device(handle);
    if (device == nullptr) {
        return std::nullopt;
    }
    return *device;
}

std::vector<RegisteredDevice> DeviceRegistry::get_all_devices() const { return inventory()->devices(); }

std::vector<RegisteredDevice> DeviceRegistry::get_devices_for_provider(const std::string &provider_id) const {
    const auto published = inventory();
    std::vector<RegisteredDevice> result;
    for (const auto &device : published->devices()) {
        if (device.provider_id == provider_id) {
            result.push_back(device);
        }
    }
    return result;
}

size_t DeviceRegistry::device_count() const { return inventory()->devices().size(); }

std::string DeviceRegistry::last_error() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return error_;
}

void DeviceRegistry::build_capabilities(const std::string &device_id, const provider::DescribedDevice &described,
                                        DeviceCapabilitySet &caps) {
    // The description the runtime reads, then the lookup maps used by
    // validation, control routing, and HTTP. A later entry with an id already
    // seen replaces the earlier one.
    caps.description = described.description;
    for (const auto &spec : described.signals) {
        caps.signals_by_id[spec.signal_id] = spec;
    }
    for (const auto &spec : described.functions) {
        if (spec.category == FunctionCategory::Unspecified) {
            LOG_WARN("[Registry] " << device_id << "/" << spec.function_name << " untagged; actuating");
        }
        caps.functions_by_id[spec.function_name] = spec;
    }
}

}  // namespace registry
}  // namespace anolis
