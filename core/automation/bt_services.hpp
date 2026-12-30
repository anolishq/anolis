#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>

#include "control/i_actuation_latch.hpp"

namespace anolis {
namespace state {
class StateCache;
}
namespace control {
class CallRouter;
}
namespace registry {
class ProviderRegistry;
}
namespace automation {

class ParameterManager;

// Monotonic, so a wall-clock jump does not distort a schedule.
inline int64_t steady_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/// How one device call of a CallDevice node ended.
struct DeviceCallOutcome {
    std::string device_handle;
    std::string function;
    bool success = false;
    std::string error;
    uint16_t node_uid = 0;  ///< Which node made it, unique in the tree, SubTrees included.
    std::string node;       ///< Its path in the tree, to show; two nodes can share one.
    std::string args;       ///< The text of its arguments, to show; empty when it could not be read.
};

// Typed blackboard payload consumed by all custom BT nodes.
struct BTServiceContext {
    state::StateCache* state_cache = nullptr;
    control::CallRouter* call_router = nullptr;
    registry::ProviderRegistry* provider_registry = nullptr;
    /// How the stop stood when this tick started. A tick that waits for a
    /// provider can outlast a stop and its clear, and what it read and decided is
    /// from before them (#1196).
    control::StopMark tick_started;
    /// Read-only: `ParameterManager::set` journals synchronously, which the
    /// tick thread must not do (#425).
    const ParameterManager* parameter_manager = nullptr;
    /// Told how each device call ended. A non-empty return is a fault: calls
    /// have failed too often in a row, and the node throws it so the
    /// engine-fault path enters FAULT (#678).
    std::function<std::string(const DeviceCallOutcome&)> on_call_result;
    /// Told that a call was refused because AUTO has ended or is ending (#762),
    /// or because of a stop, which ends it too (#1195).
    std::function<void()> on_automation_stopped;
    /// The time the scheduling nodes read, in milliseconds. A test sets its own.
    std::function<int64_t()> now_ms = steady_now_ms;
};

inline constexpr const char* kBTServiceContextKey = "anolis.bt_service_context";

}  // namespace automation
}  // namespace anolis
