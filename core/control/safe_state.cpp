#include "control/safe_state.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <format>
#include <iterator>
#include <map>
#include <set>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>

#include "control/call_router.hpp"
#include "control/mode_manager.hpp"
#include "logging/logger.hpp"
#include "registry/kept_per_inventory.hpp"
#include "registry/provider_registry.hpp"
#include "state/state_cache.hpp"

namespace anolis {
namespace control {

namespace {

int64_t now_epoch_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// A zero/neutral Value of the given type for rung-3 zeroing. Non-numeric types
// (bool/string/bytes) return nullopt: we refuse to invent a "zero" for them.
// A bool has no knowable safe pole -- false disables an enable flag but
// releases a brake flag -- so a function that needs one is reported, not sent.
std::optional<values::Value> zero_value(values::ValueType type) {
    switch (type) {
        case values::ValueType::Double:
            return values::Value{0.0};
        case values::ValueType::Int64:
            return values::Value{int64_t{0}};
        case values::ValueType::Uint64:
            return values::Value{uint64_t{0}};
        default:
            return std::nullopt;
    }
}

// Rung 3's arguments for `spec`: every required argument zeroed. Returns why
// rung 3 cannot drive the function, or an empty string when `args` is complete.
std::string build_zero_args(const registry::FunctionSpec &spec, std::map<std::string, values::Value> &args) {
    for (const auto &arg : spec.args) {
        if (!arg.required) {
            continue;
        }
        auto zero = zero_value(arg.type);
        if (!zero.has_value()) {
            return "cannot zero required non-numeric argument '" + arg.name + "'";
        }
        args[arg.name] = *zero;
    }

    // Refuse to bare-invoke a function with nothing to zero: "zero the outputs"
    // means driving a numeric setpoint to 0, not calling a no-argument command
    // (which could energize hardware). Still latches; the operator should
    // declare a hook for such a function.
    if (args.empty()) {
        return "cannot zero: no numeric required argument to drive to zero";
    }
    return {};
}

// What a declared call is reported as: its function by name, else by id.
std::string function_of(const runtime::ModeTransitionCallConfig &call) {
    return call.function_name.empty() ? std::to_string(call.function_id) : call.function_name;
}

// Why a call to a device that was set aside is not made yet. `re_asserted`: the safe state names it.
std::string not_called_yet(const std::string &device, bool lost, bool re_asserted) {
    const std::string why = !lost         ? "the emergency stop in force may have cut the power of " + device
                            : re_asserted ? device + " is unreachable; its return re-asserts the safe state"
                                          : device + " is unreachable";
    return "not called yet: " + why +
           ". Its calls follow after this reply, see estop.background_calls in GET /v0/runtime/status";
}

// The outcome of `make`. One that throws is a call that failed, so that the
// calls after it are still made. Whether it was written is not known then.
template <typename Make>
CallOutcome made_or_failed(const std::string &device_handle, const std::string &function, const Make &make) {
    CallOutcome failed{device_handle, function, false, "Internal error during the call", FailureCause::Run, true, true};
    try {
        return make();
    } catch (const std::exception &e) {
        failed.error += std::string(": ") + e.what();
    } catch (...) {
        failed.error += ": not a std::exception";
    }
    return failed;
}

// Runs one step of a stop. One that throws is logged, so that the steps after
// it still run and FAULT is entered (#1195). Returns whether it did not throw.
template <typename Step>
bool stop_step(const char *what, const Step &step) {
    try {
        step();
        return true;
    } catch (const std::exception &e) {
        LOG_ERROR("[SafeState] E-stop: " << what << " ended with an exception: " << e.what());
    } catch (...) {
        LOG_ERROR("[SafeState] E-stop: " << what << " ended with an exception");
    }
    return false;
}

CallRequest to_call_request(const runtime::ModeTransitionCallConfig &call) {
    CallRequest request;
    request.device_handle = call.device_handle;
    request.function_id = call.function_id;
    request.function_name = call.function_name;
    request.is_automated = false;
    request.safe_state = true;
    for (const auto &[name, value] : call.args) {
        request.args[name] = automation::parameter_to_value(value);
    }
    return request;
}

// True if `setpoint` targets the same function as an actuating `spec` on `handle`.
// When both selectors are present they must agree (mirroring CallRouter, which
// requires id and name to resolve to the same function), so a contradictory
// setpoint does not count toward coverage.
bool setpoint_matches(const runtime::ModeTransitionCallConfig &setpoint, const std::string &handle,
                      const registry::FunctionSpec &spec) {
    if (setpoint.device_handle != handle) {
        return false;
    }
    const bool has_id = setpoint.function_id != 0;
    const bool has_name = !setpoint.function_name.empty();
    if (has_id && setpoint.function_id != spec.function_id) {
        return false;
    }
    if (has_name && setpoint.function_name != spec.function_name) {
        return false;
    }
    return has_id || has_name;
}

// The ladder EXECUTES against explicitly-declared actuators only. This is
// deliberately narrower than the CallRouter latch's fail-closed `is_actuating`
// (any not-READ function): the latch refuses unknown calls (conservative about
// ALLOWING), while the ladder must not blindly invoke a CONFIG change or an
// untagged command to "make it safe" (conservative about ACTING). Untagged
// actuators are still latched; declare a hook/setpoint to drive them.
std::vector<std::pair<std::string, registry::FunctionSpec>> actuating_functions_for(
    const registry::Inventory &inventory) {
    std::vector<std::pair<std::string, registry::FunctionSpec>> out;
    for (const auto &device : inventory.devices()) {
        for (const auto &[name, spec] : device.capabilities.functions_by_id) {
            (void)name;
            if (spec.category == registry::FunctionCategory::Actuate) {
                out.emplace_back(device.get_handle(), spec);
            }
        }
    }
    return out;
}

}  // namespace

bool leaves_for_any_mode(const runtime::ModeTransitionHookConfig &hook) {
    return hook.to != "FAULT" && (hook.from == "IDLE" || hook.from == "MANUAL");
}

const registry::FunctionSpec *declared_function(const registry::Inventory &inventory,
                                                const runtime::ModeTransitionCallConfig &call) {
    const auto *device = inventory.find_device(call.device_handle);
    if (device == nullptr) {
        return nullptr;
    }
    const auto &functions = device->capabilities.functions_by_id;
    const auto found = std::find_if(functions.begin(), functions.end(), [&call](const auto &entry) {
        return call.function_name.empty() ? entry.second.function_id == call.function_id
                                          : entry.first == call.function_name;
    });
    return found == functions.end() ? nullptr : &found->second;
}

std::vector<std::string> uncovered_actuating_functions(const registry::DeviceRegistry &registry,
                                                       const CallRouter &call_router,
                                                       const std::vector<runtime::ModeTransitionCallConfig> &calls) {
    return uncovered_actuating_functions(*registry.inventory(), call_router, calls);
}

std::vector<std::string> uncovered_actuating_functions(const registry::Inventory &inventory,
                                                       const CallRouter &call_router,
                                                       const std::vector<runtime::ModeTransitionCallConfig> &calls) {
    std::vector<std::string> out;
    for (const auto &[handle, spec] : actuating_functions_for(inventory)) {
        bool covered = false;
        for (const auto &call : calls) {
            std::string err;
            if (setpoint_matches(call, handle, spec) &&
                call_router.validate_call(inventory, to_call_request(call), err)) {
                covered = true;
                break;
            }
        }
        if (!covered) {
            out.push_back(handle + "/" + spec.function_name);
        }
    }
    return out;
}

const char *safe_state_kind_to_string(SafeStateKind kind) {
    switch (kind) {
        case SafeStateKind::Hooks:
            return "hooks";
        case SafeStateKind::Setpoints:
            return "setpoints";
        case SafeStateKind::Zero:
            return "zero";
        case SafeStateKind::Mixed:
            return "mixed";
        case SafeStateKind::None:
        default:
            return "none";
    }
}

void SafeStateController::set_mode_manager(automation::ModeManager *mode_manager) { mode_manager_ = mode_manager; }

namespace {
// The controller whose FAULT entry this thread is inside of. One per thread, as a
// press and a hold can be inside one at the same time (#1197).
thread_local const SafeStateController *entering_fault = nullptr;

struct EnteringFault {
    explicit EnteringFault(const SafeStateController *controller) { entering_fault = controller; }
    EnteringFault(const EnteringFault &) = delete;
    EnteringFault &operator=(const EnteringFault &) = delete;
    ~EnteringFault() { entering_fault = nullptr; }
};
}  // namespace

bool SafeStateController::entering_fault_on_this_thread() const { return entering_fault == this; }

const char *background_state_to_string(BackgroundCalls::State state) {
    switch (state) {
        case BackgroundCalls::State::Running:
            return "running";
        case BackgroundCalls::State::Done:
            return "done";
        case BackgroundCalls::State::TakenOver:
            return "taken_over";
        case BackgroundCalls::State::Dropped:
        default:
            return "dropped";
    }
}

bool SafeStateController::is_engaged() const { return latched_.load(std::memory_order_acquire); }

namespace detail {

// One entry of a worked-out plan, in the order the stop runs them.
struct PlanStep {
    enum class Kind {
        Call,       // a declared hook or setpoint, sent as declared
        Zero,       // rung-3 zero for `spec`, which dispatches
        NotDriven,  // `spec` has no call that dispatches; reported, not sent
    };
    Kind kind = Kind::Call;
    const runtime::ModeTransitionCallConfig *call = nullptr;  // Call
    std::string handle;                                       // Zero, NotDriven
    registry::FunctionSpec spec;                              // Zero, NotDriven
    std::string why;                                          // NotDriven
};

struct WorkedPlan {
    SafeStatePlan summary;
    std::vector<PlanStep> steps;
};

}  // namespace detail

namespace {

using detail::PlanStep;
using detail::WorkedPlan;

const std::string &handle_of(const PlanStep &step) {
    return step.kind == PlanStep::Kind::Call ? step.call->device_handle : step.handle;
}

std::string function_of(const PlanStep &step) {
    return step.kind == PlanStep::Kind::Call ? function_of(*step.call) : step.spec.function_name;
}

// Not so for a refused setpoint of a function that another setpoint drives.
bool is_uncovered(const WorkedPlan &plan, const PlanStep &step) {
    const auto &uncovered = plan.summary.uncovered;
    return std::find(uncovered.begin(), uncovered.end(), handle_of(step) + "/" + function_of(step)) != uncovered.end();
}

bool achieved(const EstopResult &result) {
    return result.kind != SafeStateKind::None && !result.actions.empty() &&
           std::all_of(result.actions.begin(), result.actions.end(), [](const CallOutcome &a) { return a.success; });
}

// What a call sends, to compare a FAULT hook's with the safe state's (#1198): the
// function as the inventory names it, and the arguments in its types, so that 0
// is 0.0. An argument that only one of two calls gives makes them differ, as what
// the provider takes for it is not known here.
struct SentCall {
    std::string target;  // provider/device/function
    std::map<std::string, values::Value> args;
    bool actuates = true;  // unknown: yes, as for the latch
    bool operator==(const SentCall &other) const { return target == other.target && args == other.args; }
};

SentCall sent_by(const registry::Inventory &inventory, const CallRouter &call_router,
                 const runtime::ModeTransitionCallConfig &call) {
    SentCall sent{call.device_handle + "/" + function_of(call), to_call_request(call).args};
    if (const auto *spec = declared_function(inventory, call)) {
        std::string error;
        auto converted = sent.args;
        if (call_router.coerce_arguments(*spec, converted, error)) {
            sent.args = std::move(converted);
        }
        sent.target = call.device_handle + "/" + spec->function_name;
        sent.actuates = registry::is_actuating(*spec);
    }
    return sent;
}

// A FAULT hook's call, to judge whether the safe state covers it.
struct HookSends {
    std::string from;  // the hook's filter
    std::string device;
    std::optional<SentCall> sent;  // none if it could not be compared
};

// Whether the safe state covers the hooks for `device`: what a change to FAULT
// from any one mode sends it stands in the safe state's calls, in that order. A
// board can ignore an output in the wrong mode, so the order counts. Calls in
// between are allowed, and a call made twice in a row counts once.
bool covers(const std::vector<SentCall> &own, const std::vector<HookSends> &hooks, const std::string &device) {
    using automation::RuntimeMode;
    for (const auto mode : {RuntimeMode::MANUAL, RuntimeMode::AUTO, RuntimeMode::IDLE}) {
        auto next = own.begin();
        const SentCall *last = nullptr;
        for (const auto &hook : hooks) {
            if (hook.device != device || !automation::mode_filter_matches(hook.from, mode)) {
                continue;
            }
            if (!hook.sent) {
                return false;
            }
            if (!hook.sent->actuates || (last != nullptr && *last == *hook.sent)) {
                continue;
            }
            next = std::find(next, own.end(), *hook.sent);
            if (next == own.end()) {
                return false;
            }
            last = &*next;
            ++next;
        }
    }
    return true;
}

std::vector<SentCall> sent_by(const registry::Inventory &inventory, const CallRouter &call_router,
                              const WorkedPlan &plan) {
    std::vector<SentCall> sent;
    for (const auto &step : plan.steps) {
        if (step.kind == PlanStep::Kind::Call) {
            sent.push_back(sent_by(inventory, call_router, *step.call));
        } else if (step.kind == PlanStep::Kind::Zero) {
            sent.push_back({step.handle + "/" + step.spec.function_name, {}});
            build_zero_args(step.spec, sent.back().args);
        }
    }
    return sent;
}

// Whether rung 3's zero call for `spec` would dispatch; why not, when not.
bool zero_dispatches(const registry::Inventory &inventory, const CallRouter &call_router, const std::string &handle,
                     const registry::FunctionSpec &spec, std::string &why) {
    CallRequest request;
    request.device_handle = handle;
    request.function_id = spec.function_id;
    request.function_name = spec.function_name;
    request.safe_state = true;
    why = build_zero_args(spec, request.args);
    if (!why.empty()) {
        return false;
    }
    return call_router.validate_call(inventory, request, why);
}

// The plan, as plan_safe_state() documents it. Every caller that needs the
// plan, the stop itself included, goes through here, so the status surface,
// the gate, the preflight and the stop cannot answer differently.
WorkedPlan work_out_plan(const registry::Inventory &inventory, const CallRouter &call_router,
                         const runtime::SafetyConfig &safety) {
    WorkedPlan plan;
    const auto &declared = safety.safe_state;
    const auto actuating = actuating_functions_for(inventory);
    plan.summary.actuating_functions = actuating.size();

    if (!declared.hooks.empty()) {
        plan.summary.kind = SafeStateKind::Hooks;
        for (const auto &call : declared.hooks) {
            plan.steps.push_back({PlanStep::Kind::Call, &call, {}, {}, {}});
        }
        plan.summary.uncovered = uncovered_actuating_functions(inventory, call_router, declared.hooks);
        return plan;
    }
    if (declared.setpoints.empty() && !declared.zero_is_safe) {
        for (const auto &[handle, spec] : actuating) {
            plan.summary.uncovered.push_back(handle + "/" + spec.function_name);
        }
        return plan;  // None: nothing declared
    }

    const auto &setpoints = declared.setpoints;
    std::vector<char> dispatches(setpoints.size(), 0);
    std::vector<char> targets_actuator(setpoints.size(), 0);
    std::vector<std::string> refusal(setpoints.size());
    for (size_t i = 0; i < setpoints.size(); ++i) {
        dispatches[i] = call_router.validate_call(inventory, to_call_request(setpoints[i]), refusal[i]) ? 1 : 0;
    }

    // Per output: its setpoint, else its zero, else reported not driven.
    std::vector<PlanStep> per_output;
    bool zeroed = false;
    bool by_setpoint = false;
    for (const auto &[handle, spec] : actuating) {
        bool driven = false;
        std::string why;
        std::vector<size_t> refused;  // this function's setpoints that do not dispatch
        for (size_t i = 0; i < setpoints.size(); ++i) {
            if (!setpoint_matches(setpoints[i], handle, spec)) {
                continue;
            }
            targets_actuator[i] = 1;
            if (dispatches[i] != 0) {
                driven = true;
            } else {
                refused.push_back(i);
                if (why.empty()) {
                    why = std::format("setpoint: {}", refusal[i]);
                }
            }
        }
        if (driven) {
            by_setpoint = true;
            // One function can drive several outputs, one setpoint per index
            // (motor_index 1 and 2). A sibling that dispatches does not drive
            // the output a refused setpoint was declared for, so each refused
            // one is reported not driven, and nothing is sent for it.
            for (const size_t i : refused) {
                per_output.push_back(
                    {PlanStep::Kind::NotDriven, nullptr, handle, spec, std::format("setpoint: {}", refusal[i])});
            }
            continue;
        }
        if (declared.zero_is_safe) {
            std::string zero_why;
            if (zero_dispatches(inventory, call_router, handle, spec, zero_why)) {
                per_output.push_back({PlanStep::Kind::Zero, nullptr, handle, spec, {}});
                zeroed = true;
                continue;
            }
            why = why.empty() ? zero_why : std::format("{}; zero: {}", why, zero_why);
        } else if (why.empty()) {
            why = "no setpoint drives it and zero_is_safe is not set";
        }
        per_output.push_back({PlanStep::Kind::NotDriven, nullptr, handle, spec, why});
        plan.summary.uncovered.push_back(handle + "/" + spec.function_name);
    }

    // Setpoints go out in declared order: each that dispatches, and each that
    // targets no registered ACTUATE function, as before. One for an ACTUATE
    // function that does not dispatch is not sent: it is reported not driven
    // above, unless no setpoint for that function dispatches and its zero
    // drives the function instead (#640, owner decision).
    for (size_t i = 0; i < setpoints.size(); ++i) {
        if (dispatches[i] != 0 || targets_actuator[i] == 0) {
            plan.steps.push_back({PlanStep::Kind::Call, &setpoints[i], {}, {}, {}});
        }
    }
    plan.steps.insert(plan.steps.end(), per_output.begin(), per_output.end());

    // The kind says how the actuating outputs are driven. A setpoint sent to
    // anything else (another category, a device not present) does not change it.
    if (by_setpoint && zeroed) {
        plan.summary.kind = SafeStateKind::Mixed;
    } else if (by_setpoint) {
        plan.summary.kind = SafeStateKind::Setpoints;
    } else if (zeroed) {
        plan.summary.kind = SafeStateKind::Zero;
    } else {
        // No output is driven: name what was declared.
        plan.summary.kind = setpoints.empty() ? SafeStateKind::Zero : SafeStateKind::Setpoints;
    }
    return plan;
}

}  // namespace

namespace {

// The plan as text, for the check build's comparison (#1131): every field a
// stop or status reads.
std::string describe_plan(const WorkedPlan &plan) {
    std::string out = std::format("kind={} actuating={} uncovered=[", safe_state_kind_to_string(plan.summary.kind),
                                  plan.summary.actuating_functions);
    for (const auto &function : plan.summary.uncovered) {
        out += function + ",";
    }
    out += "] steps=[";
    for (const auto &step : plan.steps) {
        out += std::format("{{{} {} {} {}/{} {}}}", static_cast<int>(step.kind), static_cast<const void *>(step.call),
                           step.handle, step.spec.function_id, step.spec.function_name, step.why);
    }
    return out + "]";
}

}  // namespace

struct SafeStateController::PlanKeeper {
    explicit PlanKeeper(const SafeStateController &owner)
        : kept(
              "plan",
              [&owner](const registry::Inventory &inventory) {
                  return work_out_plan(inventory, owner.call_router_, owner.safety_);
              },
              describe_plan) {}

