#pragma once

/**
 * @file value.hpp
 * @brief The runtime's one value type, with its type and quality (kernel RFC, D3).
 *
 * Protobuf is converted to and from these in one place, provider/value_codec.
 */

#include <cstdint>
#include <cstring>
#include <string>
#include <variant>

namespace anolis {
namespace values {

/**
 * @brief The raw bytes of a `bytes` signal value.
 *
 * A distinct type, not a std::string alternative of Value, so a bytes value is
 * never mistaken for text. The bytes are arbitrary and need not be valid UTF-8;
 * each consumer encodes them for its own wire (the SSE stream sends base64, as
 * the REST API does).
 */
struct BytesValue {
    std::string bytes;

    bool operator==(const BytesValue &) const = default;
};

/**
 * @brief A signal or argument value.
 *
 * Matches the JSON format: {"type": "double", "double": 23.5}. std::monostate is
 * a reading with no value (the provider sent none): null on the JSON wires, and
 * no value field in telemetry (#1063).
 */
using Value = std::variant<double,         // "double"
                           int64_t,        // "int64"
                           uint64_t,       // "uint64"
                           bool,           // "bool"
                           std::string,    // "string"
                           BytesValue,     // "bytes" (raw; base64 on the JSON wire)
                           std::monostate  // no value: null
                           >;

/** @brief A declared value type, in the provider protocol's order. */
enum class ValueType {
    Unspecified = 0,
    Bool = 1,
    Int64 = 2,
    Uint64 = 3,
    Double = 4,
    String = 5,
    Bytes = 6,
};

/**
 * @brief A provider-reported signal quality, in the provider protocol's order.
 *
 * The protocol forbids a value with an unset quality, so one that comes is
 * reported as Unknown is: nobody vouched for the value (#524). The two stay
 * apart because the stop chain names which it was. A number the protocol does
 * not name is kept as it is, so it prints as it always has.
 */
enum class Quality {
    Unspecified = 0,
    Ok = 1,
    Stale = 2,
    Fault = 3,
    Unknown = 4,
};

/** @brief The quality's name as the provider protocol prints it, e.g. "QUALITY_OK"; its number if it has none. */
inline std::string quality_name(Quality quality) {
    switch (quality) {
        case Quality::Ok:
            return "QUALITY_OK";
        case Quality::Stale:
            return "QUALITY_STALE";
        case Quality::Fault:
            return "QUALITY_FAULT";
        case Quality::Unknown:
            return "QUALITY_UNKNOWN";
        case Quality::Unspecified:
            return "QUALITY_UNSPECIFIED";
    }
    return std::to_string(static_cast<int>(quality));
}

/** @brief How bad a quality is: Ok, Stale, Fault, then any that does not say (#524). */
inline int severity(Quality quality) {
    switch (quality) {
        case Quality::Ok:
            return 0;
        case Quality::Stale:
            return 1;
        case Quality::Fault:
            return 2;
        case Quality::Unknown:
        case Quality::Unspecified:
            break;
    }
    return 3;
}

/** @brief The worse of two qualities by severity(); a device's folds this over its signals', from Ok. */
inline Quality worse(Quality current, Quality next) { return severity(next) > severity(current) ? next : current; }

/** @brief The type a value holds; Unspecified for a value with none. */
inline ValueType type_of(const Value &value) {
    switch (value.index()) {
        case 0:
            return ValueType::Double;
        case 1:
            return ValueType::Int64;
        case 2:
            return ValueType::Uint64;
        case 3:
            return ValueType::Bool;
        case 4:
            return ValueType::String;
        case 5:
            return ValueType::Bytes;
        default:
            return ValueType::Unspecified;
    }
}

/** @brief The JSON name of a value type: "double", "int64", ...; "unknown" for Unspecified. */
inline const char *value_type_name(ValueType type) {
    switch (type) {
        case ValueType::Double:
            return "double";
        case ValueType::Int64:
            return "int64";
        case ValueType::Uint64:
            return "uint64";
        case ValueType::Bool:
            return "bool";
        case ValueType::String:
            return "string";
        case ValueType::Bytes:
            return "bytes";
        case ValueType::Unspecified:
            break;
    }
    return "unknown";
}

/**
 * @brief Whether a reading differs from the last one, for change detection.
 *
 * Doubles compare bitwise, so NaN equals NaN and +0 differs from -0, and no
 * floating-point edge case raises a spurious change. A reading with no value is
 * always a change, as a reading of no declared type has always been.
 */
inline bool value_changed(const Value &before, const Value &after) {
    if (before.index() != after.index() || std::holds_alternative<std::monostate>(after)) {
        return true;
    }
    if (const auto *b = std::get_if<double>(&before)) {
        const double a = std::get<double>(after);
        std::uint64_t before_bits = 0;
        std::uint64_t after_bits = 0;
        std::memcpy(&before_bits, b, sizeof(double));
        std::memcpy(&after_bits, &a, sizeof(double));
        return before_bits != after_bits;
    }
    return before != after;
}

}  // namespace values
}  // namespace anolis
