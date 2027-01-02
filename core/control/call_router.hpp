#pragma once

/**
 * @file call_router.hpp
 * @brief Validated control-path entry point for device function calls.
 */

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "control/authority.hpp"
#include "control/i_actuation_latch.hpp"
#include "provider/provider_session.hpp"
#include "registry/device_registry.hpp"
#include "registry/inventory.hpp"
#include "registry/provider_registry.hpp"
#include "state/state_cache.hpp"
#include "values/status.hpp"
#include "values/value.hpp"

namespace anolis {

// Forward declarations
namespace automation {
class ModeManager;
}

namespace state {
class IDeviceLossLatch;
}  // namespace state

namespace control {

/**
 * @brief High-level request for executing a device function.
 *
 * Callers may identify the target function by `function_id`, `function_name`,
 * or both. When both are supplied they must resolve to the same function.
 */
struct CallRequest {
    std::string device_handle;  // "provider_id/device_id"
    uint32_t function_id = 0;   // Optional selector used by HTTP API
    std::string function_name;  // Optional selector used by automation/internal callers
    std::map<std::string, values::Value> args;
    bool is_automated = false;  // true if called from BT automation, false if manual (HTTP/UI)
    // True only for calls issued by the behaviour tree's control loop. Narrower
    // than `is_automated`, which mode-transition hooks also set: the device-loss
    // latch must block the tree without blocking the hooks that re-arm it (#285).
    bool is_behavior_tree = false;
    // true only for e-stop safe-state actions, the FAULT hooks a software stop
    // makes itself included (#1195). Bypasses IDLE/AUTO gating and the
    // actuation latch so the safe-state ladder can still drive actuators while
    // the latch blocks every other actuating call. Never stale (see StopMark).
    // Never set from an HTTP call.
    bool safe_state = false;
    // True for a mode-transition hook call on an entry into FAULT. The e-stop
    // latch refuses it like any other call; the runtime then notes it as not
    // made (#648). Never set from an HTTP call.
    bool fault_entry_hook = false;
    // True for a hook of a change into FAULT (#1201) or out of AUTO (#1212): it
    // may come right after the tree has written the output. Passes
    // min_interval_ms, and is still recorded. Never set from an HTTP call.
    bool passes_min_interval = false;
    // True for a fault_entry_hook unless its hook is for leaving IDLE or MANUAL
    // to any mode. Passes the IDLE gate (#1207) and allowed_modes (#1201), so an output
    // is turned off whatever the mode. Never set from an HTTP call.
    bool sent_in_any_mode = false;
    // True only for a software stop's own calls: they go ahead of every other
    // request that waits for the provider (#986). Narrower than `safe_state`, which the startup safe state and
    // re-asserts also set. Never set from an HTTP call.
    bool stop = false;
    // Set on a hook call of an ordinary transition that moves toward
    // actuation: the count of FAULT requests when that transition was
    // requested. The call is refused once a FAULT has been requested since, so
    // it cannot act after FAULT's hooks (#775). Never set from an HTTP call.
    std::optional<std::uint64_t> fault_requests_at_transition;
    // How the stop stood when this call was asked for or decided, for a caller
    // that knows it from before the call: HTTP, the behaviour tree, a mode hook.
    // Unset, execute_call takes it on entry. See StopMark for the rule.
    std::optional<StopMark> asked;
    // True for a hook of a transition that does not move toward actuation: into
    // FAULT, out of AUTO or into IDLE. By convention it makes outputs safe, so
    // it is still sent after a stop and its clear. Never set from an HTTP call.
    bool makes_safe = false;
};

/**
 * @brief Result of a routed device call.
 *
 * On failure, `success` is false and `status_code` / `error_message` describe
 * the reason.
 */
struct CallResult {
    bool success;
    std::string error_message;
    values::Status status_code = values::Status::Ok;
    // True once the call was sent to its provider; false for a call refused
    // before that, by resolution, argument validation or gating (#616).
    bool dispatched = false;
    // True for a behaviour-tree call refused because AUTO has ended or is
    // ending (#762), or because of a stop: its latch holds, or the call is from
    // before it. It says nothing about the device, so automation does not count
    // it as a failed call.
    bool automation_stopped = false;
    // The provider's generation the call was checked against (#1131).
    std::uint64_t checked_generation = 0;
    // Whether the request may have reached the provider: true once it
    // succeeded, or when the session's error says so (#1131).
    bool may_have_been_written = false;
    // What the provider returned, by name, when the call succeeded (#722).
    std::map<std::string, values::Value> results;
};

/**
 * @brief Unified control path for validated device function calls.
 *
 * CallRouter resolves device and function selectors against the registry,
 * enforces runtime mode gating, serializes calls per provider, forwards the
 * provider RPC, and triggers a best-effort post-call cache refresh.
 *
 * Threading:
 * `execute_call()` is safe for concurrent use. Calls to the same provider are
 * serialized; calls to different providers may proceed concurrently.
 *
 * Invariants:
 * Control actions should enter the runtime through CallRouter rather than
 * direct `provider->call()` use so validation and mode enforcement are not
 * bypassed.
 */
class CallRouter {
public:
    /**
     * @brief Construct the router against the live device registry and state cache.
     */
    CallRouter(const registry::DeviceRegistry &registry, state::StateCache &state_cache);