    registry::KeptPerInventory<WorkedPlan> kept;
};

SafeStateController::SafeStateController(const registry::DeviceRegistry &registry, CallRouter &call_router,
                                         registry::ProviderRegistry &provider_registry,
                                         const runtime::SafetyConfig &safety)
    : registry_(registry), call_router_(call_router), provider_registry_(provider_registry), safety_(safety) {
    plan_keeper_ = std::make_unique<PlanKeeper>(*this);
}

SafeStateController::~SafeStateController() {
    if (worker_.joinable()) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            worker_state_ = Worker::Ends;
        }
        turn_ended_.notify_all();
        worker_.join();
    }
}

void SafeStateController::prepare_plan() const { (void)plan_keeper_->kept.get(registry_.inventory()); }

SafeStatePlan plan_safe_state(const registry::DeviceRegistry &registry, const CallRouter &call_router,
                              const runtime::SafetyConfig &safety) {
    return plan_safe_state(*registry.inventory(), call_router, safety);
}

SafeStatePlan plan_safe_state(const registry::Inventory &inventory, const CallRouter &call_router,
                              const runtime::SafetyConfig &safety) {
    return work_out_plan(inventory, call_router, safety).summary;
}

std::optional<std::string> warning_for(const EstopResult &result) {
    const std::string later =
        result.called_later.empty() ? "" : "It makes those to the devices in called_later only after this reply. ";
    if (result.kind == SafeStateKind::None) {
        return "No software safe state is declared. This stop makes only the calls of the FAULT hooks, if there are "
               "any, and does not know whether they make the machine safe. " +
               later + "Check the outputs, or use the hardware e-stop";
    }
    if (result.no_plan) {
        return "The declared software safe state could not be worked out, and none of its calls has been made. This "
               "stop makes the calls of the FAULT hooks, if there are any. " +
               later + "Check the outputs, or use the hardware e-stop";
    }
    return std::nullopt;
}

