#pragma once

#include <chrono>
#include <nlohmann/json.hpp>

#include "automation/tick_lateness.hpp"
#include "registry/device_registry.hpp"
#include "state/state_cache.hpp"
#include "values/value.hpp"

namespace anolis {
namespace http {

/**
 * @brief JSON encoding utilities for ADPP types
 *
 * All value types use lowercase JSON-idiomatic names:
 * - double, int64, uint64, bool, string, bytes (base64)
 *
 * This mirrors the ADPP Value union safely while avoiding
 * exposure of protobuf enum names.
 */

// Forward declarations
nlohmann::json encode_value(const values::Value& value);
// The quality a signal or device reports: OK, STALE, UNAVAILABLE or FAULT.
std::string quality_to_string(values::Quality quality);
nlohmann::json encode_signal_value(const state::CachedSignalValue& cached, const std::string& signal_id);
// The device's quality is the worst of the signals encoded: those in `only`, or
// every one when it is empty.
nlohmann::json encode_device_state(const state::DeviceState& state, const std::string& provider_id,
                                   const std::string& device_id, const std::vector<std::string>& only = {});
nlohmann::json encode_device_info(const registry::RegisteredDevice& device);
nlohmann::json encode_capabilities(const registry::DeviceCapabilitySet& caps);
nlohmann::json encode_signal_spec(const registry::SignalSpec& spec);
nlohmann::json encode_function_spec(const registry::FunctionSpec& spec);
nlohmann::json encode_tick_lateness(const automation::TickLatenessView& lateness);

// Standard base64 with padding, as a `bytes` value carries it in JSON
std::string base64_encode(const std::string& bytes);

// Decode functions for incoming requests
bool decode_value(const nlohmann::json& json, values::Value& value, std::string& error);
bool decode_call_request(const nlohmann::json& json, std::string& provider_id, std::string& device_id,
                         uint32_t& function_id, std::map<std::string, values::Value>& args, std::string& error);

// Quality conversions
std::string function_category_to_string(registry::FunctionCategory category);

}  // namespace http
}  // namespace anolis
