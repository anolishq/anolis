#pragma once

/**
 * @file safe_state.hpp
 * @brief Runtime software safe-state controller for POST /v0/estop.
 *
 * Owns the actuation latch and the declared safe-state ladder. Works whether or
 * not the automation layer is enabled: it reads the profile's `safety` config
 * directly and drives actuators through CallRouter, independent of the
 * automation-gated mode-transition-hook path.
 */

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "control/i_actuation_latch.hpp"
#include "control/latch_store.hpp"
#include "control/latch_writer.hpp"
#include "control/mode_manager.hpp"
#include "control/safety_config.hpp"
#include "provider/provider_turn.hpp"
#include "registry/device_registry.hpp"

namespace anolis {

namespace automation {
class ModeManager;
}
namespace registry {
class ProviderRegistry;
}

namespace control {

namespace detail {
struct PlanStep;
struct WorkedPlan;
}  // namespace detail

class CallRouter;
struct CallResult;

/**
 * @brief What a software stop would drive, by where its calls come from.
 *
 * `Hooks`: the declared hooks, and nothing else. Otherwise the plan is per
 * output, and the kind says how the ACTUATE outputs are driven: `Setpoints`
 * or `Zero` when every driven output gets that, `Mixed` when some get their
 * setpoint and others their zero. A setpoint sent to anything else does not
 * count. When no output is driven, it names what is declared: `Setpoints` if
 * any are, else `Zero`. `None` when no software safe state is declared at all.
 */
enum class SafeStateKind { None, Hooks, Setpoints, Zero, Mixed };

/** @brief What a software stop would do, as `plan_safe_state` works it out. */
struct SafeStatePlan {
    SafeStateKind kind = SafeStateKind::None;
    // ACTUATE functions the plan does not drive with any dispatchable call, as
    // "provider/device/function". Every ACTUATE function under `None`. A
    // function one setpoint drives while another of its setpoints is refused
    // is not listed; the stop reports the refused one as not driven.
    std::vector<std::string> uncovered;
    // ACTUATE functions in the inventory.
    size_t actuating_functions = 0;