const char *failure_cause_to_string(FailureCause cause) {
    switch (cause) {
        case FailureCause::Run:
            return "run";
        case FailureCause::Config:
            return "config";
    }
    return "run";
}

// Refused before it reached the provider, for a reason the config fixes: the
// device or function does not exist, or an argument does not validate. Gating
// (FAILED_PRECONDITION) and an unavailable provider are the runtime's state,
// not the config's.
FailureCause cause_of(const CallResult &res) {
    if (!res.dispatched &&
        (res.status_code == values::Status::NotFound || res.status_code == values::Status::InvalidArgument)) {
        return FailureCause::Config;
    }
    return FailureCause::Run;
}

CallOutcome SafeStateController::run_call(const runtime::ModeTransitionCallConfig &call, bool stop) {
    // Once more if its provider was published again while it waited and
    // nothing of it was written (#1131), checked against the new inventory.
    auto request = to_call_request(call);
    request.stop = stop;
    const auto res = call_router_.execute_making_safe(request, provider_registry_);

    CallOutcome outcome;
    outcome.device_handle = call.device_handle;
    outcome.function = function_of(call);
    outcome.success = res.success;
    if (!res.success) {
        outcome.error = res.error_message;
        outcome.cause = cause_of(res);
        outcome.may_have_run = res.may_have_been_written;
        outcome.unanswered = state::is_transport_failure(res.status_code);
    }
    return outcome;
}

CallOutcome SafeStateController::run_zero_call(const std::string &device_handle, const registry::FunctionSpec &spec,
                                               bool stop) {
    CallOutcome outcome;
    outcome.device_handle = device_handle;
    outcome.function = spec.function_name.empty() ? std::to_string(spec.function_id) : spec.function_name;

    CallRequest request;
    request.device_handle = device_handle;
    request.function_id = spec.function_id;
    request.function_name = spec.function_name;
    request.is_automated = false;
    request.safe_state = true;
    request.stop = stop;
    if (auto why = build_zero_args(spec, request.args); !why.empty()) {
        outcome.success = false;
        outcome.error = std::move(why);
        outcome.cause = FailureCause::Config;
        outcome.sent = false;
        return outcome;
    }

    auto res = call_router_.execute_call(request, provider_registry_);
    // Its provider was published again while it waited, and nothing of it was
    // written (#1131): once more, the zero built from the new device's function.
    if (call_router_.may_send_again(request, res, provider_registry_)) {
        LOG_WARN("[SafeState] " << device_handle << ": provider published again while the zero waited ("
                                << res.error_message << "); sending it again");
        const auto inventory = registry_.inventory();
        const registry::RegisteredDevice *device = inventory->find_device(device_handle);
        const registry::FunctionSpec *now = nullptr;
        if (device != nullptr) {
            const auto found = device->capabilities.functions_by_id.find(spec.function_name);
            if (found != device->capabilities.functions_by_id.end()) {
                now = &found->second;
            }
        }
        if (now == nullptr) {
            outcome.success = false;
            outcome.error = "Function not found in the inventory published since: " + spec.function_name;
            outcome.cause = FailureCause::Config;
            outcome.sent = false;
            return outcome;
        }
        request.function_id = now->function_id;
        request.args.clear();
        if (auto why = build_zero_args(*now, request.args); !why.empty()) {
            outcome.success = false;
            outcome.error = std::move(why);
            outcome.cause = FailureCause::Config;
            outcome.sent = false;
            return outcome;
        }
        res = call_router_.execute_call(request, provider_registry_);
    }
    outcome.success = res.success;
    if (!res.success) {
        outcome.error = res.error_message;
        outcome.cause = cause_of(res);
        outcome.may_have_run = res.may_have_been_written;
        outcome.unanswered = state::is_transport_failure(res.status_code);
    }
    return outcome;
}

bool SafeStateController::is_lost(const std::string &handle, bool if_unknown) const {
    // If that cannot be told, the device is called: at worst that is a timeout,
    // and not calling it could leave an output on.
    try {
        return unreachable_ && unreachable_(handle);
    } catch (const std::exception &e) {
        LOG_WARN("[SafeState] Calling " << handle << ", not knowing whether it is unreachable: " << e.what());
        return if_unknown;
    }
}

bool SafeStateController::is_cut_off(const std::string &handle) const {
    // If that cannot be told, the device is called at once, as with an unknown status.
    bool cut_off = false;
    stop_step("asking whether the emergency stop is in force",
              [&] { cut_off = in_scope_ && in_scope_(handle) && in_force_(); });
    return cut_off;
}

bool SafeStateController::set_aside(Run &run, const std::string &device) const {
    if (!run.sets_aside) {
        return false;
    }
    if (std::any_of(run.aside.begin(), run.aside.end(), [&](const auto &one) { return one.device == device; })) {
        return true;
    }
    const bool lost = is_lost(device);
    // An observed stop has left out those that it cuts off.
    if (!lost && !(run.pressed && is_cut_off(device))) {
        return false;
    }
    run.aside.push_back({device, lost});
    return true;
}

bool SafeStateController::ends_here(Run &run, bool repeat) const {
    if (!run.late) {
        return false;
    }
    // The plan's calls after a hook's are all made, whether or not the one before was
    // answered: it may have been for another output than the hook's.
    if (!run.no_more || repeat) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (repeat ? worker_state_ != Worker::Ends : worker_state_ == Worker::Runs) {
            return false;
        }
        run.interrupted = true;
        run.no_more = "the runtime shuts down";
    }
    return run.no_more.has_value();
}

std::string SafeStateController::sent_as(const std::string &device, const std::string &function) const {
    // By name, as one call can name the function by its id and another by its name.
    std::string name = function;
    const auto inventory = registry_.inventory();
    if (const auto *known = inventory->find_device(device)) {
        const auto &functions = known->capabilities.functions_by_id;
        const auto by_id = std::find_if(functions.begin(), functions.end(), [&function](const auto &entry) {
            return std::to_string(entry.second.function_id) == function;
        });
        if (by_id != functions.end()) {
            name = by_id->first;
        }
    }
    return device + "/" + name;
}

void SafeStateController::note(Run &run, const CallOutcome &outcome) const {
    if (outcome.sent) {
        run.called.insert(outcome.device_handle);
    }
    if (outcome.success || outcome.may_have_run) {
        run.went_out.insert(sent_as(outcome.device_handle, outcome.function));
    }
    if (!run.late) {
        return;
    }
    if (outcome.unanswered) {
        run.no_more = "the call before was not answered";
    }
    run.returned = run.returned || (run.was_lost && !is_lost(outcome.device_handle, true));
}

