#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>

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

// Typed blackboard payload consumed by all custom BT nodes.
struct BTServiceContext {
    state::StateCache* state_cache = nullptr;
    control::CallRouter* call_router = nullptr;
    registry::ProviderRegistry* provider_registry = nullptr;
    /// The stops counted when this tick started. A tick that waits for a provider
    /// can outlast a stop and its clear, and what it read and decided is from
    /// before them (#1196).
    std::uint64_t stops_at_tick = 0;
    /// Read-only: `ParameterManager::set` journals synchronously, which the
    /// tick thread must not do (#425).
    const ParameterManager* parameter_manager = nullptr;
    /// Told each device call's outcome as `(device_handle, function, success,
    /// error)`. A non-empty return is a fault: the call has failed too often in
    /// a row, and the node throws it so the engine-fault path enters FAULT (#678).
    std::function<std::string(const std::string&, const std::string&, bool, const std::string&)> on_call_result;
    /// Told that a call was refused because AUTO has ended or is ending (#762).
    std::function<void()> on_automation_stopped;
    /// The time the scheduling nodes read, in milliseconds. A test sets its own.
    std::function<int64_t()> now_ms = steady_now_ms;
};

inline constexpr const char* kBTServiceContextKey = "anolis.bt_service_context";

}  // namespace automation
}  // namespace anolis
