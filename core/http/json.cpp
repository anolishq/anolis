#include "json.hpp"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <optional>
#include <sstream>
#include <type_traits>
#include <variant>

#include "events/event_types.hpp"

namespace anolis {
namespace http {

// Base64 encoding for bytes
static const std::string base64_chars =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
    "abcdefghijklmnopqrstuvwxyz"
    "0123456789+/";

std::string base64_encode(const std::string &bytes) {
    std::string encoded;
    unsigned int val = 0;
    int bits = -6;

    for (unsigned char c : bytes) {
        val = (val << 8) + c;
        bits += 8;
        while (bits >= 0) {
            encoded.push_back(base64_chars[(val >> bits) & 0x3F]);
            bits -= 6;
        }
    }
    if (bits > -6) {
        encoded.push_back(base64_chars[((val << 8) >> (bits + 8)) & 0x3F]);
    }
    while ((encoded.size() % 4) != 0) {
        encoded.push_back('=');
    }
    return encoded;
}

static std::optional<std::string> base64_decode(const std::string &encoded) {
    std::string decoded;
    std::vector<int> T(256, -1);
    for (int i = 0; i < 64; i++) {
        T[base64_chars[i]] = i;
    }

    unsigned int val = 0;
    int bits = -8;
    for (unsigned char c : encoded) {
        if (c == '=') break;                  // valid padding — stop
        if (T[c] == -1) return std::nullopt;  // illegal character — fail
        val = (val << 6) + static_cast<unsigned int>(T[c]);
        bits += 6;
        if (bits >= 0) {
            decoded.push_back(char((val >> bits) & 0xFF));
            bits -= 8;
        }
    }
    return decoded;
}

std::string quality_to_string(values::Quality quality) {
    return events::quality_to_string(events::to_event_quality(quality));
}

std::string function_category_to_string(registry::FunctionCategory category) {
    using C = registry::FunctionCategory;
    switch (category) {
        case C::Read:
            return "READ";
        case C::Config:
            return "CONFIG";
        case C::Actuate:
            return "ACTUATE";
        case C::Unspecified:
            break;
    }
    return "UNSPECIFIED";  // also a category the protocol does not name
}

nlohmann::json encode_value(const values::Value &value) {
    // The held value, whatever type the provider declared (kernel RFC, D3).
    return std::visit(
        [](const auto &held) -> nlohmann::json {
            using T = std::decay_t<decltype(held)>;
            if constexpr (std::is_same_v<T, values::BytesValue>) {
                return {{"type", "bytes"}, {"base64", base64_encode(held.bytes)}};
            } else if constexpr (std::is_same_v<T, std::monostate>) {
                // A reading with no value is null, as on the SSE stream (#1063).
                return nullptr;
            } else {
                const char *name = values::value_type_name(values::type_of(values::Value{held}));
                return {{"type", name}, {name, held}};
            }
        },
        value);
}

nlohmann::json encode_signal_value(const state::CachedSignalValue &cached, const std::string &signal_id) {
    auto now = std::chrono::system_clock::now();
    auto timestamp_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(cached.timestamp.time_since_epoch()).count();
    auto age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - cached.timestamp).count();

