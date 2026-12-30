#include "runtime/actuation_gate.hpp"

#include <algorithm>
#include <format>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "control/mode_manager.hpp"
#include "control/safe_state.hpp"
#include "logging/logger.hpp"
#include "registry/device_registry.hpp"
#include "registry/kept_per_inventory.hpp"
#include "runtime/config.hpp"

namespace anolis {
namespace runtime {

namespace {

// Autonomous actuation only happens in AUTO, so the fault that must be caught is
// the `AUTO -> FAULT` transition. A hook runs on it iff BOTH of its filters match
// (mirrors runtime.cpp dispatch: hook_mode_matches(from, prev) &&
// hook_mode_matches(to, next), where empty/"*" is a wildcard). The loader
// validates from/to to MANUAL/AUTO/IDLE/FAULT/"*"/empty (config.cpp), so plain
// compares suffice. A hook that covers only, e.g., AUTO->MANUAL or IDLE->FAULT is
// NOT an autonomous FAULT safe-state path.
bool hook_covers_auto_to_fault(const ModeTransitionHookConfig &hook) {
    const bool from_ok = hook.from.empty() || hook.from == "*" || hook.from == "AUTO";
    const bool to_ok = hook.to.empty() || hook.to == "*" || hook.to == "FAULT";
    return from_ok && to_ok;
}

}  // namespace

control::CallRequest mode_hook_request(const ModeTransitionCallConfig &call, automation::RuntimeMode next) {
    control::CallRequest request;
    request.device_handle = call.device_handle;
    request.function_id = call.function_id;
    request.function_name = call.function_name;
    request.is_automated = true;
    request.fault_entry_hook = next == automation::RuntimeMode::FAULT;
    request.makes_safe = request.fault_entry_hook;
    request.passes_min_interval = request.fault_entry_hook;
    for (const auto &[arg_name, arg_value] : call.args) {
        request.args[arg_name] = automation::parameter_to_value(arg_value);
    }
    return request;
}

control::CallRequest mode_hook_request(const ModeTransitionCallConfig &call, automation::RuntimeMode prev,
                                       automation::RuntimeMode next, const automation::ModeManager &mode_manager) {
    auto request = mode_hook_request(call, next);
    if (automation::ModeManager::moves_toward_actuation(prev, next)) {
        request.fault_requests_at_transition = mode_manager.fault_requests_at_current_transition();
        request.asked = mode_manager.stop_mark_at_current_transition();
    } else {
        request.makes_safe = true;
        request.passes_min_interval = request.fault_entry_hook || prev == automation::RuntimeMode::AUTO;
    }
    return request;
}

control::CallRequest mode_hook_request(const ModeTransitionHookConfig &hook, const ModeTransitionCallConfig &call,
                                       automation::RuntimeMode prev, automation::RuntimeMode next,
                                       const automation::ModeManager &mode_manager) {
    auto request = mode_hook_request(call, prev, next, mode_manager);
    request.sent_in_any_mode = request.fault_entry_hook && !control::leaves_for_any_mode(hook);
    return request;
}

// The gate is satisfied only by a declared hook that fires on `AUTO -> FAULT` and
// drives a safe state there (#232).
bool has_fault_safe_state_hook(const AutomationConfig &automation) {
    const auto &hooks = automation.mode_transition_hooks;
    return std::any_of(hooks.before_transition.begin(), hooks.before_transition.end(), hook_covers_auto_to_fault) ||
           std::any_of(hooks.after_transition.begin(), hooks.after_transition.end(), hook_covers_auto_to_fault);
}

std::vector<std::string> fault_hook_uncovered_functions(const registry::DeviceRegistry &registry,
                                                        const control::CallRouter &call_router,
                                                        const AutomationConfig &automation) {
    return fault_hook_uncovered_functions(*registry.inventory(), call_router, automation);
}

std::vector<std::string> fault_hook_uncovered_functions(const registry::Inventory &inventory,
                                                        const control::CallRouter &call_router,
                                                        const AutomationConfig &automation) {
    if (!automation.enabled || !has_fault_safe_state_hook(automation)) {
        return {};
    }
    std::vector<ModeTransitionCallConfig> calls;
    for (const auto *group :
         {&automation.mode_transition_hooks.before_transition, &automation.mode_transition_hooks.after_transition}) {
        for (const auto &hook : *group) {
            if (hook_covers_auto_to_fault(hook)) {
                calls.insert(calls.end(), hook.calls.begin(), hook.calls.end());
            }
        }
    }
    return control::uncovered_actuating_functions(inventory, call_router, calls);
}

std::vector<std::string> contradicting_fault_hooks(const registry::Inventory &inventory,
                                                   const AutomationConfig &automation) {
    // What each hook sends each function, in the order a stop makes the calls.
    using Sent = std::map<std::string, std::vector<std::map<std::string, automation::ParameterValue>>>;
    std::vector<std::pair<std::string, Sent>> sent;
    for (const auto *group :
         {&automation.mode_transition_hooks.before_transition, &automation.mode_transition_hooks.after_transition}) {
        for (const auto &hook : *group) {
            if (hook.from == "FAULT" || !automation::mode_filter_matches(hook.to, automation::RuntimeMode::FAULT)) {
                continue;
            }
            auto &[from, calls] = sent.emplace_back(hook.from.empty() ? "*" : hook.from, Sent{});
            for (const auto &call : hook.calls) {
                if (const auto *spec = control::declared_function(inventory, call)) {
                    calls[call.device_handle + "/" + spec->function_name].push_back(call.args);
                }
            }
        }
    }
    std::vector<std::string> out;
    for (auto later = sent.begin(); later != sent.end(); ++later) {
        for (auto earlier = sent.begin(); earlier != later; ++earlier) {
            for (const auto &[function, args] : later->second) {
                const auto other = earlier->second.find(function);
                if (earlier->first != later->first && other != earlier->second.end() && other->second != args) {
                    out.push_back(function + " (from: " + earlier->first + ", then from: " + later->first + ")");
                }
            }
        }
    }
    return out;
}

HooklessAutoGate evaluate_hookless_auto_gate(const registry::DeviceRegistry &registry,
                                             const control::CallRouter &call_router, const AutomationConfig &automation,
                                             const SafetyConfig &safety) {
    return evaluate_hookless_auto_gate(*registry.inventory(), call_router, automation, safety);
}

std::string describe_hookless_auto_gate(const HooklessAutoGate &gate) {
    std::string out = gate.refused ? "refused [" : "admitted [";
    for (const auto &function : gate.actuating_functions) {
        out += function + ",";
    }
    return out + "] " + gate.message;
}

HooklessAutoGate evaluate_hookless_auto_gate(const registry::Inventory &inventory,
                                             const control::CallRouter &call_router, const AutomationConfig &automation,
                                             const SafetyConfig &safety) {
    HooklessAutoGate result;

    // Only AUTO-capable configs are gated.
    if (!automation.enabled) {
        return result;
    }

    // A hook that drives actuators to a safe state on ->FAULT is the autonomous
    // safe-state path and satisfies the gate. (safety.safe_state is the manual
    // e-stop path only, and a non-FAULT hook is not a fault-safe path.)
    if (has_fault_safe_state_hook(automation)) {
        return result;
    }

    // Collect actuating outputs, fail-closed: any function not explicitly
    // read-only counts (registry::is_actuating). No actuators -> nothing unsafe
    // can happen in AUTO, so a hookless automation config is allowed.
    for (const auto &device : inventory.devices()) {
        for (const auto &[name, spec] : device.capabilities.functions_by_id) {
            (void)name;
            if (registry::is_actuating(spec)) {
                result.actuating_functions.push_back(device.get_handle() + "/" + spec.function_name);
            }
        }
    }

    if (result.actuating_functions.empty()) {
        return result;
    }

    result.refused = true;
    std::ostringstream msg;
    msg << "refusing AUTO: automation is enabled with actuating outputs but no safe-state hook "
           "covers the AUTO->FAULT transition. Declare an automation.mode_transition_hooks entry "
           "matching AUTO->FAULT (from: AUTO/\"*\"/omitted and to: FAULT/\"*\"/omitted) with calls "
           "that drive actuators to a safe state. Actuating outputs: ";
    for (size_t i = 0; i < result.actuating_functions.size(); ++i) {
        msg << (i != 0 ? ", " : "") << result.actuating_functions[i];
    }

    // A machine declares its safe state twice over, for two different triggers,
    // and this gate only ever asks for one of them. An operator who follows the
    // sentence above to the letter satisfies the gate and still has a machine
    // whose e-stop ladder drives nothing: it runs only the hooks they just
    // added, which nothing checked as a safe state (#251). Say so here, where
    // they are reading, rather than leaving it to a startup warning they have
    // already scrolled past. Text only: the verdict does not depend on
    // safety.safe_state, because the ladder fires on operator request, never
    // autonomously.
    if (control::plan_safe_state(inventory, call_router, safety).drives_no_output()) {
        msg << ". Note: that hook satisfies this gate but is NOT the e-stop's safe state — POST /v0/estop runs "
               "safety.safe_state, and on this inventory it would drive no actuating output, so the e-stop would "
               "run only the -> FAULT hooks, and report safe_state_achieved=false. "
               "Declare safety.safe_state that drives these outputs (a setpoint, or zero_is_safe, counts for an "
               "output only if its call passes validation)";
    }

    result.message = msg.str();
    return result;
}

void install_hookless_auto_gate(automation::ModeManager &mode_manager, const registry::DeviceRegistry &registry,
                                const control::CallRouter &call_router, const AutomationConfig &automation,
                                const SafetyConfig &safety) {
    // Worked out once per published inventory and shared by the before-callback
    // and the commit guard (#1131).
    auto kept = std::make_shared<registry::KeptPerInventory<HooklessAutoGate>>(
        "hookless_gate",
        [&call_router, &automation, &safety](const registry::Inventory &inventory) {
            return evaluate_hookless_auto_gate(inventory, call_router, automation, safety);
        },
        describe_hookless_auto_gate);
    const auto check = [&registry, kept](automation::RuntimeMode /*prev*/, automation::RuntimeMode next,
                                         std::string &veto_reason) {
        if (next != automation::RuntimeMode::AUTO) {
            return true;
        }
        const auto gate = kept->get(registry.inventory());
        if (gate->refused) {
            veto_reason = gate->message;
            return false;
        }
        return true;
    };
    mode_manager.on_before_mode_change(check);
    mode_manager.add_commit_guard(check);
}

void install_estop_auto_gate(automation::ModeManager &mode_manager, const control::IActuationLatch &latch) {
    const auto check = [&latch](automation::RuntimeMode /*prev*/, automation::RuntimeMode next,
                                std::string &veto_reason) {
        if (next != automation::RuntimeMode::AUTO || !latch.is_engaged()) {
            return true;
        }
        veto_reason =
            "refusing AUTO: the software stop's latch is engaged. Clear it (POST /v0/estop/clear) once the machine "
            "is safe, then enter AUTO.";
        return false;
    };
    mode_manager.on_before_mode_change(check);
    mode_manager.add_commit_guard(check);
}

void install_device_loss_auto_gate(automation::ModeManager &mode_manager, const state::DeviceLossBook &book) {
    const auto check = [&book](automation::RuntimeMode /*prev*/, automation::RuntimeMode next,
                               std::string &veto_reason) {
        if (next != automation::RuntimeMode::AUTO) {
            return true;
        }
        const auto holding = book.holding_auto_back();
        if (holding.empty()) {
            return true;
        }
        std::string devices;
        for (const auto &handle : holding) {
            devices += (devices.empty() ? "" : ", ") + handle;
        }
        veto_reason = std::format(
            "refusing AUTO: the safe state of {} is being re-asserted after it came back from a loss. Enter AUTO "
            "once those calls have finished.",
            devices);
        return false;
    };
    mode_manager.on_before_mode_change(check);
    mode_manager.add_commit_guard(check);
}

void install_stale_request_gate(automation::ModeManager &mode_manager, const control::IActuationLatch &latch) {
    const auto check = [&mode_manager, &latch](automation::RuntimeMode prev, automation::RuntimeMode next,
                                               std::string &veto_reason) {
        const auto asked = mode_manager.stop_mark_at_current_transition();
        if (!asked || !automation::ModeManager::moves_toward_actuation(prev, next) || !latch.is_stale(*asked)) {
            return true;
        }
        veto_reason = std::format(
            "refusing {}: this request is from before a stop, or from while it held. Send it again if it is still "
            "wanted.",
            automation::mode_to_string(next));
        return false;
    };
    mode_manager.on_before_mode_change(check);
    mode_manager.add_commit_guard(check);
}

bool enforce_hookless_gate_in_auto(const registry::DeviceRegistry &registry, const control::CallRouter &call_router,
                                   const AutomationConfig &automation, const SafetyConfig &safety,
                                   automation::ModeManager &mode_manager, const std::string &context) {
    // Only autonomous actuation (AUTO) is at risk; cheapest check first, and it
    // skips the O(inventory) scan on the common non-AUTO restart.
    if (mode_manager.current_mode() != automation::RuntimeMode::AUTO) {
        return false;
    }

    // evaluate_hookless_auto_gate already returns non-refused when automation is
    // disabled or nothing actuates, so a same-inventory restart is a no-op here.
    const auto gate = evaluate_hookless_auto_gate(registry, call_router, automation, safety);
    if (!gate.refused) {
        return false;
    }

    LOG_ERROR("[Runtime] " << context << " changed the device inventory while in AUTO: " << gate.message);
    std::string err;
    if (!mode_manager.set_mode(automation::RuntimeMode::FAULT, err)) {
        // Unreachable: a FAULT request always ends in FAULT, and no ordinary
        // transition can commit during its before-callbacks (#528, #763).
        LOG_ERROR("[Runtime] Failed to force FAULT after in-AUTO gate refusal: " << err);
    } else {
        LOG_ERROR(
            "[Runtime] Forcing FAULT: autonomous actuation halted; manual control and "
            "/v0/estop remain available.");
    }
    return true;
}

}  // namespace runtime
}  // namespace anolis