CallOutcome SafeStateController::run_step(const PlanStep &step, bool skip_lost, Run *run, bool repeat) {
    const std::string &handle = handle_of(step);
    const std::string function = function_of(step);
    auto outcome = made_or_failed(handle, function, [&]() -> CallOutcome {
        // For a device that was set aside: once it is back, its re-assert makes the
        // plan's calls, and the stop itself has reported what nothing drives.
        const bool seen_to =
            run != nullptr && run->late && !repeat && (run->returned || step.kind == PlanStep::Kind::NotDriven);
        if (seen_to && step.kind != PlanStep::Kind::NotDriven) {
            run->left_to_reassert = true;
        }
        if (seen_to || (run != nullptr && run->leave_out && run->leave_out(handle, repeat))) {
            return {handle, function, false, "left out", FailureCause::Run, false, false, true};
        }
        if (step.kind == PlanStep::Kind::NotDriven) {
            return {handle, function, false, step.why, FailureCause::Config, false};
        }
        if (run != nullptr && ends_here(*run, repeat)) {
            return {handle, function, false, "not called: " + *run->no_more, FailureCause::Run, false};
        }
        if (run != nullptr && !repeat && set_aside(*run, handle)) {
            const bool lost = std::any_of(run->aside.begin(), run->aside.end(),
                                          [&](const auto &one) { return one.device == handle && one.lost; });
            CallOutcome later{handle, function, false, {}, FailureCause::Run, false};
            later.error = not_called_yet(handle, lost, true);
            later.later = true;
            return later;
        }
        // A device held for a transport loss is not called: each call to it
        // would wait out its timeout, and a stop with seven of them took 33 s
        // to reach FAULT (#679). Its return re-asserts the safe state.
        // Recorded as not driven, so not achieved. One that was asked about above is
        // called, if it was not lost then.
        if (skip_lost && (run == nullptr || !run->sets_aside) && is_lost(handle)) {
            return {handle,
                    function,
                    false,
                    "not called: " + handle + " is unreachable; its return re-asserts the safe state",
                    FailureCause::Run,
                    false};
        }
        // Not for a device that was set aside: its calls let polls through (provider::LateCalls).
        const bool stop = run != nullptr && !run->late;
        return step.kind == PlanStep::Kind::Call ? run_call(*step.call, stop) : run_zero_call(handle, step.spec, stop);
    });
    if (run != nullptr && !outcome.left_out && !outcome.later && step.kind != PlanStep::Kind::NotDriven) {
        note(*run, outcome);
    }
    return outcome;
}

EstopResult SafeStateController::run_ladder(const WorkedPlan &plan, const std::string *only_device,
                                            const AbsentDevices *absent, bool skip_lost, Run *run) {
    // Not for a device that was set aside: nobody waits for its calls, and one that
    // hangs must not end the session of the devices beside it.
    std::optional<provider::MakingSafe::Scope> making_safe;
    if (provider_turns_ != nullptr && (run == nullptr || !run->late)) {
        making_safe.emplace(provider_turns_->make_safe());
    }
    const auto wanted = [only_device](const std::string &handle) {
        return only_device == nullptr || handle == *only_device;
    };

    EstopResult result;
    result.kind = plan.summary.kind;
    result.drives_no_output = plan.summary.drives_no_output();
    for (const auto &step : plan.steps) {
        const std::string &handle = handle_of(step);
        if (!wanted(handle)) {
            continue;
        }
        // An entry for a device in `absent` is recorded, not run: one its
        // provider reports missing (anolishq/anolis#461), or one behind a stop
        // chain in force at startup (#483). Zero and not-driven entries check
        // too: a device behind the stop is registered, only unpowered.
        if (absent != nullptr) {
            if (const auto it = absent->find(handle); it != absent->end()) {
                result.skipped.push_back({handle, function_of(step), it->second});
                continue;
            }
        }
        if (run != nullptr && run->leave_out && step.kind == PlanStep::Kind::NotDriven && is_uncovered(plan, step)) {
            // Never due a call, and the status names it as uncovered: not a job's failure.
            result.actions.push_back(
                {handle_of(step), function_of(step), false, step.why, FailureCause::Config, false, false, true});
            continue;
        }
        result.actions.push_back(run_step(step, skip_lost, run));
    }
    // No fall-through at run time: a call that failed then mostly failed on
    // transport, and another call would go to the same device. The verdict
    // says so instead.
    result.safe_state_achieved = achieved(result);
    return result;
}

std::vector<SafeStateController::HookCall> SafeStateController::fault_hook_calls(
    automation::RuntimeMode pressed_in) const {
    using automation::RuntimeMode;
    // Whatever its `from`, a hook that matches `to: FAULT` is made. Not so one
    // for leaving IDLE or MANUAL to any mode: it may switch an output on, so it
    // is made only where a change to FAULT makes it, or would have but for the
    // latch. That is one from the mode the stop was pressed in or the mode now,
    // or one whose hooks the latch cut short.
    const auto now = mode_manager_->fault_reading();
    const auto left_for_fault = [&](RuntimeMode from, bool after) {
        const auto mode = automation::ModeManager::FaultEntries::index(from);
        return pressed_in == from || now.mode == from ||
               now.entries.committed.at(mode) > entries_at_latch_.committed.at(mode) ||
               (after && entries_at_latch_.in_after_callbacks.at(mode) > 0);
    };
    std::vector<HookCall> calls;
    if (transition_hooks_ == nullptr) {
        return calls;
    }
    for (const auto *group : {&transition_hooks_->before_transition, &transition_hooks_->after_transition}) {
        for (const auto &hook : *group) {
            // FAULT is never entered from FAULT: such a hook is for leaving it.
            if (hook.from == "FAULT" || !automation::mode_filter_matches(hook.to, RuntimeMode::FAULT)) {
                continue;
            }
            const bool after = group == &transition_hooks_->after_transition;
            const bool limited = leaves_for_any_mode(hook);
            const RuntimeMode from = hook.from == "IDLE" ? RuntimeMode::IDLE : RuntimeMode::MANUAL;
            // The IDLE gate refuses the calls of a hook before a change out of IDLE.
            if (limited && (!left_for_fault(from, after) || (!after && from == RuntimeMode::IDLE))) {
                continue;
            }
            for (const auto &call : hook.calls) {
                // `limited`: judged in the mode a change to FAULT makes this call in.
                calls.push_back({&call, hook.from, !limited ? "" : after ? "FAULT" : hook.from});
            }
        }
    }
    return calls;
}

CallOutcome SafeStateController::run_hook_call(const HookCall &hook, bool stop) {
    const auto &call = *hook.call;
    auto outcome = made_or_failed(call.device_handle, function_of(call), [&] {
        if (!hook.judged_in.empty()) {
            const auto inventory = registry_.inventory();
            const auto *spec = declared_function(*inventory, call);
            if (const auto modes = spec != nullptr ? CallRouter::modes_excluding(*spec, hook.judged_in)
                                                   : std::optional<std::string>{}) {
                return CallOutcome{
                    call.device_handle,
                    spec->function_name,
                    false,
                    std::format("not called: allowed only in {}, and this hook runs in {}", *modes, hook.judged_in),
                    FailureCause::Run,
                    false};
            }
        }
        return run_call(call, stop);
    });
    if (outcome.success) {
        LOG_INFO("[SafeState] E-stop drove " << outcome.device_handle << "/" << outcome.function << " (-> FAULT hook)");
    } else {
        LOG_WARN("[SafeState] E-stop did not drive " << outcome.device_handle << "/" << outcome.function << ": "
                                                     << outcome.error);
    }
    return outcome;
}

void SafeStateController::repeat_plan(const WorkedPlan &plan, const std::string &device, EstopResult &result,
                                      Run &run) {
    // Also to a device that did not answer the hook's call.
    run.no_more.reset();
    run.left_to_reassert = false;
    for (std::size_t i = 0; i < plan.steps.size(); ++i) {
        const auto &step = plan.steps[i];
        if (handle_of(step) != device || step.kind == PlanStep::Kind::NotDriven) {
            continue;
        }
        // Lost or not: the hook's call may have worked, as with a device whose
        // reads alone fail, and such a device may never count as returned.
        auto again = run_step(step, false, &run, true);
        if (again.left_out) {
            continue;
        }
        auto &action = result.actions.at(i);
        if (!again.success) {
            // The hook's value may be on the output now, whatever the first try did.
            LOG_WARN("[SafeState] E-stop did not drive " << again.device_handle << "/" << again.function
                                                         << " after a -> FAULT hook: " << again.error);
            again.error =
                std::string(action.sent ? "sent again" : "sent") + " after the calls of a FAULT hook: " + again.error;
            again.may_have_run = again.may_have_run || action.success || action.may_have_run;
            again.sent = again.sent || action.sent;
        }
        action = std::move(again);
    }
}

