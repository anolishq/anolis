#pragma once

/**
 * @file health_metrics.hpp
 * @brief Strict parsers for the string values of provider-reported metrics.
 */

#include <cstdint>
#include <string>

namespace anolis {
namespace telemetry {

/**
 * @brief Strict non-negative base-10 integer parse: digits only, no leftovers.
 *
 * Every allowlisted integer key is a counter or duration with contract
 * `minimum: 0`; a negative value is a provider bug and is skipped rather than
 * written as a schema-illegal row.
 */
inline bool parse_metric_int(const std::string &s, int64_t &out) {
    if (s.empty()) return false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    try {
        out = std::stoll(s);
    } catch (...) {
        return false;
    }
    return true;
}

/** @brief Strict bool parse: exactly "true" or "false". */
inline bool parse_metric_bool(const std::string &s, bool &out) {
    if (s == "true") {
        out = true;
        return true;
    }
    if (s == "false") {
        out = false;
        return true;
    }
    return false;
}

}  // namespace telemetry
}  // namespace anolis
