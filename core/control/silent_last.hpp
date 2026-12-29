#pragma once

/**
 * @file silent_last.hpp
 * @brief The order of calls that make outputs safe when a provider does not answer (#986).
 */

#include <set>
#include <string>
#include <vector>

namespace anolis {
namespace control {

/**
 * @brief Runs `run` on each item in order, but leaves the rest of a provider's
 *        items to the end once one of them had no reply.
 *
 * A call to a provider that does not answer waits out its timeout, and its
 * session is kept for a few of them. The devices of every other provider must
 * not wait for that. The silent provider's calls are still made, in their
 * order, since it may only have been slow.
 *
 * `provider_of(item)` names the provider an item calls, or is empty for one that
 * calls none. `run(item)` returns whether its provider did not answer.
 */
template <typename Item, typename ProviderOf, typename Run>
void run_silent_last(const std::vector<Item> &items, ProviderOf provider_of, Run run) {
    std::set<std::string> silent;
    std::vector<const Item *> left;
    for (const Item &item : items) {
        const std::string provider = provider_of(item);
        if (!provider.empty() && silent.count(provider) > 0) {
            left.push_back(&item);
        } else if (run(item)) {
            silent.insert(provider);
        }
    }
    for (const Item *item : left) {
        (void)run(*item);
    }
}

/** @brief The provider part of a "<provider_id>/<device_id>" handle. */
inline std::string provider_of_handle(const std::string &handle) { return handle.substr(0, handle.find('/')); }

}  // namespace control
}  // namespace anolis