    /**
     * True when the stop would leave every actuating output as it was: no
     * safe state is declared, or a per-output plan drives none of them. Never
     * true under `Hooks`, whose calls the stop runs whatever they cover.
     */
    bool drives_no_output() const {
        return kind == SafeStateKind::None ||
               (kind != SafeStateKind::Hooks && actuating_functions > 0 && uncovered.size() == actuating_functions);
    }
};

/**
 * @brief What the e-stop would drive for this config against this inventory,
 *        without needing a controller.
 *
 * The single answer to "does this machine have a working software safe state".
 * Callers outside the controller (the refuse-hookless gate, the startup
 * preflight) must use this rather than inspecting `safety.safe_state`
 * themselves: a second, weaker answer to this question is precisely how a
 * machine gets reported as safe while its e-stop does nothing (#251, #258).
 *
 * Declared hooks are the whole plan when present. Otherwise each ACTUATE
 * function is planned on its own (#640):
 *  1. its declared setpoint, if one dispatches (passes
 *     `CallRouter::validate_call`);
 *  2. else its zero, if `zero_is_safe` is set and the zero call dispatches;
 *  3. else it is not driven: the stop reports it as a config failure without
 *     a call.
 * A setpoint that does not dispatch is never sent. When another setpoint
 * drives the same function (one per index, say), the refused one is reported
 * as a not-driven config failure of its own, since one function can drive
 * several outputs; that function stays out of `uncovered`. When none does and
 * the zero drives the function, the refused setpoint is dropped and only the
 * startup preflight reports it, at ERROR.
 * A setpoint that targets no registered ACTUATE function (another category, a
 * device not present) is sent as declared. Validation reads the live
 * registry, so the plan can change when a provider restart republishes its
 * inventory.
 */
SafeStatePlan plan_safe_state(const registry::DeviceRegistry &registry, const CallRouter &call_router,
                              const runtime::SafetyConfig &safety);

/** @brief As above, against the given inventory, which is all it reads (#1131). */
SafeStatePlan plan_safe_state(const registry::Inventory &inventory, const CallRouter &call_router,
                              const runtime::SafetyConfig &safety);

const char *safe_state_kind_to_string(SafeStateKind kind);

/**
 * @brief ACTUATE functions that no call in `calls` drives with a dispatchable
 *        request, as "<device_handle>/<function_name>".
 *
 * A function is covered when a call targets it (same device; id and name, where
 * given, agree) AND that call passes `CallRouter::validate_call` -- the same
 * dry run the startup preflight uses. Naming a function is not enough: a call
 * that cannot dispatch drives nothing (#253). Covered means driven, not driven
 * to a safe value: a hook that sets a duty to 100 covers that function.
 */
std::vector<std::string> uncovered_actuating_functions(const registry::DeviceRegistry &registry,
                                                       const CallRouter &call_router,
                                                       const std::vector<runtime::ModeTransitionCallConfig> &calls);

/** @brief As above, against the given inventory (#1131). */
std::vector<std::string> uncovered_actuating_functions(const registry::Inventory &inventory,
                                                       const CallRouter &call_router,
                                                       const std::vector<runtime::ModeTransitionCallConfig> &calls);

/**
 * @brief Why a safe-state call did not succeed (#616).
 *
 * `Config`: the call could not be planned from the config on these devices,
 * and fails the same way on every run: the zero rung could not build its
 * arguments, or the call was refused before it reached the provider because
 * its device or function does not exist or an argument is invalid. `Run`:
 * anything else, such as a provider that failed the call, which a later run
 * may not repeat.
 */
enum class FailureCause {
    Run,
    Config,
};

const char *failure_cause_to_string(FailureCause cause);

/**
 * @brief Whether a hook that runs on a change to FAULT is for leaving IDLE or
 *        MANUAL to any mode. It may switch an output on (#1195).
 */
bool leaves_for_any_mode(const runtime::ModeTransitionHookConfig &hook);

/** @brief The function a declared call names, or nullptr if the inventory has none such. */
const registry::FunctionSpec *declared_function(const registry::Inventory &inventory,
                                                const runtime::ModeTransitionCallConfig &call);

/** @brief The cause of a call that CallRouter answered without success. */
FailureCause cause_of(const CallResult &res);

/** @brief Per-call outcome recorded while running the ladder. */
struct CallOutcome {
    std::string device_handle;
    std::string function;
    bool success = false;
    std::string error;
    FailureCause cause = FailureCause::Run;  // meaningful only when !success
    // False for an entry no call was made for: an output the plan cannot
    // drive, or a zero it could not build. Such an entry is never a success.
    bool sent = true;
    // Whether a call that failed may have reached its provider, as in
    // CallResult::may_have_been_written (#1179); false when no call was made.
    bool may_have_run = false;
};

/**
 * @brief A call the startup run left out because its provider reports the
 *        target device missing (anolishq/anolis#461).
 */
struct SkippedAction {
    std::string device_handle;
    std::string function;
    std::string reason;  // the provider's own message for the missing device
};

/**
 * @brief Devices their provider reports missing at startup, by handle, with
 *        the provider's reason. Keys are "<provider_id>/<device_id>".
 */
using AbsentDevices = std::map<std::string, std::string>;

/** @brief Result of a POST /v0/estop trigger. */
struct EstopResult {
    SafeStateKind kind = SafeStateKind::None;
    std::vector<CallOutcome> actions;
    // Calls left out because their device is absent; only drive_safe_state()
    // with an AbsentDevices map fills this. Not in `actions`, so they count
    // for neither side of the verdict.
    std::vector<SkippedAction> skipped;
    // True only when a plan ran, it has at least one action, and every action
    // succeeded. One failed call makes the whole run not achieved (#256), and
    // so does an output the plan reports not driven (#640).
    bool safe_state_achieved = false;
    // The plan drives no actuating output (SafeStatePlan::drives_no_output).
    bool drives_no_output = false;
    // An internal error kept a stop from working out its plan. `kind` is then
    // what is declared, and none of its calls was made.
    bool no_plan = false;
    bool fault_requested = false;  // automation machine: FAULT drive attempted
    bool fault_ok = false;
    // The -> FAULT hook calls this stop made, because its plan drives no
    // actuating output, that did not succeed (#1193). They are no part of the
    // verdict.
    std::vector<automation::FailedHookCall> failed_hook_calls;
};

/** @brief What the reply of a stop warns of, or nothing. */
std::optional<std::string> warning_for(const EstopResult &result);

/** @brief Snapshot for GET /v0/runtime/status. */
struct EstopCapability {
    bool latched = false;
    SafeStateKind software_safe_state = SafeStateKind::None;  // what a trigger WOULD do now
    std::optional<int64_t> latched_at_epoch_ms;
    size_t uncovered_actuating_functions = 0;      // ACTUATE functions the plan cannot drive
    std::vector<std::string> uncovered_functions;  // the same, as "provider/device/function" (#698)
    // Set while the latch is one this runtime started with, read from disk (#482): why.
    std::optional<std::string> restored_reason;
};

/** @brief What the `safety.on_startup` run did, for GET /v0/runtime/status (#362). */
struct StartupSafeStateReport {
    runtime::StartupOutputs on_startup = runtime::StartupOutputs::SafeState;
    bool ran = false;  // a rung ran; false for `leave` and for no declared safe state
    SafeStateKind kind = SafeStateKind::None;
    bool safe_state_achieved = false;  // same verdict as EstopResult
    std::vector<CallOutcome> failed_actions;
    std::vector<SkippedAction> skipped_actions;
};

/**
 * @brief Owns the e-stop latch and the declared safe-state ladder.
 *
 * Threading: `is_engaged()` and `stops()` are lock-free. There is one lock,
 * `mutex_`. It guards the latch's metadata and whose turn it is to make a stop's
 * calls. It is held for moments only: never over a call or a change of mode, nor
 * over a wait for the disk once start_latch_writer() has its thread. So whoever
 * sets the latch, counts a stop, or reads the status waits for no provider.
 * Without that thread a hold() or a clear() writes the latch under the lock.
 *
 * - trigger() latches and counts under the lock, then waits for its turn. Turns
 *   go in the order the stops came. It has the turn, and no lock, from its save
 *   to its FAULT entry, so two stops never mix their calls, and the latch on disk
 *   ends as the newest one's.
 * - hold() latches and counts under the lock, and enters FAULT without it. It
 *   makes no calls and takes no turn.
 * - clear() waits until every turn taken has ended, then
 *   decides and releases the latch under the same lock, so no stop comes between.
 * - reassert_for() and drive_safe_state() take neither, but for the report.
 *
 * Lock order: `mutex_` before the LatchWriter's two, the stop chain's (in the
 * clear guard) and the ModeManager's (its mode, read before the latch, and again
 * by a trigger() that had to wait). The logger's comes last of all. A latch write
 * never takes `mutex_`.
 *
 * What the code relies on besides:
 * - `entries_at_latch_` is read without `mutex_` during a turn. It is written only
 *   while the latch is free, and a clear waits for every turn.
 * - `fault_entry_thread_` holds one thread, as one stop at a time has the turn.
 * - `is_engaged()` and `stops()` have to stay lock-free: the ModeManager's guards
 *   ask them under its lock.
 */
class SafeStateController : public IActuationLatch {
public:
    SafeStateController(const registry::DeviceRegistry &registry, CallRouter &call_router,
                        registry::ProviderRegistry &provider_registry, const runtime::SafetyConfig &safety);
    ~SafeStateController() override;

