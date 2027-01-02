#include "control/mode_manager.hpp"

#include <iostream>

#include "logging/logger.hpp"
#include "registry/kept_per_inventory.hpp"

namespace anolis {
namespace automation {

bool mode_filter_matches(const std::string &filter, RuntimeMode mode) {
    return filter.empty() || filter == "*" || filter == mode_to_string(mode);
}

ModeManager::ModeManager(RuntimeMode initial_mode)
    : current_mode_(initial_mode), auto_entries_(initial_mode == RuntimeMode::AUTO ? 1 : 0) {
    LOG_INFO("[ModeManager] Initialized in " << mode_to_string(initial_mode) << " mode");
}

RuntimeMode ModeManager::current_mode() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_mode_;
}

ModeManager::FaultReading ModeManager::fault_reading() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return {current_mode_, fault_entries_};
}

std::uint64_t ModeManager::auto_entries() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return auto_entries_;
}

control::ModeReading ModeManager::authority_reading() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return authority_reading_locked();
}

control::ModeReading ModeManager::authority_reading_locked() const {
    return {current_mode_,
            leaving_auto_pending_ > 0,
            fault_requests_pending_ > 0,
            leave_auto_after_callbacks_running_ > 0,
            fault_requests_,
            changes_};
}

namespace {
// In the check build, the authority unit's verdict beside set_mode's own
// (#1208). Asked with the mode lock held, so both read the same state.
void compare_with_unit(const char *kind, const control::TransitionVerdict &own,
                       const control::TransitionVerdict &unit) {
    registry::check::compare(kind, control::describe(own), control::describe(unit));
}
}  // namespace

bool ModeManager::is_idle() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_mode_ == RuntimeMode::IDLE;
}

bool ModeManager::is_leaving_auto() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return leaving_auto_pending_ > 0;
}

bool ModeManager::automation_may_dispatch() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_mode_ == RuntimeMode::AUTO && leaving_auto_pending_ == 0;
}

namespace {
// The ordinary transition whose callbacks run on this thread, if any (#775).
thread_local std::optional<std::uint64_t> current_transition_fault_requests;
// Where the hook calls that fail in the transition on this thread go (#1184).
thread_local std::vector<FailedHookCall> *current_failed_hook_calls = nullptr;
// How the stop stood when the transition on this thread was asked for (#1196).
thread_local std::optional<control::StopMark> current_transition_stop_mark;
}  // namespace

std::optional<std::uint64_t> ModeManager::fault_requests_at_current_transition() const {
    return current_transition_fault_requests;
}

std::optional<control::StopMark> ModeManager::stop_mark_at_current_transition() const {
    return current_transition_stop_mark;
}

bool ModeManager::moves_toward_actuation(RuntimeMode from, RuntimeMode to) {
    return to == RuntimeMode::AUTO ||
           (to == RuntimeMode::MANUAL && (from == RuntimeMode::FAULT || from == RuntimeMode::IDLE));
}

bool ModeManager::fault_requested_since(std::uint64_t fault_requests) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return fault_requests_ != fault_requests;
}

std::vector<FailedHookCall> *ModeManager::failed_hook_calls() { return current_failed_hook_calls; }

