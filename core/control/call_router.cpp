/**
 * @file call_router.cpp
 * @brief Implementation of the validated device control path.
 *
 * CallRouter combines static registry-based validation with dynamic runtime
 * checks such as mode gating, provider availability, per-provider call
 * serialization, and best-effort post-call state refresh.
 */

#include "call_router.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <limits>
#include <sstream>
#include <type_traits>
#include <unordered_map>

#include "control/i_actuation_latch.hpp"
#include "control/mode_manager.hpp"
#include "logging/logger.hpp"
#include "provider/value_codec.hpp"
#include "registry/kept_per_inventory.hpp"
#include "state/i_device_loss_latch.hpp"

namespace anolis {
namespace control {

namespace {

// Where a call came from, from the flags its caller sets.
const char* call_source(const CallRequest& request) {
    if (request.safe_state) {
        return "safe-state";
    }
    if (request.is_behavior_tree) {
        return "behavior tree";
    }
    if (request.is_automated) {
        return "hook";
    }
    return "HTTP";
}

std::string format_value(const values::Value& value) {
    return std::visit(
        [](const auto& held) -> std::string {
            using T = std::decay_t<decltype(held)>;
            if constexpr (std::is_same_v<T, bool>) {
                return held ? "true" : "false";
            } else if constexpr (std::is_same_v<T, int64_t> || std::is_same_v<T, uint64_t>) {
                return std::to_string(held);
            } else if constexpr (std::is_same_v<T, double>) {
                return std::format("{}", held);
            } else if constexpr (std::is_same_v<T, std::string>) {
                return "\"" + held + "\"";
            } else if constexpr (std::is_same_v<T, values::BytesValue>) {
                return std::format("<{} bytes>", held.bytes.size());
            } else {
                return "<unset>";
            }
        },
        value);
}

// Who is asking, from the flags its caller sets, for the check build's
// comparison (#1208). A re-assert sets the startup safe state's flags.
Caller caller_of(const CallRequest& request) {
    using Kind = Caller::Kind;
    if (request.safe_state) {
        return {request.stop ? Kind::Stop : Kind::StartupSafeState, std::nullopt, false};
    }
    if (request.is_behavior_tree) {
        return {Kind::Tree, std::nullopt, false};
    }
    if (!request.is_automated) {
        return {Kind::Operator, std::nullopt, false};
    }
    if (request.fault_entry_hook) {
        return {Kind::HookEnteringFault, std::nullopt, !request.sent_in_any_mode};
    }
    if (request.makes_safe) {
        return {Kind::HookMakingSafe, std::nullopt, false};
    }
    return {Kind::HookTowardActuation, request.fault_requests_at_transition, false};
}

}  // namespace

void CallRouter::log_call_record(const CallRequest& request, const std::string& function_name,
                                 const std::map<std::string, values::Value>& args, const std::string& result) {
    std::string formatted;
    for (const auto& [name, value] : args) {
        formatted += (formatted.empty() ? "" : ", ") + name + "=" + format_value(value);
    }
    const std::string record = std::format("call {} {}({}) from {}: {}", request.device_handle, function_name,
                                           formatted, call_source(request), result);
    if (request.is_behavior_tree) {
        std::lock_guard<std::mutex> lock(last_tree_record_mutex_);
        auto& last = last_tree_record_[request.device_handle + " " + function_name];
        if (last == record) {
            return;
        }
        last = record;
    }
    LOG_INFO("[CallRouter] " << record);
}

CallRouter::CallRouter(const registry::DeviceRegistry& registry, state::StateCache& state_cache)
    : registry_(registry), state_cache_(state_cache) {}

void CallRouter::set_mode_manager(automation::ModeManager* mode_manager, const std::string& gating_policy) {
    mode_manager_ = mode_manager;
    manual_gating_policy_ = gating_policy;
}

void CallRouter::set_actuation_latch(const IActuationLatch* latch) { actuation_latch_ = latch; }

StopMark CallRouter::stop_mark() const { return actuation_latch_ == nullptr ? StopMark{} : actuation_latch_->mark(); }

bool CallRouter::is_stale(const StopMark& mark) const {
    return actuation_latch_ != nullptr && actuation_latch_->is_stale(mark);
}

void CallRouter::set_device_loss_latch(const state::IDeviceLossLatch* latch) { device_loss_latch_ = latch; }

std::optional<Authority> CallRouter::read_authority() const {
    Authority authority;
    if (actuation_latch_ != nullptr) {
        const auto counted = actuation_latch_->stops();
        authority.stop = read_stop(*actuation_latch_);
        if (authority.stop->stops != counted) {
            return std::nullopt;
        }
    }
    if (mode_manager_ != nullptr) {
        authority.mode = mode_manager_->authority_reading();
    }
    if (device_loss_latch_ != nullptr) {
        authority.lost_devices = device_loss_latch_->latched();
    }
    return authority;
}

void CallRouter::compare_with_unit(const char* kind, const std::optional<Authority>& before,
                                   const std::function<std::optional<Refusal>(const Authority&)>& unit, bool refused,
                                   const CallResult& result) const {
    // A stop that engages between the latch and the count of one reading, and
    // is cleared before the other, would leave both readings the same while
    // the router saw it; the count read on either side of the latch shows it.
    // A device's loss latch that changes and changes back between the two
    // readings can still read the same: lost and re-armed, or re-armed and
    // lost, within one check. Re-arming follows a change into AUTO.
    const auto after = before ? read_authority() : std::nullopt;
    if (!before || !after || *after != *before) {
        registry::check::count(std::format("{} skipped", kind).c_str());
        return;
    }
    const std::optional<Refusal> own =
        refused ? std::optional<Refusal>(Refusal{result.error_message, result.status_code, result.automation_stopped})
                : std::nullopt;
    registry::check::compare(kind, describe(own), describe(unit(*before)));
}

bool CallRouter::automation_stopped_refuses(const CallRequest& request, CallResult& result) const {
    if (request.safe_state || !request.is_behavior_tree || mode_manager_ == nullptr ||
        mode_manager_->automation_may_dispatch()) {
        return false;
    }
    result.error_message = "Automation has stopped: the runtime is leaving or has left AUTO";
    result.status_code = values::Status::FailedPrecondition;
    result.automation_stopped = true;
    LOG_WARN("[CallRouter] " << result.error_message << " (" << request.device_handle << ")");
    return true;
}

bool CallRouter::mode_gates_refuse(const CallRequest& request, CallResult& result) const {
    if (request.safe_state || mode_manager_ == nullptr) {
        return false;
    }
    // A hook of a transition that moves toward actuation, once a FAULT has been
    // requested since that transition began: FAULT's hooks have the last word
    // (#775). Checked again after each wait, like every gate here.
    if (request.fault_requests_at_transition.has_value() &&
        mode_manager_->fault_requested_since(*request.fault_requests_at_transition)) {
        result.error_message = "Refused: a FAULT was requested during this transition";
        result.status_code = values::Status::FailedPrecondition;
        LOG_WARN("[CallRouter] " << request.device_handle << ": " << result.error_message);
        return true;
    }
    // Block control operations in IDLE mode. E-stop safe-state actions bypass
    // gating so the ladder can still drive actuators to a safe state, and so do
    // most hooks on an entry to FAULT (#1207).
    if (!request.sent_in_any_mode && mode_manager_->is_idle()) {
        result.error_message = "Control operations blocked in IDLE mode";
    } else if (!request.is_automated && manual_gating_policy_ == "BLOCK" &&
               mode_manager_->current_mode() == automation::RuntimeMode::AUTO) {
        result.error_message = "Manual call blocked in AUTO mode (policy: BLOCK)";
    } else {
        return false;
    }
    result.status_code = values::Status::FailedPrecondition;
    LOG_WARN("[CallRouter] " << result.error_message);
    return true;
}

std::optional<std::string> CallRouter::modes_excluding(const registry::FunctionSpec& spec, const std::string& mode) {
    return control::modes_excluding(spec.allowed_modes, mode);
}

bool CallRouter::allowed_modes_refuse(const CallRequest& request, const registry::FunctionSpec& spec,
                                      const std::string& resolved_function_name, CallResult& result) const {
    if (request.safe_state || request.sent_in_any_mode) {
        return false;
    }
    const std::string mode =
        mode_manager_ != nullptr ? automation::mode_to_string(mode_manager_->current_mode()) : std::string("MANUAL");
    const auto modes = modes_excluding(spec, mode);
    if (!modes) {
        return false;
    }
    result.error_message =
        std::format("{} is allowed only in {}; the runtime is in {}", resolved_function_name, *modes, mode);
    result.status_code = values::Status::FailedPrecondition;
    LOG_WARN("[CallRouter] " << request.device_handle << ": " << result.error_message);
    return true;
}

bool CallRouter::refused_since_admitted(const CallRequest& request, const registry::FunctionSpec& spec,
                                        const std::string& resolved_function_name, const StopMark& asked,
                                        CallResult& result) const {
    const std::optional<Authority> before = registry::check::enabled() ? read_authority() : std::nullopt;
    const bool refused = [&] {
        // An e-stop could have engaged (and its ladder run to completion for this
        // provider) while this call waited; without this check an actuating call
        // would land after the safe state was applied. Safe-state calls are exempt.
        // The tree is not charged a failed call here or for a stale one below, as
        // neither says anything about the device, and the stop ends AUTO (#1195).
        if (latch_holds(request, spec)) {
            result.error_message = "Actuation latched by e-stop (POST /v0/estop/clear to release)";
            result.status_code = values::Status::FailedPrecondition;
            result.automation_stopped = request.is_behavior_tree;
            LOG_WARN("[CallRouter] " << result.error_message);
            return true;
        }

        // Or it has been cleared again (#1196), see StopMark. Asked after the latch:
        // a stop that comes and is cleared between the two shows here.
        if (!request.safe_state && !request.makes_safe && registry::is_actuating(spec) && is_stale(asked)) {
            result.error_message = "Refused: this call is from before a stop, or from while it held; it was not sent";
            result.status_code = values::Status::FailedPrecondition;
            result.automation_stopped = request.is_behavior_tree;
            LOG_WARN("[CallRouter] " << result.error_message << " (" << request.device_handle << ")");
            return true;
        }

        // The mode may have changed (#762). Automation is refused from the moment a
        // transition out of AUTO starts, while the mode still reads AUTO, so a tree
        // command cannot land after a before-hook made the output safe. Safe-state
        // calls are exempt so the ladder can always run.
        if (automation_stopped_refuses(request, result) || mode_gates_refuse(request, result) ||
            allowed_modes_refuse(request, spec, resolved_function_name, result)) {
            return true;
        }

        // The device could have gone unreachable, and the tree's command would land
        // on a device nobody has re-armed.
        if (!request.safe_state && request.is_behavior_tree && device_loss_latch_ != nullptr &&
            device_loss_latch_->is_latched(request.device_handle) && registry::is_actuating(spec)) {
            result.error_message =
                "Device was unreachable and has not been re-armed; once a read succeeds, re-enter AUTO to resume "
                "automation";
            result.status_code = values::Status::FailedPrecondition;
            LOG_WARN("[CallRouter] " << result.error_message << " (" << request.device_handle << ")");
            return true;
        }
        return false;
    }();
    if (registry::check::enabled()) {
        compare_with_unit(
            "admit_since", before,
            [&](const Authority& authority) {
                return admit_since(authority, caller_of(request), spec, resolved_function_name, request.device_handle,
                                   asked, manual_gating_policy_ == "BLOCK");
            },
            refused, result);
    }
    return refused;
}

CallResult CallRouter::execute_call(const CallRequest& request, registry::ProviderRegistry& provider_registry) {
    CallResult result;
    result.success = false;

    // Before the first look at the latch: see StopMark.
    const StopMark mark = request.asked ? *request.asked : stop_mark();

    // Dynamic gating lives here, not in validate_call(). That keeps the
    // validation-only path useful for static checks while reserving runtime
    // mode/provider availability enforcement for real execution. Asked first, so
    // a tree call refused because AUTO ended is always classified as that (#762).
    const std::optional<Authority> before_mode = registry::check::enabled() ? read_authority() : std::nullopt;
    const bool refused_by_mode = automation_stopped_refuses(request, result) || mode_gates_refuse(request, result);
    if (registry::check::enabled()) {
        compare_with_unit(
            "admit_mode", before_mode,
            [&](const Authority& authority) {
                return admit_mode(authority, caller_of(request), manual_gating_policy_ == "BLOCK");
            },
            refused_by_mode, result);
    }
    if (refused_by_mode) {
        return result;
    }

    // Parse device handle
    std::string provider_id, device_id;
    if (!parse_device_handle(request.device_handle, provider_id, device_id, result.error_message)) {
        result.status_code = values::Status::InvalidArgument;
        return result;
    }

    // The session, its availability and the device all come from one published
    // inventory, held until the call returns (#1131).
    const auto inventory = provider_registry.inventory();
    const registry::PublishedProvider* published = inventory->find_provider(provider_id);
    std::shared_ptr<provider::Provider> provider = published == nullptr ? nullptr : published->session;
    if (provider && published->withdrawn) {
        // Withdrawn for a restart (#1131): refused before it waits, as an
        // unavailable session is below.
        result.error_message = "Provider not available: " + provider_id;
        result.status_code = values::Status::Unavailable;
        LOG_ERROR("[CallRouter] " << result.error_message);
        return result;
    }
    if (provider) {
        result.checked_generation = published->generation;
    }
    if (!provider) {
        result.error_message = "Provider not found: " + provider_id;
        result.status_code = values::Status::NotFound;
        LOG_ERROR("[CallRouter] " << result.error_message);
        return result;
    }

    if (!provider->is_available()) {
        result.error_message = "Provider not available: " + provider_id;
        result.status_code = values::Status::Unavailable;
        LOG_ERROR("[CallRouter] " << result.error_message);
        return result;
    }

    // Get device and function spec for function_id
    const registry::RegisteredDevice* device_entry = inventory->find_device(provider_id, device_id);
    if (device_entry == nullptr) {
        result.error_message = "Device not found in registry";
        result.status_code = values::Status::NotFound;
        return result;
    }
    const auto& device = *device_entry;

    const registry::FunctionSpec* func_spec = nullptr;
    std::string resolved_function_name;
    if (!resolve_function_spec(device, request, func_spec, resolved_function_name, result.error_message)) {
        if (result.error_message.find("not found") != std::string::npos) {
            result.status_code = values::Status::NotFound;
        } else {
            result.status_code = values::Status::InvalidArgument;
        }
        return result;
    }

    // Refuse a call outside the function's declared allowed_modes (#566), for
    // manual, behaviour-tree and mode-hook calls alike: the runtime is the
    // protocol's authoritative enforcer. Safe-state calls are exempt so the
    // ladder can always drive outputs safe, and so are most hooks on an entry to
    // FAULT (CallRequest::sent_in_any_mode). Without automation there is no
    // mode manager and the runtime is under manual control, so the call is judged
    // as MANUAL. AUTO may have ended since the first gate; that is not a refusal
    // of this function (#762).
    const std::optional<Authority> before_function = registry::check::enabled() ? read_authority() : std::nullopt;
    const bool refused_by_function = [&] {
        if (automation_stopped_refuses(request, result) ||
            allowed_modes_refuse(request, *func_spec, resolved_function_name, result)) {
            return true;
        }

        // Refuse actuating calls while the e-stop latch is engaged. Fail closed:
        // only a function declared READ passes (registry::is_actuating), so CONFIG
        // and unclassified functions are refused too. Safe-state actions are
        // unaffected.
        if (latch_holds(request, *func_spec)) {
            result.error_message = "Actuation latched by e-stop (POST /v0/estop/clear to release)";
            result.status_code = values::Status::FailedPrecondition;
            result.automation_stopped = request.is_behavior_tree;
            LOG_WARN("[CallRouter] " << result.error_message);
            return true;
        }

        // Refuse behaviour-tree calls to a device that went unreachable and has not
        // been re-armed (#285). Without this, a device that loses power and returns
        // is re-commanded by the tree's keepalive -- measured at ~1.4 s after power
        // returned on the reference rig -- which is the machine restarting because
        // power came back rather than because anyone decided it should.
        //
        // Scoped to `is_behavior_tree`, NOT `is_automated`: mode-transition hooks
        // set the latter too, and refusing them vetoes the very MANUAL -> AUTO
        // transition that clears this latch.
        if (!request.safe_state && request.is_behavior_tree && device_loss_latch_ != nullptr &&
            device_loss_latch_->is_latched(request.device_handle) && registry::is_actuating(*func_spec)) {
            result.error_message =
                "Device was unreachable and has not been re-armed; once a read succeeds, re-enter AUTO to resume "
                "automation";
            result.status_code = values::Status::FailedPrecondition;
            LOG_WARN("[CallRouter] " << result.error_message << " (" << request.device_handle << ")");
            return true;
        }
        return false;
    }();
    if (registry::check::enabled()) {
        compare_with_unit(
            "admit_function", before_function,
            [&](const Authority& authority) {
                return admit_function(authority, caller_of(request), *func_spec, resolved_function_name,
                                      request.device_handle);
            },
            refused_by_function, result);
    }
    if (refused_by_function) {
        return result;
    }

    // Reconcile integer signedness against the resolved spec BEFORE validating.
    // A config-authored argument carries no declared type (YAML integers all
    // arrive as int64), so a uint64 parameter would otherwise be uncallable from
    // a hook. Widening only; out-of-range is an error, never a wrap.
    std::map<std::string, values::Value> args = request.args;
    if (!coerce_arguments(*func_spec, args, result.error_message)) {
        result.status_code = values::Status::InvalidArgument;
        LOG_WARN("[CallRouter] Coercion failed: " << result.error_message);
        return result;
    }

    // Validate function arguments after selector resolution.
    if (!validate_arguments(*func_spec, args, result.error_message)) {
        result.status_code = values::Status::InvalidArgument;
        LOG_WARN("[CallRouter] Validation failed: " << result.error_message);
        return result;
    }

    // The gates once before the wait for the provider's turn, so a call that
    // can no longer run does not queue behind the exchanges ahead of it. They
    // are asked again once it has the turn, which is what decides (#1004).
    if (refused_since_admitted(request, *func_spec, resolved_function_name, mark, result)) {
        return result;
    }

    const std::string interval_key = request.device_handle + "/" + std::to_string(func_spec->function_id);

    // Asked by the session once the call has the provider's turn (#1004,
    // #1117): the gates again, then the min_interval_ms check (#566), its
    // clock read and the record of the dispatch, together under
    // last_dispatch_mutex_, so two calls cannot both pass the interval. A call
    // is refused, not deferred, so the caller decides whether to retry.
    // Safe-state calls and hooks into FAULT or out of AUTO (#1201, #1212) are
    // exempt, and are still recorded. A session that fails the call without
    // asking (one no longer healthy) has not dispatched it, and the failure is
    // its own.
    bool asked = false;
    const auto may_dispatch = [&] {
        asked = true;
        // K2 for the inventory (#1131): sent only to the provider it was
        // checked against. A withdraw or publish since gives a new generation.
        const auto published_now = provider_registry.inventory();
        const registry::PublishedProvider* current = published_now->find_provider(provider_id);
        if (current == nullptr || current->generation != result.checked_generation) {
            result.error_message = std::format(
                "Provider {} was withdrawn for a restart while this call waited; nothing was sent", provider_id);
            result.status_code = values::Status::Unavailable;
            LOG_WARN("[CallRouter] " << request.device_handle << ": " << result.error_message);
            return false;
        }
        if (refused_since_admitted(request, *func_spec, resolved_function_name, mark, result)) {
            return false;
        }
        if (func_spec->min_interval_ms > 0) {
            const auto now = std::chrono::steady_clock::now();
            std::lock_guard<std::mutex> lock(last_dispatch_mutex_);
            const auto last = last_dispatch_.find(interval_key);
            if (!request.safe_state && !request.passes_min_interval && last != last_dispatch_.end()) {
                const auto interval = std::chrono::milliseconds(func_spec->min_interval_ms);
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - last->second);
                if (elapsed < interval) {
                    result.error_message =
                        std::format("{} may be called once every {} ms; retry in {} ms", resolved_function_name,
                                    func_spec->min_interval_ms, (interval - elapsed).count());
                    result.status_code = values::Status::FailedPrecondition;
                    LOG_WARN("[CallRouter] " << request.device_handle << ": " << result.error_message);
                    return false;
                }
            }
            last_dispatch_[interval_key] = now;
        }
        result.dispatched = true;
        return true;
    };