    SafeStateController(const SafeStateController &) = delete;
    SafeStateController &operator=(const SafeStateController &) = delete;

    /** @brief Attach the mode manager (nullptr when automation is disabled). */
    void set_mode_manager(automation::ModeManager *mode_manager);

    /**
     * @brief The mode-transition hooks, whose -> FAULT calls are a stop's plan
     *        when its own drives no actuating output (#1195). Set once at
     *        startup; `hooks` has to outlive this.
     */
    void set_transition_hooks(const runtime::ModeTransitionHooksConfig *hooks) { transition_hooks_ = hooks; }

    /**
     * @brief Keep the latch on disk across restarts, and restore it now (#482).
     *
     * A file that is present, or present but unreadable, engages the latch
     * before anything can call in; why is logged and kept for `capability()`.
     * From then on `trigger()` writes the file before it runs the ladder and
     * `clear()` removes it before it returns. Call once, before the HTTP server
     * opens.
     */
    void attach_latch_store(std::unique_ptr<LatchStore> store);

    /**
     * @brief From here on hold() does not wait for the disk (#910).
     *
     * Until then, as at startup, it saves the latch before it returns.
     */
    void start_latch_writer();

    /**
     * @brief True on a thread that is inside trigger()'s FAULT entry. The next
     *        stop's calls and a clear wait for it, so it must not wait for the
     *        disk there (#910). trigger() has seen to the -> FAULT hook
     *        calls by then, so the hooks of that entry make none (#1195).
     */
    bool entering_fault_on_this_thread() const;

