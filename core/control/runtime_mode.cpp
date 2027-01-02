#include "control/runtime_mode.hpp"

namespace anolis {
namespace automation {

const char *mode_to_string(RuntimeMode mode) {
    switch (mode) {
        case RuntimeMode::MANUAL:
            return "MANUAL";
        case RuntimeMode::AUTO:
            return "AUTO";
        case RuntimeMode::IDLE:
            return "IDLE";
        case RuntimeMode::FAULT:
            return "FAULT";
        default:
            return "UNKNOWN";
    }
}

std::optional<RuntimeMode> string_to_mode(const std::string &str) {
    if (str == "MANUAL") {
        return RuntimeMode::MANUAL;
    }
    if (str == "AUTO") {
        return RuntimeMode::AUTO;
    }
    if (str == "IDLE") {
        return RuntimeMode::IDLE;
    }
    if (str == "FAULT") {
        return RuntimeMode::FAULT;
    }

    return std::nullopt;  // Strict validation - no silent defaults
}

}  // namespace automation
}  // namespace anolis