void SafeStateController::run_fault_hooks(const WorkedPlan *plan, EstopResult &result, Run &run) {
    std::optional<provider::MakingSafe::Scope> making_safe;
    if (!run.late) {
        if (provider_turns_ != nullptr) {
            making_safe.emplace(provider_turns_->make_safe());
        }
        run.hooks = fault_hook_calls(run.pressed_in);
    }
    const auto &hooks = run.hooks;
    if (hooks.empty() && result.drives_no_output && !run.leave_out) {
        LOG_WARN("[SafeState] E-stop drove nothing: its plan drives no actuating output, and no -> FAULT hook matches "
                 << automation::mode_to_string(run.pressed_in));
    }

    struct Hook {
        const HookCall *call;
        std::string device;
        bool actuates = true;
        bool own = false;   // the safe state makes the same call
        bool made = false;  // or tried
    };
    std::vector<HookSends> sends;
    std::vector<Hook> live;
    std::vector<Hook> lost;       // last of all: a call to them can wait out a timeout each (#679)
    std::set<std::string> adds;   // devices where a hook does something that the safe state does not
    std::set<std::string> named;  // devices the safe state calls
    // Each hook's call is compared with the safe state's, where that drives
    // anything. One that cannot be compared differs, so that it is still made.
    const auto inventory = registry_.inventory();
    const bool compare = plan != nullptr && !result.drives_no_output;
    std::vector<SentCall> own;
    if (compare) {
        stop_step("reading the safe state's calls", [&] { own = sent_by(*inventory, call_router_, *plan); });
    }
    std::map<std::string, bool> held;  // asked once for each device, so that its hooks stay together
    for (const auto &call : hooks) {
        Hook hook{&call, call.call->device_handle};
        bool is_held = false;
        sends.push_back({call.from, hook.device, std::nullopt});
        stop_step("comparing a FAULT hook's call", [&] {
            const auto known = held.find(hook.device);
            is_held = known != held.end() ? known->second : (held[hook.device] = is_lost(hook.device));
            if (compare) {
                auto sent = sent_by(*inventory, call_router_, *call.call);
                hook.own = std::find(own.begin(), own.end(), sent) != own.end();
                hook.actuates = sent.actuates;
                sends.back().sent = std::move(sent);
            }
        });
        (is_held ? lost : live).push_back(std::move(hook));
    }
    for (const auto &hook : sends) {
        if (!adds.contains(hook.device) && !covers(own, sends, hook.device)) {
            adds.insert(hook.device);
        }
    }
    if (plan != nullptr) {
        for (const auto &step : plan->steps) {
            if (step.kind != PlanStep::Kind::NotDriven) {
                named.insert(handle_of(step));
            }
        }
    }

    // Whether the call may have changed the device.
    const auto make = [&](Hook &hook) {
        if (run.leave_out && run.leave_out(hook.device, false)) {
            return false;
        }
        if (ends_here(run, false)) {
            if (!hook.own) {
                run.not_called.push_back({hook.device, function_of(*hook.call->call), false,
                                          "not called: " + *run.no_more, FailureCause::Run, false});
            }
            return false;
        }
        hook.made = true;
        bool changed = hook.actuates;
        stop_step("a FAULT hook's call", [&] {
            auto outcome = run_hook_call(*hook.call, !run.late);
            note(run, outcome);
            changed = hook.actuates && (outcome.success || outcome.may_have_run);
            // One the safe state makes too has its entry in `actions`.
            if (!outcome.success && !hook.own) {
                result.failed_hook_calls.push_back({std::move(outcome.device_handle), std::move(outcome.function),
                                                    std::move(outcome.error), outcome.cause, outcome.may_have_run});
            }
        });
        return changed;
    };
    for (auto *part : {&live, &lost}) {
        // A device that both drive: the whole sequence of the hooks, as a mode is
        // often set before an output, and then the safe state again, so that it
        // has the last word (#251). Not when nothing of the hooks can have arrived.
        std::set<std::string> done;
        for (const auto &first : *part) {
            if (!adds.contains(first.device) || !named.contains(first.device) || !done.insert(first.device).second ||
                set_aside(run, first.device)) {
                continue;
            }
            bool changed = false;
            for (auto &hook : *part) {
                changed = (hook.device == first.device && make(hook)) || changed;
            }
            if (changed) {
                repeat_plan(*plan, first.device, result, run);
            }
        }
        for (auto &hook : *part) {
            // Left out: what the safe state makes too, and calls that only read,
            // as they turn nothing off and one that hangs would hold the stop up.
            if (!done.contains(hook.device) && adds.contains(hook.device) && !set_aside(run, hook.device)) {
                make(hook);
            }
        }
    }
    result.safe_state_achieved = achieved(result);

    // Those that come later. What the safe state makes too has its entry in `actions`.
    for (const auto *part : {&live, &lost}) {
        for (const auto &hook : *part) {
            const auto aside = std::find_if(run.aside.begin(), run.aside.end(),
                                            [&](const auto &one) { return one.device == hook.device; });
            if (aside == run.aside.end() || !adds.contains(hook.device) || hook.own || hook.made) {
                continue;
            }
            const auto function = function_of(*hook.call->call);
            run.hooks_later.push_back(
                {hook.device, function, false, not_called_yet(hook.device, aside->lost, named.contains(hook.device)),
                 FailureCause::Run, false, run.went_out.contains(sent_as(hook.device, function))});
        }
    }
}

std::vector<std::string> SafeStateController::hooks_unlike_safe_state(
    const runtime::ModeTransitionHooksConfig &hooks) const {
    const auto inventory = registry_.inventory();
    const auto own = sent_by(*inventory, call_router_, *plan_keeper_->kept.get(inventory));
    std::set<std::string> out;
    std::vector<HookSends> sends;
    std::set<std::string> others;  // devices a hook sends something else
    for (const auto *group : {&hooks.before_transition, &hooks.after_transition}) {
        for (const auto &hook : *group) {
            if (hook.from == "FAULT" || !automation::mode_filter_matches(hook.to, automation::RuntimeMode::FAULT)) {
                continue;
            }
            // Those a stop never makes, as in fault_hook_calls and run_hook_call.
            const bool after = group == &hooks.after_transition;
            const bool limited = leaves_for_any_mode(hook);
            if (limited && !after && hook.from == "IDLE") {
                continue;
            }
            for (const auto &call : hook.calls) {
                const auto *spec = declared_function(*inventory, call);
                if (limited && spec != nullptr && CallRouter::modes_excluding(*spec, after ? "FAULT" : hook.from)) {
                    continue;
                }
                const auto sent = sent_by(*inventory, call_router_, call);
                sends.push_back({hook.from, call.device_handle, sent});
                if (!sent.actuates || std::find(own.begin(), own.end(), sent) != own.end()) {
                    continue;
                }
                others.insert(call.device_handle);
                const auto same_function = [&sent](const SentCall &mine) { return mine.target == sent.target; };
                if (std::any_of(own.begin(), own.end(), same_function)) {
                    out.insert(sent.target + " with different arguments");
                }
            }
        }
    }
    for (const auto &hook : sends) {
        if (!others.contains(hook.device) && !covers(own, sends, hook.device)) {
            out.insert(hook.device + " in a different order");
        }
    }
    return {out.begin(), out.end()};
}

EstopResult SafeStateController::reassert_for(const std::string &device_handle) {
    return run_ladder(*plan_keeper_->kept.get(registry_.inventory()), &device_handle);
}

EstopResult SafeStateController::drive_safe_state(const AbsentDevices &absent) {
    EstopResult result = run_ladder(*plan_keeper_->kept.get(registry_.inventory()), nullptr, &absent, false);

    StartupSafeStateReport report;
    report.ran = result.kind != SafeStateKind::None;
    report.kind = result.kind;
    report.safe_state_achieved = result.safe_state_achieved;
    for (const auto &action : result.actions) {
        if (!action.success) {
            report.failed_actions.push_back(action);
        }
    }
    report.skipped_actions = result.skipped;
    std::lock_guard<std::mutex> lock(mutex_);
    startup_report_ = std::move(report);
    return result;
}

StartupSafeStateReport SafeStateController::startup_report() const {
    std::lock_guard<std::mutex> lock(mutex_);
    StartupSafeStateReport report = startup_report_;
    report.on_startup = safety_.on_startup;
    return report;
}

automation::RuntimeMode SafeStateController::read_mode_before_latch() {
    if (mode_manager_ == nullptr) {
        return automation::RuntimeMode::MANUAL;  // no hooks to match
    }
    const auto reading = mode_manager_->fault_reading();
    if (!latched_.load(std::memory_order_acquire)) {
        entries_at_latch_ = reading.entries;
    }
    return reading.mode;
}

