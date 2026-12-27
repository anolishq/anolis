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
#include "protocol.pb.h"
#include "provider/value_codec.hpp"

namespace anolis {
namespace registry {

namespace {

namespace adpp = anolis::deviceprovider::v1;

static_assert(static_cast<int>(FunctionCategory::Unspecified) == adpp::FunctionPolicy_Category_CATEGORY_UNSPECIFIED &&
              static_cast<int>(FunctionCategory::Read) == adpp::FunctionPolicy_Category_CATEGORY_READ &&
              static_cast<int>(FunctionCategory::Config) == adpp::FunctionPolicy_Category_CATEGORY_CONFIG &&
              static_cast<int>(FunctionCategory::Actuate) == adpp::FunctionPolicy_Category_CATEGORY_ACTUATE);

ArgSpec to_arg_spec(const adpp::ArgSpec &arg) {
    ArgSpec spec;
    spec.name = arg.name();
    spec.type = provider::to_value_type(arg.type());
    spec.unit = arg.unit();
    spec.description = arg.description();
    spec.required = arg.required();
    if (arg.has_min_double()) spec.min_double = arg.min_double();
    if (arg.has_max_double()) spec.max_double = arg.max_double();
    if (arg.has_min_int64()) spec.min_int64 = arg.min_int64();
    if (arg.has_max_int64()) spec.max_int64 = arg.max_int64();
    if (arg.has_min_uint64()) spec.min_uint64 = arg.min_uint64();
    if (arg.has_max_uint64()) spec.max_uint64 = arg.max_uint64();
    spec.allowed_values.assign(arg.allowed_values().begin(), arg.allowed_values().end());
    return spec;
}

}  // namespace

namespace {

// The first (function, arg) whose arg name repeats within that function.
// Removes each function that declares two args with one name and returns
// (function, argument) for each. Capabilities would show only the last of the
// two while a call is checked against every one (#741), so the function is
// left out. The device and its other functions are kept: a restart must not
// take a working device off a running machine (review of #885).
// The id of the first signal whose value type is unset or not one the runtime
// knows, if any (#499).
std::optional<std::string> signal_without_value_type(const anolis::deviceprovider::v1::CapabilitySet &caps) {
    for (const auto &signal : caps.signals()) {
        const auto type = signal.value_type();
        if (type == anolis::deviceprovider::v1::VALUE_TYPE_UNSPECIFIED ||
            !anolis::deviceprovider::v1::ValueType_IsValid(type)) {
            return signal.signal_id();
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

bool DeviceRegistry::discover_provider(const std::string &provider_id, anolis::provider::IProviderHandle &provider,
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
                                              anolis::provider::IProviderHandle &provider,
                                              std::vector<RegisteredDevice> &discovered_devices) {
    discovered_devices.clear();

    // Step 1: ListDevices
    std::vector<anolis::deviceprovider::v1::Device> device_list;
    if (!provider.list_devices(device_list)) {
        error_ = "ListDevices failed: " + provider.last_error();
        LOG_ERROR("[Registry] " << error_);
        return false;
    }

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
    for (const auto &device_brief : device_list) {
        const std::string &device_id = device_brief.device_id();
        if (!seen_ids.insert(device_id).second) {
            LOG_WARN("[Registry] Provider " << provider_id << " lists device " << device_id
                                            << " more than once; registering the first copy only");
            continue;
        }
        LOG_INFO("[Registry] Describing device: " << device_id);

        anolis::deviceprovider::v1::DescribeDeviceResponse describe_response;
        if (!provider.describe_device(device_id, describe_response)) {
            // Device unavailable - log warning and continue with other devices
            LOG_WARN("[Registry] Device " << device_id << " unavailable: " << provider.last_error());
            continue;  // Skip this device, don't fail entire provider
        }

        // A signal needs a value type the runtime knows: one without was
        // registered and reported to HTTP as "unknown", outside the API's
        // value types (#499). Such a device is not registered.
        if (const auto untyped = signal_without_value_type(describe_response.capabilities())) {
            LOG_ERROR("[Registry] " << provider_id << "/" << device_id << ": signal '" << *untyped
                                    << "' declares no value type the runtime knows; the device is not registered");
            continue;
        }

        // Build capabilities
        RegisteredDevice reg_device;
        reg_device.provider_id = provider_id;
        reg_device.device_id = device_id;

        build_capabilities(describe_response.device(), describe_response.capabilities(), reg_device.capabilities);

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

void DeviceRegistry::commit_provider_devices(const std::string &provider_id,
                                             std::vector<RegisteredDevice> discovered_devices, bool replace_existing) {
    std::unique_lock<std::shared_mutex> lock(mutex_);

    // Replacement commits atomically swap one provider's published inventory so
    // readers never see a half-cleared, half-rebuilt registry view.
    if (replace_existing) {
        auto new_end = std::remove_if(devices_.begin(), devices_.end(), [&provider_id](const RegisteredDevice &device) {
            return device.provider_id == provider_id;
        });
        devices_.erase(new_end, devices_.end());
    }

    // A device whose handle is already published replaces that entry, so a
    // handle is never held twice (#558).
    for (auto &device : discovered_devices) {
        const std::string handle = device.get_handle();
        auto existing = std::find_if(devices_.begin(), devices_.end(),
                                     [&handle](const RegisteredDevice &d) { return d.get_handle() == handle; });
        if (existing != devices_.end()) {
            *existing = std::move(device);
        } else {
            devices_.push_back(std::move(device));
        }
    }

    handle_to_index_.clear();
    handle_to_index_.reserve(devices_.size());
    for (size_t i = 0; i < devices_.size(); ++i) {
        handle_to_index_[devices_[i].get_handle()] = i;
    }
}

std::optional<RegisteredDevice> DeviceRegistry::get_device_copy(const std::string &provider_id,
                                                                const std::string &device_id) const {
    std::string handle = provider_id + "/" + device_id;
    return get_device_by_handle_copy(handle);
}

std::optional<RegisteredDevice> DeviceRegistry::get_device_by_handle_copy(const std::string &handle) const {
    // Shared read access - multiple threads can read concurrently
    std::shared_lock<std::shared_mutex> lock(mutex_);

    auto it = handle_to_index_.find(handle);
    if (it == handle_to_index_.end()) {
        return std::nullopt;
    }
    // Return copy under lock (safe even if registry is cleared by another thread)
    return devices_[it->second];
}

std::vector<RegisteredDevice> DeviceRegistry::get_all_devices() const {
    // Shared read access - return vector copy
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return devices_;  // Copy the vector (RegisteredDevice has implicit copy)
}

std::vector<RegisteredDevice> DeviceRegistry::get_devices_for_provider(const std::string &provider_id) const {
    // Shared read access
    std::shared_lock<std::shared_mutex> lock(mutex_);

    std::vector<RegisteredDevice> result;
    for (const auto &device : devices_) {
        if (device.provider_id == provider_id) {
            result.push_back(device);  // Copy device
        }
    }
    return result;
}

size_t DeviceRegistry::device_count() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return devices_.size();
}

std::string DeviceRegistry::last_error() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return error_;
}

void DeviceRegistry::build_capabilities(const anolis::deviceprovider::v1::Device &proto_device,
                                        const anolis::deviceprovider::v1::CapabilitySet &proto_caps,
                                        DeviceCapabilitySet &caps) {
    // The description the runtime reads, then the lookup maps used by
    // validation, control routing, and HTTP.
    caps.description.label = proto_device.label();
    caps.description.type_id = proto_device.type_id();
    caps.description.type_version = proto_device.type_version();
    caps.description.tags.insert(proto_device.tags().begin(), proto_device.tags().end());

    // Build signal lookup map
    for (const auto &signal : proto_caps.signals()) {
        SignalSpec spec;
        spec.signal_id = signal.signal_id();
        spec.label = signal.name();
        spec.unit = signal.unit();
        spec.description = signal.description();
        spec.type = provider::to_value_type(signal.value_type());
        spec.readable = true;                           // All signals readable in v0
        spec.writable = false;                          // No writable signals in v0
        spec.is_polled = (signal.poll_hint_hz() > 0);   // Polled if the provider gave a poll hint
        spec.stale_after_ms = signal.stale_after_ms();  // Provider-declared freshness bound (#220)
        spec.poll_hint_hz = signal.poll_hint_hz();

        caps.signals_by_id[spec.signal_id] = spec;
    }

    // Build function lookup map
    for (const auto &function : proto_caps.functions()) {
        FunctionSpec spec;
        spec.function_id = function.function_id();
        spec.function_name = function.name();
        spec.label = function.description();
        // Retain the actuation classification. proto3 yields CATEGORY_UNSPECIFIED
        // when policy is absent, which is the fail-closed default we want. By
        // number, so a category the protocol does not name keeps it.
        spec.category = static_cast<FunctionCategory>(static_cast<int>(function.policy().category()));
        spec.allowed_modes.assign(function.policy().allowed_modes().begin(), function.policy().allowed_modes().end());
        spec.min_interval_ms = function.policy().min_interval_ms();
        spec.requires_lease = function.policy().requires_lease();
        if (spec.category == FunctionCategory::Unspecified) {
            LOG_WARN("[Registry] " << proto_device.device_id() << "/" << spec.function_name << " untagged; actuating");
        }

        // Every ArgSpec, for validation (type, required, bounds, allowed values)
        for (const auto &arg : function.args()) {
            spec.args.push_back(to_arg_spec(arg));
        }

        caps.functions_by_id[spec.function_name] = spec;
    }
}

bool is_actuating(const FunctionSpec &spec) {
    // Fail closed: only an explicit Read is treated as non-actuating.
    return spec.category != FunctionCategory::Read;
}

}  // namespace registry
}  // namespace anolis