    /**
     * @brief Attach the runtime mode manager used for gating manual calls.
     *
     * `gating_policy` is expected to be the string form of the configured
     * manual gating policy, typically `BLOCK` or `OVERRIDE`.
     */
    void set_mode_manager(automation::ModeManager *mode_manager, const std::string &gating_policy);

    /**
     * @brief Attach the e-stop actuation latch consulted before actuating calls.
     *
     * While the latch is engaged, actuating calls (fail-closed on unclassified
     * functions) are refused unless the request carries `safe_state`.
     */
    void set_actuation_latch(const IActuationLatch *latch);

    /** @brief IActuationLatch::mark(); a mark of nothing without a latch. */
    StopMark stop_mark() const;

    /** @brief IActuationLatch::is_stale(); false without a latch. */
    bool is_stale(const StopMark &mark) const;

    /**
     * @brief Supply the per-device loss latch (#285).
     *
     * Refuses BEHAVIOUR-TREE calls to a device that went unreachable and has not
     * been re-armed. Deliberately not applied to mode-transition hooks: those
     * carry `is_automated` too, and `AUTO -> MANUAL` is `fail_on_error: true`, so
     * refusing them fails the before-callback and VETOES the transition --
     * stranding the operator in AUTO with no way to re-arm. That is #251's shape,
     * and refusing a zeroing command from a hook has no safety value anyway.
     */
    void set_device_loss_latch(const state::IDeviceLossLatch *latch);

    /**
     * @brief Execute a validated device function call.
     *
     * Error handling:
     * The returned `CallResult` is the full status channel for execution
     * failures, including mode gating, missing providers, validation errors,
     * provider RPC failures, and unavailable providers.
     *
     * On success, the router issues a best-effort immediate cache refresh for
     * the affected device.
     */
    CallResult execute_call(const CallRequest &request, registry::ProviderRegistry &provider_registry);

    /**
     * @brief Whether a call that makes outputs safe may be sent once more,
     *        to the provider published in place of the one it was checked
     *        against (#1131).
     *
     * True when it did not succeed, nothing of it can have reached the
     * provider, and the provider has been published again since, with a session
     * and not withdrawn. Its caller sends it again, worked out from the new
     * inventory; only it knows how the call was built.
     */
    bool may_send_again(const CallRequest &request, const CallResult &result,
                        registry::ProviderRegistry &provider_registry) const;

    /**
     * @brief execute_call, then, for a call that makes outputs safe (a
     *        safe-state call or a hook on an entry to FAULT), once more if
     *        may_send_again says so (#1131).
     *
     * For a call sent as declared, so checking it against the new inventory is
     * all that working it out again needs. A zero, whose arguments come from
     * the function's spec, is built again by its caller instead.
     */
    CallResult execute_making_safe(const CallRequest &request, registry::ProviderRegistry &provider_registry);

    /**
     * @brief Validate device existence, selector resolution, and argument shape.
     *
     * This does not check runtime mode, provider availability, or provider RPC
     * success. It is therefore useful for static validation, but not a full
     * execution preflight.
     */
    bool validate_call(const CallRequest &request, std::string &error) const;

    /** @brief What was wrong with an argument's value, if that is why a call was refused. */
    enum class ArgumentFault {
        None,
        TypeMismatch,   ///< the value is not of the declared type, after the widening coerce_arguments allows
        Unconvertible,  ///< of a type that converts, but outside what the declared type holds (-1 for a uint64)
    };

    /**
     * @brief As validate_call, and also reports whether the refusal was an
     * argument's value. Startup refuses a declared call with such an argument
     * rather than finding out when it fires.
     */
    bool validate_call(const CallRequest &request, std::string &error, ArgumentFault &argument_fault) const;

    /**
     * @brief The modes the function's allowed_modes names, as "MANUAL, IDLE",
     *        if `mode` is not among them; else nothing (#566).
     */
    static std::optional<std::string> modes_excluding(const registry::FunctionSpec &spec, const std::string &mode);

    /**
     * @brief Reconcile integer signedness of `args` against the resolved spec.
     *
     * Config-authored call arguments (mode-transition hooks, `safety.safe_state`)
     * carry no declared type: `parse_scalar_parameter_value` maps every YAML
     * integer to int64, and `ParameterValue` has no unsigned alternative. Without
     * this, a `uint64` parameter is uncallable from any hook — which left the
     * heater on the reference machine with no expressible safe state (#252).
     *
     * Widening only, and never silent: a negative for a uint64 parameter, or a
     * value above `INT64_MAX` for an int64 one, is refused rather than wrapped.
     */
    bool coerce_arguments(const registry::FunctionSpec &spec, std::map<std::string, values::Value> &args,
                          std::string &error) const;

