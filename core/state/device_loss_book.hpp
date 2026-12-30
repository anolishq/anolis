#pragma once

/**
 * @file device_loss_book.hpp
 * @brief One record per device of its loss (kernel step 8, #1165).
 *
 * Until #1165 a device's loss was kept in three places, the state cache's
 * flags, a device-loss latch and a re-assert worker's queue, joined by edges
 * delivered outside the cache's lock, so two edges for a device could arrive
 * in either order (#403), and some orders lost a re-assert (#1164). The book is
 * told each input under the cache's lock, in the order the cache decides it,
 * so it keeps one sequence per device and has no stale edge to drop.
 *
 * Its rules are those three places' when every edge arrived in the order it
 * was decided:
 * - reachability: a device is unavailable from a failed read, or its provider
 *   found lost, until its next good read; a device a restart dropped during a
 *   loss keeps it, so its next good read is a return (#424);
 * - the latch: a device latches on a transport loss only (#285), and again if
 *   an outage that began answered worsens to one (#764); a return of a latched
 *   device makes its safe-state re-assert due; a re-arm releases a latched
 *   device whose newest input is not a transport loss (#765), and without
 *   automation a return releases it (#565); a device a restart drops while it
 *   is not answering is a transport loss (#801);
 * - the re-asserts: a device due already is not due twice, one whose re-assert
 *   is running is due again, and nothing is due after stop() (#427).
 * While the runtime shuts down no loss is decided and no event is said (#350).
 *
 * One rule is new (D9, #1165): a device whose re-assert is due or running
 * holds AUTO back, unless it is latched by a transport loss again, and a
 * re-arm does not release it.
 *
 * Threading: every member takes `mutex_`, a leaf. StateCache calls it under
 * its own lock; wait_due() waits on it alone.
 */

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "state/i_device_loss_latch.hpp"
#include "values/status.hpp"

namespace anolis {
namespace state {

class DeviceLossBook : public IDeviceLossLatch {
public:
    /** @brief What releases a latched device. */
    enum class Release {
        OnAuto,    // an operator's MANUAL -> AUTO, through rearm()
        OnReturn,  // its return: without automation there is no AUTO to enter (#565)
    };

    /** @brief A device's reachability, as the book keeps it. */
    struct Reach {
        bool available = true;             // DeviceState::provider_available
        bool loss_reported = false;        // a loss decided, and no return since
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

    Release release() const { return release_; }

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

    /**
     * @brief MANUAL -> AUTO: release every latched device whose newest edge is
     *        not a transport loss and whose re-assert is neither due nor running
     *        (D9), and return them, sorted. One whose re-assert is due or
     *        running stays latched until the operator enters AUTO again.
     */
    std::vector<std::string> rearm();

    /**
     * @brief The devices that hold AUTO back (D9), sorted: each whose re-assert
     *        is due or running, unless it is latched with a transport loss as its
     *        newest edge. Such a device stays latched, so the tree cannot drive
     *        it, and its re-assert runs as before.
     */
    std::vector<std::string> holding_auto_back() const;

    /** @brief Take the next device whose re-assert is due, in the order asked. */
    std::optional<std::string> take_due();

    /**
     * @brief Wait for a device whose re-assert is due, and take it.
     *
     * Empty once stop() has been called and nothing is due: those due when it
     * is called are still taken.
     */
    std::optional<std::string> wait_due();

    /** @brief The re-assert taken for this device has finished. */
    void finished(const std::string &handle);

    /** @brief Ask for no more re-asserts; those already due can still be taken. */
    void stop();

    bool is_latched(const std::string &handle) const override;
    /** @brief Latched, and its newest edge is a transport loss (#679). */
    bool is_transport_lost(const std::string &handle) const;
    /** @brief The latched devices, sorted. */
    std::vector<std::string> latched() const override;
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
    std::optional<std::string> take_due_locked();
    bool is_due(const std::string &handle) const;

    const Release release_;
    mutable std::mutex mutex_;
    std::condition_variable due_changed_;  // a re-assert came due, or stop()
    std::unordered_map<std::string, Record> records_;
    std::deque<std::string> due_;
    bool stopping_ = false;
};

/**
 * @brief The line logged when `handle`'s loss latches it (#285): a loss the
 *        host expected, such as one under an emergency stop in force with the
 *        device in its scope, names its reason and is not a fault (#483).
 */
std::string latch_engaged_line(const std::string &handle, DeviceLossBook::Release release,
                               const std::optional<std::string> &expected);

/**
 * @brief Run `book`'s due re-asserts one at a time with `reassert`, until it is
 *        stopped and nothing is due (#427).
 *
 * The host runs this on a thread of its own, which holds no provider's turn
 * when it starts a re-assert (kernel RFC, D6). A re-assert that throws is
 * logged and still finishes, so it never stays running.
 */
void run_reasserts(DeviceLossBook &book, const std::function<void(const std::string &)> &reassert);

}  // namespace state
}  // namespace anolis
