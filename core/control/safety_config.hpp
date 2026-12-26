#pragma once

/**
 * @file safety_config.hpp
 * @brief Settings for the software stop, the stop chain and mode-transition
 *        hooks, as `runtime/config.hpp` parses them.
 */

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "values/parameter_types.hpp"

namespace anolis {
namespace runtime {

/**
 * @brief Generic device call payload for a mode-transition hook.
 */
struct ModeTransitionCallConfig {
    std::string device_handle;                               // provider_id/device_id
    uint32_t function_id = 0;                                // optional numeric selector
    std::string function_name;                               // optional name selector
    std::map<std::string, automation::ParameterValue> args;  // scalar args only
};

/**
 * @brief Hook definition for mode transition lifecycle.
 *
 * `from` or `to` may be empty (wildcard). Matching is runtime-string based
 * against MANUAL/AUTO/IDLE/FAULT.
 */
struct ModeTransitionHookConfig {
    std::string from;  // optional mode filter, empty or "*" means any
    std::string to;    // optional mode filter, empty or "*" means any
    bool fail_on_error = true;
    std::vector<ModeTransitionCallConfig> calls;
};

/**
 * @brief Grouped mode transition hooks by lifecycle timing.
 */
struct ModeTransitionHooksConfig {
    std::vector<ModeTransitionHookConfig> before_transition;
    std::vector<ModeTransitionHookConfig> after_transition;
};

/**
 * @brief Declared software safe-state actions for `POST /v0/estop`.
 *
 * Parsed independently of the `automation` section so it is available on a
 * pure-manual machine. The estop ladder consumes these in order: run `hooks`;
 * else drive `setpoints` (only if they cover every actuating output); else zero
 * all actuating outputs, but only if `zero_is_safe` is explicitly asserted.
 */
struct SafeStateConfig {
    std::vector<ModeTransitionCallConfig> hooks;
    std::vector<ModeTransitionCallConfig> setpoints;
    bool zero_is_safe = false;
};

/**
 * @brief What `safety.on_startup` does to outputs at startup (#362).
 *
 * `SafeState` runs `safety.safe_state` once, after provider discovery and
 * before the HTTP server opens. `Leave` leaves outputs as they were.
 */
enum class StartupOutputs { SafeState, Leave };

/**
 * @brief Settings from the top-level `safety` YAML section.
 */
/**
 * @brief `safety.stop_chain` (#483): observing the emergency stop.
 *
 * `status` names a boolean signal any provider publishes,
 * `provider/device/signal`, and the value that means the stop is in force.
 * `devices` is the scope: what the stop removes power from. The runtime only
 * observes; it never drives the chain. Absent means today's behaviour.
 */
struct StopChainStatusConfig {
    std::string signal;  // "provider/device/signal"
    bool active = true;  // the value meaning "stop in force"
};

/**
 * @brief What a device in scope does when the stop is in force (#484).
 *
 * A device with no expectation is held and never raises a mismatch.
 */
enum class StopChainExpect {
    PowerLoss,     // goes silent
    ReportsEstop,  // stays on the bus and reports its `estop` signal true
};

struct StopChainConfig {
    std::optional<StopChainStatusConfig> status;
    std::vector<std::string> devices;                     // "provider/device" handles in scope
    std::map<std::string, StopChainExpect> expectations;  // by handle; a device with none is absent
};

struct SafetyConfig {
    SafeStateConfig safe_state;
    StartupOutputs on_startup = StartupOutputs::SafeState;
    StopChainConfig stop_chain;
};

}  // namespace runtime
}  // namespace anolis
