/**
 * @file provider_registry.cpp
 * @brief Reads the published sessions from the device registry's inventory.
 */

#include "provider_registry.hpp"

#include <utility>

namespace anolis {
namespace registry {

void ProviderRegistry::add_provider(const std::string &provider_id, std::shared_ptr<provider::Provider> provider) {
    devices_.publish_session(provider_id, std::move(provider));
}

bool ProviderRegistry::remove_provider(const std::string &provider_id) {
    if (!has_provider(provider_id)) {
        return false;
    }
    devices_.publish_session(provider_id, nullptr);
    return true;
}

std::shared_ptr<provider::Provider> ProviderRegistry::get_provider(const std::string &provider_id) const {
    const auto published = inventory();
    const PublishedProvider *entry = published->find_provider(provider_id);
    return entry == nullptr ? nullptr : entry->session;
}

std::unordered_map<std::string, std::shared_ptr<provider::Provider>> ProviderRegistry::get_all_providers() const {
    const auto published = inventory();
    std::unordered_map<std::string, std::shared_ptr<provider::Provider>> sessions;
    for (const auto &[id, entry] : published->providers()) {
        if (entry.session != nullptr) {
            sessions.emplace(id, entry.session);
        }
    }
    return sessions;
}

std::vector<std::string> ProviderRegistry::get_provider_ids() const {
    const auto published = inventory();
    std::vector<std::string> ids;
    for (const auto &[id, entry] : published->providers()) {
        if (entry.session != nullptr) {
            ids.push_back(id);
        }
    }
    return ids;
}

bool ProviderRegistry::has_provider(const std::string &provider_id) const {
    return get_provider(provider_id) != nullptr;
}

size_t ProviderRegistry::provider_count() const { return get_provider_ids().size(); }

void ProviderRegistry::clear() { devices_.clear_sessions(); }

}  // namespace registry
}  // namespace anolis