EstopResult SafeStateController::make_calls(Run &run) {
    EstopResult result;
    std::shared_ptr<const WorkedPlan> plan;
    if (!stop_step("the ladder", [&] {
            plan = plan_keeper_->kept.get(registry_.inventory());
            result = run_ladder(*plan, nullptr, nullptr, !run.late, &run);
        })) {
        plan.reset();
        // No plan could be worked out, and nothing was sent: once there is one,
        // each of its steps is guarded. The FAULT hooks are what is left.
        const auto &declared = safety_.safe_state;
        result.kind = !declared.hooks.empty()       ? SafeStateKind::Hooks
                      : !declared.setpoints.empty() ? SafeStateKind::Setpoints
                      : declared.zero_is_safe       ? SafeStateKind::Zero
                                                    : SafeStateKind::None;
        result.no_plan = true;
        result.drives_no_output = true;
    }

    // A skipped zero-rung call never reaches the CallRouter, so this is the
    // only place it is reported. Same shape as the re-assert path's warning.
    stop_step("the ladder's log", [&] {
        for (const auto &action : result.actions) {
            if (!action.success && !action.left_out) {
                LOG_WARN("[SafeState] E-stop did not drive " << action.device_handle << "/" << action.function << ": "
                                                             << action.error);
            }
        }
    });

    // Then the calls of the FAULT hooks that the plan does not make: a stop does at
    // least what a change to FAULT does (#1198). They are made here, whatever the
    // mode: in FAULT the entry runs no hooks, and the latch may have cut short
    // those of the change that got there first (#1195). They come after the
    // plan's, so that none of them delays or prevents one: a provider that does
    // not answer is given up.
    if (mode_manager_ != nullptr) {
        stop_step("the FAULT hooks", [&] { run_fault_hooks(plan.get(), result, run); });
    }
    for (const auto &one : run.aside) {
        result.called_later.push_back(one.device);
        // Also when it was set aside only for the hooks' calls, which the plan's follow.
        result.safe_state_achieved =
            result.safe_state_achieved &&
            std::none_of(result.actions.begin(), result.actions.end(),
                         [&](const CallOutcome &action) { return action.device_handle == one.device; });
    }
    return result;
}

std::vector<CallOutcome> SafeStateController::failures_of(const EstopResult &result) {
    std::vector<CallOutcome> failed;
    for (const auto &action : result.actions) {
        if (!action.success && !action.left_out && !action.later) {
            failed.push_back(action);
        }
    }
    for (const auto &call : result.failed_hook_calls) {
        failed.push_back({call.device_handle, call.function, false, call.error, call.cause, true, call.may_have_run});
    }
    return failed;
}

std::vector<SafeStateController::Late> SafeStateController::late_devices(const Run &run, const EstopResult &result) {
    std::vector<Late> late;
    for (const auto &aside : run.aside) {
        const auto &device = aside.device;
        Late one;
        one.device = device;
        one.was_lost = aside.lost;
        one.pressed = run.pressed;
        const auto misses = [&](const std::string &function) {
            one.missed.push_back({device, function, false, {}, FailureCause::Run, false});
        };
        for (const auto &action : result.actions) {
            if (action.device_handle == device && action.later) {
                misses(action.function);
            }
        }
        for (const auto &call : run.hooks_later) {
            if (call.device_handle == device) {
                misses(call.function);
            }
        }
        for (const auto &hook : run.hooks) {
            if (hook.call->device_handle == device) {
                one.hooks.push_back(hook);
            }
        }
        late.push_back(std::move(one));
    }
    return late;
}

void SafeStateController::remember(const Run &run) { went_out_.insert(run.went_out.begin(), run.went_out.end()); }

void SafeStateController::forget(const std::string &device) {
    auto &report = background_calls_;
    std::erase_if(report.failed_actions, [&](const CallOutcome &call) { return call.device_handle == device; });
    std::erase(report.skipped_devices, device);
    std::erase(report.left_to_reassert, device);
}

void SafeStateController::list(std::vector<CallOutcome> calls) {
    for (auto &call : calls) {
        // One not made this time may have been made before, in the same stop or an earlier one.
        call.may_have_run = call.may_have_run || went_out_.contains(sent_as(call.device_handle, call.function));
        background_calls_.failed_actions.push_back(std::move(call));
    }
}

BackgroundCalls::State SafeStateController::state_by_now() const {
    using State = BackgroundCalls::State;
    return !late_.empty() || !jobs_.empty() ? State::Running : late_incomplete_ ? State::Dropped : State::Done;
}

void SafeStateController::drop_late(const std::string &why) {
    if (late_.empty()) {
        return;
    }
    for (auto &late : late_) {
        LOG_WARN("[SafeState] No more calls to " << late.device << ", which a stop had set aside: " << why);
        for (auto &call : late.missed) {
            call.error = "not called: " + why;
        }
        list(std::move(late.missed));
    }
    late_.clear();
    background_calls_.state = BackgroundCalls::State::Dropped;
}

void SafeStateController::end_turn(bool press, std::vector<Late> late) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++turns_ended_;
        presses_ -= press ? 1 : 0;
        // A press that waits sees to them itself, but after another press one of them goes first.
        // With presses that overlap none would be called otherwise. If no press waits, a clear
        // that does goes before it.
        late_turn_ = press && !late.empty() && worker_state_ == Worker::Runs && (presses_ > 0 || clears_waiting_ == 0);
        if ((presses_ == 0 || late_turn_) && !late.empty()) {
            if (press) {
                late_not_before_ = {};  // its first device may well have power
            }
            if (press && presses_ == 0) {
                background_calls_ =
                    BackgroundCalls{"pressed_stop", BackgroundCalls::State::Running, now_epoch_ms(), {}, {}, {}};
            }
            for (auto &one : late) {
                std::erase_if(late_, [&one](const Late &other) { return other.device == one.device; });
                late_.push_back(std::move(one));
            }
            // Those not yet called first, then the one whose turn was the longest ago, so that somebody
            // who presses again and again keeps none of them waiting; and those given up last.
            const auto place = [this](const Late &one) {
                const auto tried = tried_.find(one.device);
                const Tried known = tried != tried_.end() ? tried->second : Tried{};
                return std::tuple(known.given_up, known.late_turn, one.was_lost);
            };
            std::stable_sort(late_.begin(), late_.end(),
                             [&](const Late &a, const Late &b) { return place(a) < place(b); });
            if (presses_ > 0 && std::get<0>(place(late_.front()))) {
                // None is left that may answer. Not again for each press: each would wait a timeout for it.
                late_turn_ = false;
                late_.clear();
            }
            if (worker_state_ != Worker::Runs) {
                drop_late("the runtime shuts down");
            }
        }
    }
    turn_ended_.notify_all();
}

void SafeStateController::start_background_calls(std::function<bool(const std::string &device_handle)> in_scope,
                                                 std::function<bool()> in_force) {
    std::lock_guard<std::mutex> lock(mutex_);
    in_scope_ = std::move(in_scope);
    in_force_ = std::move(in_force);
    try {
        worker_ = std::thread([this] { run_jobs(); });
        worker_state_ = Worker::Runs;
    } catch (const std::system_error &e) {
        LOG_ERROR("[SafeState] No thread for the calls of a stop in the background ("
                  << e.what()
                  << "): an observed emergency stop latches and enters FAULT, and turns nothing off itself. A pressed "
                     "one does not call a device that is unreachable and that the safe state covers");
    }
}

void SafeStateController::finish_background_calls() {
    if (!worker_.joinable()) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        worker_state_ = Worker::Finishes;
    }
    turn_ended_.notify_all();
    worker_.join();
}

void SafeStateController::run_jobs() {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        for (;;) {
            // One look at the clock for both the question and the wait: with two, the pause could
            // end between them, and the plain wait would have nobody to end it.
            const auto until = late_not_before_;
            const bool paused = pause_clock_() < until;
            if (late_turn_ || worker_state_ == Worker::Ends || (jobs_.empty() && worker_state_ == Worker::Finishes) ||
                (!jobs_.empty() && jobs_.front().turn_no == turns_ended_) ||
                (!late_.empty() && clears_waiting_ == 0 && turns_ended_ == turns_taken_ && !paused)) {
                break;
            }
            if (paused && !late_.empty()) {
                turn_ended_.wait_until(lock, until);
            } else {
                turn_ended_.wait(lock);
            }
        }
        if (!late_turn_ && (worker_state_ == Worker::Ends || (jobs_.empty() && worker_state_ == Worker::Finishes))) {
            drop_late("the runtime shuts down");
            return;
        }
        if (late_turn_ || jobs_.empty() || jobs_.front().turn_no != turns_ended_) {
            late_turn_ = true;
            hold_during_late_.reset();
            Late late = std::move(late_.front());
            late_.pop_front();
            lock.unlock();
            run_late(std::move(late));
            lock.lock();
            continue;
        }
        const Job job = jobs_.front();
        jobs_.pop_front();
        lock.unlock();
        std::vector<Late> late;
        if (!stop_step("the calls of an observed stop", [&] { late = run_job(job); })) {
            std::lock_guard<std::mutex> report(mutex_);
            late_incomplete_ = true;
            if (presses_ == 0) {
                background_calls_.state = state_by_now();
            }
        }
        end_turn(false, std::move(late));
        lock.lock();
    }
}