    // Forward call to provider. Its result carries this call's own failure,
    // not the provider's last one: a poll can run its exchange between this
    // one releasing the session and us looking (#950).
    const auto priority = request.stop ? provider::Priority::Stop : provider::Priority::Rest;
    auto called = provider->call(device_id, *func_spec, args, may_dispatch, priority);
    if (!called) {
        if (asked && !result.dispatched) {
            return result;  // refused, and may_dispatch said why
        }
        const provider::ExchangeError& failure = called.error();
        result.error_message = "Provider call failed: " + failure.message;
        result.status_code = failure.code;
        result.may_have_been_written = failure.may_have_been_written;
        log_call_record(request, resolved_function_name, args, values::status_name(result.status_code));
        LOG_ERROR("[CallRouter] Call failed: " << result.error_message
                                               << " (Code: " << static_cast<int>(result.status_code) << ")");
        return result;
    }

    log_call_record(request, resolved_function_name, args, "OK");
    result.may_have_been_written = true;

    // Post-call state update: immediate poll of affected device. A stop waits
    // for it before its next call, so it goes ahead as the call did (#986).
    state_cache_.poll_device_now(request.device_handle, provider_registry, priority);

    result.results = std::move(called.value().results);
    result.success = true;
    return result;
}

bool CallRouter::may_send_again(const CallRequest& request, const CallResult& result,
                                registry::ProviderRegistry& provider_registry) const {
    if (result.success || result.may_have_been_written || result.checked_generation == 0) {
        return false;
    }
    std::string provider_id, device_id, error;
    if (!parse_device_handle(request.device_handle, provider_id, device_id, error)) {
        return false;
    }
    const auto inventory = provider_registry.inventory();
    const registry::PublishedProvider* published = inventory->find_provider(provider_id);
    return published != nullptr && published->session != nullptr && !published->withdrawn &&
           published->generation != result.checked_generation;
}

CallResult CallRouter::execute_making_safe(const CallRequest& request, registry::ProviderRegistry& provider_registry) {
    auto result = execute_call(request, provider_registry);
    if ((request.safe_state || request.fault_entry_hook) && may_send_again(request, result, provider_registry)) {
        LOG_WARN("[CallRouter] " << request.device_handle << ": provider published again while the call waited ("
                                 << result.error_message << "); sending it again");
        result = execute_call(request, provider_registry);
    }
    return result;
}

bool CallRouter::latch_holds(const CallRequest& request, const registry::FunctionSpec& spec) const {
    return !request.safe_state && actuation_latch_ != nullptr && actuation_latch_->is_engaged() &&
           registry::is_actuating(spec);
}

bool CallRouter::latch_refuses(const CallRequest& request) const {
    if (request.safe_state || actuation_latch_ == nullptr || !actuation_latch_->is_engaged()) {
        return false;
    }
    std::string provider_id, device_id, error;
    if (!parse_device_handle(request.device_handle, provider_id, device_id, error)) {
        return false;
    }
    const auto inventory = registry_.inventory();
    const registry::RegisteredDevice* device = inventory->find_device(provider_id, device_id);
    if (device == nullptr) {
        return false;
    }
    const registry::FunctionSpec* func_spec = nullptr;
    std::string resolved_function_name;
    if (!resolve_function_spec(*device, request, func_spec, resolved_function_name, error)) {
        return false;
    }
    return latch_holds(request, *func_spec);
}

bool CallRouter::validate_call(const CallRequest& request, std::string& error) const {
    return validate_call_impl(*registry_.inventory(), request, error, nullptr);
}

bool CallRouter::validate_call(const CallRequest& request, std::string& error, ArgumentFault& argument_fault) const {
    argument_fault = ArgumentFault::None;
    return validate_call_impl(*registry_.inventory(), request, error, &argument_fault);
}

bool CallRouter::validate_call(const registry::Inventory& inventory, const CallRequest& request,
                               std::string& error) const {
    return validate_call_impl(inventory, request, error, nullptr);
}

bool CallRouter::validate_call_impl(const registry::Inventory& inventory, const CallRequest& request,
                                    std::string& error, ArgumentFault* argument_fault) const {
    // Check device exists
    if (inventory.find_device(request.device_handle) == nullptr) {
        error = "Device not found: " + request.device_handle;
        return false;
    }

    // Parse device handle
    std::string provider_id, device_id;
    if (!parse_device_handle(request.device_handle, provider_id, device_id, error)) {
        return false;
    }

    // Get device
    const registry::RegisteredDevice* device_entry = inventory.find_device(provider_id, device_id);
    if (device_entry == nullptr) {
        error = "Device not found in registry: " + request.device_handle;
        return false;
    }
    const auto& device = *device_entry;

    // Resolve function selector (ID or name)
    const registry::FunctionSpec* func_spec = nullptr;
    std::string resolved_function_name;
    if (!resolve_function_spec(device, request, func_spec, resolved_function_name, error)) {
        return false;
    }

    // Mirror execute_call: coerce integer signedness against the spec first, so a
    // dry-run validation accepts exactly what a real dispatch would.
    std::map<std::string, values::Value> args = request.args;
    if (!coerce_arguments(*func_spec, args, error)) {
        // A value that cannot be converted to the argument's type is wrong in
        // the config as a wrong type is, so startup preflight refuses it too
        // (review of #911).
        if (argument_fault != nullptr) {
            *argument_fault = ArgumentFault::Unconvertible;
        }
        return false;
    }

    // Validate arguments
    if (!validate_arguments(*func_spec, args, error, argument_fault)) {
        return false;
    }

    return true;
}

bool CallRouter::coerce_arguments(const registry::FunctionSpec& spec, std::map<std::string, values::Value>& args,
                                  std::string& error) const {
    using ValueType = values::ValueType;

    // Integers exactly representable as a double. Past this, int64 -> double
    // silently rounds, and a setpoint arriving at the hardware as a different
    // number than the operator wrote is the failure this change exists to stop.
    static constexpr int64_t kMaxExactDouble = 1LL << 53;

    // Driven off the spec's own arg list rather than a name->spec index: these
    // lists are single digits long, and it avoids duplicating the map that
    // validate_arguments already builds a few lines later.
    for (const auto& arg_spec : spec.args) {
        auto it = args.find(arg_spec.name);
        if (it == args.end()) {
            // Absent: validate_arguments reports it as missing-if-required, which
            // names the real problem better than anything this pass could say.
            continue;
        }
        auto& arg_value = it->second;
        const auto& arg_name = arg_spec.name;

        switch (arg_spec.type) {
            // int64 -> uint64. The only unrepresentable case is a negative, which
            // is a genuine authoring error: refuse rather than wrap to a huge duty.
            case ValueType::Uint64:
                if (const auto* held = std::get_if<int64_t>(&arg_value)) {
                    const int64_t raw = *held;
                    if (raw < 0) {
                        error = "Argument '" + arg_name + "': " + std::to_string(raw) +
                                " is negative but the parameter is uint64";
                        return false;
                    }
                    arg_value = static_cast<uint64_t>(raw);
                }
                break;

            // uint64 -> int64, for callers sending an unsigned value to a signed
            // parameter. Refuse above INT64_MAX rather than wrapping negative.
            case ValueType::Int64:
                if (const auto* held = std::get_if<uint64_t>(&arg_value)) {
                    const uint64_t raw = *held;
                    if (raw > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
                        error = "Argument '" + arg_name + "': " + std::to_string(raw) +
                                " exceeds the maximum of an int64 parameter";
                        return false;
                    }
                    arg_value = static_cast<int64_t>(raw);
                }
                break;

            // Integer -> double. Without this the fix is asymmetric on a single
            // physical device: a device whose duty is uint64 and whose
            // setpoints are double would accept `duty1_pct: 0` but not
            // `setpoint1_c: 0`. Writing a plain 0 is the obvious way to express
            // a safe value.
            case ValueType::Double:
                if (const auto* held = std::get_if<int64_t>(&arg_value)) {
                    const int64_t raw = *held;
                    if (raw > kMaxExactDouble || raw < -kMaxExactDouble) {
                        error = "Argument '" + arg_name + "': " + std::to_string(raw) +
                                " cannot be represented exactly as a double";
                        return false;
                    }
                    arg_value = static_cast<double>(raw);
                } else if (const auto* unsigned_held = std::get_if<uint64_t>(&arg_value)) {
                    const uint64_t raw = *unsigned_held;
                    if (raw > static_cast<uint64_t>(kMaxExactDouble)) {
                        error = "Argument '" + arg_name + "': " + std::to_string(raw) +
                                " cannot be represented exactly as a double";
                        return false;
                    }
                    arg_value = static_cast<double>(raw);
                }
                break;

            // Deliberately no narrowing: double -> integer would discard a
            // fractional part the author wrote on purpose. Left to
            // validate_arguments to reject as a type mismatch.
            default:
                break;
        }
    }

    return true;
}

bool CallRouter::validate_function_exists(const registry::RegisteredDevice& device, const std::string& function_name,
                                          const registry::FunctionSpec*& out_spec, std::string& error) const {
    auto it = device.capabilities.functions_by_id.find(function_name);
    if (it == device.capabilities.functions_by_id.end()) {
        error = "Function not found: " + function_name + " on device " + device.get_handle();
        return false;
    }
    out_spec = &it->second;
    return true;
}

bool CallRouter::resolve_function_spec(const registry::RegisteredDevice& device, const CallRequest& request,
                                       const registry::FunctionSpec*& out_spec, std::string& out_function_name,
                                       std::string& error) const {
    out_spec = nullptr;
    out_function_name.clear();

    // If the caller supplied a numeric selector, resolve that first and require
    // any accompanying name to agree. This catches stale UI/client mappings
    // without forcing all callers to send both selectors.
    if (request.function_id != 0) {
        for (const auto& [name, spec] : device.capabilities.functions_by_id) {
            if (spec.function_id == request.function_id) {
                out_spec = &spec;
                out_function_name = name;
                break;
            }
        }

        if (out_spec == nullptr) {
            error = "Function ID not found: " + std::to_string(request.function_id);
            return false;
        }

        if (!request.function_name.empty() && request.function_name != out_function_name) {
            error = "Function selector mismatch: function_id " + std::to_string(request.function_id) + " maps to '" +
                    out_function_name + "', not '" + request.function_name + "'";
            return false;
        }

        return true;
    }

    if (request.function_name.empty()) {
        error = "Missing function selector (function_id or function_name)";
        return false;
    }

    if (!validate_function_exists(device, request.function_name, out_spec, error)) {
        return false;
    }

    out_function_name = request.function_name;
    return true;
}

bool CallRouter::validate_arguments(const registry::FunctionSpec& spec,
                                    const std::map<std::string, values::Value>& args, std::string& error,
                                    ArgumentFault* argument_fault) const {
    // Build arg name to ArgSpec map for validation
    std::unordered_map<std::string, const registry::ArgSpec*> spec_map;
    for (const auto& arg_spec : spec.args) {
        spec_map[arg_spec.name] = &arg_spec;
    }

    // A caller asking about type mismatches (startup preflight) is told of one
    // even when a missing or an unknown argument would fail first: preflight
    // refuses startup on a mismatch, and another fault in the same call hid it
    // (review of #896).
    if (argument_fault != nullptr) {
        for (const auto& [arg_name, arg_value] : args) {
            const auto spec_it = spec_map.find(arg_name);
            if (spec_it != spec_map.end() && !validate_argument_type(*spec_it->second, arg_value, error)) {
                *argument_fault = ArgumentFault::TypeMismatch;
                std::string message("Argument '");
                message.append(arg_name);
                message.append("': ");
                message.append(error);
                error = std::move(message);
                return false;
            }
        }
    }

    // Check all required arguments are present
    for (const auto& arg_spec : spec.args) {
        if (arg_spec.required && args.find(arg_spec.name) == args.end()) {
            error = "Missing required argument: " + arg_spec.name;
            return false;
        }
    }

    // Validate provided arguments
    for (const auto& [arg_name, arg_value] : args) {
        // Check that argument is expected
        auto spec_it = spec_map.find(arg_name);
        if (spec_it == spec_map.end()) {
            error = "Unknown argument: " + arg_name;
            return false;
        }

        const auto& arg_spec = *spec_it->second;

        // Type validation
        if (!validate_argument_type(arg_spec, arg_value, error)) {
            if (argument_fault != nullptr) {
                *argument_fault = ArgumentFault::TypeMismatch;
            }
            std::string message;
            message.reserve(arg_name.size() + error.size() + 14);
            message.append("Argument '");
            message.append(arg_name);
            message.append("': ");
            message.append(error);
            error = std::move(message);
            return false;
        }

        // Range validation for numeric types
        if (!validate_argument_range(arg_spec, arg_value, error)) {
            std::string message;
            message.reserve(arg_name.size() + error.size() + 14);
            message.append("Argument '");
            message.append(arg_name);
            message.append("': ");
            message.append(error);
            error = std::move(message);
            return false;
        }
    }

    return true;
}

bool CallRouter::validate_argument_type(const registry::ArgSpec& spec, const values::Value& value,
                                        std::string& error) const {
    const values::ValueType expected = spec.type;
    if (expected == values::ValueType::Unspecified) {
        error = "Unknown type in ArgSpec";
        return false;
    }
    if (values::type_of(value) != expected) {
        error = std::string("Type mismatch: expected ") + values::value_type_name(expected) + ", got " +
                values::value_type_name(values::type_of(value));
        return false;
    }

    return true;
}

bool CallRouter::validate_argument_range(const registry::ArgSpec& spec, const values::Value& value,
                                         std::string& error) const {
    using ValueType = values::ValueType;

    switch (spec.type) {
        case ValueType::Double: {
            const double val = std::get<double>(value);
            bool has_min = spec.min_double.has_value();
            bool has_max = spec.max_double.has_value();

            if (has_min && val < *spec.min_double) {
                std::ostringstream oss;
                oss << "Value " << val << " below minimum " << *spec.min_double;
                error = oss.str();
                return false;
            }
            if (has_max && val > *spec.max_double) {
                std::ostringstream oss;
                oss << "Value " << val << " above maximum " << *spec.max_double;
                error = oss.str();
                return false;
            }
            break;
        }
        case ValueType::Int64: {
            const int64_t val = std::get<int64_t>(value);
            bool has_min = spec.min_int64.has_value();
            bool has_max = spec.max_int64.has_value();

            if (has_min && val < *spec.min_int64) {
                std::ostringstream oss;
                oss << "Value " << val << " below minimum " << *spec.min_int64;
                error = oss.str();
                return false;
            }
            if (has_max && val > *spec.max_int64) {
                std::ostringstream oss;
                oss << "Value " << val << " above maximum " << *spec.max_int64;
                error = oss.str();
                return false;
            }
            break;
        }
        case ValueType::Uint64: {
            const uint64_t val = std::get<uint64_t>(value);
            bool has_min = spec.min_uint64.has_value();
            bool has_max = spec.max_uint64.has_value();

            if (has_min && val < *spec.min_uint64) {
                std::ostringstream oss;
                oss << "Value " << val << " below minimum " << *spec.min_uint64;
                error = oss.str();
                return false;
            }
            if (has_max && val > *spec.max_uint64) {
                std::ostringstream oss;
                oss << "Value " << val << " above maximum " << *spec.max_uint64;
                error = oss.str();
                return false;
            }
            break;
        }
        case ValueType::String: {
            const auto& allowed = spec.allowed_values;
            const auto& text = std::get<std::string>(value);
            if (!allowed.empty() && std::find(allowed.begin(), allowed.end(), text) == allowed.end()) {
                std::string list;
                for (const auto& candidate : allowed) {
                    if (!list.empty()) list += ", ";
                    list += candidate;
                }
                error = std::format("Value '{}' not in allowed values: {}", text, list);
                return false;
            }
            break;
        }
        default:
            // No range validation for bool, bytes
            break;
    }

    return true;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
bool CallRouter::parse_device_handle(const std::string& device_handle, std::string& provider_id, std::string& device_id,
                                     std::string& error) const {
    // Device handle format: "provider_id/device_id"
    auto slash_pos = device_handle.find('/');
    if (slash_pos == std::string::npos) {
        error = "Invalid device handle format (expected 'provider/device'): " + device_handle;
        return false;
    }

    provider_id = device_handle.substr(0, slash_pos);
    device_id = device_handle.substr(slash_pos + 1);

    if (provider_id.empty() || device_id.empty()) {
        error = "Invalid device handle (empty provider or device): " + device_handle;
        return false;
    }

    return true;
}

}  // namespace control
}  // namespace anolis
