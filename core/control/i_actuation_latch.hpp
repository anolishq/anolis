#pragma once

/**
 * @file i_actuation_latch.hpp
 * @brief Minimal read-only view of the e-stop actuation latch.
 *
 * CallRouter consults this to refuse actuating calls while the latch is
 * engaged. Kept as a narrow interface so `anolis_control` does not depend on
 * the full SafeStateController (which itself depends on CallRouter).
 */

#include <cstdint>

namespace anolis {
namespace control {

/**
 * @brief How the stop stood when something was asked for or decided.
 *
 * The rule (#1196): what a client or the behaviour tree asked for before a stop,
 * or while its latch held, and that still waits when the stop is cleared, does
 * not act after the clear. The clear says that the machine may be operated
 * again, not that an earlier command still counts. Only what makes outputs safe
 * still acts.
 *
 * Whoever asks takes a mark (IActuationLatch::mark) as early as it can: the HTTP
 * server as a request arrives, the tree as a tick starts, the CallRouter as a
 * call enters it, if it has none. Whoever acts asks is_stale() just before:
 * the CallRouter once a call has its provider's turn, a mode change toward
 * actuation as it starts and commits, a clear, and a parameter write.
 */
struct StopMark {
    std::uint64_t stops = 0;  ///< Stops counted so far.
    bool latched = false;     ///< Whether the latch held.
};

class IActuationLatch {
public:
    virtual ~IActuationLatch() = default;

    /** @brief True while a software e-stop is latched (actuation blocked). */
    virtual bool is_engaged() const = 0;

    /**
     * @brief How many stops have engaged or held the latch so far, cleared ones
     *        and those that found it engaged included.
     *
     * Goes up only once the latch is engaged. So a caller that reads the count
     * first, then finds the latch free, sees another count after any stop it
     * did not see engaged (#1196).
     */
    virtual std::uint64_t stops() const { return 0; }

    /** @brief How the stop stands now. */
    StopMark mark() const {
        const auto counted = stops();  // before the latch: see stops()
        return {counted, is_engaged()};
    }

    /**
     * @brief Whether what `mark` was taken for no longer acts: another stop has
     *        come since, or the one that held then has been cleared.
     *
     * False while the latch still holds as it did, which is for the latch to refuse.
     */
    bool is_stale(const StopMark &mark) const {
        // The latch first. A stop that comes and is cleared between the two
        // looks is then in the count; the other way round it is in neither.
        const bool cleared = mark.latched && !is_engaged();
        return cleared || stops() != mark.stops;
    }

    /**
     * @brief True while the e-stop's own FAULT entry may run `-> FAULT` hooks.
     *
     * CallRouter lets a request marked `fault_entry_hook` through the engaged
     * latch only while this holds. It holds only on the thread running the
     * e-stop's FAULT entry, and only when the ladder planned no rung (#251).
     */
    virtual bool admits_fault_entry_hooks() const { return false; }
};

}  // namespace control
}  // namespace anolis