    // IActuationLatch
    bool is_engaged() const override;
    std::uint64_t stops() const override { return stops_.load(); }

    /**
     * @brief Engage the latch, run the safe-state ladder, and (if automation) drive FAULT.
     *
     * On an automation machine a stop does at least what a change to FAULT does
     * (#1198), except on a lost device that the plan covers (#679). After the
     * plan's calls it makes those of the `-> FAULT` hooks: for a device where
     * the hooks do something that the plan does not, their whole sequence and
     * then the plan's calls for that device again; then for the devices only the
     * hooks name; then the same for lost devices. FAULT is entered last. That is
     * so in any mode, FAULT included: the latch holds the hooks of another
     * change to FAULT that is under way, so without this their outputs would
     * stay on (#1195). The latch refuses every other hook that actuates, on this
     * FAULT entry and later ones.
     *
     * Latches at once, and then waits until every trigger() before it has
     * returned from its FAULT entry. The mode that decides which hooks count is
     * that after the wait.
     */
    EstopResult trigger(const std::string &reason);

    /**
     * @brief Release the latch. Does NOT change the runtime mode.
     *
     * Refused while the clear guard objects, such as while an observed
     * emergency stop is in force or its status unknown (#483): both when the
     * clear arrives and when it takes effect. Refused too if a trigger() or
     * hold() came after it arrived, so it never releases a stop its sender
     * could not have known of (#910). `asked` is when it arrived, for a clear
     * that waited before this call; unset, it arrives now. Returns the reason
     * it was refused, or nullopt once the latch is released and its file's
     * removal has succeeded or failed. Saves pending when it arrives finish
     * before the latch is released, and so does every trigger() that has come,
     * with up to a timeout for each provider that does not answer.
     */
    std::optional<std::string> clear(const std::optional<StopMark> &asked = std::nullopt);

    /**
     * @brief Hold the latch for an observed emergency stop (#483).
     *
     * Engages the latch, queues its save, and on an automation machine enters
     * FAULT, without running the ladder: the devices behind the stop may be
     * unpowered, and the hardware stop is what makes them safe. The latch
     * refuses the FAULT entry's actuating hook calls. A latch already held is
     * left as it is, its time and file unchanged, and FAULT is still entered
     * (#547). One held only for another project's stop (#1013) becomes a stop
     * of this project, with a time and file of its own. After a crash
     * before the save has finished, only a stop still in force latches the
     * next start.
     */
    void hold(const std::string &reason);

