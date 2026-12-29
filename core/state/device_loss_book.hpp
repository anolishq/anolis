#pragma once

/**
 * @file device_loss_book.hpp
 * @brief One record per device of its loss: what the state cache, the
 *        device-loss latch and the re-assert worker keep apart today
 *        (kernel step 8, #1165).
 *
 * Today a device's loss is kept in three places joined by edges delivered
 * outside the cache's lock, so two edges for a device can arrive in either
 * order (#403), and some orders lose a re-assert (#1164). The book is told
 * each input under the cache's lock, in the order the cache decided it, so it
 * keeps one sequence per device and has no stale edge to drop.
 *
 * Until step 8's next PR the book is in shadow: StateCache tells it every input
 * beside its own flags, and nothing but tests reads it. It does what today's
 * classes do when every edge is delivered in the order it was decided:
 * - the cache's `provider_available`, `loss_reported`, `loss_was_transport`
 *   and `unavailable_emitted`, and `departed_` for a device a restart dropped
 *   during a loss (#424);
 * - DeviceLossLatch: a device latches on a transport loss only; a return of a
 *   latched device asks for its safe state to be re-asserted; a re-arm
 *   releases a latched device whose newest edge is not a transport loss
 *   (#765), and without automation a return releases it (#565);
 * - ReissueWorker's queue: a device waiting already is not queued twice, one
 *   whose re-assert is running is queued again, and nothing is queued after
 *   stop().
 *
 * The cache decides an edge only when it has a reachability sink; the book
 * does not know whether it has one.
 *
 * Threading: every member takes `mutex_`, a leaf. StateCache calls it under
 * its own lock.
 */

#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "values/status.hpp"

namespace anolis {
namespace state {

class DeviceLossBook {
public:
    /** @brief What releases a latched device, as DeviceLossLatch::Release. */
    enum class Release {
        OnAuto,    // an operator's MANUAL -> AUTO, through rearm()
        OnReturn,  // its return: without automation there is no AUTO to enter (#565)
    };

    /** @brief What the cache keeps of a device's reachability. */
    struct Reach {
        bool available = true;             // DeviceState::provider_available
        bool loss_reported = false;        // a loss edge, and no return since
        bool loss_transport = false;       // that outage's loss was a transport loss (#764)
        bool unavailable_emitted = false;  // `available: false` went out, and no `true` since (#300)
        bool operator==(const Reach &) const = default;
    };

    /** @brief What one input changed, for the caller to act on outside the lock. */
    struct Change {
        bool unavailable = false;  // a device_availability event with `available: false`
        bool available = false;    // a device_availability event with `available: true`
        bool removed = false;      // a device_removed event (#402)
        bool engaged = false;      // the latch engaged; #483 logs its reason
        bool reassert = false;     // a re-assert was asked for
    };

    explicit DeviceLossBook(Release release = Release::OnAuto) : release_(release) {}

    DeviceLossBook(const DeviceLossBook &) = delete;
    DeviceLossBook &operator=(const DeviceLossBook &) = delete;

    /** @brief The cache's initialize(): these devices are listed, each as new. */
    void initialize(const std::vector<std::string> &handles);

    /** @brief A read of a listed device succeeded. */
    Change read_succeeded(const std::string &handle);

    /** @brief A read failed and the provider answered with `code`. */
    Change read_failed(const std::string &handle, values::Status code, bool shutting_down);

    /**
     * @brief The provider did not answer a read of this device, or was found
     *        lost: the device is unavailable, and nothing latches (#301).
     */
    Change provider_lost(const std::string &handle, bool shutting_down);

    /**
     * @brief A restart lists this device again: it keeps what it had, or what
     *        was kept when an earlier restart dropped it during a loss (#424).
     */
    void listed(const std::string &handle);

    /**
     * @brief The rest of a restart: each device of `provider_id` listed before
     *        it and not in `listed_now` is dropped. One dropped while it was
     *        not answering is a transport loss (#801).
     */
    std::vector<std::pair<std::string, Change>> drop_unlisted(const std::string &provider_id,
                                                              const std::vector<std::string> &listed_now,
                                                              bool shutting_down);

    /** @brief MANUAL -> AUTO: release every latched device whose newest edge is not a transport loss. */
    std::vector<std::string> rearm();

    /** @brief Take the next device whose re-assert is due, in the order asked. */
    std::optional<std::string> take_due();

    /** @brief The re-assert taken for this device has finished. */
    void finished(const std::string &handle);

    /** @brief Ask for no more re-asserts; those already due can still be taken. */
    void stop();

    bool is_latched(const std::string &handle) const;
    /** @brief Latched, and its newest edge is a transport loss (#679). */
    bool is_transport_lost(const std::string &handle) const;
    std::vector<std::string> latched() const;
    /** @brief The device's reachability while it is listed. */
    std::optional<Reach> reach(const std::string &handle) const;
    /** @brief The devices whose re-assert is due, in the order they will be taken. */
    std::vector<std::string> due() const;
    bool is_running(const std::string &handle) const;

private:
    struct Record {
        std::optional<Reach> listed;    // while the inventory lists the device
        std::optional<Reach> departed;  // kept after a restart dropped it during a loss
        bool latched = false;
        bool newest_transport_loss = false;
        bool running = false;
    };

    // Each takes `mutex_` held.
    void apply_loss(Record &record, bool transport, Change &change);
    void apply_return(Record &record, const std::string &handle, Change &change);
    void ask(const std::string &handle, Change &change);

    const Release release_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, Record> records_;
    std::deque<std::string> due_;
    bool stopping_ = false;
};

}  // namespace state
}  // namespace anolis
