#pragma once

/**
 * @file provider_registry.hpp
 * @brief The published providers' sessions, as the runtime's callers ask for them.
 */

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "provider/provider_session.hpp"
#include "registry/device_registry.hpp"
#include "registry/inventory.hpp"

namespace anolis {
namespace registry {

/**
 * @brief The sessions in a `DeviceRegistry`'s published inventory.
 *
 * Holds nothing of its own: a session is published with its provider's devices
 * in one `Inventory` (#1131), and this reads it from there. A provider whose
 * devices were published without a session is not listed here.
 *
 * Ownership:
 * Readers receive copied `std::shared_ptr` instances, so an in-flight user can
 * finish safely even if the provider is published again or cleared later.
 */
class ProviderRegistry {
public:
    explicit ProviderRegistry(DeviceRegistry &devices) : devices_(devices) {}

    ProviderRegistry(const ProviderRegistry &) = delete;
    ProviderRegistry &operator=(const ProviderRegistry &) = delete;
    ProviderRegistry(ProviderRegistry &&) = delete;
    ProviderRegistry &operator=(ProviderRegistry &&) = delete;

    /**
     * @brief Publish a provider's session, keeping its devices.
     *
     * A session handed out earlier stays valid until its last holder releases it.
     *
     * @param provider Shared pointer to provider handle (must not be null)
     */
    void add_provider(const std::string &provider_id, std::shared_ptr<provider::Provider> provider);

    /**
     * @brief Publish the provider without its session.
     *
     * @return true if it had one
     */
    bool remove_provider(const std::string &provider_id);

    /** @brief The provider's session, or null if none is published. */
    std::shared_ptr<provider::Provider> get_provider(const std::string &provider_id) const;

    /** @brief Every published session, by provider id, from one inventory. */
    std::unordered_map<std::string, std::shared_ptr<provider::Provider>> get_all_providers() const;

    /** @brief The ids of the providers with a published session. */
    std::vector<std::string> get_provider_ids() const;

    /** @brief Whether the provider has a published session. */
    bool has_provider(const std::string &provider_id) const;

    /** @brief How many providers have a published session. */
    size_t provider_count() const;

    /** @brief Publish every provider without its session, at shutdown. */
    void clear();

    /** @brief The inventory the sessions are read from. Never null. */
    std::shared_ptr<const Inventory> inventory() const { return devices_.inventory(); }

private:
    DeviceRegistry &devices_;
};

}  // namespace registry
}  // namespace anolis