    /** @brief Consulted by clear(): a reason to refuse it, or nullopt. Set once at startup. */
    void set_clear_guard(std::function<std::optional<std::string>()> guard);

    /** @brief The runtime's turns, told while a ladder runs that one timeout is enough (#986). Set once at startup. */
    void set_provider_turns(provider::ProviderTurns *turns) { provider_turns_ = turns; }

    /**
     * @brief Consulted by the ladder: true for a device to leave out.
     *
     * The runtime sets it to the device-loss latch's transport loss: a device
     * that could not answer and has not come back, whose return re-asserts its
     * safe state. Such a device is not called. It is recorded as not driven,
     * so the verdict stays not achieved, and a stop does not wait out a
     * timeout per call on a bus that is down (#679). The startup run calls
     * every device. Set once at startup.
     */
    void set_unreachable_probe(std::function<bool(const std::string &device_handle)> probe);

    /** @brief Current latch + planned-safe-state snapshot for the status surface. */
    EstopCapability capability() const;

    /**
     * @brief Work the plan out for the inventory published now, if it is not
     *        kept yet (#1131).
     *
     * The plan is kept per inventory; the runtime asks for it right after a
     * publish, so a stop does not wait for it.
     */
    void prepare_plan() const;

    /**
     * @brief Re-assert the planned safe state for ONE device, in place.
     *
     * Runs the same plan `trigger()` would (`plan_safe_state`), restricted to
     * the entries for `device_handle`. Does not engage the
     * latch, does not drive FAULT, does not take `mutex_`: this runs on the
     * poll thread when a lost device answers again (#285), and an e-stop
     * arriving over HTTP must never wait behind it. The provider's turn, which
     * each call takes, is the only ordering the two need (#1117).
     *
     * `result.actions` is empty when the planned rung has nothing for this
     * device, which the caller should log: the device may still be running
     * its last command.
     */
    EstopResult reassert_for(const std::string &device_handle);

    /**
     * @brief Run the planned rung once across every device (#362).
     *
     * The same ladder and verdict as `trigger()`, without engaging the latch
     * or driving FAULT. Used by `safety.on_startup: safe_state` before the
     * HTTP server opens, so nothing else is calling in yet. The outcome is
     * kept for `startup_report()`.
     *
     * A hook or setpoint call whose device is in `absent` is not issued: it
     * goes in `skipped` with the provider's reason (anolishq/anolis#461).
     * Skipped calls are not actions, so a run that skips every call reports
     * `safe_state_achieved` false with no failed actions. Only devices a
     * provider reports missing belong in `absent`: any other handle that does
     * not resolve is still issued and fails.
     */
    EstopResult drive_safe_state(const AbsentDevices &absent = {});

    /**
     * @brief Where a `-> FAULT` hook and the safe state make other calls (#1198):
     *        "provider/device/function with different arguments", or
     *        "provider/device in a different order" for the same calls.
     *
     * The safe state has the last word where both are for the same output.
     */
    std::vector<std::string> hooks_unlike_safe_state(const runtime::ModeTransitionHooksConfig &hooks) const;

