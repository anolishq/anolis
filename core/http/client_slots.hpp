#pragma once

/**
 * @file client_slots.hpp
 * @brief A fixed number of places, taken and given back from any thread.
 */

#include <atomic>
#include <memory>

namespace anolis {
namespace http {

/**
 * @brief Counts the clients that hold a place, and never lets in more than its limit
 *
 * Checking the count and raising it are one step, so clients that arrive
 * together cannot all pass the check before any is counted (#581). It must
 * outlive the places it hands out.
 */
class ClientSlots {
public:
    explicit ClientSlots(int limit) : limit_(limit) {}

    /// A place, given back when its last copy goes, or null when all are taken.
    std::shared_ptr<const void> try_take() {
        int taken = taken_.load();
        do {
            if (taken >= limit_) {
                return nullptr;
            }
        } while (!taken_.compare_exchange_weak(taken, taken + 1));
        return {this, [this](const void *) { taken_.fetch_sub(1); }};
    }

    int limit() const { return limit_; }

private:
    const int limit_;
    std::atomic<int> taken_{0};
};

}  // namespace http
}  // namespace anolis
