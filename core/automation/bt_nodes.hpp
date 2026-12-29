#pragma once

#include <behaviortree_cpp/action_node.h>
#include <behaviortree_cpp/condition_node.h>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

#include "automation/bt_services.hpp"
#include "values/value.hpp"

namespace BT {
class BehaviorTreeFactory;
}  // namespace BT

namespace anolis {

// Forward declarations
namespace state {
class StateCache;
}
namespace control {
class CallRouter;
}
namespace registry {
class ProviderRegistry;
}  // namespace registry

namespace automation {

class ParameterManager;

/**
 * ReadSignalNode - BT action node for reading device signals
 *
 * Reads a signal value from StateCache via blackboard.
 *
 * XML Port Configuration:
 * - device_handle (input): "provider_id/device_id"
 * - signal_id (input): Signal identifier
 * - value (output): Signal value as a double; written only on SUCCESS
 * - quality (output): Signal quality ("OK", "STALE", "UNAVAILABLE", "FAULT")
 *
 * Returns:
 * - SUCCESS: Signal read successfully, value/quality written to outputs
 * - FAILURE: Signal not found, or with no number or bool to give, or
 *   StateCache unavailable; quality is written then too
 *
 * Example XML:
 * <ReadSignal device_handle="sim/tempctl0" signal_id="tc1_temp"
 *             value="{temp_value}" quality="{temp_quality}"/>
 */
class ReadSignalNode : public BT::SyncActionNode {
public:
    ReadSignalNode(const std::string &name, const BT::NodeConfig &config);

    BT::NodeStatus tick() override;

    static BT::PortsList providedPorts();

private:
    std::optional<BTServiceContext> get_services() const;
};

/// Whether CallDevice's `args`, as written in the tree, means a call with no arguments.
bool means_no_call_args(const std::string &port_text);

/// Reads the text of CallDevice's `args`, a JSON object with or without the
/// json: prefix, into `args`. Returns why it cannot be read, or "".
std::string parse_call_args(std::string text, std::map<std::string, values::Value> &args);

/**
 * CallDeviceNode - BT action node for calling device functions
 *
 * Invokes a device function via CallRouter with arguments.
 *
 * XML Port Configuration:
 * - device_handle (input): "provider_id/device_id"
 * - function_name (input): Function identifier
 * - args (input, optional): JSON object with function arguments (e.g., 'json:{"target":25.0}')
 * - success (output): Call result (true/false)
 * - error (output): Error message if call failed
 *
 * Returns:
 * - SUCCESS: Function executed successfully
 * - FAILURE: Function call failed (precondition violated, provider unavailable, etc.)
 *
 * Example XML:
 * <CallDevice device_handle="sim/tempctl0" function_name="set_target_temp"
 *             args='json:{"target":25.0}' success="{call_success}" error="{call_error}"/>
 *
 * Note: This node may BLOCK during device call execution. Design BTs accordingly.
 */
class CallDeviceNode : public BT::SyncActionNode {
public:
    CallDeviceNode(const std::string &name, const BT::NodeConfig &config);

    BT::NodeStatus tick() override;

    static BT::PortsList providedPorts();

private:
    std::optional<BTServiceContext> get_services() const;
};

/**
 * CheckQualityNode - BT condition node for verifying signal quality
 *
 * Checks if a signal's quality meets expectations.
 *
 * XML Port Configuration:
 * - device_handle (input): "provider_id/device_id"
 * - signal_id (input): Signal identifier
 * - expected_quality (input, optional): Expected quality ("OK", default)
 *
 * Returns:
 * - SUCCESS: Signal quality matches expected
 * - FAILURE: Signal quality does not match or signal not found
 *
 * Example XML:
 * <CheckQuality device_handle="sim/tempctl0" signal_id="tc1_temp"
 *               expected_quality="OK"/>
 *
 * This is useful for gating control actions on sensor availability:
 * <Sequence>
 *   <CheckQuality device_handle="sim/tempctl0" signal_id="tc1_temp"/>
 *   <CallDevice device_handle="sim/tempctl0" function_name="set_target_temp"
 *               args='json:{"target":30.0}'/>
 * </Sequence>
 */
class CheckQualityNode : public BT::ConditionNode {
public:
    CheckQualityNode(const std::string &name, const BT::NodeConfig &config);

    BT::NodeStatus tick() override;

    static BT::PortsList providedPorts();

private:
    std::optional<BTServiceContext> get_services() const;
};

/**
 * GetParameterNode - BT action node for reading runtime parameters
 *
 * Reads a parameter value from ParameterManager via blackboard.
 *
 * XML Port Configuration:
 * - param (input): Parameter name
 * - value (output): Parameter value (numeric only:
 * double/int64)
 * Returns:
 * - SUCCESS: Parameter read successfully, value written to output
 * - FAILURE: Parameter not found, ParameterManager
 * unavailable, or non-numeric type
 * Example XML: <GetParameter param="temp_setpoint" value="{target_temp}"/>
 *
 * Note: To use parameter values with CallDevice, construct JSON args using Script nodes
 * or use static values directly in the args attribute.
 */
class GetParameterNode : public BT::SyncActionNode {
public:
    GetParameterNode(const std::string &name, const BT::NodeConfig &config);

