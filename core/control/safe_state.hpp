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
#include <deque>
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
    // Not called on purpose: see SafeStateController::LeaveOut. Not a failure.
    bool left_out = false;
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
    // The -> FAULT hook calls this stop made, as its plan does not make them
    // (#1198), that did not succeed (#1193). They are no part of the verdict.
    std::vector<automation::FailedHookCall> failed_hook_calls;
};

/** @brief What the reply of a stop warns of, or nothing. */
std::optional<std::string> warning_for(const EstopResult &result);

/**
 * @brief The calls of a stop that nobody waits for a reply of (#1197), for GET
 *        /v0/runtime/status.
 */
struct BackgroundCalls {
    enum class State {
        Running,
        Done,
        TakenOver,  // a press has come since: its reply has the outcome
        Dropped,    // not all were made: a shutdown, an internal error, or no plan
    };
    std::string of;  // whose calls: "observed_stop"
    State state = State::Running;
    int64_t started_epoch_ms = 0;
    // These fill in when the devices outside the scope are done, and at the end.
    std::vector<std::string> skipped_devices;  // not called, as the stop cuts them off
    std::vector<CallOutcome> failed_actions;   // of the safe state and of the FAULT hooks
};

const char *background_state_to_string(BackgroundCalls::State state);

/** @brief Snapshot for GET /v0/runtime/status. */
struct EstopCapability {
    bool latched = false;
    SafeStateKind software_safe_state = SafeStateKind::None;  // what a trigger WOULD do now
    std::optional<int64_t> latched_at_epoch_ms;
    size_t uncovered_actuating_functions = 0;      // ACTUATE functions the plan cannot drive
    std::vector<std::string> uncovered_functions;  // the same, as "provider/device/function" (#698)
    // Set while the latch is one this runtime started with, read from disk (#482): why.
    std::optional<std::string> restored_reason;
    // The last calls of a stop observed since this start; none until there were some (#1197).
    std::optional<BackgroundCalls> background_calls;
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
 *   makes no calls: it leaves them as a job for the worker, a thread of this
 *   class, so that the main loop goes on (#1197).
 * - A job takes a turn as a trigger() does. When one comes, the worker leaves it
 *   the rest, before its next call.
 * - clear() waits until every turn taken has ended, then decides and releases the
 *   latch under the same lock, so no stop comes between.
 * - reassert_for() and drive_safe_state() take neither, but for the report.
 *
 * Lock order: `mutex_` before the LatchWriter's two, the stop chain's (in the
 * clear guard, and to ask whether the stop is in force) and the ModeManager's (its
 * mode, read before the latch, and again by a trigger() that had to wait). The
 * logger's comes last of all. A latch write never takes `mutex_`.
 *
 * What the code relies on besides:
 * - `entries_at_latch_` is read without `mutex_` during a turn. It is written only
 *   while the latch is free, and a clear waits for every turn.
 * - Which thread is inside a FAULT entry is noted per thread: a press and a hold()
 *   can be inside one at the same time.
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
     * @brief Start the thread that makes the calls of an observed stop (#1197).
     *
     * Before this a hold() makes none: at startup safety.on_startup has seen to
     * the outputs. The probes say whether a device is in the scope of the stop
     * chain, and whether the stop is in force now, so that its power may be cut.
     */
    void start_background_calls(std::function<bool(const std::string &device_handle)> in_scope,
                                std::function<bool()> in_force);

    /**
     * @brief End those calls before a shutdown: devices outside the scope still
     *        get theirs, the others not. Returns when the thread has ended.
     */
    void finish_background_calls();

    /**
     * @brief True on a thread that is inside the FAULT entry of a trigger() or a
     *        hold(). The hooks of that entry make no calls: trigger() has made
     *        them, and for a hold() the worker does (#1195, #1197). The next stop
     *        and a clear wait for a trigger(), and the main loop for a hold(), so
     *        such a thread must not wait for the disk (#910).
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
     * FAULT. The hooks of that entry make no calls.
     *
     * Waits for no call. Once start_background_calls() has run, the worker makes
     * the calls a trigger() makes, except to devices whose power the stop may
     * have cut (#1197): with the stop in force those in its scope get none, and
     * while its status is unknown they come last. The calls are not made again
     * until the clear, however often the status changes, but for a device in the
     * scope when the stop comes in force and goes again while they are made.
     *
     * A latch already held is left as it is, its time and file unchanged, and
     * FAULT is still entered (#547). One held only for another project's stop
     * (#1013) becomes a stop of this project, with a time and file of its own.
     * After a crash before the save has finished, only a stop still in force
     * latches the next start.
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
    // Asked before each call of a job: whether to leave the device out now.
    // `repeat`: for the safe state's calls after a hook's, which only a press,
    // that makes them itself, does away with.
    using LeaveOut = std::function<bool(const std::string &device, bool repeat)>;
    EstopResult run_ladder(const detail::WorkedPlan &plan, const std::string *only_device = nullptr,
                           const AbsentDevices *absent = nullptr, bool skip_lost = true, bool stop = false,
                           const LeaveOut &leave_out = nullptr);
    CallOutcome run_step(const detail::PlanStep &step, bool skip_lost, bool stop, const LeaveOut &leave_out = nullptr,
                         bool repeat = false);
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
    void run_fault_hooks(automation::RuntimeMode pressed_in, const detail::WorkedPlan *plan, EstopResult &result,
                         const LeaveOut &leave_out = nullptr);
    // Sends the plan's calls for `device` again. Each entry of `actions` then
    // tells of its second call, or of both if that one failed.
    void repeat_plan(const detail::WorkedPlan &plan, const std::string &device, EstopResult &result,
                     const LeaveOut &leave_out);
    // The plan's calls and then the hooks', as far as one could be worked out.
    EstopResult make_calls(automation::RuntimeMode pressed_in, const LeaveOut &leave_out);

    // Calls to make with nobody waiting. A list, so that other kinds can follow (#1221).
    struct Job {
        automation::RuntimeMode pressed_in;
        std::uint64_t turn_no;
    };
    // How far the calls got since the latch engaged. A press with a plan gets to All.
    enum class Reached { Nobody, OutsideTheScope, All };
    void run_jobs();
    void run_job(const Job &job);
    // Takes mutex_ itself. A job that belongs to the turn (#1221) has to be queued
    // in here, or a clear could come between.
    void end_turn(bool press);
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
    mutable std::mutex mutex_;            // see the class comment
    std::condition_variable turn_ended_;  // with mutex_, also for the worker's changes
    std::uint64_t turns_taken_ = 0;       // one for each trigger() and job; guarded by mutex_
    std::uint64_t turns_ended_ = 0;       // also the number of the turn now; guarded by mutex_
    int presses_ = 0;                     // the trigger()s not yet done; guarded by mutex_
    std::deque<Job> jobs_;                // not yet begun; guarded by mutex_
    Reached reached_ = Reached::Nobody;   // guarded by mutex_
    BackgroundCalls background_calls_;    // `of` is empty until there were some; guarded by mutex_
    enum class Worker { None, Runs, Finishes, Ends } worker_state_ = Worker::None;  // guarded by mutex_
    std::function<bool(const std::string &)> in_scope_;                             // set before the worker starts
    std::function<bool()> in_force_;                                                // set before the worker starts
    std::optional<int64_t> latched_at_ms_;                                          // guarded by mutex_
    std::unique_ptr<LatchStore> latch_store_;                                       // optional; set once at startup
    std::optional<std::string> restored_reason_;                                    // guarded by mutex_
    std::atomic<bool> found_only_{false};                      // latched for another project's stop
    std::function<std::optional<std::string>()> clear_guard_;  // set once at startup
    std::function<bool(const std::string &)> unreachable_;     // set once at startup
    provider::ProviderTurns *provider_turns_ = nullptr;        // set once at startup
    StartupSafeStateReport startup_report_;                    // guarded by mutex_
    LatchWriter latch_writer_;                                 // last: its writes use the members above
    std::thread worker_;                                       // ended by finish_background_calls or the destructor
};

}  // namespace control
}  // namespace anolis
