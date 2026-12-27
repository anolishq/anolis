#pragma once

/**
 * @file device.hpp
 * @brief What a provider says its devices are, in the runtime's own types (#1101).
 *
 * Below provider/, which converts a provider's description into these, and
 * registry/, which keeps them.
 */

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "values/value.hpp"

namespace anolis {
namespace values {

/**
 * @brief Flattened signal metadata used for polling and validation.
 */
struct SignalSpec {
    std::string signal_id;
    std::string label;
    std::string unit;         // Provider-declared unit; empty = undeclared
    std::string description;  // Provider-declared description; empty = undeclared
    values::ValueType type = values::ValueType::Unspecified;
    bool readable;
    bool writable;
    bool is_polled;               // Polled every interval: the provider gave a poll hint
    uint32_t stale_after_ms = 0;  // Provider-declared freshness bound; 0 = unset => inherit liveness bound (#220)
    double poll_hint_hz = 0.0;    // Provider's advisory poll rate; 0 = unset. Reported, never honoured (#269)
};

/**
 * @brief A function argument as the provider declares it.
 *
 * Each bound is checked only for an argument of its type, and only when set.
 */
struct ArgSpec {
    std::string name;
    values::ValueType type = values::ValueType::Unspecified;
    std::string unit;
    std::string description;
    bool required = false;
    std::optional<double> min_double;
    std::optional<double> max_double;
    std::optional<int64_t> min_int64;
    std::optional<int64_t> max_int64;
    std::optional<uint64_t> min_uint64;
    std::optional<uint64_t> max_uint64;
    std::vector<std::string> allowed_values;  // For a string argument; empty admits any
};

/**
 * @brief A function's effect, as the provider classifies it.
 *
 * Numbered as the provider protocol numbers them; a number it does not name
 * is kept, and fails closed to actuating (is_actuating).
 */
enum class FunctionCategory {
    Unspecified = 0,
    Read = 1,
    Config = 2,
    Actuate = 3,
};

/**
 * @brief Flattened function metadata used for selector resolution and arg validation.
 */
struct FunctionSpec {
    uint32_t function_id;
    std::string function_name;
    std::string label;
    std::vector<ArgSpec> args;  // In the order the provider declared them
    // Actuation classification from the provider's FunctionPolicy. Retained so
    // safety gates (software safe-state, refuse-hookless) can tell which outputs
    // actuate. Defaults to UNSPECIFIED so an untagged function fails closed.
    FunctionCategory category = FunctionCategory::Unspecified;
    // The rest of the FunctionPolicy (#566). The CallRouter enforces
    // allowed_modes (empty: every mode) and min_interval_ms (0: none);
    // requires_lease is kept for the capabilities surface only, since protocol
    // v1 leases are not implemented.
    std::vector<std::string> allowed_modes;
    uint32_t min_interval_ms = 0;
    bool requires_lease = false;
};

/**
 * @brief Fail-closed actuation predicate for a function.
 *
 * A function is treated as actuating unless it *explicitly* declares itself
 * read-only (`Read`). `Unspecified` (an untagged, e.g. third-party, provider),
 * `Config` (persistent effect), and any unknown future category all fail
 * closed to actuating. Safety gates must use this rather than checking
 * `== Actuate`.
 */
inline bool is_actuating(const FunctionSpec &spec) {
    // Fail closed: only an explicit Read is treated as non-actuating.
    return spec.category != FunctionCategory::Read;
}

/**
 * @brief What a provider says a device is, from its description.
 */
struct DeviceDescription {
    std::string label;
    std::string type_id;
    std::string type_version;
    std::map<std::string, std::string> tags;
};

}  // namespace values
}  // namespace anolis
