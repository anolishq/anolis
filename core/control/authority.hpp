#pragma once

/**
 * @file authority.hpp
 * @brief What can withdraw permission, who is asking, and the pure functions
 *        that judge a call and a mode transition against them (kernel RFC D4;
 *        step 9 of #1009, #1208).
 *
 * Builds without protobuf: it includes values/ and the control headers that
 * include nothing of the runtime. Nothing here reads a clock, a lock or a
 * global; each function gives the same answer for the same values.
 *
 * Until the CallRouter and the ModeManager decide with these functions, each
 * works their answer out beside its own checks, and the check build
 * (ANOLIS_CHECK_INVENTORY) aborts where the two differ.
 */

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "control/i_actuation_latch.hpp"
#include "control/runtime_mode.hpp"
#include "values/device.hpp"
#include "values/status.hpp"

namespace anolis {
namespace control {

/**
 * @brief The mode manager's part of authority, read at once under its lock.
 */
struct ModeReading {
    automation::RuntimeMode mode = automation::RuntimeMode::IDLE;
    bool leaving_auto = false;                // a transition out of AUTO between its request and its commit (#762)
    bool fault_pending = false;               // a FAULT request between its request and its commit (#763)
    bool leave_auto_after_callbacks = false;  // a transition out of AUTO committed, its after-callbacks running (#776)
    std::uint64_t fault_requests = 0;         // FAULT requests so far, a no-op one in FAULT included (#774)
    // Goes up at least once whenever the mode or one of the three above
    // changes, and at times when neither does. Two readings with the same
    // count saw the same mode manager in between.
    std::uint64_t changes = 0;
    bool operator==(const ModeReading &) const = default;
};

/**
 * @brief Everything that can withdraw permission from a call, in one value.
 *
 * Read in D6's order: the stop first, then the mode manager, then the loss book,
 * each once.
 */
struct Authority {
    // None without automation: the runtime is then under manual control, and a
    // call is judged as in MANUAL.
    std::optional<ModeReading> mode;
    // How the stop stands, none without a latch. Read with read_stop().
    std::optional<StopMark> stop;
    // The devices the loss book holds against the behaviour tree (#285).
    std::vector<std::string> lost_devices;
    bool operator==(const Authority &) const = default;
};

/**
 * @brief How the stop stands, read as judging needs it: the latch first, then
 *        the count, as IActuationLatch::is_stale() reads them.
 *
 * Read the other way, a stop and its clear between the two reads give an old
 * count and a free latch, and a call from before the stop is admitted (#1200).
 */
inline StopMark read_stop(const IActuationLatch &latch) {
    const bool latched = latch.is_engaged();
    return {latch.stops(), latched};
}

/** @brief Whether what `asked` was taken for no longer acts, with the stop standing as `now`; see StopMark. */
inline bool is_stale(const StopMark &now, const StopMark &asked) {
    return (asked.latched && !now.latched) || now.stops != asked.stops;
}

/**
 * @brief Who is asking for a call (kernel RFC D4).
 */
struct Caller {
    enum class Kind : std::uint8_t {
        Operator,             // a client, through HTTP
        Tree,                 // the behaviour tree's control loop
        HookTowardActuation,  // a hook of a change into AUTO, or FAULT -> MANUAL or IDLE -> MANUAL
        HookMakingSafe,       // a hook of a change out of AUTO or into IDLE
        HookEnteringFault,    // a hook of a change into FAULT
        Stop,                 // a software stop's own calls, the FAULT hooks it makes itself included (#1195)
        StartupSafeState,     // the safe state applied at startup
        Reassert,             // a device's safe state applied again after it came back (D9)
    };
    Kind kind = Kind::Operator;
    // HookTowardActuation: the count of FAULT requests when its transition was
    // requested. Once a FAULT is requested since, it is refused (#775). None when
    // the transition is not known to its caller.
    std::optional<std::uint64_t> fault_requests_at_transition;
    // HookEnteringFault: its hook is for leaving IDLE or MANUAL to any mode, so
    // the IDLE gate and allowed_modes judge it as on a plain change (#1201,
    // #1207). Every other hook into FAULT passes both.
    bool leaves_a_mode = false;
    bool operator==(const Caller &) const = default;
};

/** @brief Why a call is refused: what its caller is told. */
struct Refusal {
    std::string message;
    values::Status status = values::Status::FailedPrecondition;
    // A behaviour-tree call refused because AUTO has ended or is ending, or
    // because of a stop; see CallResult::automation_stopped.
    bool automation_stopped = false;
    bool operator==(const Refusal &) const = default;
};

/**
 * @brief The modes `allowed_modes` names, as "MANUAL, IDLE", if `mode` is not
 *        among them; else nothing (#566). Empty allows every mode.
 */
std::optional<std::string> modes_excluding(const std::vector<std::string> &allowed_modes, const std::string &mode);

/**
 * @brief Before the device and function are looked up: automation stopped,
 *        then the mode gates (a FAULT requested during this transition, IDLE,
 *        a client's call in AUTO under BLOCK).
 */
std::optional<Refusal> admit_mode(const Authority &authority, const Caller &caller, bool block_manual_in_auto);

/**
 * @brief Once the function is known: automation stopped, allowed_modes, the
 *        stop's latch, then device loss. `function_name` is the name the call
 *        resolved to.
 */
std::optional<Refusal> admit_function(const Authority &authority, const Caller &caller,
                                      const values::FunctionSpec &spec, const std::string &function_name,
                                      const std::string &device_handle);

/**
 * @brief After the arguments are validated, and again once the call has its
 *        provider's turn: the latch, whether `asked` is stale, automation
 *        stopped, the mode gates, allowed_modes, then device loss (#1004,
 *        #1117, #1196).
 */
std::optional<Refusal> admit_since(const Authority &authority, const Caller &caller, const values::FunctionSpec &spec,
                                   const std::string &function_name, const std::string &device_handle,
                                   const StopMark &asked, bool block_manual_in_auto);

/** @brief Whether a change from `from` to `to` is one the modes allow; the same mode counts. */
bool valid_transition(automation::RuntimeMode from, automation::RuntimeMode to);

/**
 * @brief Whether a change moves toward actuation: into AUTO, FAULT -> MANUAL or
 *        IDLE -> MANUAL (#774, #775).
 */
bool moves_toward_actuation(automation::RuntimeMode from, automation::RuntimeMode to);

/** @brief A mode change, as its request left it. */
struct Transition {
    automation::RuntimeMode from = automation::RuntimeMode::IDLE;
    automation::RuntimeMode to = automation::RuntimeMode::IDLE;
    std::uint64_t fault_requests_at_request = 0;  // its own counted, for a FAULT
};

/** @brief What a request for a change, or its commit, comes to. */
struct TransitionVerdict {
    enum class Kind : std::uint8_t {
        Proceed,  // run the before-callbacks (at the request), or write the mode (at the commit)
        Done,     // nothing to do, and the request succeeds
        Refused,
    };
    Kind kind = Kind::Proceed;
    // At the commit: the mode it commits from. A FAULT that found the mode
    // moved commits from where it is (#528).
    automation::RuntimeMode from = automation::RuntimeMode::IDLE;
    std::string error;  // when refused
    bool operator==(const TransitionVerdict &) const = default;
};

/**
 * @brief A request for `to`, with the mode manager read as `mode`, its FAULT
 *        request already counted: the mode already in force, a FAULT in
 *        progress, validity, IDLE waiting for a change out of AUTO to finish.
 */
TransitionVerdict judge_request(const ModeReading &mode, automation::RuntimeMode to);

/**
 * @brief The commit of `transition`, with the mode manager read as `mode`: a
 *        FAULT in progress, IDLE waiting, a FAULT requested since a change
 *        toward actuation was, the mode moved, validity. The commit guards
 *        come after.
 */
TransitionVerdict judge_commit(const ModeReading &mode, const Transition &transition);

/** @brief Every field, as text, for the check build. */
std::string describe(const std::optional<Refusal> &refusal);
std::string describe(const TransitionVerdict &verdict);

}  // namespace control
}  // namespace anolis