bool ModeManager::set_mode(RuntimeMode new_mode, std::string &error, std::vector<FailedHookCall> *failed_hook_calls,
                           std::optional<control::StopMark> asked) {
    RuntimeMode previous_mode;
    std::vector<BeforeModeChangeCallback> before_callbacks_copy;
    std::vector<ModeChangeCallback> callbacks_copy;

    // Marks this request as in progress from validation until its commit, or
    // until set_mode returns if it never reaches one.
    struct PendingTransition {
        ModeManager &manager;
        bool fault = false;
        bool leaving_auto = false;
        void begin_locked(RuntimeMode from, RuntimeMode to) {
            fault = to == RuntimeMode::FAULT;
            leaving_auto = from == RuntimeMode::AUTO;
            manager.fault_requests_pending_ += fault ? 1 : 0;
            manager.leaving_auto_pending_ += leaving_auto ? 1 : 0;
            ++manager.changes_;
        }
        void end_locked() {
            ++manager.changes_;
            manager.fault_requests_pending_ -= fault ? 1 : 0;
            manager.leaving_auto_pending_ -= leaving_auto ? 1 : 0;
            fault = false;
            leaving_auto = false;
        }
        ~PendingTransition() {
            std::lock_guard<std::mutex> lock(manager.mutex_);
            end_locked();
        }
    } pending{*this};

    // Marks a committed transition out of AUTO (#776), or into FAULT (#1195), as
    // still in progress until its after-callbacks have returned.
    struct AfterCallbacks {
        ModeManager &manager;
        bool leaving_auto = false;
        int *entering_fault = nullptr;
        void begin_locked(RuntimeMode from, RuntimeMode to) {
            leaving_auto = from == RuntimeMode::AUTO;
            manager.leave_auto_after_callbacks_running_ += leaving_auto ? 1 : 0;
            ++manager.changes_;
            if (to == RuntimeMode::FAULT) {
                ++manager.fault_entries_.committed.at(FaultEntries::index(from));
                entering_fault = &manager.fault_entries_.in_after_callbacks.at(FaultEntries::index(from));
                ++*entering_fault;
            }
        }
        ~AfterCallbacks() {
            if (leaving_auto || entering_fault != nullptr) {
                std::lock_guard<std::mutex> lock(manager.mutex_);
                manager.leave_auto_after_callbacks_running_ -= leaving_auto ? 1 : 0;
                ++manager.changes_;
                if (entering_fault != nullptr) {
                    --*entering_fault;
                }
            }
        }
    } after_callbacks{*this};

    // FAULT requests made before this one: a recovery from FAULT that sees the
    // count move by its commit was overtaken by a FAULT request (#774).
    std::uint64_t fault_requests_at_request = 0;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        // Counted even when it is a no-op below: in FAULT, a request for FAULT
        // still has to stop a recovery that is under way (#774).
        if (new_mode == RuntimeMode::FAULT) {
            ++fault_requests_;
        }
        fault_requests_at_request = fault_requests_;

        const control::TransitionVerdict verdict = [&]() -> control::TransitionVerdict {
            using Kind = control::TransitionVerdict::Kind;
            // No-op if already in requested mode
            if (current_mode_ == new_mode) {
                return {Kind::Done, current_mode_, {}};
            }

            // An ordinary request made after a FAULT started must not run its
            // before-callbacks: they could actuate after its safe-state hooks (#763).
            // One already running when the FAULT starts is refused at its commit.
            if (new_mode != RuntimeMode::FAULT && fault_requests_pending_ > 0) {
                return {Kind::Refused, current_mode_, "Refused: a transition to FAULT is in progress"};
            }

            // Validate transition
            if (!is_valid_transition(current_mode_, new_mode)) {
                return {Kind::Refused, current_mode_,
                        std::string("Invalid mode transition: ") + mode_to_string(current_mode_) + " -> " +
                            mode_to_string(new_mode)};
            }

            // A transition out of AUTO is not over until its after-callbacks, its
            // after-hooks among them, have returned. Entering IDLE first would put
            // the hooks' calls under the IDLE gate, which refuses those of a change
            // to MANUAL (#776, #1207). Checked after the validity check, so only a valid MANUAL -> IDLE
            // meets it.
            if (new_mode == RuntimeMode::IDLE && leave_auto_after_callbacks_running_ > 0) {
                return {Kind::Refused, current_mode_,
                        "Refused: a transition out of AUTO is still running its after-hooks"};
            }
            return {Kind::Proceed, current_mode_, {}};
        }();
        if (registry::check::enabled()) {
            compare_with_unit("mode_request", verdict, control::judge_request(authority_reading_locked(), new_mode));
        }
        if (verdict.kind == control::TransitionVerdict::Kind::Done) {
            return true;
        }
        if (verdict.kind == control::TransitionVerdict::Kind::Refused) {
            error = verdict.error;
            LOG_ERROR("[ModeManager] " << error);
            return false;
        }

        previous_mode = current_mode_;
        pending.begin_locked(previous_mode, new_mode);

        // Copy callbacks while holding lock
        before_callbacks_copy = before_callbacks_;
        callbacks_copy = callbacks_;
    }  // Lock released here

    // Lets a hook of this transition be refused once a FAULT is requested
    // (#775) or once a stop has come and gone (#1196), and gives its failed
    // calls to whoever asked for them (#1184).
    // Restored on return, so a transition nested on this thread does not leave
    // its values behind.
    struct CurrentTransition {
        std::optional<std::uint64_t> saved = current_transition_fault_requests;
        std::vector<FailedHookCall> *saved_failed = current_failed_hook_calls;
        std::optional<control::StopMark> saved_mark = current_transition_stop_mark;
        CurrentTransition(std::optional<std::uint64_t> value, std::vector<FailedHookCall> *failed,
                          const std::optional<control::StopMark> &asked) {
            current_transition_fault_requests = value;
            current_failed_hook_calls = failed;
            current_transition_stop_mark = asked;
        }
        CurrentTransition(const CurrentTransition &) = delete;
        CurrentTransition &operator=(const CurrentTransition &) = delete;
        ~CurrentTransition() {
            current_transition_fault_requests = saved;
            current_failed_hook_calls = saved_failed;
            current_transition_stop_mark = saved_mark;
        }
    } current_transition{
        new_mode == RuntimeMode::FAULT ? std::nullopt : std::optional<std::uint64_t>(fault_requests_at_request),
        failed_hook_calls, asked};

    // Execute before-transition callbacks (may veto transition)
    // NOTE: FAULT transitions are fail-safe and cannot be vetoed by callbacks.
    for (const auto &callback : before_callbacks_copy) {
        try {
            std::string callback_error;
            if (!callback(previous_mode, new_mode, callback_error)) {
                if (new_mode == RuntimeMode::FAULT) {
                    const std::string warn =
                        callback_error.empty() ? "Before-mode callback rejected FAULT transition" : callback_error;
                    LOG_WARN("[ModeManager] Ignoring before-mode rejection during FAULT transition: " << warn);
                    continue;
                }
                error = callback_error.empty() ? "Mode transition rejected by before-mode callback" : callback_error;
                LOG_ERROR("[ModeManager] " << error);
                return false;
            }
        } catch (const std::exception &e) {
            if (new_mode == RuntimeMode::FAULT) {
                LOG_WARN("[ModeManager] Ignoring before-mode callback exception during FAULT transition: " << e.what());
                continue;
            }
            error = std::string("Before mode change callback error: ") + e.what();
            LOG_ERROR("[ModeManager] " << error);
            return false;
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);

        const control::TransitionVerdict verdict = [&]() -> control::TransitionVerdict {
            using Kind = control::TransitionVerdict::Kind;
            // Also checked here: this request may have started before the FAULT did.
            // A FAULT in progress chose its before-callbacks for the current mode,
            // and committing under it would move FAULT to a mode those callbacks
            // never covered (#763).
            if (new_mode != RuntimeMode::FAULT && fault_requests_pending_ > 0) {
                return {Kind::Refused, previous_mode, "Refused: a transition to FAULT is in progress"};
            }

            // Also checked here: the mode can leave this request's mode and return
            // to it while its before-callbacks run, MANUAL -> AUTO -> MANUAL, and
            // the AUTO -> MANUAL after-hooks may not have run yet (#776).
            if (new_mode == RuntimeMode::IDLE && leave_auto_after_callbacks_running_ > 0) {
                return {Kind::Refused, previous_mode,
                        "Refused: a transition out of AUTO is still running its after-hooks"};
            }

            // A FAULT requested since this transition toward actuation was
            // requested. For a recovery, a FAULT made in FAULT returned at once,
            // and committing now would leave the runtime in MANUAL after it was
            // told FAULT (#774). For any of them, a FAULT that came and went
            // during its before-callbacks had its hooks refused (#775), and it
            // must not commit without them.
            if (moves_toward_actuation(previous_mode, new_mode) && fault_requests_ != fault_requests_at_request) {
                return {Kind::Refused, previous_mode,
                        previous_mode == RuntimeMode::FAULT ? "Refused: a FAULT was requested during this recovery"
                                                            : "Refused: a FAULT was requested during this transition"};
            }

            // Transition may have changed while callbacks were running.
            RuntimeMode from = previous_mode;
            if (current_mode_ != previous_mode) {
                // While a FAULT is pending only another FAULT can commit (#763), so
                // the reassignment below is defensive: if that ever stops being true,
                // FAULT still commits (#528).
                if (new_mode == RuntimeMode::FAULT) {
                    if (current_mode_ == RuntimeMode::FAULT) {
                        return {Kind::Done, current_mode_, {}};  // a concurrent FAULT entry already committed
                    }
                    LOG_WARN("[ModeManager] Entering FAULT from "
                             << mode_to_string(current_mode_)
                             << ", which committed while FAULT's before-callbacks ran");
                    from = current_mode_;
                } else {
                    return {Kind::Refused, previous_mode,
                            "Concurrent mode change detected while processing transition callbacks"};
                }
            }

            if (!is_valid_transition(current_mode_, new_mode)) {
                return {Kind::Refused, previous_mode,
                        std::string("Invalid mode transition: ") + mode_to_string(current_mode_) + " -> " +
                            mode_to_string(new_mode)};
            }
            return {Kind::Proceed, from, {}};
        }();
        if (registry::check::enabled()) {
            compare_with_unit("mode_commit", verdict,
                              control::judge_commit(authority_reading_locked(),
                                                    {previous_mode, new_mode, fault_requests_at_request}));
        }
        if (verdict.kind == control::TransitionVerdict::Kind::Done) {
            return true;
        }
        if (verdict.kind == control::TransitionVerdict::Kind::Refused) {
            error = verdict.error;
            LOG_ERROR("[ModeManager] " << error);
            return false;
        }
        previous_mode = verdict.from;

        // Re-judge the transition against the state it commits into (#239).
        // A before-callback's verdict can be stale by now: it ran unlocked,
        // ahead of callbacks that may take seconds.
        if (new_mode != RuntimeMode::FAULT) {
            for (const auto &guard : commit_guards_) {
                std::string guard_error;
                bool allowed = false;
                try {
                    allowed = guard(previous_mode, new_mode, guard_error);
                } catch (const std::exception &e) {
                    guard_error = std::string("Mode commit guard error: ") + e.what();
                }
                if (!allowed) {
                    error = guard_error.empty() ? "Mode transition rejected at commit" : guard_error;
                    LOG_ERROR("[ModeManager] " << error);
                    return false;
                }
            }
        }

        current_mode_ = new_mode;
        ++changes_;
        auto_entries_ += new_mode == RuntimeMode::AUTO ? 1 : 0;
        pending.end_locked();
        after_callbacks.begin_locked(previous_mode, new_mode);
        for (const auto &listener : commit_listeners_) {
            try {
                listener(previous_mode, new_mode);
            } catch (const std::exception &e) {
                LOG_ERROR("[ModeManager] Error in mode commit listener: " << e.what());
            }
        }
    }

    LOG_INFO("[ModeManager] Mode changed: " << mode_to_string(previous_mode) << " -> " << mode_to_string(new_mode));

    // Notify callbacks without holding lock (prevents deadlocks)
    for (const auto &callback : callbacks_copy) {
        try {
            callback(previous_mode, new_mode);
        } catch (const std::exception &e) {
            LOG_ERROR("[ModeManager] Error in mode change callback: " << e.what());
        }
    }

    return true;
}

