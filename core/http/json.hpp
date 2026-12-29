#pragma once

#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>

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

/**
 * @brief Read a whole number from a request, refusing any other value.
 *
 * nlohmann's get<Int>() turns a boolean, a fraction or a number out of range into
 * another number without an error (#1178). This takes only a number that is whole,
 * 7.0 included, from `min` to the type's largest; otherwise `value` is untouched and
 * `error` names the field, the range and what was sent.
 *
 * A number written with a fraction or an exponent, or too large for 64 bits, is
 * held as a double, rounded to one when it was read. One that is whole and lies
 * within the type is taken as the double's exact value. A double of -2^63 is
 * refused: it can be a rounded -2^63 - 1, and -2^63 itself is held as an integer.
 */
template <typename Int>
bool decode_integer(const nlohmann::json& json, const std::string& field, Int& value, std::string& error,
                    Int min = std::numeric_limits<Int>::min()) {
    constexpr Int kMax = std::numeric_limits<Int>::max();
    bool fits = false;
    Int read = 0;
    const auto take = [&](auto raw) {
        fits = std::in_range<Int>(raw);
        if (fits) read = static_cast<Int>(raw);
    };
    if (json.is_number_unsigned()) {
        take(json.get<uint64_t>());
    } else if (json.is_number_integer()) {
        take(json.get<int64_t>());
    } else if (json.is_number_float()) {
        const auto raw = json.get<double>();
        // One above the largest value: a power of two, so exact as a double.
        const double end = std::ldexp(1.0, std::numeric_limits<Int>::digits);
        const double before = std::numeric_limits<Int>::is_signed ? -end : -1.0;
        fits = raw > before && raw < end && raw == std::trunc(raw);
        if (fits) read = static_cast<Int>(raw);
    }
    if (!fits || read < min) {
        // Named by type where it can be as long as the request, or nested so deep
        // that dump(), which recurses, runs out of stack.
        const std::string sent = json.is_string()       ? "a string"
                                 : json.is_structured() ? std::string("an ") + json.type_name()
                                                        : json.dump();
        error = std::format("'{}' must be a whole number from {} to {}, got {}", field, min, kMax, sent);
        return false;
    }
    value = read;
    return true;
}

// Decode functions for incoming requests
bool decode_value(const nlohmann::json& json, values::Value& value, std::string& error);
bool decode_call_request(const nlohmann::json& json, std::string& provider_id, std::string& device_id,
                         uint32_t& function_id, std::map<std::string, values::Value>& args, std::string& error);

// Quality conversions
std::string function_category_to_string(registry::FunctionCategory category);

}  // namespace http
}  // namespace anolis