    /** @brief The outcome of `drive_safe_state()`; `ran` is false if it never ran a rung. */
    StartupSafeStateReport startup_report() const;

private:
    // The save of a hold, on latch_writer_. `found`: only while the file still says the latch is another project's.
    void save_hold(int64_t latched_at_epoch_ms, const std::string &reason, bool found);
    // What a latch that could not be saved means: held in memory only while the store is missing.
    const char *unpersisted_consequence() const;
    // Clears restored_reason_ for a new stop, except while the store is missing. Needs mutex_.
    void reset_restored_reason();
    // Runs the plan. With `only_device` set, only entries whose target is that
    // handle are run. With `absent` set, entries whose target is in it are
    // skipped instead.
    // `skip_lost`: consult the unreachable probe. The startup run does not.
    EstopResult run_ladder(const detail::WorkedPlan &plan, const std::string *only_device = nullptr,
                           const AbsentDevices *absent = nullptr, bool skip_lost = true, bool stop = false);
    CallOutcome run_step(const detail::PlanStep &step, bool skip_lost, bool stop);
    // Whether the device-loss latch holds the device for a transport loss.
    bool is_lost(const std::string &handle) const;
    // Gives the mode, and keeps the changes to FAULT unless the latch is set
    // already. Called with mutex_ held, just before the latch is set.
    automation::RuntimeMode read_mode_before_latch();
    // One call of a -> FAULT hook, with the hook's `from`. `judged_in`: the mode its allowed_modes are
    // judged in, or empty when they are not.
    struct HookCall {
        const runtime::ModeTransitionCallConfig *call;
        std::string from;
        std::string judged_in;
    };
    // The hook calls that count for a stop pressed in `pressed_in`, in the order
    // of the config.
    std::vector<HookCall> fault_hook_calls(automation::RuntimeMode pressed_in) const;
    CallOutcome run_hook_call(const HookCall &hook);
    // Makes the hook calls that the plan does not make, as trigger() says. `plan`
    // is null when none could be worked out. A lost device is called too: its
    // return re-asserts only the plan.
    void run_fault_hooks(automation::RuntimeMode pressed_in, const detail::WorkedPlan *plan, EstopResult &result);
    // Sends the plan's calls for `device` again. Each entry of `actions` then
    // tells of its second call, or of both if that one failed.
    void repeat_plan(const detail::WorkedPlan &plan, const std::string &device, EstopResult &result);
    CallOutcome run_call(const runtime::ModeTransitionCallConfig &call, bool stop);
    CallOutcome run_zero_call(const std::string &device_handle, const registry::FunctionSpec &spec, bool stop);

    const registry::DeviceRegistry &registry_;
    CallRouter &call_router_;
    registry::ProviderRegistry &provider_registry_;
    const runtime::SafetyConfig &safety_;
    automation::ModeManager *mode_manager_ = nullptr;                       // optional
    const runtime::ModeTransitionHooksConfig *transition_hooks_ = nullptr;  // optional

    // The plan, worked out once per published inventory (#1131).
    struct PlanKeeper;
    std::unique_ptr<PlanKeeper> plan_keeper_;

    std::atomic<bool> latched_{false};
    // The changes to FAULT as read just before the latch was set: the latch cut
    // short the hooks of those still running then, and of every one since (#1195).
    // Written under mutex_ while the latch is free. So a turn reads it without: a
    // clear waits for every turn.
    automation::ModeManager::FaultEntries entries_at_latch_;
    // Counts trigger() and hold(), so clear() can tell a stop that came after
    // it, and the CallRouter one that came while a call waited (#1196). Goes up
    // after latched_ is set, see IActuationLatch::stops().
    std::atomic<std::uint64_t> stops_{0};
    // The thread running trigger()'s FAULT entry; empty otherwise.
    std::atomic<std::thread::id> fault_entry_thread_{};
    mutable std::mutex mutex_;                                 // see the class comment
    std::condition_variable turn_ended_;                       // with mutex_
    std::uint64_t turns_taken_ = 0;                            // one for each trigger(); guarded by mutex_
    std::uint64_t turns_ended_ = 0;                            // also the number of the turn now; guarded by mutex_
    std::optional<int64_t> latched_at_ms_;                     // guarded by mutex_
    std::unique_ptr<LatchStore> latch_store_;                  // optional; set once at startup
    std::optional<std::string> restored_reason_;               // guarded by mutex_
    std::atomic<bool> found_only_{false};                      // latched for another project's stop
    std::function<std::optional<std::string>()> clear_guard_;  // set once at startup
    std::function<bool(const std::string &)> unreachable_;     // set once at startup
    provider::ProviderTurns *provider_turns_ = nullptr;        // set once at startup
    StartupSafeStateReport startup_report_;                    // guarded by mutex_
    LatchWriter latch_writer_;                                 // last: its writes use the members above
};

}  // namespace control
}  // namespace anolis