void SafeStateController::run_late(Late late) {
    LOG_WARN("[SafeState] Calling " << late.device << ", which the stop has set aside");
    Run run;
    run.late = true;
    run.was_lost = late.was_lost;
    run.returned = late.was_lost && !is_lost(late.device, true);
    run.hooks = late.hooks;
    const auto begun = std::chrono::steady_clock::now();
    bool cut_off = false;
    run.leave_out = [&](const std::string &device, bool repeat) {
        if (device != late.device) {
            return true;
        }
        cut_off = cut_off || (!late.pressed && !repeat && in_scope_(late.device) && in_force_());
        return cut_off && !repeat;
    };
    bool planned = false;
    std::vector<CallOutcome> failed;
    stop_step("the calls to a device that was set aside", [&] {
        const provider::LateCalls late_calls;
        const auto result = make_calls(run);
        planned = !result.no_plan;
        failed = failures_of(result);
        failed.insert(failed.end(), run.not_called.begin(), run.not_called.end());
    });
    {
        // It ends its turn here, with what the report says of it.
        std::lock_guard<std::mutex> lock(mutex_);
        late_turn_ = false;
        remember(run);
        const auto now = std::chrono::steady_clock::now();
        late_not_before_ = now + (now - begun);
        auto &report = background_calls_;
        if (!cut_off || !run.called.empty()) {
            tried_[late.device] = {run.no_more.has_value(), ++late_turns_};
        }
        if (presses_ > 0) {
            late_.clear();  // the press sees to them all, and has said so in the report
        } else {
            if (!run.called.empty() || run.left_to_reassert) {
                forget(late.device);
            }
            if (cut_off) {
                std::erase(report.skipped_devices, late.device);
                report.skipped_devices.push_back(late.device);
                reached_ = std::min(reached_, Reached::OutsideTheScope);  // due when the status changes again
            }
            if (run.left_to_reassert) {
                report.left_to_reassert.push_back(late.device);
            }
            list(std::move(failed));
            late_incomplete_ = late_incomplete_ || !planned || run.interrupted;
            report.state = state_by_now();
            if (cut_off && hold_during_late_) {
                // The status may have changed back since it was asked, and that hold() found no call due.
                queue_job(*hold_during_late_);
            }
        }
    }
    turn_ended_.notify_all();
}

std::vector<SafeStateController::Late> SafeStateController::run_job(const Job &job) {
    using State = BackgroundCalls::State;
    std::vector<CallOutcome> failed;
    std::vector<Late> late;
    bool rest_only = false;  // the devices outside the scope have had theirs
    bool sets_aside = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (presses_ > 0) {
            return late;  // a press has taken over
        }
        sets_aside = worker_state_ == Worker::Runs;
        rest_only = reached_ == Reached::OutsideTheScope;
        if (reached_ == Reached::All || (rest_only && in_force_())) {
            // The status changed again since the hold.
            background_calls_.state = state_by_now();
            return late;
        }
        late_incomplete_ = late_incomplete_ && !late_.empty();
        background_calls_.state = State::Running;
        failed = background_calls_.failed_actions;  // of the same stop, and still so
    }
    LOG_WARN("[SafeState] Making the calls of the observed stop");
    bool taken_over = false;
    bool dropped = false;
    bool no_plan = false;
    std::set<std::string> cut_off;
    std::set<std::string> called;  // the devices that this job has called itself
    const auto report = [&](bool ends) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (presses_ > 0) {
            return State::TakenOver;  // trigger() has said so
        }
        // The calls end with those to the devices set aside.
        const auto state = ends && late.empty() ? state_by_now() : State::Running;
        background_calls_.state = state;
        background_calls_.skipped_devices.assign(cut_off.begin(), cut_off.end());
        background_calls_.failed_actions.clear();
        std::erase_if(background_calls_.left_to_reassert,
                      [&](const std::string &device) { return called.contains(device); });
        list(failed);
        return state;
    };
    // The devices outside the scope, and then those in it, whose power may be cut.
    for (const bool scope : {false, true}) {
        if (!scope && rest_only) {
            continue;
        }
        Run run;
        run.pressed_in = job.pressed_in;
        run.sets_aside = sets_aside;
        run.leave_out = [&](const std::string &device, bool repeat) {
            bool shutting_down = false;
            bool ends = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                ends = worker_state_ == Worker::Ends;
                taken_over = taken_over || presses_ > 0 || ends;
                shutting_down = worker_state_ == Worker::Finishes;
            }
            if ((repeat ? ends : taken_over) || in_scope_(device) != scope) {
                return true;
            }
            if (!scope || repeat) {
                return false;
            }
            if (in_force_()) {
                cut_off.insert(device);
                return true;
            }
            dropped = dropped || shutting_down;
            return shutting_down;
        };
        const auto result = make_calls(run);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            remember(run);
        }
        no_plan = no_plan || result.no_plan;
        const auto failures = failures_of(result);
        // In place of what an earlier job of the same stop said of these devices.
        auto now_known = run.called;
        for (const auto &call : failures) {
            now_known.insert(call.device_handle);
        }
        std::erase_if(failed, [&](const CallOutcome &call) { return now_known.contains(call.device_handle); });
        failed.insert(failed.end(), failures.begin(), failures.end());
        called.insert(now_known.begin(), now_known.end());
        auto aside = late_devices(run, result);
        std::move(aside.begin(), aside.end(), std::back_inserter(late));
        report(false);
    }
    // Without a plan the next change of the status tries again.
    if (!taken_over && !no_plan) {
        std::lock_guard<std::mutex> lock(mutex_);
        reached_ = std::max(reached_, cut_off.empty() && !dropped ? Reached::All : Reached::OutsideTheScope);
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        late_incomplete_ = late_incomplete_ || dropped || no_plan;
    }
    const auto end = report(true);
    LOG_WARN("[SafeState] The calls of the observed stop: "
             << background_state_to_string(end) << ", " << failed.size() << " failed, " << cut_off.size()
             << " device(s) without power left out, " << late.size() << " set aside");
    return late;
}

EstopResult SafeStateController::trigger(const std::string &reason) {
    // Latched and counted at once, whatever another stop is doing. Then this one
    // waits for its turn to make its calls, and has no lock while it makes them.
    std::unique_lock<std::mutex> lock(mutex_);
    auto pressed_in = read_mode_before_latch();
    latched_.store(true);
    ++stops_;
    const auto latched_at = now_epoch_ms();
    latched_at_ms_ = latched_at;
    reset_restored_reason();
    stop_step("the log", [&] { LOG_WARN("[SafeState] E-stop engaged" << (reason.empty() ? "" : (": " + reason))); });
    // It makes every call, so an observed stop leaves the rest of its own to it.
    ++presses_;
    if (!background_calls_.of.empty()) {
        background_calls_.state = BackgroundCalls::State::TakenOver;
        background_calls_.skipped_devices.clear();
        background_calls_.failed_actions.clear();
        background_calls_.left_to_reassert.clear();
    }
    // In the order they came, so the newest is the last to save the latch.
    const auto turn_no = turns_taken_++;
    if (turns_ended_ != turn_no || late_turn_) {
        turn_ended_.wait(lock, [&] { return turns_ended_ == turn_no && !late_turn_; });
        if (mode_manager_ != nullptr) {
            pressed_in = mode_manager_->current_mode();  // the hooks that count are those for the mode by now
        }
    }
    late_.clear();
    late_incomplete_ = false;
    Run run;
    run.pressed_in = pressed_in;
    run.pressed = true;
    run.sets_aside = worker_state_ == Worker::Runs;
    lock.unlock();
    // However this returns, the next stop gets its turn, and a clear its end.
    struct Turn {
        SafeStateController &controller;
        std::vector<Late> late;
        Turn(const Turn &) = delete;
        Turn &operator=(const Turn &) = delete;
        explicit Turn(SafeStateController &owner) : controller(owner) {}
        ~Turn() { controller.end_turn(true, std::move(late)); }
    } turn(*this);

    // From here on, whatever throws, the steps after it run and FAULT is entered:
    // the latch refuses the tree's calls, which would otherwise stay in AUTO.
    stop_step("saving the latch, which a restart may then lose,", [&] {
        // On disk before the ladder runs, so a crash or restart mid-ladder still
        // comes back latched (#482).
        if (latch_store_ != nullptr) {
            std::string error;
            bool saved = false;
            latch_writer_
                .submit([&] {
                    saved = latch_store_->save(latched_at, reason, error);
                    if (saved) {
                        found_only_ = false;  // before a hold's save behind this one, which looks at it
                    }
                })
                .get();
            if (!saved) {
                LOG_ERROR("[SafeState] E-stop latch not persisted (" << error << "); " << unpersisted_consequence());
            }
        }
    });

    auto result = make_calls(run);
    stop_step("listing the devices that were set aside", [&] {
        turn.late = late_devices(run, result);
        for (const auto &call : run.hooks_later) {
            result.failed_hook_calls.push_back(
                {call.device_handle, call.function, call.error, call.cause, call.may_have_run});
        }
    });
    {
        // Without a plan, a later change of an observed stop's status tries again.
        std::lock_guard<std::mutex> done(mutex_);
        reached_ = result.no_plan ? Reached::Nobody : Reached::All;
        remember(run);
    }

    // On an automation machine, also drive FAULT: any->FAULT is always valid and
    // cannot be vetoed, so it stops the behavior tree and routes the operator to
    // the FAULT->MANUAL recovery path. It comes last, so a change out of it
    // meanwhile does not outlive the stop.
    if (mode_manager_ != nullptr) {
        result.fault_requested = true;
        std::string err;
        const EnteringFault entering(this);
        result.fault_ok = mode_manager_->set_mode(automation::RuntimeMode::FAULT, err);
        if (!result.fault_ok) {
            LOG_WARN("[SafeState] Could not drive FAULT on e-stop: " << err);
        }
    }

    if (result.safe_state_achieved) {
        LOG_INFO("[SafeState] E-stop ladder=" << safe_state_kind_to_string(result.kind)
                                              << " actions=" << result.actions.size() << " safe_state_achieved=true");
    } else {
        LOG_WARN("[SafeState] E-stop ladder=" << safe_state_kind_to_string(result.kind)
                                              << " actions=" << result.actions.size() << " safe_state_achieved=false");
    }
    return result;
}