    /**
     * @brief As validate_call, against the given inventory rather than the one
     *        published now, so a plan worked out for one inventory reads no
     *        other (#1131).
     */
    bool validate_call(const registry::Inventory &inventory, const CallRequest &request, std::string &error) const;

    /**
     * @brief Whether execute_call would refuse this request for the e-stop
     * latch, answered without dispatching or logging anything.
     *
     * A request whose device or function cannot be resolved is not refused
     * here; execute_call reports what is wrong with it. A FAULT-entry hook
     * the latch holds is skipped rather than refused, so a software stop does
     * not log each one as a failure (#648).
     */
    bool latch_refuses(const CallRequest &request) const;

private:
    const registry::DeviceRegistry &registry_;
    state::StateCache &state_cache_;
    automation::ModeManager *mode_manager_ = nullptr;  // optional
    std::string manual_gating_policy_ = "BLOCK";
    const IActuationLatch *actuation_latch_ = nullptr;            // optional e-stop latch view
    const state::IDeviceLossLatch *device_loss_latch_ = nullptr;  // optional per-device loss latch view

    // The last record logged for each behaviour-tree call, keyed by device
    // handle and function: the tree repeats a call every tick, so it is logged
    // only when its arguments or result change (#623).
    std::map<std::string, std::string> last_tree_record_;
    std::mutex last_tree_record_mutex_;

    // When each function with a min_interval_ms was last dispatched, keyed by
    // "device_handle/function_id" (#566). Checked and written together in the
    // dispatch check, which runs with the provider's turn held, so two calls
    // cannot both pass the interval (#1117).
    std::map<std::string, std::chrono::steady_clock::time_point> last_dispatch_;
    std::mutex last_dispatch_mutex_;

    // Log the call a provider received, with its source, arguments and result.
    void log_call_record(const CallRequest &request, const std::string &function_name,
                         const std::map<std::string, values::Value> &args, const std::string &result);

    // Authority as it stands, read in D6's order: the stop, the mode manager,
    // then the loss book (#1208). None when the stop's count moved while it was
    // read, so that the latch and the count may be from different moments.
    std::optional<Authority> read_authority() const;

    // In the check build, the authority unit's answer beside the router's own
    // (#1208). `before` is authority read before the router's checks, or none
    // outside the check build; the router refused if `refused`, and filled
    // `result`. Compared only when authority was read steadily, and reads the
    // same after the checks as before them; else the two may have read
    // different moments, and the skip is counted.
    void compare_with_unit(const char *kind, const std::optional<Authority> &before,
                           const std::function<std::optional<Refusal>(const Authority &)> &unit, bool refused,
                           const CallResult &result) const;

    // The e-stop latch check execute_call makes, on a resolved function.
    bool latch_holds(const CallRequest &request, const registry::FunctionSpec &spec) const;

    // Every check whose answer can change while a call waits: the e-stop latch,
    // whether `asked` is stale, the mode and the device-loss latch. execute_call
    // asks before the call waits for the provider's turn and again once it has
    // it (#1004, #1117). Fills `result` and returns true to refuse the call.
    bool refused_since_admitted(const CallRequest &request, const registry::FunctionSpec &spec,
                                const std::string &resolved_function_name, const StopMark &asked,
                                CallResult &result) const;

    // The mode checks, which execute_call also makes before the call waits
    // (#762). Each fills `result` and returns true to refuse the call.
    bool automation_stopped_refuses(const CallRequest &request, CallResult &result) const;
    bool mode_gates_refuse(const CallRequest &request, CallResult &result) const;
    bool allowed_modes_refuse(const CallRequest &request, const registry::FunctionSpec &spec,
                              const std::string &resolved_function_name, CallResult &result) const;

    // Validation helpers
    // validate_call; a non-null fault asks for a fault in a value to be found first.
    bool validate_call_impl(const registry::Inventory &inventory, const CallRequest &request, std::string &error,
                            ArgumentFault *argument_fault) const;
    bool validate_function_exists(const registry::RegisteredDevice &device, const std::string &function_name,
                                  const registry::FunctionSpec *&out_spec, std::string &error) const;
    bool resolve_function_spec(const registry::RegisteredDevice &device, const CallRequest &request,
                               const registry::FunctionSpec *&out_spec, std::string &out_function_name,
                               std::string &error) const;
    bool validate_arguments(const registry::FunctionSpec &spec, const std::map<std::string, values::Value> &args,
                            std::string &error, ArgumentFault *argument_fault = nullptr) const;
    bool validate_argument_type(const registry::ArgSpec &spec, const values::Value &value, std::string &error) const;
    bool validate_argument_range(const registry::ArgSpec &spec, const values::Value &value, std::string &error) const;

    // Helper: Parse device_handle into provider_id and device_id
    bool parse_device_handle(const std::string &device_handle, std::string &provider_id, std::string &device_id,
                             std::string &error) const;
};

}  // namespace control
}  // namespace anolis