    BT::NodeStatus tick() override;

    static BT::PortsList providedPorts();

private:
    std::optional<BTServiceContext> get_services() const;
};

/**
 * GetParameterBoolNode - BT action node for reading bool runtime parameters.
 *
 * XML Port Configuration:
 * - param (input): Parameter name
 * - value (output): Parameter value (bool only)
 *
 * Returns:
 * - SUCCESS: Parameter read successfully and is bool
 * - FAILURE: Parameter missing, manager unavailable, or non-bool type
 */
class GetParameterBoolNode : public BT::SyncActionNode {
public:
    GetParameterBoolNode(const std::string &name, const BT::NodeConfig &config);

    BT::NodeStatus tick() override;

    static BT::PortsList providedPorts();

private:
    std::optional<BTServiceContext> get_services() const;
};

/**
 * GetParameterInt64Node - BT action node for reading int64 runtime parameters.
 *
 * Returns SUCCESS only when the parameter exists and has int64 type.
 */
class GetParameterInt64Node : public BT::SyncActionNode {
public:
    GetParameterInt64Node(const std::string &name, const BT::NodeConfig &config);

    BT::NodeStatus tick() override;

    static BT::PortsList providedPorts();

private:
    std::optional<BTServiceContext> get_services() const;
};

/**
 * CheckBoolNode - generic bool condition node.
 *
 * Returns SUCCESS when input `value` equals `expected` (default true).
 */
class CheckBoolNode : public BT::ConditionNode {
public:
    CheckBoolNode(const std::string &name, const BT::NodeConfig &config);

    BT::NodeStatus tick() override;

    static BT::PortsList providedPorts();
};

/**
 * PeriodicPulseWindowNode - Generic periodic scheduler window.
 *
 * Computes whether current time is inside a pulse window after startup delay.
 * Useful for simple time-based dosing/actuation schedules.
 */
class PeriodicPulseWindowNode : public BT::SyncActionNode {
public:
    PeriodicPulseWindowNode(const std::string &name, const BT::NodeConfig &config);

    BT::NodeStatus tick() override;

    static BT::PortsList providedPorts();

private:
    bool initialized_ = false;
    int64_t enabled_at_ms_ = 0;
};

/**
 * RequestedPulseWindowNode - One pulse per operator request (#697).
 *
 * `request` is a counter parameter an operator increases, such as from an
 * operator action. Each increase runs one pulse: `delay_s`, then `active` for
 * `pulse_s`. Requests that arrive while one runs wait their turn (`queued`),
 * up to `max_queued` outstanding, the running one included (default 1);
 * presses beyond it add nothing.
 * The counter's first value is the baseline, so a runtime start runs nothing,
 * and a counter that drops (a restart's default) only moves the baseline.
 * Names no device: a tree drives an output from `active`.
 */
class RequestedPulseWindowNode : public BT::SyncActionNode {
public:
    RequestedPulseWindowNode(const std::string &name, const BT::NodeConfig &config);

    BT::NodeStatus tick() override;

    static BT::PortsList providedPorts();

private:
    bool initialized_ = false;
    int64_t last_request_ = 0;
    int64_t queued_ = 0;
    bool running_ = false;
    int64_t start_ms_ = 0;
};

/**
 * EmitOnChangeOrIntervalNode - Generic emission gate.
 *
 * Emits true when an input key changes or keepalive interval elapses.
 * This helps avoid unnecessary repeated calls while preserving liveness.
 */
class EmitOnChangeOrIntervalNode : public BT::SyncActionNode {
public:
    EmitOnChangeOrIntervalNode(const std::string &name, const BT::NodeConfig &config);

    BT::NodeStatus tick() override;

    static BT::PortsList providedPorts();

private:
    bool has_last_emit_ = false;
    int64_t last_emit_ms_ = 0;
    std::string last_key_;
    bool awaiting_sent_ = false;     ///< The last tick emitted; `sent` will say whether its call succeeded.
    uint64_t sent_seq_at_emit_ = 0;  ///< `sent`'s write count at that emit: a later one is that call's.
    bool resend_ = false;            ///< The last emitted call failed: emit again (#812).
};

/**
 * BuildArgsJsonNode - Build JSON args object from typed input slots.
 *
 * Supports up to 6 argument slots, each with:
 * - argN_name (string)
 * - argN_type (optional: int64|double|bool|string)
 * - argN_num / argN_bool / argN_str (one value source)
 */
class BuildArgsJsonNode : public BT::SyncActionNode {
public:
    BuildArgsJsonNode(const std::string &name, const BT::NodeConfig &config);

    BT::NodeStatus tick() override;

    static BT::PortsList providedPorts();
};

/// Registers every node above: the set a tree may use beside
/// BehaviorTree.CPP's own, and the one the published node model lists.
void register_nodes(BT::BehaviorTreeFactory &factory);

}  // namespace automation
}  // namespace anolis
