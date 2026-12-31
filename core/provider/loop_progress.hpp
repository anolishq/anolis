#pragma once

/**
 * @file loop_progress.hpp
 * @brief Whether one of the runtime's loops is still turning, for the heartbeat (#987).
 *
 * Controller-loss RFC, "Feeding": a provider gets a heartbeat only while the
 * main loop turns and, in AUTO, the tick loop does. The tick loop calls
 * providers itself, so a tick inside an exchange still makes progress for as
 * long as that exchange may take, and one that waits for a provider's turn for
 * as long as the heartbeat timeout, or one exchange there if that is longer.
 */

#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <thread>

namespace anolis {
namespace provider {

class LoopProgress {
public:
    using Clock = std::chrono::steady_clock;

    /** @brief The loop runs on this thread: its waits and exchanges count from now on. */
    void watch_this_thread();
    /** @brief The loop has ended. */
    void unwatch();

    /** @brief The loop has turned. */
    void turned(Clock::time_point now = Clock::now());

    /** @brief Whether this is the loop's own thread. */
    bool on_loop_thread() const { return thread_.load(std::memory_order_acquire) == std::this_thread::get_id(); }

    // Told by the provider's turn, on the loop's thread only.
    /** @brief It waits for a turn whose exchanges may each take `limit`. */
    void waits_for_turn(std::chrono::milliseconds limit, Clock::time_point now = Clock::now());
    /** @brief An exchange that may take `limit` begins. */
    void exchange_begins(std::chrono::milliseconds limit, Clock::time_point now = Clock::now());
    void exchange_ends(Clock::time_point now = Clock::now());

    /**
     * @brief How long the loop has been stalled at `now`, or nothing while it makes progress.
     *
     * Outside an exchange it may go `progress_timeout` without turning. It may
     * wait `turn_wait` for a provider's turn, or as long as one exchange there
     * may take if that is longer, and be in an exchange for the time it has.
     */
    std::optional<std::chrono::milliseconds> stalled_for(Clock::time_point now,
                                                         std::chrono::milliseconds progress_timeout,
                                                         std::chrono::milliseconds turn_wait) const;

    /** @brief The longest time between two turns so far. */
    std::chrono::milliseconds longest_interval() const;

private:
    enum class Doing { Turning, Waiting, Exchanging };

    std::atomic<std::thread::id> thread_{};
    mutable std::mutex mutex_;
    Doing doing_ = Doing::Turning;
    Clock::time_point since_ = Clock::now();  // when what it is doing began, or it last turned
    std::chrono::milliseconds exchange_limit_{0};
    std::optional<Clock::time_point> last_turn_;
    std::chrono::milliseconds longest_interval_{0};
};

}  // namespace provider
}  // namespace anolis