std::optional<std::string> SafeStateController::clear(const std::optional<StopMark> &asked) {
    const auto refuse = [](std::string why) {
        LOG_WARN("[SafeState] E-stop latch clear refused: " << why);
        return std::optional<std::string>(std::move(why));
    };
    // Judged as the clear arrives, before any wait: releasing the stop while
    // the clear waits must not perform it. The count comes first, so a stop
    // after it shows either there or in the guard.
    const auto stops_at_arrival = asked ? asked->stops : stops_.load();
    if (clear_guard_) {
        if (auto refusal = clear_guard_()) {
            return refuse(std::move(*refusal));
        }
    }
    // The latch holds until the saves before this clear have finished. Waited
    // for without mutex_, so a stop observed meanwhile is held at once (#910).
    latch_writer_.submit([] {}).get();
    std::unique_lock<std::mutex> lock(mutex_);
    // Nor before every stop that has come has made its calls: a clear between
    // two of them would let others in (kernel RFC, K3).
    ++clears_waiting_;
    turn_ended_.wait(lock, [this] { return turns_ended_ == turns_taken_ && !late_turn_; });
    --clears_waiting_;
    turn_ended_.notify_all();  // the devices set aside get their calls if it is refused below
    if (clear_guard_) {
        if (auto refusal = clear_guard_()) {
            return refuse(std::move(*refusal));
        }
    }
    // Whoever sent this clear cannot have known of a stop that came after it.
    if (stops_ != stops_at_arrival) {
        return refuse(
            "a stop was engaged after this clear arrived; check why, make the machine safe, then clear again");
    }
    // A stop engaged while the store is missing is held only in memory, and a
    // clear could not be recorded either: the next start, with the disk back,
    // would not know of it (#1077).
    if (latch_store_ != nullptr) {
        if (const auto &why = latch_store_->unavailable(); why.has_value()) {
            return refuse(std::format("the data store is not there ({}); mount it, then restart the runtime", *why));
        }
    }
    latched_.store(false, std::memory_order_release);
    latched_at_ms_.reset();
    reached_ = Reached::Nobody;
    drop_late("the stop was cleared first");
    went_out_.clear();
    tried_.clear();
    restored_reason_.reset();
    found_only_ = false;
    LOG_INFO("[SafeState] E-stop latch cleared");
    if (latch_store_ != nullptr) {
        std::string error;
        bool removed = false;
        auto done = latch_writer_.submit([&] { removed = latch_store_->remove(error); });
        lock.unlock();
        done.get();
        if (!removed) {
            // Fails toward held: what is left behind latches the next start.
            LOG_WARN("[SafeState] E-stop clear not stored (" << error << "); the next start will come back latched");
        }
    }
    return std::nullopt;
}

int SafeStateController::clears_waiting() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return clears_waiting_;
}

void SafeStateController::reset_restored_reason() {
    // While the store is missing, the status keeps saying so after a new stop:
    // that is still why a clear is refused (#1077).
    if (latch_store_ == nullptr || !latch_store_->unavailable()) {
        restored_reason_.reset();
    }
}

const char *SafeStateController::unpersisted_consequence() const {
    return latch_store_ != nullptr && latch_store_->unavailable()
               ? "it is held in memory, and a clear is refused until the store is back"
               : "a restart would come back unlatched";
}

void SafeStateController::set_clear_guard(std::function<std::optional<std::string>()> guard) {
    std::lock_guard<std::mutex> lock(mutex_);
    clear_guard_ = std::move(guard);
}

void SafeStateController::set_unreachable_probe(std::function<bool(const std::string &device_handle)> probe) {
    std::lock_guard<std::mutex> lock(mutex_);
    unreachable_ = std::move(probe);
}

bool SafeStateController::queue_job(automation::RuntimeMode pressed_in) {
    // Not again for a device that has had its calls since the latch engaged:
    // nothing else can have changed it since. A press makes them all itself.
    // `jobs_.empty()`: no job of an observed stop is waiting. One that is will do,
    // as it asks for the status only when it runs. Another kind of job would not
    // (#1233).
    if (worker_state_ != Worker::Runs || presses_ > 0 || !jobs_.empty() ||
        reached_ >= (in_force_() ? Reached::OutsideTheScope : Reached::All)) {
        return false;
    }
    jobs_.push_back({pressed_in, turns_taken_++});
    // Said here, so that no status shows the latch with the calls of a stop before it.
    using State = BackgroundCalls::State;
    if (reached_ != Reached::Nobody || (!background_calls_.of.empty() && background_calls_.state == State::Running)) {
        background_calls_.state = State::Running;  // more calls of the same stop
    } else {
        background_calls_ = BackgroundCalls{"observed_stop", State::Running, now_epoch_ms(), {}, {}, {}};
    }
    turn_ended_.notify_all();
    return true;
}

void SafeStateController::hold(const std::string &reason) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto mode = read_mode_before_latch();
        const bool latched = latched_.load(std::memory_order_acquire);
        const bool found = latched && found_only_;
        // restored_reason_ goes with this project's first stop, while
        // found_only_ stays until one is saved.
        if (latched && !(found && restored_reason_)) {
            // Already held: the latch keeps the time and file of when it was
            // engaged, and the stop still enters FAULT below (#547).
            LOG_WARN("[SafeState] E-stop latch already held: " << reason);
        } else {
            latched_.store(true);
            latched_at_ms_ = now_epoch_ms();
            reset_restored_reason();
            LOG_WARN("[SafeState] E-stop latch held: " << reason);
        }
        ++stops_;
        if (!queue_job(mode)) {
            hold_during_late_ = mode;
        }
        if (latch_store_ != nullptr && (!latched || found)) {
            latch_writer_.submit(
                [this, at = latched_at_ms_.value_or(now_epoch_ms()), reason, found] { save_hold(at, reason, found); });
        }
    }
    // FAULT outside mutex_, and at once. Its hooks make no calls on this thread:
    // the worker makes them.
    if (mode_manager_ != nullptr) {
        std::string err;
        const EnteringFault entering(this);
        if (!mode_manager_->set_mode(automation::RuntimeMode::FAULT, err)) {
            LOG_ERROR("[SafeState] E-stop hold could not enter FAULT: " << err);
        }
    }
}

void SafeStateController::save_hold(int64_t latched_at_epoch_ms, const std::string &reason, bool found) {
    if (found && !found_only_) {
        return;  // an earlier save has written this project's stop
    }
    std::string error;
    bool saved = false;
    try {
        saved = latch_store_->save(latched_at_epoch_ms, reason, error);
    } catch (const std::exception &e) {
        error = e.what();  // nothing reads the future
    }
    if (!saved) {
        LOG_ERROR("[SafeState] E-stop latch not persisted (" << error << "); " << unpersisted_consequence());
    } else {
        found_only_ = false;  // not before: the next hold() then tries again
    }
}

void SafeStateController::start_latch_writer() {
    std::lock_guard<std::mutex> lock(mutex_);
    latch_writer_.start();
}

void SafeStateController::attach_latch_store(std::unique_ptr<LatchStore> store) {
    std::lock_guard<std::mutex> lock(mutex_);
    latch_store_ = std::move(store);
    if (latch_store_ == nullptr) {
        return;
    }
    const PersistedLatch persisted = latch_store_->load();
    for (const auto &stop : persisted.not_applied) {
        LOG_WARN("[SafeState] Software stop not applied here: " << stop);
    }
    if (persisted.state == PersistedLatch::State::Absent) {
        return;
    }
    latched_.store(true, std::memory_order_release);
    // latched_at is never null while latched; a file that cannot say when
    // gets the time it was found.
    latched_at_ms_ = persisted.latched_at_epoch_ms.value_or(now_epoch_ms());
    restored_reason_ = std::format("started latched: {}", persisted.detail);
    LOG_WARN("[SafeState] E-stop " << *restored_reason_
                                   << "; clear it (POST /v0/estop/clear) once the machine is "
                                      "safe");
    // Latched for another project's file: this one needs its own, since the
    // other may not latch it at the next start. hold() replaces it with a stop
    // of this project's when there is one.
    found_only_ = !persisted.own_file || persisted.found_only;
    if (!persisted.own_file) {
        std::string error;
        if (!latch_store_->save(*latched_at_ms_, *restored_reason_, error, true)) {
            LOG_ERROR("[SafeState] E-stop latch not persisted (" << error << "); a restart may come back unlatched");
        }
    }
}

EstopCapability SafeStateController::capability() const {
    EstopCapability cap;
    // Kind and uncovered list from one evaluation of the plan, so the pair
    // cannot disagree (#640).
    const auto kept_plan = plan_keeper_->kept.get(registry_.inventory());
    cap.software_safe_state = kept_plan->summary.kind;
    cap.uncovered_functions = kept_plan->summary.uncovered;
    cap.uncovered_actuating_functions = cap.uncovered_functions.size();
    {
        // Read latch flag and timestamp together so the pair is consistent
        // against a concurrent clear() (no {latched:true, latched_at:null}).
        std::lock_guard<std::mutex> lock(mutex_);
        cap.latched = latched_.load(std::memory_order_acquire);
        cap.latched_at_epoch_ms = latched_at_ms_;
        cap.restored_reason = restored_reason_;
        if (!background_calls_.of.empty()) {
            cap.background_calls = background_calls_;
        }
    }
    return cap;
}

}  // namespace control
}  // namespace anolis
