#pragma once

/**
 * @file kept_per_inventory.hpp
 * @brief An answer worked out from one published inventory, kept until the
 *        next is published (#1131).
 */

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "registry/inventory.hpp"

namespace anolis {
namespace registry {

namespace check {

// Whether this build (ANOLIS_CHECK_INVENTORY) checks each kept answer against
// a fresh one, and the authority unit's answers against the router's and the
// mode manager's (#1208).
bool enabled();

// Counts a hit of this kind, compares the two descriptions, and on a
// difference calls the difference handler.
void compare(const char *kind, const std::string &kept, const std::string &fresh);

// Counts a hit of this kind and compares nothing: a comparison skipped, so
// how often that happens shows beside how often one was made (#1208).
void count(const char *kind);

// The hits counted so far of this kind, compared or not; for a test.
long hits(const char *kind);

// What a difference does. By default: log it, write a marker file under
// $ANOLIS_CHECK_INVENTORY_DIR when set, and abort. A test replaces it to see
// a difference without ending the process; it returns the one it replaced.
using DifferenceHandler = std::function<void(const char *kind, const std::string &kept, const std::string &fresh)>;
DifferenceHandler set_difference_handler(DifferenceHandler handler);

}  // namespace check

/**
 * @brief Works an answer out from the inventory it is given, and keeps it
 *        until it is given another.
 *
 * Only a publish changes what it is worked out from, so the answer is worked
 * out once per inventory instead of on each read. `compute` may read config the
 * runtime never changes, and nothing else; in a build with
 * ANOLIS_CHECK_INVENTORY, every read that finds the answer kept also works it
 * out again from the inventory given and the live config, and aborts if the two
 * differ, which a stale key or another input would show.
 */
template <typename T>
class KeptPerInventory {
public:
    using Compute = std::function<T(const Inventory &)>;
    using Describe = std::function<std::string(const T &)>;

    KeptPerInventory(const char *kind, Compute compute, Describe describe)
        : kind_(kind), compute_(std::move(compute)), describe_(std::move(describe)) {}

    /** @brief The answer for `inventory`, worked out now if not kept for it. */
    std::shared_ptr<const T> get(const std::shared_ptr<const Inventory> &inventory) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool kept = answer_ != nullptr && !source_.owner_before(inventory) && !inventory.owner_before(source_);
        if (!kept) {
            answer_ = std::make_shared<const T>(compute_(*inventory));
            source_ = inventory;
        } else if (check::enabled()) {
            check::compare(kind_, describe_(*answer_), describe_(compute_(*inventory)));
        }
        return answer_;
    }

private:
    const char *kind_;
    Compute compute_;
    Describe describe_;
    mutable std::mutex mutex_;
    // Held weakly, so a kept answer does not keep an old inventory, and the
    // sessions in it, alive. Compared by owner, which no later inventory shares.
    mutable std::weak_ptr<const Inventory> source_;
    mutable std::shared_ptr<const T> answer_;
};

}  // namespace registry
}  // namespace anolis
