#include "automation/bt_nodes.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <stdexcept>

#include "automation/parameter_manager.hpp"
#include "control/call_router.hpp"
#include "logging/logger.hpp"
#include "state/state_cache.hpp"

namespace anolis {
namespace automation {

namespace {
std::optional<BTServiceContext> read_service_context(const BT::TreeNode &node, const char *node_name) {
    const auto blackboard = node.config().blackboard;
    if (!blackboard) {
        LOG_ERROR("[" << node_name << "] Blackboard is null");
        return std::nullopt;
    }

    try {
        // BTRuntime puts the context on the root blackboard. A SubTree has its
        // own, whose parent chain leads there, so read the root's: a node in a
        // SubTree without _autoremap found nothing and failed every tick (#807).
        return blackboard->rootBlackboard()->get<BTServiceContext>(kBTServiceContextKey);
    } catch (const std::exception &e) {
        LOG_ERROR("[" << node_name << "] Missing/invalid BT service context: " << e.what());
        return std::nullopt;
    }
}

// An optional input (#941): nullopt when the port is not in the node's
// input_ports, so the caller's default applies, and the value otherwise.
// BehaviorTree.CPP puts a declared port default there when the tree leaves the
// port out, so only a port declared without one reaches nullopt. A port that
// reads a blackboard entry nothing wrote, or one that cannot be converted to
// the port's type, sets `error`, naming the port, so the node fails instead of
// running on the default (an unwritten `enabled` ran a pulse window).
template <typename T>
std::optional<T> optional_input(const BT::TreeNode &node, const std::string &port, std::string &error) {
    const auto &ports = node.config().input_ports;
    if (ports.find(port) == ports.end()) {
        return std::nullopt;
    }
    auto value = node.getInput<T>(port);
    if (value) {
        return value.value();
    }
    if (error.empty()) {
        error = "input '" + port + "': " + value.error();
    }
    return std::nullopt;
}

int64_t current_time_ms() {
    // Use monotonic time to avoid schedule distortions from wall-clock jumps.
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
}  // namespace

// Helper: Convert protobuf Value to double (for output port). A string, bytes
// or unset value has no number to give, so there is none: ReadSignal fails
// rather than report 0.0 as a successful read (#816).
static std::optional<double> value_to_double(const anolis::deviceprovider::v1::Value &val) {
    switch (val.kind_case()) {
        case anolis::deviceprovider::v1::Value::kDoubleValue:
            return val.double_value();
        case anolis::deviceprovider::v1::Value::kInt64Value:
            return static_cast<double>(val.int64_value());
        case anolis::deviceprovider::v1::Value::kUint64Value:
            return static_cast<double>(val.uint64_value());
        case anolis::deviceprovider::v1::Value::kBoolValue:
            return val.bool_value() ? 1.0 : 0.0;
        default:
            return std::nullopt;
    }
}

static const char *value_kind_name(const anolis::deviceprovider::v1::Value &val) {
    switch (val.kind_case()) {
        case anolis::deviceprovider::v1::Value::kStringValue:
            return "a string";
        case anolis::deviceprovider::v1::Value::kBytesValue:
            return "bytes";
        default:
            return "unset";
    }
}

// The quality a reading has as HTTP and events name it: an unknown quality,
// or one the provider did not set, is UNAVAILABLE (#888 review).
static anolis::deviceprovider::v1::SignalValue_Quality normalized_quality(
    anolis::deviceprovider::v1::SignalValue_Quality q) {
    switch (q) {
        case anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_OK:
        case anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_STALE:
        case anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_FAULT:
            return q;
        default:
            return anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_UNKNOWN;
    }
}

// Helper: Convert quality enum to string, with the names HTTP and events use.
static std::string quality_to_string(anolis::deviceprovider::v1::SignalValue_Quality q) {
    switch (normalized_quality(q)) {
        case anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_OK:
            return "OK";
        case anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_STALE:
            return "STALE";
        case anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_FAULT:
            return "FAULT";
        default:
            return "UNAVAILABLE";
    }
}

// Helper: Convert string to quality enum
// The quality names CheckQuality accepts. UNAVAILABLE is the name HTTP and
// events give QUALITY_UNKNOWN; UNKNOWN is kept for trees written before. Any
// other text is not a quality (#797).
static std::optional<anolis::deviceprovider::v1::SignalValue_Quality> string_to_quality(const std::string &s) {
    if (s == "OK") {
        return anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_OK;
    }
    if (s == "STALE") {
        return anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_STALE;
    }
    if (s == "FAULT") {
        return anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_FAULT;
    }
    if (s == "UNAVAILABLE" || s == "UNKNOWN") {
        return anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_UNKNOWN;
    }
    return std::nullopt;
}

static constexpr const char *kQualityNames = "OK, STALE, FAULT, UNAVAILABLE";

// Helper: Create protobuf Value from double
static anolis::deviceprovider::v1::Value double_to_value(double d) {
    anolis::deviceprovider::v1::Value val;
    val.set_type(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE);
    val.set_double_value(d);
    return val;
}

// Helper: Create protobuf Value from int64
static anolis::deviceprovider::v1::Value int64_to_value(int64_t i) {
    anolis::deviceprovider::v1::Value val;
    val.set_type(anolis::deviceprovider::v1::VALUE_TYPE_INT64);
    val.set_int64_value(i);
    return val;
}

// Helper: Create protobuf Value from bool
static anolis::deviceprovider::v1::Value bool_to_value(bool b) {
    anolis::deviceprovider::v1::Value val;
    val.set_type(anolis::deviceprovider::v1::VALUE_TYPE_BOOL);
    val.set_bool_value(b);
    return val;
}

// Helper: Create protobuf Value from string
static anolis::deviceprovider::v1::Value string_to_value(const std::string &s) {
    anolis::deviceprovider::v1::Value val;
    val.set_type(anolis::deviceprovider::v1::VALUE_TYPE_STRING);
    val.set_string_value(s);
    return val;
}

//-----------------------------------------------------------------------------
// ReadSignalNode
//-----------------------------------------------------------------------------

ReadSignalNode::ReadSignalNode(const std::string &name, const BT::NodeConfig &config)
    : BT::SyncActionNode(name, config) {}

BT::PortsList ReadSignalNode::providedPorts() {
    return {BT::InputPort<std::string>("device_handle", "Device handle (provider_id/device_id)"),
            BT::InputPort<std::string>("signal_id", "Signal identifier"),
            BT::OutputPort<double>("value", "Signal value (as double); written only on SUCCESS"),
            BT::OutputPort<std::string>("quality", "Signal quality (OK/STALE/UNAVAILABLE/FAULT)")};
}

BT::NodeStatus ReadSignalNode::tick() {
    // Every failure writes a quality, so the port never keeps an earlier
    // tick's: a reading that cannot be had at all is UNAVAILABLE (review of
    // #902). `value` is written only on SUCCESS.
    const auto unavailable = [this] {
        setOutput("quality", std::string("UNAVAILABLE"));
        return BT::NodeStatus::FAILURE;
    };

    const auto services = get_services();
    if (!services || services->state_cache == nullptr) {
        LOG_ERROR("[ReadSignalNode] StateCache not available in BT service context");
        return unavailable();
    }

    // Get input ports
    auto device_handle = getInput<std::string>("device_handle");
    auto signal_id = getInput<std::string>("signal_id");

    if (!device_handle || !signal_id) {
        LOG_ERROR("[ReadSignalNode] Missing required input ports");
        return unavailable();
    }

    // Read signal from StateCache
    auto signal_value = services->state_cache->get_signal_value(device_handle.value(), signal_id.value());

    if (!signal_value) {
        LOG_ERROR("[ReadSignalNode] Signal not found: " << device_handle.value() << "/" << signal_id.value());
        return unavailable();
    }

    // A reading with no number to give still has its own quality (#887 review).
    setOutput("quality", quality_to_string(signal_value->quality));

    const std::optional<double> value_out = value_to_double(signal_value->value);
    if (!value_out) {
        LOG_ERROR("[ReadSignalNode] Signal " << device_handle.value() << "/" << signal_id.value() << " is "
                                             << value_kind_name(signal_value->value)
                                             << "; ReadSignal reads numeric and bool signals only");
        return BT::NodeStatus::FAILURE;
    }
    setOutput("value", *value_out);
    return BT::NodeStatus::SUCCESS;
}

std::optional<BTServiceContext> ReadSignalNode::get_services() const {
    return read_service_context(*this, "ReadSignalNode");
}

//-----------------------------------------------------------------------------
// CallDeviceNode
//-----------------------------------------------------------------------------

namespace {

// The args a CallDevice port carries when it is literal text, not a
// blackboard reference: what follows "json:" must be a JSON object. Returns
// the reason when it is not (#806).
std::optional<std::string> literal_args_problem(const std::string &raw) {
    if (raw.empty() || raw == "{}") {
        return std::nullopt;
    }
    if (raw.rfind("json:", 0) == 0) {
        try {
            if (!nlohmann::json::parse(raw.substr(5)).is_object()) {
                return "args after json: must be a JSON object, got: " + raw;
            }
        } catch (const nlohmann::json::parse_error &e) {
            return "args after json: are not valid JSON: " + std::string(e.what());
        }
        return std::nullopt;
    }
    if (BT::TreeNode::isBlackboardPointer(raw)) {
        // {"value":25.0} reads as a reference to a blackboard key named
        // "value":25.0, which nothing writes, so its call went out with no
        // arguments. A key with quotes or a colon is JSON meant literally.
        if (raw.find_first_of("\":") != std::string::npos) {
            return "args " + raw + " is JSON without the json: prefix; write it as json:" + raw;
        }
        return std::nullopt;
    }
    return "args must be json:{...} or a blackboard reference {key}, got: " + raw;
}

}  // namespace

CallDeviceNode::CallDeviceNode(const std::string &name, const BT::NodeConfig &config)
    : BT::SyncActionNode(name, config) {
    // Literal args are checked when the tree is built, so a malformed one
    // refuses the tree rather than failing, or calling with no arguments, at
    // every tick (#806).
    const auto it = config.input_ports.find("args");
    if (it != config.input_ports.end()) {
        if (const auto problem = literal_args_problem(it->second)) {
            throw BT::RuntimeError("CallDevice '", name, "': ", *problem);
        }
    }
}

BT::PortsList CallDeviceNode::providedPorts() {
    // Structured payload interface: device_handle + function_name + args (JSON)
    // Args is a JSON object after the json: prefix, e.g. 'json:{"target":30.0}',
    // or a blackboard reference holding one.
    // Validation handled by CallRouter using ArgSpec metadata
    return {BT::InputPort<std::string>("device_handle", "Device handle (provider_id/device_id)"),
            BT::InputPort<std::string>("function_name", "Function identifier"),
            BT::InputPort<std::string>("args", "{}",
                                       "Arguments as a JSON object after the json: prefix (e.g., "
                                       "'json:{\"target\":30.0}'), or a blackboard reference holding one"),
            BT::InputPort<std::string>("reason", "", "Optional emission reason included in the success log"),
            BT::OutputPort<bool>("success", "Call result (true/false)"),
            BT::OutputPort<std::string>("error", "Error message if call failed")};
}

BT::NodeStatus CallDeviceNode::tick() {
    const auto services = get_services();
    if (!services || services->call_router == nullptr) {
        LOG_ERROR("[CallDeviceNode] CallRouter not available in BT service context");
        setOutput("success", false);
        setOutput("error", "CallRouter not available");
        return BT::NodeStatus::FAILURE;
    }

    // Get input ports
    auto device_handle = getInput<std::string>("device_handle");
    auto function_name = getInput<std::string>("function_name");

    if (!device_handle || !function_name) {
        LOG_ERROR("[CallDeviceNode] Missing required input ports");
        setOutput("success", false);
        setOutput("error", "Missing device_handle or function_name");
        return BT::NodeStatus::FAILURE;
    }

    // Build CallRequest
    control::CallRequest request;
    request.device_handle = device_handle.value();
    request.function_name = function_name.value();
    request.is_automated = true;      // Mark as automated (BT) call to bypass manual gating
    request.is_behavior_tree = true;  // Subject to the device-loss latch (#285)

    // An args failure is a failed call: it is reported and counted like one,
    // so repeated failures reach FAULT, and no call goes out (#806).
    const auto fail_args = [&](const std::string &reason) {
        LOG_ERROR("[CallDeviceNode] " << device_handle.value() << "/" << function_name.value() << ": " << reason);
        setOutput("success", false);
        setOutput("error", reason);
        if (services->on_call_result) {
            const auto fault = services->on_call_result(device_handle.value(), function_name.value(), false, reason);
            if (!fault.empty()) {
                throw std::runtime_error(fault);
            }
        }
        return BT::NodeStatus::FAILURE;
    };

    // Parse args JSON and convert to protobuf Value map. An absent port means
    // no arguments; a port that is present but cannot be read is a failure,
    // not an empty argument set.
    std::string args_str = "{}";
    const auto args_port = config().input_ports.find("args");
    if (args_port != config().input_ports.end() && !args_port->second.empty() && args_port->second != "{}") {
        auto read = getInput<std::string>("args");
        if (!read) {
            return fail_args("args could not be read: " + read.error());
        }
        args_str = read.value();
    }

    // Strip "json:" prefix if present (BT.CPP convention for JSON literals)
    if (args_str.size() >= 5 && args_str.substr(0, 5) == "json:") {
        args_str = args_str.substr(5);  // Remove "json:" prefix
    }

    // An empty value read from the blackboard, with or without the prefix,
    // is not an argument object: a refused BuildArgsJson writes one (#941).
    // An empty literal never gets here: it is skipped above and still means
    // no arguments, and a literal `json:` is refused when the tree is built.
    if (args_str.empty()) {
        return fail_args("args is empty");
    }

    if (!args_str.empty() && args_str != "{}") {
        try {
            auto json_args = nlohmann::json::parse(args_str);

            if (!json_args.is_object()) {
                return fail_args("args must be a JSON object, got: " + args_str);
            }
            for (auto &[key, value] : json_args.items()) {
                if (value.is_number_float()) {
                    request.args[key] = double_to_value(value.get<double>());
                } else if (value.is_number_integer()) {
                    // JSON integers could be int or uint - use int64 as safe default
                    request.args[key] = int64_to_value(value.get<int64_t>());
                } else if (value.is_boolean()) {
                    request.args[key] = bool_to_value(value.get<bool>());
                } else if (value.is_string()) {
                    request.args[key] = string_to_value(value.get<std::string>());
                } else {
                    return fail_args("Unsupported JSON type for arg '" + key + "'");
                }
            }
        } catch (const nlohmann::json::parse_error &e) {
            return fail_args(std::string("JSON parse error: ") + e.what());
        }
    }

    // Get provider registry from blackboard
    if (services->provider_registry == nullptr) {
        LOG_ERROR("[CallDeviceNode] ProviderRegistry not available in BT service context");
        setOutput("success", false);
        setOutput("error", "Provider registry not available");
        return BT::NodeStatus::FAILURE;
    }

    // Execute call via CallRouter
    auto result = services->call_router->execute_call(request, *services->provider_registry);

    setOutput("success", result.success);
    setOutput("error", result.error_message);

    // A call refused because AUTO is ending says nothing about the device, and
    // counting it could turn a routine AUTO -> MANUAL into a FAULT (#762).
    if (result.automation_stopped) {
        if (services->on_automation_stopped) {
            services->on_automation_stopped();
        }
    } else if (services->on_call_result) {
        const auto fault = services->on_call_result(device_handle.value(), function_name.value(), result.success,
                                                    result.error_message);
        if (!fault.empty()) {
            throw std::runtime_error(fault);
        }
    }

    if (result.success) {
        // Emission reason (change vs keepalive, from EmitOnChangeOrInterval)
        // disambiguates real command changes from liveness re-emissions in the
        // journal (#196).
        const auto reason = getInput<std::string>("reason").value_or("");
        if (reason.empty()) {
            LOG_INFO("[CallDeviceNode] Call succeeded: " << device_handle.value() << "/" << function_name.value());
        } else {
            LOG_INFO("[CallDeviceNode] Call succeeded: " << device_handle.value() << "/" << function_name.value()
                                                         << " (reason=" << reason << ")");
        }
        return BT::NodeStatus::SUCCESS;
    }

    LOG_ERROR("[CallDeviceNode] Call failed: " << result.error_message);
    return BT::NodeStatus::FAILURE;
}

std::optional<BTServiceContext> CallDeviceNode::get_services() const {
    return read_service_context(*this, "CallDeviceNode");
}

//-----------------------------------------------------------------------------
//-----------------------------------------------------------------------------
// CheckQualityNode
//-----------------------------------------------------------------------------

CheckQualityNode::CheckQualityNode(const std::string &name, const BT::NodeConfig &config)
    : BT::ConditionNode(name, config) {
    // A literal expected_quality is checked when the tree is built, so a typo
    // refuses the tree instead of a node that can never match (#797). A value
    // from the blackboard is checked at tick.
    const auto it = config.input_ports.find("expected_quality");
    if (it != config.input_ports.end() && !BT::TreeNode::isBlackboardPointer(it->second) &&
        !string_to_quality(it->second)) {
        throw BT::RuntimeError("CheckQuality '", name, "': expected_quality '", it->second, "' is not one of ",
                               kQualityNames);
    }
}

BT::PortsList CheckQualityNode::providedPorts() {
    return {BT::InputPort<std::string>("device_handle", "Device handle (provider_id/device_id)"),
            BT::InputPort<std::string>("signal_id", "Signal identifier"),
            BT::InputPort<std::string>("expected_quality", "OK", "Expected quality (default: OK)")};
}

BT::NodeStatus CheckQualityNode::tick() {
    const auto services = get_services();
    if (!services || services->state_cache == nullptr) {
        LOG_ERROR("[CheckQualityNode] StateCache not available in BT service context");
        return BT::NodeStatus::FAILURE;
    }

    // Get input ports
    auto device_handle = getInput<std::string>("device_handle");
    auto signal_id = getInput<std::string>("signal_id");
    std::string input_error;
    const auto expected_quality_str =
        optional_input<std::string>(*this, "expected_quality", input_error).value_or("OK");

    if (!device_handle || !signal_id) {
        LOG_ERROR("[CheckQualityNode] Missing required input ports");
        return BT::NodeStatus::FAILURE;
    }
    if (!input_error.empty()) {
        LOG_ERROR("[CheckQualityNode] " << input_error);
        return BT::NodeStatus::FAILURE;
    }

    // Read signal from StateCache
    auto signal_value = services->state_cache->get_signal_value(device_handle.value(), signal_id.value());

    if (!signal_value) {
        LOG_ERROR("[CheckQualityNode] Signal not found: " << device_handle.value() << "/" << signal_id.value());
        return BT::NodeStatus::FAILURE;
    }

    // Check quality
    const auto expected_quality = string_to_quality(expected_quality_str);
    if (!expected_quality) {
        LOG_ERROR("[CheckQualityNode] expected_quality '" << expected_quality_str << "' is not one of "
                                                          << kQualityNames);
        return BT::NodeStatus::FAILURE;
    }

    if (normalized_quality(signal_value->quality) == *expected_quality) {
        return BT::NodeStatus::SUCCESS;
    }

    LOG_INFO("[CheckQualityNode] Quality mismatch: expected " << expected_quality_str << ", got "
                                                              << quality_to_string(signal_value->quality));
    return BT::NodeStatus::FAILURE;
}

std::optional<BTServiceContext> CheckQualityNode::get_services() const {
    return read_service_context(*this, "CheckQualityNode");
}

//-----------------------------------------------------------------------------
// GetParameterNode
//-----------------------------------------------------------------------------

GetParameterNode::GetParameterNode(const std::string &name, const BT::NodeConfig &config)
    : BT::SyncActionNode(name, config) {}

/*static*/ BT::PortsList GetParameterNode::providedPorts() {
    return {BT::InputPort<std::string>("param", "Parameter name"),
            BT::OutputPort<double>("value", "Parameter value (numeric only: double or int64)")};
}

BT::NodeStatus GetParameterNode::tick() {
    const auto services = get_services();
    if (!services || services->parameter_manager == nullptr) {
        LOG_ERROR("[GetParameterNode] ParameterManager not available in BT service context");
        return BT::NodeStatus::FAILURE;
    }

    // Get input port
    auto param_name = getInput<std::string>("param");
    if (!param_name) {
        LOG_ERROR("[GetParameterNode] Missing 'param' input port");
        return BT::NodeStatus::FAILURE;
    }

    // Read parameter value
    auto value_opt = services->parameter_manager->get(param_name.value());
    if (!value_opt.has_value()) {
        LOG_ERROR("[GetParameterNode] Parameter not found: " << param_name.value());
        return BT::NodeStatus::FAILURE;
    }

    // Explicit contract: GetParameter exposes numeric values only.
    // String/bool parameters must be handled by dedicated BT nodes in a future extension.
    double output_value = 0.0;
    const auto &param_value = value_opt.value();

    if (std::holds_alternative<double>(param_value)) {
        output_value = std::get<double>(param_value);
    } else if (std::holds_alternative<int64_t>(param_value)) {
        output_value = static_cast<double>(std::get<int64_t>(param_value));
    } else {
        LOG_ERROR("[GetParameterNode] Parameter '" << param_name.value() << "' has non-numeric type '"
                                                   << parameter_value_type_name(param_value) << "'");
        return BT::NodeStatus::FAILURE;
    }

    setOutput("value", output_value);

    // DEBUG, as GetParameterBool and GetParameterInt64 do not log at all: a
    // ReactiveSequence re-ticks this every engine tick, and at INFO a tree's
    // unchanged reads filled the journal (960 of 975 lines in 80 s of AUTO on
    // the reference rig, #612).
    LOG_DEBUG("[GetParameterNode] Read parameter '" << param_name.value() << "' = " << output_value);

    return BT::NodeStatus::SUCCESS;
}

std::optional<BTServiceContext> GetParameterNode::get_services() const {
    return read_service_context(*this, "GetParameterNode");
}

//-----------------------------------------------------------------------------
// GetParameterBoolNode
//-----------------------------------------------------------------------------

GetParameterBoolNode::GetParameterBoolNode(const std::string &name, const BT::NodeConfig &config)
    : BT::SyncActionNode(name, config) {}

/*static*/ BT::PortsList GetParameterBoolNode::providedPorts() {
    return {BT::InputPort<std::string>("param", "Parameter name"),
            BT::OutputPort<bool>("value", "Parameter value (bool)")};
}

BT::NodeStatus GetParameterBoolNode::tick() {
    const auto services = get_services();
    if (!services || services->parameter_manager == nullptr) {
        LOG_ERROR("[GetParameterBoolNode] ParameterManager not available in BT service context");
        return BT::NodeStatus::FAILURE;
    }

    auto param_name = getInput<std::string>("param");
    if (!param_name) {
        LOG_ERROR("[GetParameterBoolNode] Missing 'param' input port");
        return BT::NodeStatus::FAILURE;
    }

    auto value_opt = services->parameter_manager->get(param_name.value());
    if (!value_opt.has_value()) {
        LOG_ERROR("[GetParameterBoolNode] Parameter not found: " << param_name.value());
        return BT::NodeStatus::FAILURE;
    }

    const auto &param_value = value_opt.value();
    if (!std::holds_alternative<bool>(param_value)) {
        LOG_ERROR("[GetParameterBoolNode] Parameter '" << param_name.value() << "' has non-bool type '"
                                                       << parameter_value_type_name(param_value) << "'");
        return BT::NodeStatus::FAILURE;
    }

    setOutput("value", std::get<bool>(param_value));
    return BT::NodeStatus::SUCCESS;
}

std::optional<BTServiceContext> GetParameterBoolNode::get_services() const {
    return read_service_context(*this, "GetParameterBoolNode");
}

//-----------------------------------------------------------------------------
// GetParameterInt64Node
//-----------------------------------------------------------------------------

GetParameterInt64Node::GetParameterInt64Node(const std::string &name, const BT::NodeConfig &config)
    : BT::SyncActionNode(name, config) {}

/*static*/ BT::PortsList GetParameterInt64Node::providedPorts() {
    return {BT::InputPort<std::string>("param", "Parameter name"),
            BT::OutputPort<int64_t>("value", "Parameter value (int64)")};
}

BT::NodeStatus GetParameterInt64Node::tick() {
    const auto services = get_services();
    if (!services || services->parameter_manager == nullptr) {
        LOG_ERROR("[GetParameterInt64Node] ParameterManager not available in BT service context");
        return BT::NodeStatus::FAILURE;
    }

    auto param_name = getInput<std::string>("param");
    if (!param_name) {
        LOG_ERROR("[GetParameterInt64Node] Missing 'param' input port");
        return BT::NodeStatus::FAILURE;
    }

    auto value_opt = services->parameter_manager->get(param_name.value());
    if (!value_opt.has_value()) {
        LOG_ERROR("[GetParameterInt64Node] Parameter not found: " << param_name.value());
        return BT::NodeStatus::FAILURE;
    }

    const auto &param_value = value_opt.value();
    if (!std::holds_alternative<int64_t>(param_value)) {
        LOG_ERROR("[GetParameterInt64Node] Parameter '" << param_name.value() << "' has non-int64 type '"
                                                        << parameter_value_type_name(param_value) << "'");
        return BT::NodeStatus::FAILURE;
    }

    setOutput("value", std::get<int64_t>(param_value));
    return BT::NodeStatus::SUCCESS;
}

std::optional<BTServiceContext> GetParameterInt64Node::get_services() const {
    return read_service_context(*this, "GetParameterInt64Node");
}

//-----------------------------------------------------------------------------
// CheckBoolNode
//-----------------------------------------------------------------------------

CheckBoolNode::CheckBoolNode(const std::string &name, const BT::NodeConfig &config) : BT::ConditionNode(name, config) {}

/*static*/ BT::PortsList CheckBoolNode::providedPorts() {
    return {BT::InputPort<bool>("value", "Boolean value to compare"),
            BT::InputPort<bool>("expected", true, "Expected value (default: true)")};
}

BT::NodeStatus CheckBoolNode::tick() {
    const auto value = getInput<bool>("value");
    if (!value) {
        LOG_ERROR("[CheckBoolNode] Missing required input 'value'");
        return BT::NodeStatus::FAILURE;
    }

    std::string input_error;
    const bool expected = optional_input<bool>(*this, "expected", input_error).value_or(true);
    if (!input_error.empty()) {
        LOG_ERROR("[CheckBoolNode] " << input_error);
        return BT::NodeStatus::FAILURE;
    }
    return (value.value() == expected) ? BT::NodeStatus::SUCCESS : BT::NodeStatus::FAILURE;
}

//-----------------------------------------------------------------------------
// PeriodicPulseWindowNode
//-----------------------------------------------------------------------------

PeriodicPulseWindowNode::PeriodicPulseWindowNode(const std::string &name, const BT::NodeConfig &config)
    : BT::SyncActionNode(name, config) {}

/*static*/ BT::PortsList PeriodicPulseWindowNode::providedPorts() {
    return {BT::InputPort<bool>("enabled", true, "Enable periodic pulse scheduling"),
            BT::InputPort<int64_t>("startup_delay_s", 0, "Initial delay before first pulse (seconds)"),
            BT::InputPort<int64_t>("interval_s", 60, "Pulse interval (seconds)"),
            BT::InputPort<int64_t>("pulse_s", 1, "Pulse width (seconds)"),
            BT::InputPort<int64_t>("max_pulses_per_hour", 0, "Optional cap (0=disabled)"),
            BT::InputPort<int64_t>("now_ms", "Optional time override for deterministic testing"),
            BT::OutputPort<bool>("active", "True when inside active pulse window"),
            BT::OutputPort<int64_t>("pulse_index", "Current pulse index after startup delay"),
            BT::OutputPort<int64_t>("elapsed_ms", "Milliseconds elapsed since node enabled")};
}

BT::NodeStatus PeriodicPulseWindowNode::tick() {
    std::string input_error;
    const bool enabled = optional_input<bool>(*this, "enabled", input_error).value_or(true);
    const int64_t startup_delay_s = optional_input<int64_t>(*this, "startup_delay_s", input_error).value_or(0);
    const int64_t interval_s = optional_input<int64_t>(*this, "interval_s", input_error).value_or(60);
    const int64_t pulse_s = optional_input<int64_t>(*this, "pulse_s", input_error).value_or(1);
    const int64_t max_pulses_per_hour = optional_input<int64_t>(*this, "max_pulses_per_hour", input_error).value_or(0);
    const int64_t now_ms = optional_input<int64_t>(*this, "now_ms", input_error).value_or(current_time_ms());

    if (!input_error.empty() || startup_delay_s < 0 || interval_s <= 0 || pulse_s <= 0 || pulse_s > interval_s ||
        max_pulses_per_hour < 0) {
        LOG_ERROR("[PeriodicPulseWindowNode] Invalid scheduling inputs"
                  << (input_error.empty() ? "" : ": " + input_error));
        // The disabled outputs, so a window refused mid-pulse does not leave
        // `active` true (#810). The schedule keeps its start: restarting it
        // here would pulse at once when the inputs become valid again,
        // whatever interval_s and max_pulses_per_hour allow.
        setOutput("active", false);
        setOutput("pulse_index", int64_t{-1});
        setOutput("elapsed_ms", int64_t{0});
        return BT::NodeStatus::FAILURE;
    }

    if (!enabled) {
        initialized_ = false;
        setOutput("active", false);
        setOutput("pulse_index", int64_t{-1});
        setOutput("elapsed_ms", int64_t{0});
        return BT::NodeStatus::SUCCESS;
    }

    if (!initialized_) {
        initialized_ = true;
        enabled_at_ms_ = now_ms;
    }

    int64_t elapsed_ms = now_ms - enabled_at_ms_;
    if (elapsed_ms < 0) {
        elapsed_ms = 0;
    }

    const int64_t startup_delay_ms = startup_delay_s * 1000;
    if (elapsed_ms < startup_delay_ms) {
        setOutput("active", false);
        setOutput("pulse_index", int64_t{-1});
        setOutput("elapsed_ms", elapsed_ms);
        return BT::NodeStatus::SUCCESS;
    }

    const int64_t pulse_ms = pulse_s * 1000;
    int64_t interval_ms = interval_s * 1000;

    if (max_pulses_per_hour > 0) {
        const int64_t min_interval_by_cap_ms = (int64_t{3600} * 1000) / max_pulses_per_hour;
        if (interval_ms < min_interval_by_cap_ms) {
            interval_ms = min_interval_by_cap_ms;
        }
    }

    const int64_t effective_ms = elapsed_ms - startup_delay_ms;
    const int64_t pulse_index = effective_ms / interval_ms;
    const int64_t offset_ms = effective_ms % interval_ms;
    const bool active = offset_ms < pulse_ms;

    setOutput("active", active);
    setOutput("pulse_index", pulse_index);
    setOutput("elapsed_ms", elapsed_ms);
    return BT::NodeStatus::SUCCESS;
}

//-----------------------------------------------------------------------------
// RequestedPulseWindowNode
//-----------------------------------------------------------------------------

RequestedPulseWindowNode::RequestedPulseWindowNode(const std::string &name, const BT::NodeConfig &config)
    : BT::SyncActionNode(name, config) {}

/*static*/ BT::PortsList RequestedPulseWindowNode::providedPorts() {
    return {BT::InputPort<int64_t>("request", "Counter an operator increases, once per request"),
            BT::InputPort<int64_t>("delay_s", 0, "Delay from a request to its pulse (seconds)"),
            BT::InputPort<int64_t>("pulse_s", 1, "Pulse width (seconds)"),
            BT::InputPort<int64_t>("max_queued", 1, "Most requests outstanding, the running one included"),
            BT::InputPort<int64_t>("now_ms", "Optional time override for deterministic testing"),
            BT::OutputPort<bool>("active", "True while a requested pulse is on"),
            BT::OutputPort<int64_t>("queued", "Requests waiting behind the current one")};
}

BT::NodeStatus RequestedPulseWindowNode::tick() {
    const auto request = getInput<int64_t>("request");
    std::string input_error;
    const int64_t delay_s = optional_input<int64_t>(*this, "delay_s", input_error).value_or(0);
    const int64_t pulse_s = optional_input<int64_t>(*this, "pulse_s", input_error).value_or(1);
    const int64_t max_queued = optional_input<int64_t>(*this, "max_queued", input_error).value_or(1);
    const int64_t now_ms = optional_input<int64_t>(*this, "now_ms", input_error).value_or(current_time_ms());

    if (!request || !input_error.empty() || delay_s < 0 || pulse_s <= 0 || max_queued < 1) {
        LOG_ERROR(
            "[RequestedPulseWindowNode] Invalid inputs: request must be set, delay_s >= 0, pulse_s > 0, "
            "max_queued >= 1"
            << (input_error.empty() ? "" : "; " + input_error));
        setOutput("active", false);
        setOutput("queued", queued_);
        return BT::NodeStatus::FAILURE;
    }

    // A pulse that has ended frees its place before new presses are counted.
    const int64_t pulse_ms = pulse_s * 1000;
    if (running_ && now_ms >= start_ms_ + pulse_ms) {
        running_ = false;
    }

    if (!initialized_) {
        initialized_ = true;
        last_request_ = *request;
    } else if (*request > last_request_) {
        // Presses beyond max_queued outstanding (the running one included)
        // add nothing; the baseline moves either way.
        const int64_t room = max_queued - queued_ - (running_ ? 1 : 0);
        queued_ += std::max<int64_t>(0, std::min(*request - last_request_, room));
        last_request_ = *request;
    } else if (*request < last_request_) {
        last_request_ = *request;
    }

    if (!running_ && queued_ > 0) {
        --queued_;
        running_ = true;
        start_ms_ = now_ms + delay_s * 1000;
    }

    setOutput("active", running_ && now_ms >= start_ms_ && now_ms < start_ms_ + pulse_ms);
    setOutput("queued", queued_);
    return BT::NodeStatus::SUCCESS;
}

//-----------------------------------------------------------------------------
// EmitOnChangeOrIntervalNode
//-----------------------------------------------------------------------------

EmitOnChangeOrIntervalNode::EmitOnChangeOrIntervalNode(const std::string &name, const BT::NodeConfig &config)
    : BT::SyncActionNode(name, config) {}

/*static*/ BT::PortsList EmitOnChangeOrIntervalNode::providedPorts() {
    return {BT::InputPort<std::string>("key", "Deterministic command key/signature"),
            BT::InputPort<int64_t>("keepalive_s", 30, "Emit at least this often (seconds)"),
            BT::InputPort<int64_t>("min_spacing_ms", 0, "Minimum spacing between emissions"),
            BT::InputPort<bool>("force", false, "Force immediate emission"),
            BT::InputPort<int64_t>("now_ms", "Optional time override for deterministic testing"),
            BT::InputPort<bool>("sent",
                                "Optional: the success output of the call an emit drives. When the call "
                                "fails, emit again, min_spacing_ms (1000 ms if 0) after the last emit"),
            BT::OutputPort<bool>("emit", "True if command should be emitted this tick"),
            BT::OutputPort<std::string>("reason", "Emission decision reason")};
}

BT::NodeStatus EmitOnChangeOrIntervalNode::tick() {
    // A refused tick emits nothing, so a Fallback that catches the failure
    // does not act on the last tick's `emit` (#941).
    const auto refuse = [this] {
        setOutput("emit", false);
        setOutput("reason", std::string("refused"));
        return BT::NodeStatus::FAILURE;
    };
    const auto key = getInput<std::string>("key");
    if (!key) {
        LOG_ERROR("[EmitOnChangeOrIntervalNode] Missing required input 'key'");
        return refuse();
    }

    std::string input_error;
    const int64_t keepalive_s = optional_input<int64_t>(*this, "keepalive_s", input_error).value_or(30);
    const int64_t min_spacing_ms = optional_input<int64_t>(*this, "min_spacing_ms", input_error).value_or(0);
    const bool force = optional_input<bool>(*this, "force", input_error).value_or(false);
    const int64_t now_ms = optional_input<int64_t>(*this, "now_ms", input_error).value_or(current_time_ms());
    if (!input_error.empty()) {
        LOG_ERROR("[EmitOnChangeOrIntervalNode] " << input_error);
        return refuse();
    }
    // `sent` is read on the tick after an emit (#812). Only a write since the
    // emit is the result of the call it drove: one from before means that
    // call did not run. Neither that nor a `sent` that cannot be read is a
    // confirmation, so the command is sent again rather than taken as sent.
    const bool has_sent = config().input_ports.contains("sent");
    if (awaiting_sent_ && has_sent) {
        awaiting_sent_ = false;
        const auto sent = getInputStamped<bool>("sent");
        if (!sent) {
            LOG_ERROR("[EmitOnChangeOrIntervalNode] input 'sent': " << sent.error() << "; sending again");
            resend_ = true;
        } else if (sent->stamp.seq <= sent_seq_at_emit_) {
            LOG_ERROR(
                "[EmitOnChangeOrIntervalNode] input 'sent' was not written since the last emit, so the call "
                "it reports did not run; sending again");
            resend_ = true;
        } else {
            resend_ = !sent->value;
        }
    }

    if (keepalive_s < 0 || min_spacing_ms < 0) {
        LOG_ERROR("[EmitOnChangeOrIntervalNode] keepalive_s and min_spacing_ms must be >= 0");
        return refuse();
    }

    bool emit = false;
    std::string reason = "hold";

    if (force) {
        emit = true;
        reason = "force";
    } else if (!has_last_emit_) {
        emit = true;
        reason = "first";
    } else {
        const int64_t since_last_ms = now_ms - last_emit_ms_;
        const bool changed = key.value() != last_key_;
        const int64_t resend_spacing_ms = min_spacing_ms > 0 ? min_spacing_ms : 1000;
        if (changed && since_last_ms >= min_spacing_ms) {
            emit = true;
            reason = "changed";
        } else if (resend_ && since_last_ms >= resend_spacing_ms) {
            emit = true;
            reason = "resend";
        } else if ((keepalive_s > 0) && since_last_ms >= (keepalive_s * 1000)) {
            emit = true;
            reason = "keepalive";
        }
    }

    if (emit) {
        has_last_emit_ = true;
        last_emit_ms_ = now_ms;
        last_key_ = key.value();
        awaiting_sent_ = true;
        resend_ = false;
        if (has_sent) {
            const auto sent = getInputStamped<bool>("sent");
            sent_seq_at_emit_ = sent ? sent->stamp.seq : 0;
        }
    }

    setOutput("emit", emit);
    setOutput("reason", reason);
    return BT::NodeStatus::SUCCESS;
}

//-----------------------------------------------------------------------------
// BuildArgsJsonNode
//-----------------------------------------------------------------------------

BuildArgsJsonNode::BuildArgsJsonNode(const std::string &name, const BT::NodeConfig &config)
    : BT::SyncActionNode(name, config) {}

/*static*/ BT::PortsList BuildArgsJsonNode::providedPorts() {
    BT::PortsList ports = {BT::OutputPort<std::string>("json", "Output JSON object string")};
    for (int i = 1; i <= 6; ++i) {
        const std::string slot = std::to_string(i);
        ports.insert(BT::InputPort<std::string>("arg" + slot + "_name", "", "Argument key name"));
        ports.insert(
            BT::InputPort<std::string>("arg" + slot + "_type", "", "Optional type override: int64|double|bool|string"));
        ports.insert(BT::InputPort<double>("arg" + slot + "_num", "Numeric argument value"));
        ports.insert(BT::InputPort<bool>("arg" + slot + "_bool", "Boolean argument value"));
        ports.insert(BT::InputPort<std::string>("arg" + slot + "_str", "String argument value"));
    }
    return ports;
}

BT::NodeStatus BuildArgsJsonNode::tick() {
    nlohmann::json args = nlohmann::json::object();
    // A refused tick leaves no arguments behind: an empty `json` is not an
    // argument object, so a CallDevice reading it fails as a counted call
    // instead of sending the last tick's arguments, or none (#941).
    const auto refuse = [this] {
        setOutput("json", std::string());
        return BT::NodeStatus::FAILURE;
    };

    for (int i = 1; i <= 6; ++i) {
        const std::string slot = std::to_string(i);
        // A source that reads an unwritten or mistyped entry is an error,
        // not a source left out: arg1_num="{n}" with n unwritten must not
        // let arg1_str be sent in its place (#941).
        std::string input_error;
        const auto arg_name = optional_input<std::string>(*this, "arg" + slot + "_name", input_error);
        const auto arg_type = optional_input<std::string>(*this, "arg" + slot + "_type", input_error).value_or("");
        const auto num_value = optional_input<double>(*this, "arg" + slot + "_num", input_error);
        const auto bool_value = optional_input<bool>(*this, "arg" + slot + "_bool", input_error);
        const auto str_value = optional_input<std::string>(*this, "arg" + slot + "_str", input_error);
        if (!input_error.empty()) {
            LOG_ERROR("[BuildArgsJsonNode] " << input_error);
            return refuse();
        }
        if (!arg_name || arg_name.value().empty()) {
            continue;
        }

        int provided_count = 0;
        provided_count += num_value.has_value() ? 1 : 0;
        provided_count += bool_value.has_value() ? 1 : 0;
        provided_count += str_value.has_value() ? 1 : 0;
        if (provided_count == 0) {
            LOG_ERROR("[BuildArgsJsonNode] Missing value for " << arg_name.value());
            return refuse();
        }
        if (provided_count > 1) {
            LOG_ERROR("[BuildArgsJsonNode] Multiple value sources for " << arg_name.value());
            return refuse();
        }

        if (arg_type == "int64") {
            if (!num_value.has_value()) {
                LOG_ERROR("[BuildArgsJsonNode] int64 type requires numeric input for " << arg_name.value());
                return refuse();
            }
            const double raw = num_value.value();
            const auto rounded = std::llround(raw);
            if (std::fabs(raw - static_cast<double>(rounded)) > 1e-9) {
                LOG_ERROR("[BuildArgsJsonNode] Non-integral numeric value for int64 arg " << arg_name.value());
                return refuse();
            }
            args[arg_name.value()] = rounded;
        } else if (arg_type == "double") {
            if (!num_value.has_value()) {
                LOG_ERROR("[BuildArgsJsonNode] double type requires numeric input for " << arg_name.value());
                return refuse();
            }
            args[arg_name.value()] = num_value.value();
        } else if (arg_type == "bool") {
            if (!bool_value.has_value()) {
                LOG_ERROR("[BuildArgsJsonNode] bool type requires bool input for " << arg_name.value());
                return refuse();
            }
            args[arg_name.value()] = bool_value.value();
        } else if (arg_type == "string") {
            if (!str_value.has_value()) {
                LOG_ERROR("[BuildArgsJsonNode] string type requires string input for " << arg_name.value());
                return refuse();
            }
            args[arg_name.value()] = str_value.value();
        } else if (!arg_type.empty()) {
            LOG_ERROR("[BuildArgsJsonNode] Unsupported arg type '" << arg_type << "' for " << arg_name.value());
            return refuse();
        } else if (num_value.has_value()) {
            args[arg_name.value()] = num_value.value();
        } else if (bool_value.has_value()) {
            args[arg_name.value()] = bool_value.value();
        } else {
            args[arg_name.value()] = str_value.value();
        }
    }

    setOutput("json", args.dump());
    return BT::NodeStatus::SUCCESS;
}

}  // namespace automation
}  // namespace anolis
