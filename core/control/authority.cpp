/**
 * @file authority.cpp
 * @brief The judging functions of authority.hpp (#1208).
 *
 * Each check below is one of the CallRouter's or the ModeManager's, with the
 * same message, and each function asks them in the order its place in the
 * router asks them today; refusal_order_test.cpp pins those orders.
 */

#include "control/authority.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <utility>

namespace anolis {
namespace control {

namespace {

using automation::RuntimeMode;
using Kind = Caller::Kind;

// The stop's own calls and the safe states: no check here refuses them.
bool passes_everything(const Caller &caller) {
    return caller.kind == Kind::Stop || caller.kind == Kind::StartupSafeState || caller.kind == Kind::Reassert;
}

// Past the IDLE gate and allowed_modes, so an output is turned off whatever
// the mode (#1201, #1207).
bool sent_in_any_mode(const Caller &caller) { return caller.kind == Kind::HookEnteringFault && !caller.leaves_a_mode; }

// A hook that by convention makes outputs safe, so still sent after a stop
// and its clear (#1196).
bool makes_safe(const Caller &caller) {
    return caller.kind == Kind::HookMakingSafe || caller.kind == Kind::HookEnteringFault;
}

Refusal refused(std::string message, bool automation_stopped = false) {
    return {std::move(message), values::Status::FailedPrecondition, automation_stopped};
}

std::optional<Refusal> automation_stopped(const Authority &authority, const Caller &caller) {
    if (caller.kind != Kind::Tree || !authority.mode ||
        (authority.mode->mode == RuntimeMode::AUTO && !authority.mode->leaving_auto)) {
        return std::nullopt;
    }
    return refused("Automation has stopped: the runtime is leaving or has left AUTO", true);
}

std::optional<Refusal> mode_gates(const Authority &authority, const Caller &caller, bool block_manual_in_auto) {
    if (passes_everything(caller) || !authority.mode) {
        return std::nullopt;
    }
    const ModeReading &mode = *authority.mode;
    if (caller.kind == Kind::HookTowardActuation && caller.fault_requests_at_transition &&
        mode.fault_requests != *caller.fault_requests_at_transition) {
        return refused("Refused: a FAULT was requested during this transition");
    }
    if (!sent_in_any_mode(caller) && mode.mode == RuntimeMode::IDLE) {
        return refused("Control operations blocked in IDLE mode");
    }
    if (caller.kind == Kind::Operator && block_manual_in_auto && mode.mode == RuntimeMode::AUTO) {
        return refused("Manual call blocked in AUTO mode (policy: BLOCK)");
    }
    return std::nullopt;
}

std::optional<Refusal> allowed_modes(const Authority &authority, const Caller &caller, const values::FunctionSpec &spec,
                                     const std::string &function_name) {
    if (passes_everything(caller) || sent_in_any_mode(caller)) {
        return std::nullopt;
    }
    const std::string mode = authority.mode ? automation::mode_to_string(authority.mode->mode) : "MANUAL";
    const auto modes = modes_excluding(spec.allowed_modes, mode);
    if (!modes) {
        return std::nullopt;
    }
    return refused(std::format("{} is allowed only in {}; the runtime is in {}", function_name, *modes, mode));
}

std::optional<Refusal> latch(const Authority &authority, const Caller &caller, const values::FunctionSpec &spec) {
    if (passes_everything(caller) || !authority.stop || !authority.stop->latched || !values::is_actuating(spec)) {
        return std::nullopt;
    }
    return refused("Actuation latched by e-stop (POST /v0/estop/clear to release)", caller.kind == Kind::Tree);
}

std::optional<Refusal> stale(const Authority &authority, const Caller &caller, const values::FunctionSpec &spec,
                             const StopMark &asked) {
    if (passes_everything(caller) || makes_safe(caller) || !values::is_actuating(spec) || !authority.stop ||
        !is_stale(*authority.stop, asked)) {
        return std::nullopt;
    }
    return refused("Refused: this call is from before a stop, or from while it held; it was not sent",
                   caller.kind == Kind::Tree);
}

std::optional<Refusal> device_loss(const Authority &authority, const Caller &caller, const values::FunctionSpec &spec,
                                   const std::string &device_handle) {
    if (caller.kind != Kind::Tree || !values::is_actuating(spec) ||
        std::find(authority.lost_devices.begin(), authority.lost_devices.end(), device_handle) ==
            authority.lost_devices.end()) {
        return std::nullopt;
    }
    return refused(
        "Device was unreachable and has not been re-armed; once a read succeeds, re-enter AUTO to resume "
        "automation");
}

TransitionVerdict refuse(std::string error) {
    return {TransitionVerdict::Kind::Refused, RuntimeMode::IDLE, std::move(error)};
}

std::string invalid(RuntimeMode from, RuntimeMode to) {
    return std::format("Invalid mode transition: {} -> {}", automation::mode_to_string(from),
                       automation::mode_to_string(to));
}

constexpr const char *kFaultInProgress = "Refused: a transition to FAULT is in progress";
constexpr const char *kAfterHooksRunning = "Refused: a transition out of AUTO is still running its after-hooks";

}  // namespace

std::optional<std::string> modes_excluding(const std::vector<std::string> &allowed_modes, const std::string &mode) {
    if (allowed_modes.empty() || std::any_of(allowed_modes.begin(), allowed_modes.end(), [&mode](std::string declared) {
            std::transform(declared.begin(), declared.end(), declared.begin(),
                           [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
            return declared == mode;
        })) {
        return std::nullopt;
    }
    std::string modes;
    for (const auto &declared : allowed_modes) {
        modes += (modes.empty() ? "" : ", ") + declared;
    }
    return modes;
}

std::optional<Refusal> admit_mode(const Authority &authority, const Caller &caller, bool block_manual_in_auto) {
    if (auto refusal = automation_stopped(authority, caller)) {
        return refusal;
    }
    return mode_gates(authority, caller, block_manual_in_auto);
}

std::optional<Refusal> admit_function(const Authority &authority, const Caller &caller,
                                      const values::FunctionSpec &spec, const std::string &function_name,
                                      const std::string &device_handle) {
    if (auto refusal = automation_stopped(authority, caller)) {
        return refusal;
    }
    if (auto refusal = allowed_modes(authority, caller, spec, function_name)) {
        return refusal;
    }
    if (auto refusal = latch(authority, caller, spec)) {
        return refusal;
    }
    return device_loss(authority, caller, spec, device_handle);
}

std::optional<Refusal> admit_since(const Authority &authority, const Caller &caller, const values::FunctionSpec &spec,
                                   const std::string &function_name, const std::string &device_handle,
                                   const StopMark &asked, bool block_manual_in_auto) {
    if (auto refusal = latch(authority, caller, spec)) {
        return refusal;
    }
    if (auto refusal = stale(authority, caller, spec, asked)) {
        return refusal;
    }
    if (auto refusal = automation_stopped(authority, caller)) {
        return refusal;
    }
    if (auto refusal = mode_gates(authority, caller, block_manual_in_auto)) {
        return refusal;
    }
    if (auto refusal = allowed_modes(authority, caller, spec, function_name)) {
        return refusal;
    }
    return device_loss(authority, caller, spec, device_handle);
}

bool valid_transition(RuntimeMode from, RuntimeMode to) {
    if (from == to || to == RuntimeMode::FAULT) {
        return true;
    }
    if (from == RuntimeMode::FAULT) {
        return to == RuntimeMode::MANUAL;
    }
    if (from == RuntimeMode::MANUAL) {
        return to == RuntimeMode::AUTO || to == RuntimeMode::IDLE;
    }
    return to == RuntimeMode::MANUAL;  // from AUTO or IDLE
}

bool moves_toward_actuation(RuntimeMode from, RuntimeMode to) {
    return to == RuntimeMode::AUTO ||
           (to == RuntimeMode::MANUAL && (from == RuntimeMode::FAULT || from == RuntimeMode::IDLE));
}

TransitionVerdict judge_request(const ModeReading &mode, RuntimeMode to) {
    if (mode.mode == to) {
        return {TransitionVerdict::Kind::Done, mode.mode, {}};
    }
    if (to != RuntimeMode::FAULT && mode.fault_pending) {
        return refuse(kFaultInProgress);
    }
    if (!valid_transition(mode.mode, to)) {
        return refuse(invalid(mode.mode, to));
    }
    if (to == RuntimeMode::IDLE && mode.leave_auto_after_callbacks) {
        return refuse(kAfterHooksRunning);
    }
    return {TransitionVerdict::Kind::Proceed, mode.mode, {}};
}

TransitionVerdict judge_commit(const ModeReading &mode, const Transition &transition) {
    if (transition.to != RuntimeMode::FAULT && mode.fault_pending) {
        return refuse(kFaultInProgress);
    }
    if (transition.to == RuntimeMode::IDLE && mode.leave_auto_after_callbacks) {
        return refuse(kAfterHooksRunning);
    }
    if (moves_toward_actuation(transition.from, transition.to) &&
        mode.fault_requests != transition.fault_requests_at_request) {
        return refuse(transition.from == RuntimeMode::FAULT ? "Refused: a FAULT was requested during this recovery"
                                                            : "Refused: a FAULT was requested during this transition");
    }
    RuntimeMode from = transition.from;
    if (mode.mode != transition.from) {
        if (transition.to != RuntimeMode::FAULT) {
            return refuse("Concurrent mode change detected while processing transition callbacks");
        }
        if (mode.mode == RuntimeMode::FAULT) {
            return {TransitionVerdict::Kind::Done, mode.mode, {}};  // a concurrent FAULT entry committed
        }
        from = mode.mode;
    }
    if (!valid_transition(mode.mode, transition.to)) {
        return refuse(invalid(mode.mode, transition.to));
    }
    return {TransitionVerdict::Kind::Proceed, from, {}};
}

std::string describe(const std::optional<Refusal> &refusal) {
    if (!refusal) {
        return "admitted";
    }
    return std::format("refused ({}{}): {}", values::status_name(refusal->status),
                       refusal->automation_stopped ? ", automation stopped" : "", refusal->message);
}

std::string describe(const TransitionVerdict &verdict) {
    switch (verdict.kind) {
        case TransitionVerdict::Kind::Proceed:
            return std::format("proceed from {}", automation::mode_to_string(verdict.from));
        case TransitionVerdict::Kind::Done:
            return "done";
        case TransitionVerdict::Kind::Refused:
        default:
            return "refused: " + verdict.error;
    }
}

}  // namespace control
}  // namespace anolis
