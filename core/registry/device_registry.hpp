#pragma once

/**
 * @file device_registry.hpp
 * @brief Live device inventory and immutable capability snapshots.
 */

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "provider/provider_lifecycle.hpp"
#include "registry/inventory.hpp"
#include "values/device.hpp"
#include "values/value.hpp"

namespace anolis {
namespace registry {

// Moved to values/ so provider/ can return them (#1101); the registry keeps
// their names.
using values::ArgSpec;
using values::DeviceDescription;
using values::FunctionCategory;
using values::FunctionSpec;
using values::is_actuating;
using values::SignalSpec;

/**
 * @brief Live inventory of discovered devices and their immutable capabilities.
 *
 * DeviceRegistry separates discovery from publication. Provider I/O happens in
 * `inspect_provider_devices()`, which builds a temporary provider-local
 * inventory without mutating the published registry. The caller can then make a
 * single exclusive update via `commit_provider_devices()`.
 *
 * Threading:
 * What is published is one immutable `Inventory` (#1131), swapped whole under
 * the lock: `inventory()` hands it out, and a reader that keeps it sees one
 * publish however long it keeps it. The copying lookups below read it too.
 *
 * Invariants:
 * Device handles are globally unique by `provider_id/device_id`.
 * Capability snapshots are treated as immutable after commit.
 */
class DeviceRegistry {
public:
    DeviceRegistry() = default;

    /**
     * @brief Discover a provider's devices without publishing them.
     *
     * Performs `ListDevices` followed by `DescribeDevice` for each device and
     * builds a temporary inventory in `discovered_devices`.
     *
     * Error handling:
     * Devices that fail `DescribeDevice` or capability parsing are skipped.
     * A provider that lists no devices, or none of whose listed devices can
     * be registered, succeeds with an empty inventory (anolishq/anolis#461).
     * Returns false only if `ListDevices` fails.
     *
     * @param provider_id Configured provider identifier
     * @param provider Connected provider handle used for discovery RPCs
     * @param discovered_devices Output vector populated with discovered devices
     * @param unregistered If given, gets each listed device that is skipped, by device id, with why
     * @return false only when `ListDevices` fails
     */
    bool inspect_provider_devices(const std::string &provider_id, anolis::provider::ProviderLifecycle &provider,
                                  std::vector<RegisteredDevice> &discovered_devices,
                                  std::map<std::string, std::string> *unregistered = nullptr);

    /**
     * @brief Publish a previously discovered provider inventory.
     *
     * When `replace_existing` is true, all existing devices for the provider
     * are removed before the new inventory is installed and reindexed. When it
     * is false, a device whose handle is already published replaces that
     * entry, so no handle is ever held twice.
     *
     * @param provider_id Configured provider identifier
     * @param discovered_devices Provider-local inventory to publish
     * @param replace_existing Whether to replace existing devices for the same provider
     */
    void commit_provider_devices(const std::string &provider_id, std::vector<RegisteredDevice> discovered_devices,
                                 bool replace_existing = false);

    /**
     * @brief Discover a provider and immediately publish the resulting inventory.
     *
     * This is a convenience wrapper around `inspect_provider_devices()` plus
     * `commit_provider_devices()`.
     *
     * @param provider_id Configured provider identifier
     * @param provider Connected provider handle used for discovery RPCs
     * @param replace_existing Whether to replace the provider's existing published devices
     * @return the result of `inspect_provider_devices()`
     */
    bool discover_provider(const std::string &provider_id, anolis::provider::ProviderLifecycle &provider,
                           bool replace_existing = false);

    /**
     * @brief Publish a provider's session and its devices together, in place
     *        of whatever was published for it.
     *
     * One swap, so no reader sees the new devices with the old session or the
     * reverse (#1131).
     */
    void publish_provider(const std::string &provider_id, std::shared_ptr<provider::Provider> session,
                          std::vector<RegisteredDevice> discovered_devices,
                          std::map<std::string, std::string> unregistered = {});

    /**
     * @brief Withdraw a provider before it is restarted, keeping its session
     *        and devices (#1131).
     *
     * A new generation, so a call checked against the provider before this is
     * refused once its turn comes. The caller holds the provider's turn.
     */
    void withdraw_provider(const std::string &provider_id);

    /**
     * @brief Publish a session for a provider, keeping its devices.
     *
     * Null publishes the provider without one.
     */
    void publish_session(const std::string &provider_id, std::shared_ptr<provider::Provider> session);

    /** @brief Publish every provider without its session, keeping the devices. */
    void clear_sessions();

    /** @brief What is published now. Never null. */
    std::shared_ptr<const Inventory> inventory() const;

    /**
     * @brief Look up a device by provider ID and device ID.
     *
     * Returns a copy so callers remain insulated from later registry mutation.
     */
    std::optional<RegisteredDevice> get_device_copy(const std::string &provider_id, const std::string &device_id) const;

    /**
     * @brief Look up a device by its canonical `provider/device` handle.
     *
     * Returns a copy so callers can safely use the result after later registry
     * mutation or provider restart.
     */
    std::optional<RegisteredDevice> get_device_by_handle_copy(const std::string &handle) const;

    /** @brief Get a snapshot copy of all published devices. */
    std::vector<RegisteredDevice> get_all_devices() const;

    /** @brief Get a snapshot copy of all published devices for one provider. */
    std::vector<RegisteredDevice> get_devices_for_provider(const std::string &provider_id) const;

    /** @brief Get the current published device count. */
    size_t device_count() const;

    /**
     * @brief Get the most recent discovery or capability-build error string.
     *
     * This is primarily intended for diagnostics after a failed discovery
     * attempt.
     */
    std::string last_error() const;

private:
    // The next inventory: a copy of the current one, changed by `change`, then
    // published under the lock.
    template <typename Change>
    void publish(Change &&change);

    std::shared_ptr<const Inventory> current_ = std::make_shared<const Inventory>();

    std::string error_;

    // Guards current_ and error_. Writers hold it exclusively across building
    // the next inventory, so two publishes cannot lose each other's change.
    mutable std::shared_mutex mutex_;

    // Helper: build capability maps from a described device. It cannot fail and
    // touches no member state, so the lock-free inspect phase calls it without
    // mutex_ (#553).
    void build_capabilities(const std::string &device_id, const provider::DescribedDevice &described,
                            DeviceCapabilitySet &caps);
};

}  // namespace registry
}  // namespace anolis