    return {{"signal_id", signal_id},
            {"value", encode_value(cached.value)},
            {"timestamp_epoch_ms", timestamp_ms},
            {"quality", quality_to_string(cached.quality)},
            {"age_ms", age_ms}};
}

nlohmann::json encode_device_state(const state::DeviceState &state, const std::string &provider_id,
                                   const std::string &device_id, const std::vector<std::string> &only) {
    nlohmann::json values = nlohmann::json::array();

    // Determine worst-case quality for device-level quality
    auto worst_quality = values::Quality::Ok;

    for (const auto &[signal_id, cached] : state.signals) {
        if (!only.empty() && std::ranges::find(only, signal_id) == only.end()) {
            continue;
        }
        values.push_back(encode_signal_value(cached, signal_id));
        worst_quality = values::worse(worst_quality, cached.quality);
    }

    // If provider is unavailable, device quality is UNAVAILABLE
    std::string device_quality = state.provider_available ? quality_to_string(worst_quality) : "UNAVAILABLE";

    return {{"provider_id", provider_id}, {"device_id", device_id}, {"quality", device_quality}, {"values", values}};
}

nlohmann::json encode_tick_lateness(const automation::TickLatenessView &lateness) {
    return {{"period_ms", lateness.period_ms},
            {"window_ticks", lateness.window_ticks},
            {"p50_ms", lateness.p50_ms},
            {"p99_ms", lateness.p99_ms},
            {"max_ms", lateness.max_ms},
            {"ticks", lateness.ticks},
            {"missed_ticks", lateness.missed_ticks},
            {"run_max_ms", lateness.run_max_ms},
            {"overdue_ms", lateness.overdue_ms}};
}

nlohmann::json encode_device_info(const registry::RegisteredDevice &device) {
    // display_name and type from the provider's description, if it gave them
    std::string display_name = device.capabilities.description.label;
    if (display_name.empty()) {
        display_name = device.device_id;
    }

    std::string type = device.capabilities.description.type_id;
    if (type.empty()) {
        type = "unknown";
    }

    return {{"provider_id", device.provider_id},
            {"device_id", device.device_id},
            {"display_name", display_name},
            {"type", type}};
}

nlohmann::json encode_signal_spec(const registry::SignalSpec &spec) {
    nlohmann::json json = {
        {"signal_id", spec.signal_id}, {"value_type", values::value_type_name(spec.type)}, {"label", spec.label}};

    // Unit and description are optional provider metadata; omit them when
    // empty, as encode_function_spec does for ArgSpec.
    if (!spec.unit.empty()) {
        json["unit"] = spec.unit;
    }
    if (!spec.description.empty()) {
        json["description"] = spec.description;
    }
    // What the provider declared; 0 is unset (#498).
    if (spec.stale_after_ms > 0) {
        json["stale_after_ms"] = spec.stale_after_ms;
    }
    if (std::isfinite(spec.poll_hint_hz) && spec.poll_hint_hz > 0) {
        json["poll_hint_hz"] = spec.poll_hint_hz;
    }

    return json;
}

nlohmann::json encode_function_spec(const registry::FunctionSpec &spec) {
    // Build args structure with full ArgSpec metadata. The object is keyed by
    // name and so holds no order (nlohmann sorts its keys); `position` carries
    // each arg's index in the order the provider declared them (#731). A name
    // declared twice keeps the last ArgSpec, with that ArgSpec's own index;
    // CallRouter still checks a call against every duplicate.
    nlohmann::json args = nlohmann::json::object();
    for (size_t position = 0; position < spec.args.size(); ++position) {
        const auto &arg = spec.args[position];
        nlohmann::json arg_info = {
            {"type", values::value_type_name(arg.type)}, {"required", arg.required}, {"position", position}};

        // Add description if present
        if (!arg.description.empty()) {
            arg_info["description"] = arg.description;
        }

        // Add unit if present
        if (!arg.unit.empty()) {
            arg_info["unit"] = arg.unit;
        }

        // Add range constraints for numeric types - emit each bound independently.
        if (arg.type == values::ValueType::Double) {
            if (arg.min_double) arg_info["min"] = *arg.min_double;
            if (arg.max_double) arg_info["max"] = *arg.max_double;
        } else if (arg.type == values::ValueType::Int64) {
            if (arg.min_int64) arg_info["min"] = *arg.min_int64;
            if (arg.max_int64) arg_info["max"] = *arg.max_int64;
        } else if (arg.type == values::ValueType::Uint64) {
            if (arg.min_uint64) arg_info["min"] = *arg.min_uint64;
            if (arg.max_uint64) arg_info["max"] = *arg.max_uint64;
        } else if (arg.type == values::ValueType::String && !arg.allowed_values.empty()) {
            arg_info["allowed_values"] = arg.allowed_values;
        }

        args[arg.name] = arg_info;
    }

    return {{"function_id", spec.function_id},
            {"name", spec.function_name},
            {"label", spec.label},
            {"args", args},
            {"category", function_category_to_string(spec.category)},
            {"actuating", registry::is_actuating(spec)},
            // The rest of the FunctionPolicy (#566): allowed_modes and
            // min_interval_ms are enforced; requires_lease is shown, not enforced.
            {"allowed_modes", spec.allowed_modes},
            {"min_interval_ms", spec.min_interval_ms},
            {"requires_lease", spec.requires_lease}};
}

nlohmann::json encode_capabilities(const registry::DeviceCapabilitySet &caps) {
    nlohmann::json signals = nlohmann::json::array();
    std::vector<std::reference_wrapper<const registry::SignalSpec>> sorted_signals;
    sorted_signals.reserve(caps.signals_by_id.size());
    for (const auto &[id, spec] : caps.signals_by_id) {
        (void)id;
        sorted_signals.emplace_back(std::cref(spec));
    }
    std::sort(sorted_signals.begin(), sorted_signals.end(),
              [](const auto &a, const auto &b) { return a.get().signal_id < b.get().signal_id; });
    for (const auto &spec : sorted_signals) {
        signals.push_back(encode_signal_spec(spec.get()));
    }

    nlohmann::json functions = nlohmann::json::array();
    std::vector<std::reference_wrapper<const registry::FunctionSpec>> sorted_functions;
    sorted_functions.reserve(caps.functions_by_id.size());
    for (const auto &[id, spec] : caps.functions_by_id) {
        (void)id;
        sorted_functions.emplace_back(std::cref(spec));
    }
    std::sort(sorted_functions.begin(), sorted_functions.end(), [](const auto &a, const auto &b) {
        if (a.get().function_id != b.get().function_id) {
            return a.get().function_id < b.get().function_id;
        }
        return a.get().function_name < b.get().function_name;
    });
    for (const auto &spec : sorted_functions) {
        functions.push_back(encode_function_spec(spec.get()));
    }

    return {{"signals", signals}, {"functions", functions}};
}

bool decode_value(const nlohmann::json &json, values::Value &value, std::string &error) {
    try {
        if (!json.contains("type")) {
            error = "Value missing 'type' field";
            return false;
        }

        std::string type = json.at("type").get<std::string>();

        if (type == "double") {
            if (!json.contains("double")) {
                error = "Value type 'double' missing 'double' field";
                return false;
            }
            value = json.at("double").get<double>();
        } else if (type == "int64") {
            if (!json.contains("int64")) {
                error = "Value type 'int64' missing 'int64' field";
                return false;
            }
            int64_t whole = 0;
            if (!decode_integer(json.at("int64"), "int64", whole, error)) {
                return false;
            }
            value = whole;
        } else if (type == "uint64") {
            if (!json.contains("uint64")) {
                error = "Value type 'uint64' missing 'uint64' field";
                return false;
            }
            uint64_t whole = 0;
            if (!decode_integer(json.at("uint64"), "uint64", whole, error)) {
                return false;
            }
            value = whole;
        } else if (type == "bool") {
            if (!json.contains("bool")) {
                error = "Value type 'bool' missing 'bool' field";
                return false;
            }
            value = json.at("bool").get<bool>();
        } else if (type == "string") {
            if (!json.contains("string")) {
                error = "Value type 'string' missing 'string' field";
                return false;
            }
            value = json.at("string").get<std::string>();
        } else if (type == "bytes") {
            if (!json.contains("base64")) {
                error = "Value type 'bytes' missing 'base64' field";
                return false;
            }
            auto decoded = base64_decode(json.at("base64").get<std::string>());
            if (!decoded.has_value()) {
                error = "Invalid Base64 encoding in 'base64' field";
                return false;
            }
            value = values::BytesValue{decoded.value()};
        } else {
            error = "Unknown value type: " + type;
            return false;
        }

        return true;
    } catch (const std::exception &e) {
        error = std::string("JSON parse error: ") + e.what();
        return false;
    }
}

bool decode_call_request(const nlohmann::json &json, std::string &provider_id, std::string &device_id,
                         uint32_t &function_id, std::map<std::string, values::Value> &args, std::string &error) {
    try {
        if (!json.contains("provider_id")) {
            error = "Missing 'provider_id'";
            return false;
        }
        if (!json.contains("device_id")) {
            error = "Missing 'device_id'";
            return false;
        }
        if (!json.contains("function_id")) {
            error = "Missing 'function_id'";
            return false;
        }

        provider_id = json.at("provider_id").get<std::string>();
        device_id = json.at("device_id").get<std::string>();
        // 0 is the protocol's "no id given", so it is no function's.
        if (!decode_integer(json.at("function_id"), "function_id", function_id, error, uint32_t{1})) {
            return false;
        }

        // Args is optional
        if (json.contains("args")) {
            const auto &args_json = json.at("args");
            if (!args_json.is_object()) {
                error = "'args' must be an object";
                return false;
            }

            for (const auto &[key, val] : args_json.items()) {
                values::Value value;
                if (!decode_value(val, value, error)) {
                    std::string message;
                    message.reserve(key.size() + error.size() + 23);
                    message.append("Invalid value for arg '");
                    message.append(key);
                    message.append("': ");
                    message.append(error);
                    error = std::move(message);
                    return false;
                }
                args[key] = value;
            }
        }

        return true;
    } catch (const std::exception &e) {
        error = std::string("JSON parse error: ") + e.what();
        return false;
    }
}

}  // namespace http
}  // namespace anolis