void ModeManager::on_before_mode_change(const BeforeModeChangeCallback &callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    before_callbacks_.push_back(callback);
}

void ModeManager::add_commit_guard(const CommitGuard &guard) {
    std::lock_guard<std::mutex> lock(mutex_);
    commit_guards_.push_back(guard);
}

void ModeManager::on_commit(const ModeChangeCallback &listener) {
    std::lock_guard<std::mutex> lock(mutex_);
    commit_listeners_.push_back(listener);
}

void ModeManager::on_mode_change(const ModeChangeCallback &callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    callbacks_.push_back(callback);
}

bool ModeManager::is_valid_transition(RuntimeMode from, RuntimeMode to) const {
    // Same mode is always valid (no-op)
    if (from == to) {
        return true;
    }

    // Any mode can transition to FAULT (error condition)
    if (to == RuntimeMode::FAULT) {
        return true;
    }

    // FAULT can only transition to MANUAL (recovery path)
    if (from == RuntimeMode::FAULT) {
        return to == RuntimeMode::MANUAL;
    }

    // Normal operations: MANUAL <-> AUTO, MANUAL <-> IDLE
    if (from == RuntimeMode::MANUAL) {
        return to == RuntimeMode::AUTO || to == RuntimeMode::IDLE;
    }

    if (from == RuntimeMode::AUTO || from == RuntimeMode::IDLE) {
        return to == RuntimeMode::MANUAL;
    }

    // All other transitions blocked
    return false;
}

}  // namespace automation
}  // namespace anolis
