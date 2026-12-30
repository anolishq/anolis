/**
 * @file config.cpp
 * @brief YAML loading and validation for the runtime configuration model.
 *
 * The loader is intentionally tolerant of unknown keys and some deprecated
 * aliases, but it always rebuilds `RuntimeConfig` from defaults on each load so
 * omitted sections never inherit stale state from a previous file.
 */

#include "config.hpp"

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <optional>
#include <regex>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "../automation/parameter_manager.hpp"
#include "../logging/logger.hpp"
#include "../telemetry/influx_sink.hpp"

namespace anolis {
namespace runtime {

// Helper to parse GatingPolicy
std::optional<GatingPolicy> parse_gating_policy(const std::string &policy_str) {
    if (policy_str == "BLOCK") {
        return GatingPolicy::BLOCK;
    }
    if (policy_str == "OVERRIDE") {
        return GatingPolicy::OVERRIDE;
    }
    return std::nullopt;
}

namespace {

// Whether two files hold the same bytes. A file that cannot be read counts as
// different, so the caller still says which one it chose.
bool same_file_contents(const std::filesystem::path &a, const std::filesystem::path &b) {
    std::ifstream fa(a, std::ios::binary);
    std::ifstream fb(b, std::ios::binary);
    if (!fa || !fb) {
        return false;
    }
    return std::equal(std::istreambuf_iterator<char>(fa), std::istreambuf_iterator<char>(),
                      std::istreambuf_iterator<char>(fb), std::istreambuf_iterator<char>());
}

// True when a token key holds a value. A YAML null (no value, `~`, `null`,
// `Null`, `NULL` or an explicit `!!null`) leaves the token unset, so its
// environment fallback applies; as<std::string>() would return its text.
bool has_token_value(const YAML::Node &node) {
    return node && !node.IsNull() && node.Tag() != "tag:yaml.org,2002:null";
}

bool ensure_mapping(const YAML::Node &node, const std::string &path, std::string &error) {
    if (!node || node.IsNull()) {
        return true;
    }
    if (!node.IsMap()) {
        error = "'" + path + "' must be a map";
        return false;
    }
    return true;
}

// `safety.stop_chain` (#483). A malformed chain is an error, not a warning: a
// stop the runtime cannot observe must not look configured.
bool parse_stop_chain(const YAML::Node &node, StopChainConfig &chain, std::string &error);

bool ensure_sequence(const YAML::Node &node, const std::string &path, std::string &error) {
    if (!node || node.IsNull()) {
        return true;
    }
    if (!node.IsSequence()) {
        error = "'" + path + "' must be a sequence";
        return false;
    }
    return true;
}

// Where a YAML merge key `<<` is, or nullopt. yaml-cpp keeps it as an ordinary
// key, so what it should bring in would be left at the defaults (#1096). Quoted,
// it is an ordinary key to YAML as well. `seen` ends the walk at a node an alias
// leads back to.
std::optional<std::string> find_merge_key(const YAML::Node &node, const std::string &path,
                                          std::vector<YAML::Node> &seen) {
    if ((!node.IsMap() && !node.IsSequence()) ||
        std::ranges::any_of(seen, [&node](const YAML::Node &other) { return other.is(node); })) {
        return std::nullopt;
    }
    seen.push_back(node);
    if (node.IsSequence()) {
        for (std::size_t i = 0; i < node.size(); ++i) {
            if (auto found = find_merge_key(node[i], std::format("{}[{}]", path, i), seen)) {
                return found;
            }
        }
        return std::nullopt;
    }
    for (const auto &entry : node) {
        const std::string key = entry.first.IsScalar() ? entry.first.Scalar() : "?";
        if (key == "<<" && entry.first.Tag() != "!") {
            return std::format("{} (line {})", path.empty() ? "the top level" : path, entry.first.Mark().line + 1);
        }
        if (auto found = find_merge_key(entry.second, path.empty() ? key : std::format("{}.{}", path, key), seen)) {
            return found;
        }
    }
    return std::nullopt;
}

void warn_unknown_keys(const YAML::Node &node, const std::string &path,
                       std::initializer_list<const char *> valid_keys) {
    if (!node || !node.IsMap()) {
        return;
    }

    for (const auto &entry : node) {
        const std::string key = entry.first.as<std::string>();
        const bool known = std::find_if(valid_keys.begin(), valid_keys.end(),
                                        [&key](const char *candidate) { return key == candidate; }) != valid_keys.end();
        if (!known) {
            LOG_WARN("[Config] Unknown key '" << path << "." << key << "' (will be ignored)");
        }
    }
}

bool is_valid_mode_name(const std::string &mode_name) {
    return mode_name == "MANUAL" || mode_name == "AUTO" || mode_name == "IDLE" || mode_name == "FAULT" ||
           mode_name == "*";
}

bool parse_scalar_parameter_value(const YAML::Node &node, automation::ParameterValue &out, std::string &error,
                                  const std::string &path) {
    if (!node || node.IsNull()) {
        error = "'" + path + "' must be a scalar value";
        return false;
    }
    if (!node.IsScalar()) {
        error = "'" + path + "' must be a scalar value";
        return false;
    }

    const std::string raw = node.as<std::string>();

    // A quoted scalar (tag "!") or one tagged !!str is a string whatever its
    // text, so a string argument can be "1" or "true". Only a plain scalar
    // (tag "?") is typed by its text below (#637).
    const std::string &tag = node.Tag();
    if (tag == "!" || tag == "tag:yaml.org,2002:str") {
        out = raw;
        return true;
    }

    // bool literal
    if (raw == "true" || raw == "false") {
        out = (raw == "true");
        return true;
    }

    // integer literal
    static const std::regex kIntPattern(R"(^[+-]?[0-9]+$)");
    if (std::regex_match(raw, kIntPattern)) {
        try {
            out = std::stoll(raw);
            return true;
        } catch (const std::exception &) {
            error = "'" + path + "' integer value out of range";
            return false;
        }
    }

    // floating literal
    static const std::regex kFloatPattern(R"(^[+-]?([0-9]+\.[0-9]*|[0-9]*\.[0-9]+)([eE][+-]?[0-9]+)?$)");
    if (std::regex_match(raw, kFloatPattern)) {
        try {
            out = std::stod(raw);
            return true;
        } catch (const std::exception &) {
            error = "'" + path + "' floating value out of range";
            return false;
        }
    }

    // Fallback: treat as string
    out = raw;
    return true;
}

// True if a bind address only accepts connections from the local host (so it is
// not exposed to the network). "0.0.0.0" / "::" (all interfaces) are NOT loopback.
// The HTTP server looks the bind up as a name, so a name such as
// "127.example.net" can resolve anywhere: only a full address in 127.0.0.0/8
// counts, plus ::1 and the name localhost (#539). A leading zero is refused
// because a lookup may not read such a part as a decimal number.
bool is_loopback_bind(const std::string &bind) {
    static const std::regex kLoopbackV4(R"(127(\.(25[0-5]|2[0-4][0-9]|1[0-9][0-9]|[1-9]?[0-9])){3})");
    return bind == "::1" || bind == "localhost" || std::regex_match(bind, kLoopbackV4);
}

// Parse a YAML sequence of device-call payloads, shared by mode-transition hooks
// and the safety safe-state ladder. `base_path` names the sequence for
// diagnostics; each element is reported as "<base_path>[i]".
bool parse_call_list(const YAML::Node &calls_node, const std::string &base_path,
                     std::vector<ModeTransitionCallConfig> &out, std::string &error) {
    out.clear();
    if (!ensure_sequence(calls_node, base_path, error)) {
        return false;
    }

    size_t call_index = 0;
    for (const auto &call_node : calls_node) {
        const std::string call_path = base_path + "[" + std::to_string(call_index) + "]";
        if (!call_node.IsMap()) {
            error = std::format("'{}' must be a map", call_path);
            return false;
        }
        warn_unknown_keys(call_node, call_path, {"device_handle", "function_id", "function_name", "args"});

        ModeTransitionCallConfig call;
        if (call_node["device_handle"]) {
            call.device_handle = call_node["device_handle"].as<std::string>();
        }
        if (call_node["function_id"]) {
            call.function_id = call_node["function_id"].as<uint32_t>();
        }
        if (call_node["function_name"]) {
            call.function_name = call_node["function_name"].as<std::string>();
        }

        if (call_node["args"]) {
            if (!ensure_mapping(call_node["args"], call_path + ".args", error)) {
                return false;
            }
            for (const auto &arg_entry : call_node["args"]) {
                const std::string arg_key = arg_entry.first.as<std::string>();
                const std::string arg_path = std::format("{}.args.{}", call_path, arg_key);
                automation::ParameterValue arg_value;
                if (!parse_scalar_parameter_value(arg_entry.second, arg_value, error, arg_path)) {
                    return false;
                }
                call.args[arg_key] = arg_value;
            }
        }

        out.push_back(std::move(call));
        ++call_index;
    }

    return true;
}

// A `provider/device` handle, or a `provider/device/signal` one: non-empty
// parts separated by `/`, and exactly `parts` of them.
bool is_handle(const std::string &value, size_t parts) {
    size_t count = 1;
    size_t start = 0;
    for (size_t i = 0; i <= value.size(); ++i) {
        if (i == value.size() || value[i] == '/') {
            if (i == start) {
                return false;
            }
            if (i < value.size()) {
                ++count;
            }
            start = i + 1;
        }
    }
    return count == parts;
}

// Refuses a `provider/device` or `provider/device/signal` handle at `path` whose
// provider is not one of `providers[]`.
bool names_configured_provider(const RuntimeConfig &config, const std::string &path, const std::string &handle,
                               std::string &error) {
    const std::string provider_id = handle.substr(0, handle.find('/'));
    if (std::any_of(config.providers.begin(), config.providers.end(),
                    [&](const auto &provider) { return provider.id == provider_id; })) {
        return true;
    }
    error = std::format("{} '{}' names no provider in providers[]", path, handle);
    return false;
}

// `polling.min_rates` (#981). A malformed entry is an error, not a warning: a
// requirement that is not checked must not look declared.
bool parse_min_rates(const YAML::Node &node, std::vector<MinRateConfig> &min_rates, std::string &error) {
    if (!ensure_sequence(node, "polling.min_rates", error)) {
        return false;
    }
    if (!node || node.IsNull()) {
        return true;
    }
    for (size_t i = 0; i < node.size(); ++i) {
        const std::string path = std::format("polling.min_rates[{}]", i);
        const auto &entry = node[i];
        if (!entry.IsMap()) {
            error = std::format("'{}' must be a map", path);
            return false;
        }
        warn_unknown_keys(entry, path, {"device_handle", "signal_id", "min_hz"});
        for (const char *key : {"device_handle", "signal_id", "min_hz"}) {
            if (!entry[key] || !entry[key].IsScalar()) {
                error = std::format("{}.{} is required", path, key);
                return false;
            }
        }
        MinRateConfig parsed;
        parsed.device_handle = entry["device_handle"].as<std::string>();
        parsed.signal_id = entry["signal_id"].as<std::string>();
        if (!YAML::convert<double>::decode(entry["min_hz"], parsed.min_hz)) {
            error = std::format("{}.min_hz must be a number, got '{}'", path, entry["min_hz"].as<std::string>());
            return false;
        }
        min_rates.push_back(std::move(parsed));
    }
    return true;
}

// Every signal is polled at polling.interval_ms, so whether a declared rate can
// be met is known here, and --check-config reports it. All shortfalls go in one
// error. The rate is the configured one: a provider whose poll overruns the
// interval is slower, and StateCache warns of that while running.
bool validate_min_rates(const RuntimeConfig &config, std::string &error) {
    const double polling_hz = 1000.0 / config.polling.interval_ms;
    std::set<std::pair<std::string, std::string>> seen;
    std::string shortfalls;
    for (size_t i = 0; i < config.polling.min_rates.size(); ++i) {
        const auto &rate = config.polling.min_rates[i];
        const std::string path = std::format("polling.min_rates[{}]", i);
        if (!is_handle(rate.device_handle, 2)) {
            error = std::format("{}.device_handle must be provider_id/device_id, got '{}'", path, rate.device_handle);
            return false;
        }
        if (!names_configured_provider(config, path + ".device_handle", rate.device_handle, error)) {
            return false;
        }
        if (rate.signal_id.empty()) {
            error = path + ".signal_id must not be empty";
            return false;
        }
        if (!std::isfinite(rate.min_hz) || rate.min_hz <= 0.0) {
            error = std::format("{}.min_hz must be a number above 0, got {}", path, rate.min_hz);
            return false;
        }
        if (!seen.emplace(rate.device_handle, rate.signal_id).second) {
            error = std::format("{} lists {}/{} more than once", path, rate.device_handle, rate.signal_id);
            return false;
        }
        if (polling_hz < rate.min_hz) {
            shortfalls += std::format("{}{}/{} needs {} Hz", shortfalls.empty() ? "" : ", ", rate.device_handle,
                                      rate.signal_id, rate.min_hz);
        }
    }
    if (!shortfalls.empty()) {
        error = std::format("polling.min_rates not met: polling.interval_ms {} samples every signal at {} Hz, but {}",
                            config.polling.interval_ms, polling_hz, shortfalls);
        return false;
    }
    return true;
}

bool parse_stop_chain(const YAML::Node &node, StopChainConfig &chain, std::string &error) {
    if (!ensure_mapping(node, "safety.stop_chain", error)) {
        return false;
    }
    warn_unknown_keys(node, "safety.stop_chain", {"status", "devices"});

    if (node["status"]) {
        const auto &status = node["status"];
        if (!ensure_mapping(status, "safety.stop_chain.status", error)) {
            return false;
        }
        warn_unknown_keys(status, "safety.stop_chain.status", {"signal", "active"});
        if (!status["signal"] || !status["signal"].IsScalar()) {
            error = "safety.stop_chain.status.signal is required: the provider/device/signal that reports the stop";
            return false;
        }
        StopChainStatusConfig parsed;
        parsed.signal = status["signal"].as<std::string>();
        if (!is_handle(parsed.signal, 3)) {
            error =
                std::format("safety.stop_chain.status.signal must be provider/device/signal, got '{}'", parsed.signal);
            return false;
        }
        if (status["active"]) {
            parsed.active = status["active"].as<bool>();
        }
        chain.status = parsed;
    }

    if (node["devices"]) {
        if (!ensure_sequence(node["devices"], "safety.stop_chain.devices", error)) {
            return false;
        }
        // A handle listed twice, in either form, is refused: a second expect
        // would otherwise win silently.
        const auto listed_once = [&](const std::string &handle, const std::string &path) {
            const auto first = std::find(chain.devices.begin(), chain.devices.end(), handle);
            if (first == chain.devices.end()) {
                return true;
            }
            error = std::format("{} lists {}, already listed at devices[{}]", path, handle,
                                std::distance(chain.devices.begin(), first));
            return false;
        };
        for (size_t i = 0; i < node["devices"].size(); ++i) {
            const auto &entry = node["devices"][i];
            const std::string path = std::format("safety.stop_chain.devices[{}]", i);
            if (entry.IsScalar()) {
                const auto handle = entry.as<std::string>();
                if (!is_handle(handle, 2)) {
                    error = std::format("{} must be provider/device, got '{}'", path, handle);
                    return false;
                }
                if (!listed_once(handle, path)) {
                    return false;
                }
                chain.devices.push_back(handle);
                continue;
            }
            // {handle, expect} (#484): expect is optional.
            if (!entry.IsMap()) {
                error = std::format("{} must be a provider/device handle or a mapping with handle", path);
                return false;
            }
            warn_unknown_keys(entry, path, {"handle", "expect"});
            if (!entry["handle"] || !entry["handle"].IsScalar()) {
                error = std::format("{}.handle is required", path);
                return false;
            }
            const auto handle = entry["handle"].as<std::string>();
            if (!is_handle(handle, 2)) {
                error = std::format("{}.handle must be provider/device, got '{}'", path, handle);
                return false;
            }
            if (!listed_once(handle, path)) {
                return false;
            }
            if (entry["expect"]) {
                const auto expect = entry["expect"].IsScalar() ? entry["expect"].as<std::string>() : std::string();
                if (expect == "power_loss") {
                    chain.expectations[handle] = StopChainExpect::PowerLoss;
                } else if (expect == "reports_estop") {
                    chain.expectations[handle] = StopChainExpect::ReportsEstop;
                } else {
                    error = std::format("{}.expect must be power_loss or reports_estop, got '{}'", path, expect);
                    return false;
                }
            }
            chain.devices.push_back(handle);
        }
    }
    return true;
}

}  // namespace

std::int64_t providers_startup_ms(const RuntimeConfig &config) {
    std::int64_t total = 0;
    for (const auto &provider : config.providers) {
        total += std::int64_t{provider.hello_timeout_ms} + provider.ready_timeout_ms;
    }
    return total;
}

std::chrono::milliseconds startup_budget(const RuntimeConfig &config) {
    constexpr std::int64_t kBesidesProvidersMs = 30000;
    return std::chrono::milliseconds(config.runtime.startup_timeout_ms
                                         ? std::int64_t{*config.runtime.startup_timeout_ms}
                                         : providers_startup_ms(config) + kBesidesProvidersMs);
}

bool validate_config(const RuntimeConfig &config, std::string &error) {
    // Validate runtime parameters
    if (config.runtime.shutdown_timeout_ms < 500 || config.runtime.shutdown_timeout_ms > 30000) {
        error = "runtime.shutdown_timeout_ms must be between 500 and 30000 (0.5s - 30s)";
        return false;
    }
    if (const auto timeout_ms = config.runtime.startup_timeout_ms) {
        if (*timeout_ms < 5000 || *timeout_ms > 300000) {
            error = "runtime.startup_timeout_ms must be between 5000 and 300000 (5s - 5min)";
            return false;
        }
        if (const auto providers_ms = providers_startup_ms(config); *timeout_ms < providers_ms) {
            LOG_WARN("[Config] runtime.startup_timeout_ms ("
                     << *timeout_ms << " ms) is less than the providers' hello_timeout_ms + ready_timeout_ms ("
                     << providers_ms
                     << " ms in all). It bounds the whole startup, so startup can fail while every provider is within "
                        "its own timeouts. Leave startup_timeout_ms unset to allow for them.");
        }
    }

    // Validate HTTP settings
    if (config.http.enabled) {
        if (config.http.port < 1 || config.http.port > 65535) {
            error = "HTTP port must be between 1 and 65535";
            return false;
        }
        if (config.http.thread_pool_size < 1) {
            error = "HTTP thread_pool_size must be at least 1";
            return false;
        }
        // CORS spec violation: wildcard origin cannot be used with credentials
        if (config.http.cors_allow_credentials) {
            for (const auto &origin : config.http.cors_allowed_origins) {
                if (origin == "*") {
                    error = "CORS wildcard origin '*' cannot be used with cors_allow_credentials=true";
                    return false;
                }
            }
        }

        // Authentication must have a token to compare against.
        if (config.http.auth_enabled && config.http.auth_token.empty()) {
            error = "http.auth_enabled=true requires http.auth_token (or the ANOLIS_API_TOKEN env var)";
            return false;
        }

        // Safety gate: never expose the REST surface to the network unauthenticated.
        if (!is_loopback_bind(config.http.bind) && !config.http.auth_enabled && !config.http.allow_insecure_bind) {
            error = "http.bind '" + config.http.bind +
                    "' is non-loopback but authentication is disabled; set http.auth_enabled=true "
                    "(recommended) or http.allow_insecure_bind=true to override. Loopback is an address "
                    "such as 127.0.0.1, ::1 or localhost, without a port";
            return false;
        }

        // TLS requires both a certificate and a key (or neither).
        if (config.http.tls_cert_path.empty() != config.http.tls_key_path.empty()) {
            error = "http TLS requires both tls_cert_path and tls_key_path (or neither)";
            return false;
        }

        // Bearer token over plaintext on the network is sniffable — warn (don't
        // block: a TLS-terminating reverse proxy is a valid deployment).
        const bool tls_on = !config.http.tls_cert_path.empty();
        if (config.http.auth_enabled && !is_loopback_bind(config.http.bind) && !tls_on) {
            LOG_WARN(
                "[Config] HTTP auth is enabled on a non-loopback bind without TLS; the Bearer token "
                "will be sent in plaintext. Configure http.tls_cert_path/tls_key_path or terminate TLS "
                "at a reverse proxy.");
        }

        if (config.http.auth_enabled && config.http.auth_exempt_loopback) {
            LOG_WARN(
                "[Config] http.auth_exempt_loopback is true: requests from this host skip the Bearer "
                "token. That trusts every local process, and any local service that forwards requests "
                "from the network (a reverse proxy, the workbench's Operate proxy). Set it to false "
                "unless every such service authenticates its own clients.");
        }
    }

    // Nothing uses the URL while telemetry is off.
    if (config.telemetry.enabled) {
        if (const auto problem = telemetry::influx_url_problem(config.telemetry.influx_url); !problem.empty()) {
            error = "telemetry.influxdb.url " + problem;
            return false;
        }
    }

    // Validate Provider settings
    if (config.providers.empty()) {
        error = "Config must specify at least one provider";
        return false;
    }

    // Check for duplicate provider IDs
    std::unordered_set<std::string> seen_provider_ids;
    for (const auto &provider : config.providers) {
        if (provider.id.empty()) {
            error = "Provider missing 'id' field";
            return false;
        }
        if (seen_provider_ids.count(provider.id)) {
            error = "Duplicate provider ID: '" + provider.id + "'";
            return false;
        }
        seen_provider_ids.insert(provider.id);

        if (provider.command.empty()) {
            error = "Provider '" + provider.id + "' missing 'command' field";
            return false;
        }
        if (provider.timeout_ms < 100) {
            error = "Provider timeout must be >= 100ms";
            return false;
        }
        if (provider.hello_timeout_ms < 100) {
            error = "Provider hello_timeout_ms must be >= 100ms";
            return false;
        }
        if (provider.ready_timeout_ms < 1000) {
            error = "Provider ready_timeout_ms must be >= 1000ms";
            return false;
        }
        if (provider.executor_failures < 1) {
            error = "Provider '" + provider.id + "' controller_loss.executor_failures must be >= 1";
            return false;
        }
        if (provider.controller_loss_policy != "observe" && provider.controller_loss_policy != "disabled") {
            error = "Provider '" + provider.id + "' controller_loss.policy must be 'observe' or 'disabled', not '" +
                    provider.controller_loss_policy + "'";
            return false;
        }
        if (provider.heartbeat_timeout_ms && *provider.heartbeat_timeout_ms < 300) {
            error = "Provider '" + provider.id + "' controller_loss.heartbeat_timeout_ms must be >= 300";
            return false;
        }
        if (provider.progress_timeout_ms) {
            const int least = provider::least_progress_timeout_ms(tick_period_ms(config));
            if (*provider.progress_timeout_ms < least) {
                error = std::format(
                    "Provider '{}' controller_loss.progress_timeout_ms must be >= {}, twice the period of the slower "
                    "of the main loop and the tick loop",
                    provider.id, least);
                return false;
            }
        }

        // Validate restart policy
        if (provider.restart_policy.enabled) {
            if (provider.restart_policy.max_attempts < 1) {
                error = "Provider '" + provider.id + "' restart policy max_attempts must be >= 1";
                return false;
            }

            if (provider.restart_policy.backoff_ms.empty()) {
                error = "Provider '" + provider.id + "' restart policy backoff_ms cannot be empty";
                return false;
            }

            // Validate backoff array length matches max_attempts
            if (provider.restart_policy.backoff_ms.size() !=
                static_cast<size_t>(provider.restart_policy.max_attempts)) {
                error = "Provider '" + provider.id + "' restart policy backoff_ms array length (" +
                        std::to_string(provider.restart_policy.backoff_ms.size()) + ") must match max_attempts (" +
                        std::to_string(provider.restart_policy.max_attempts) + ")";
                return false;
            }

            // Validate backoff values are positive
            for (size_t i = 0; i < provider.restart_policy.backoff_ms.size(); ++i) {
                if (provider.restart_policy.backoff_ms[i] < 0) {
                    error = "Provider '" + provider.id + "' restart policy backoff_ms[" + std::to_string(i) +
                            "] must be >= 0";
                    return false;
                }
            }

            // Unset, timeout_ms is hello_timeout_ms + ready_timeout_ms. An
            // explicit value below that sum loads, but a restart then fails
            // whenever Hello and WaitReady together outlast it, even when each
            // finishes within its own timeout (#556).
            if (const auto timeout_ms = provider.restart_policy.timeout_ms) {
                if (*timeout_ms < 1000) {
                    error = "Provider '" + provider.id + "' restart policy timeout_ms must be >= 1000ms";
                    return false;
                }
                const std::int64_t startup_ms = std::int64_t{provider.hello_timeout_ms} + provider.ready_timeout_ms;
                if (*timeout_ms < startup_ms) {
                    LOG_WARN("[Config] Provider '"
                             << provider.id << "' restart_policy.timeout_ms (" << *timeout_ms
                             << " ms) is less than hello_timeout_ms + ready_timeout_ms (" << provider.hello_timeout_ms
                             << " + " << provider.ready_timeout_ms << " = " << startup_ms
                             << " ms). It bounds the whole restart attempt, so a restart fails when Hello and "
                                "WaitReady together take longer than "
                             << *timeout_ms
                             << " ms, even within their own timeouts. Leave timeout_ms unset to use the sum.");
                }
            }
            if (provider.restart_policy.success_reset_ms < 0) {
                error = "Provider '" + provider.id + "' restart policy success_reset_ms must be >= 0";
                return false;
            }
        }
    }

    // Validate Polling settings
    if (config.polling.interval_ms < 100) {
        error = "polling interval must be >= 100ms";
        return false;
    }
    if (!validate_min_rates(config, error)) {
        return false;
    }

    // Validate Health staleness overrides (#220). 0 means "derive from cadence";
    // a negative value is nonsense. When both are explicit, WARNING must precede
    // STALE.
    if (config.health.staleness.warn_after_ms < 0 || config.health.staleness.stale_after_ms < 0) {
        error = "health.staleness.warn_after_ms/stale_after_ms must be >= 0";
        return false;
    }
    if (config.health.staleness.warn_after_ms > 0 && config.health.staleness.stale_after_ms > 0 &&
        config.health.staleness.stale_after_ms <= config.health.staleness.warn_after_ms) {
        error = "health.staleness.stale_after_ms must be > warn_after_ms when both are set";
        return false;
    }

    // Validate Logging settings
    if (config.logging.level != "debug" && config.logging.level != "info" && config.logging.level != "warn" &&
        config.logging.level != "error") {
        error = "Invalid log level: " + config.logging.level;
        return false;
    }

    // Validate Automation settings
    if (config.automation.enabled) {
        if (config.automation.behavior_tree.empty()) {
            error = "Automation enabled but behavior_tree path not specified";
            return false;
        }
        if (config.automation.tick_rate_hz < 1 || config.automation.tick_rate_hz > 1000) {
            error = "Automation tick_rate_hz must be between 1 and 1000 Hz";
            return false;
        }
        if (config.automation.max_consecutive_call_failures < 1) {
            error = "Automation max_consecutive_call_failures must be at least 1";
            return false;
        }

        // The checks ParameterManager::define applies at startup, so a config
        // that validates defines every parameter it declares (#567).
        std::unordered_map<std::string, size_t> parameter_index;
        for (size_t i = 0; i < config.automation.parameters.size(); ++i) {
            const auto &param = config.automation.parameters[i];
            if (!automation::validate_parameter_definition(param.name, param.type, param.default_value, param.min,
                                                           param.max, param.allowed_values_constraint(), error,
                                                           param.default_omitted)) {
                return false;
            }
            const auto [first, inserted] = parameter_index.emplace(param.name, i);
            if (!inserted) {
                error =
                    std::format("automation.parameters[{}] names '{}', already defined at automation.parameters[{}]", i,
                                param.name, first->second);
                return false;
            }
        }

        const auto validate_hook_group = [&](const std::vector<ModeTransitionHookConfig> &hooks,
                                             const std::string &group_name) -> bool {
            for (size_t hook_index = 0; hook_index < hooks.size(); ++hook_index) {
                const auto &hook = hooks[hook_index];
                const std::string hook_path =
                    "automation.mode_transition_hooks." + group_name + "[" + std::to_string(hook_index) + "]";

                if (!hook.from.empty() && !is_valid_mode_name(hook.from)) {
                    error = hook_path + ".from must be one of MANUAL/AUTO/IDLE/FAULT/*";
                    return false;
                }
                if (!hook.to.empty() && !is_valid_mode_name(hook.to)) {
                    error = hook_path + ".to must be one of MANUAL/AUTO/IDLE/FAULT/*";
                    return false;
                }
                if (hook.calls.empty()) {
                    error = hook_path + ".calls must contain at least one call";
                    return false;
                }

                for (size_t call_index = 0; call_index < hook.calls.size(); ++call_index) {
                    const auto &call = hook.calls[call_index];
                    const std::string call_path = hook_path + ".calls[" + std::to_string(call_index) + "]";
                    if (call.device_handle.empty()) {
                        error = call_path + ".device_handle is required";
                        return false;
                    }
                    if (!is_handle(call.device_handle, 2)) {
                        error = std::format("{}.device_handle must be provider_id/device_id, got '{}'", call_path,
                                            call.device_handle);
                        return false;
                    }
                    if (!names_configured_provider(config, call_path + ".device_handle", call.device_handle, error)) {
                        return false;
                    }
                    if (call.function_id == 0 && call.function_name.empty()) {
                        error = call_path + " must provide function_id or function_name";
                        return false;
                    }
                }
            }
            return true;
        };

        if (!validate_hook_group(config.automation.mode_transition_hooks.before_transition, "before_transition")) {
            return false;
        }
        if (!validate_hook_group(config.automation.mode_transition_hooks.after_transition, "after_transition")) {
            return false;
        }
    }

    // Safety safe-state calls are validated unconditionally: a pure-manual
    // machine has no automation section but may still declare a software
    // safe-state, and the estop ladder must be able to trust these calls.
    const auto validate_safety_calls = [&](const std::vector<ModeTransitionCallConfig> &calls,
                                           const std::string &list_name) -> bool {
        for (size_t i = 0; i < calls.size(); ++i) {
            const auto &call = calls[i];
            const std::string call_path = "safety.safe_state." + list_name + "[" + std::to_string(i) + "]";
            if (call.device_handle.empty()) {
                error = call_path + ".device_handle is required";
                return false;
            }
            // The same shape and provider check min_rates makes (#1061).
            if (!is_handle(call.device_handle, 2)) {
                error = std::format("{}.device_handle must be provider_id/device_id, got '{}'", call_path,
                                    call.device_handle);
                return false;
            }
            if (!names_configured_provider(config, call_path + ".device_handle", call.device_handle, error)) {
                return false;
            }
            if (call.function_id == 0 && call.function_name.empty()) {
                error = call_path + " must provide function_id or function_name";
                return false;
            }
        }
        return true;
    };
    if (!validate_safety_calls(config.safety.safe_state.hooks, "hooks")) {
        return false;
    }
    if (!validate_safety_calls(config.safety.safe_state.setpoints, "setpoints")) {
        return false;
    }

    // A handle on a provider that is not configured can never match (#1079).
    const auto &chain = config.safety.stop_chain;
    if (chain.status.has_value() &&
        !names_configured_provider(config, "safety.stop_chain.status.signal", chain.status->signal, error)) {
        return false;
    }
    for (size_t i = 0; i < chain.devices.size(); ++i) {
        if (!names_configured_provider(config, std::format("safety.stop_chain.devices[{}]", i), chain.devices[i],
                                       error)) {
            return false;
        }
    }
    for (const auto &[handle, signals] : config.health.excluded_signals) {
        if (!names_configured_provider(config, "health.excluded_signals device_handle", handle, error)) {
            return false;
        }
    }

    return true;
}

bool load_config(const std::string &config_path, RuntimeConfig &config, std::string &error) {
    try {
        YAML::Node yaml = YAML::LoadFile(config_path);
        if (!yaml.IsMap()) {
            error = "Config root must be a map";
            return false;
        }
        std::vector<YAML::Node> seen;
        if (const auto place = find_merge_key(yaml, "", seen)) {
            error = "the YAML merge key '<<' in " + *place +
                    " is not supported; write the keys it should bring in where they are used";
            return false;
        }

        // Start from defaults on every load so omitted sections do not retain
        // stale values from previous files.
        config = RuntimeConfig{};
        {
            std::error_code ec;
            std::filesystem::path file = std::filesystem::absolute(config_path, ec);
            if (!ec) {
                auto canonical = std::filesystem::weakly_canonical(file, ec);
                if (!ec) {
                    file = canonical;
                }
            }
            config.config_dir = file.parent_path().string();
        }

        // Unknown keys are warned about and ignored so config evolution can be
        // rolled out without breaking older runtimes immediately.
        const std::vector<std::string> valid_keys = {"runtime", "http",       "providers", "polling", "telemetry",
                                                     "logging", "automation", "safety",    "health"};
        for (const auto &key_node : yaml) {
            std::string key = key_node.first.as<std::string>();
            bool known = false;
            for (const auto &valid_key : valid_keys) {
                if (key == valid_key) {
                    known = true;
                    break;
                }
            }
            if (!known) {
                LOG_WARN("[Config] Unknown top-level key: '" << key << "' (will be ignored)");
            }
        }

        // Load runtime params
        if (yaml["runtime"]) {
            if (!ensure_mapping(yaml["runtime"], "runtime", error)) {
                return false;
            }
            warn_unknown_keys(
                yaml["runtime"], "runtime",
                {"name", "shutdown_timeout_ms", "startup_timeout_ms", "data_dir", "data_dir_must_exist", "mode"});

            if (yaml["runtime"]["name"]) {
                config.runtime.name = yaml["runtime"]["name"].as<std::string>();
            }
            if (yaml["runtime"]["data_dir"]) {
                config.runtime.data_dir = yaml["runtime"]["data_dir"].as<std::string>();
            }
            if (yaml["runtime"]["data_dir_must_exist"]) {
                config.runtime.data_dir_must_exist = yaml["runtime"]["data_dir_must_exist"].as<bool>();
            }
            if (yaml["runtime"]["shutdown_timeout_ms"]) {
                config.runtime.shutdown_timeout_ms = yaml["runtime"]["shutdown_timeout_ms"].as<int>();
            }
            if (yaml["runtime"]["startup_timeout_ms"]) {
                config.runtime.startup_timeout_ms = yaml["runtime"]["startup_timeout_ms"].as<int>();
            }

            // Reject configs with deprecated 'mode' field
            if (yaml["runtime"]["mode"]) {
                error =
                    "runtime.mode is no longer configurable. IDLE mode is enforced at startup. "
                    "Use HTTP POST /v0/mode to transition: IDLE -> MANUAL -> AUTO";
                return false;
            }
        }

        // Load HTTP config
        if (yaml["http"]) {
            if (!ensure_mapping(yaml["http"], "http", error)) {
                return false;
            }
            warn_unknown_keys(yaml["http"], "http",
                              {"enabled", "bind", "port", "cors_allowed_origins", "cors_allow_credentials",
                               "thread_pool_size", "auth_enabled", "auth_token", "auth_exempt_loopback",
                               "allow_insecure_bind", "tls_cert_path", "tls_key_path"});

            if (yaml["http"]["enabled"]) {
                config.http.enabled = yaml["http"]["enabled"].as<bool>();
            }
            if (yaml["http"]["bind"]) {
                config.http.bind = yaml["http"]["bind"].as<std::string>();
            }
            if (yaml["http"]["port"]) {
                config.http.port = yaml["http"]["port"].as<int>();
            }

            // CORS allowlist (supports scalar or sequence)
            if (yaml["http"]["cors_allowed_origins"]) {
                const auto &origins_node = yaml["http"]["cors_allowed_origins"];
                config.http.cors_allowed_origins.clear();
                if (origins_node.IsSequence()) {
                    for (const auto &origin : origins_node) {
                        config.http.cors_allowed_origins.push_back(origin.as<std::string>());
                    }
                } else if (origins_node.IsScalar()) {
                    config.http.cors_allowed_origins.push_back(origins_node.as<std::string>());
                } else {
                    error = "'http.cors_allowed_origins' must be a string or sequence";
                    return false;
                }
            }
            if (yaml["http"]["cors_allow_credentials"]) {
                config.http.cors_allow_credentials = yaml["http"]["cors_allow_credentials"].as<bool>();
            }

            if (yaml["http"]["thread_pool_size"]) {
                config.http.thread_pool_size = yaml["http"]["thread_pool_size"].as<int>();
            }

            // Authentication
            if (yaml["http"]["auth_enabled"]) {
                config.http.auth_enabled = yaml["http"]["auth_enabled"].as<bool>();
            }
            if (has_token_value(yaml["http"]["auth_token"])) {
                config.http.auth_token = yaml["http"]["auth_token"].as<std::string>();
            }
            if (yaml["http"]["auth_exempt_loopback"]) {
                config.http.auth_exempt_loopback = yaml["http"]["auth_exempt_loopback"].as<bool>();
            }
            if (yaml["http"]["allow_insecure_bind"]) {
                config.http.allow_insecure_bind = yaml["http"]["allow_insecure_bind"].as<bool>();
            }

            // TLS
            if (yaml["http"]["tls_cert_path"]) {
                config.http.tls_cert_path = yaml["http"]["tls_cert_path"].as<std::string>();
            }
            if (yaml["http"]["tls_key_path"]) {
                config.http.tls_key_path = yaml["http"]["tls_key_path"].as<std::string>();
            }

            // Environment fallback: only when auth is enabled and the config did
            // not provide a token. Mirrors the INFLUXDB_TOKEN handling below.
            if (config.http.auth_enabled && config.http.auth_token.empty()) {
#ifdef _WIN32
                char *token_env = nullptr;
                size_t token_len = 0;
                if (_dupenv_s(&token_env, &token_len, "ANOLIS_API_TOKEN") == 0 && token_env != nullptr) {
                    config.http.auth_token = token_env;
                    std::free(token_env);
                }
#else
                const char *token_env = std::getenv("ANOLIS_API_TOKEN");
                if (token_env != nullptr) {
                    config.http.auth_token = token_env;
                }
#endif
            }
        }

        // Provider blocks are parsed independently so structural validation can
        // point at the exact provider index that failed.
        if (yaml["providers"]) {
            if (!ensure_sequence(yaml["providers"], "providers", error)) {
                return false;
            }

            config.providers.clear();
            size_t provider_index = 0;
            for (const auto &provider_node : yaml["providers"]) {
                const std::string provider_path = "providers[" + std::to_string(provider_index) + "]";
                if (!provider_node.IsMap()) {
                    error = "'" + provider_path + "' must be a map";
                    return false;
                }
                warn_unknown_keys(provider_node, provider_path,
                                  {"id", "command", "args", "timeout_ms", "hello_timeout_ms", "ready_timeout_ms",
                                   "restart_policy", "controller_loss"});

                provider::ProviderConfig provider;

                if (provider_node["id"]) {
                    provider.id = provider_node["id"].as<std::string>();
                }

                if (provider_node["command"]) {
                    provider.command = provider_node["command"].as<std::string>();
                }

                if (provider_node["args"]) {
                    if (!ensure_sequence(provider_node["args"], provider_path + ".args", error)) {
                        return false;
                    }
                    for (const auto &arg : provider_node["args"]) {
                        provider.args.push_back(arg.as<std::string>());
                    }
                }

                if (provider_node["timeout_ms"]) {
                    provider.timeout_ms = provider_node["timeout_ms"].as<int>();
                }

                if (provider_node["hello_timeout_ms"]) {
                    provider.hello_timeout_ms = provider_node["hello_timeout_ms"].as<int>();
                }

                if (provider_node["ready_timeout_ms"]) {
                    provider.ready_timeout_ms = provider_node["ready_timeout_ms"].as<int>();
                }

                if (provider_node["controller_loss"]) {
                    const auto &loss = provider_node["controller_loss"];
                    if (!ensure_mapping(loss, provider_path + ".controller_loss", error)) {
                        return false;
                    }
                    warn_unknown_keys(loss, provider_path + ".controller_loss",
                                      {"policy", "executor_failures", "heartbeat_timeout_ms", "progress_timeout_ms"});
                    if (loss["executor_failures"]) {
                        provider.executor_failures = loss["executor_failures"].as<int>();
                    }
                    if (loss["policy"]) {
                        provider.controller_loss_policy = loss["policy"].as<std::string>();
                    }
                    if (loss["heartbeat_timeout_ms"]) {
                        provider.heartbeat_timeout_ms = loss["heartbeat_timeout_ms"].as<int>();
                    }
                    if (loss["progress_timeout_ms"]) {
                        provider.progress_timeout_ms = loss["progress_timeout_ms"].as<int>();
                    }
                }

                // Restart policy is nested because its defaults and validation
                // rules belong to the provider entry, not the global runtime.
                if (provider_node["restart_policy"]) {
                    const auto &rp = provider_node["restart_policy"];
                    if (!ensure_mapping(rp, provider_path + ".restart_policy", error)) {
                        return false;
                    }
                    warn_unknown_keys(rp, provider_path + ".restart_policy",
                                      {"enabled", "max_attempts", "backoff_ms", "timeout_ms", "success_reset_ms"});

                    if (rp["enabled"]) {
                        provider.restart_policy.enabled = rp["enabled"].as<bool>();
                    }

                    if (rp["max_attempts"]) {
                        provider.restart_policy.max_attempts = rp["max_attempts"].as<int>();
                    }

                    if (rp["backoff_ms"]) {
                        if (!ensure_sequence(rp["backoff_ms"], provider_path + ".restart_policy.backoff_ms", error)) {
                            return false;
                        }
                        provider.restart_policy.backoff_ms.clear();
                        for (const auto &backoff : rp["backoff_ms"]) {
                            provider.restart_policy.backoff_ms.push_back(backoff.as<int>());
                        }
                    }

                    if (rp["timeout_ms"]) {
                        provider.restart_policy.timeout_ms = rp["timeout_ms"].as<int>();
                    }
                    if (rp["success_reset_ms"]) {
                        provider.restart_policy.success_reset_ms = rp["success_reset_ms"].as<int>();
                    }
                }

                config.providers.push_back(provider);
                ++provider_index;
            }
        }

        // Load polling config
        if (yaml["polling"]) {
            if (!ensure_mapping(yaml["polling"], "polling", error)) {
                return false;
            }
            warn_unknown_keys(yaml["polling"], "polling", {"interval_ms", "min_rates"});
            if (yaml["polling"]["interval_ms"]) {
                config.polling.interval_ms = yaml["polling"]["interval_ms"].as<int>();
            }
            if (!parse_min_rates(yaml["polling"]["min_rates"], config.polling.min_rates, error)) {
                return false;
            }
        }

        // Load health config (#220): device-liveness staleness thresholds.
        if (yaml["health"]) {
            if (!ensure_mapping(yaml["health"], "health", error)) {
                return false;
            }
            warn_unknown_keys(yaml["health"], "health", {"staleness", "excluded_signals"});
            if (yaml["health"]["staleness"]) {
                if (!ensure_mapping(yaml["health"]["staleness"], "health.staleness", error)) {
                    return false;
                }
                warn_unknown_keys(yaml["health"]["staleness"], "health.staleness", {"warn_after_ms", "stale_after_ms"});
                if (yaml["health"]["staleness"]["warn_after_ms"]) {
                    config.health.staleness.warn_after_ms = yaml["health"]["staleness"]["warn_after_ms"].as<int>();
                }
                if (yaml["health"]["staleness"]["stale_after_ms"]) {
                    config.health.staleness.stale_after_ms = yaml["health"]["staleness"]["stale_after_ms"].as<int>();
                }
            }
            if (yaml["health"]["excluded_signals"]) {
                const auto &excluded = yaml["health"]["excluded_signals"];
                if (!ensure_sequence(excluded, "health.excluded_signals", error)) {
                    return false;
                }
                for (size_t i = 0; i < excluded.size(); ++i) {
                    const std::string entry_path = std::format("health.excluded_signals[{}]", i);
                    const auto &entry = excluded[i];
                    if (!ensure_mapping(entry, entry_path, error)) {
                        return false;
                    }
                    warn_unknown_keys(entry, entry_path, {"device_handle", "signals"});
                    if (!entry["device_handle"] || !entry["device_handle"].IsScalar()) {
                        error = entry_path + ".device_handle is required";
                        return false;
                    }
                    const auto handle = entry["device_handle"].as<std::string>();
                    const auto slash = handle.find('/');
                    if (slash == std::string::npos || slash == 0 || slash + 1 == handle.size() ||
                        handle.find('/', slash + 1) != std::string::npos) {
                        error =
                            std::format("{}.device_handle must be provider_id/device_id, got '{}'", entry_path, handle);
                        return false;
                    }
                    if (config.health.excluded_signals.count(handle) > 0) {
                        error = std::format("{}.device_handle '{}' is listed more than once", entry_path, handle);
                        return false;
                    }
                    if (!entry["signals"]) {
                        error = entry_path + ".signals is required";
                        return false;
                    }
                    if (!ensure_sequence(entry["signals"], entry_path + ".signals", error)) {
                        return false;
                    }
                    if (entry["signals"].size() == 0) {
                        error = entry_path + ".signals must list at least one signal";
                        return false;
                    }
                    auto &signals = config.health.excluded_signals[handle];
                    for (const auto &signal : entry["signals"]) {
                        const auto signal_id = signal.as<std::string>();
                        if (signal_id.empty()) {
                            error = entry_path + ".signals must not contain an empty signal id";
                            return false;
                        }
                        signals.insert(signal_id);
                    }
                }
            }
        }

        // Load telemetry config
        if (yaml["telemetry"]) {
            if (!ensure_mapping(yaml["telemetry"], "telemetry", error)) {
                return false;
            }
            // The flat keys were renamed under `telemetry.influxdb` and are no
            // longer read (anolishq/.github#205). Refuse them, so a config that
            // still uses them fails at load and does not run on the defaults.
            for (const auto &[flat_key, nested_key] : std::initializer_list<std::pair<const char *, const char *>>{
                     {"influx_url", "url"},
                     {"influx_org", "org"},
                     {"influx_bucket", "bucket"},
                     {"influx_token", "token"},
                     {"batch_size", "batch_size"},
                     {"flush_interval_ms", "flush_interval_ms"}}) {
                if (yaml["telemetry"][flat_key]) {
                    error = std::format("telemetry.{} is no longer accepted; use telemetry.influxdb.{}", flat_key,
                                        nested_key);
                    return false;
                }
            }

            warn_unknown_keys(yaml["telemetry"], "telemetry", {"enabled", "influxdb", "health_interval_ms"});

            if (yaml["telemetry"]["enabled"]) {
                config.telemetry.enabled = yaml["telemetry"]["enabled"].as<bool>();
            }

            if (yaml["telemetry"]["health_interval_ms"]) {
                config.telemetry.health_interval_ms = yaml["telemetry"]["health_interval_ms"].as<int>();
                if (config.telemetry.health_interval_ms < 0) {
                    error = "telemetry.health_interval_ms must be >= 0";
                    return false;
                }
            }

            if (yaml["telemetry"]["influxdb"]) {
                auto influx = yaml["telemetry"]["influxdb"];
                if (!ensure_mapping(influx, "telemetry.influxdb", error)) {
                    return false;
                }
                warn_unknown_keys(influx, "telemetry.influxdb",
                                  {"url", "org", "bucket", "token", "batch_size", "flush_interval_ms",
                                   "max_retry_buffer_size", "queue_size"});

                if (influx["url"]) {
                    config.telemetry.influx_url = influx["url"].as<std::string>();
                }
                if (influx["org"]) {
                    config.telemetry.influx_org = influx["org"].as<std::string>();
                }
                if (influx["bucket"]) {
                    config.telemetry.influx_bucket = influx["bucket"].as<std::string>();
                }
                if (has_token_value(influx["token"])) {
                    config.telemetry.influx_token = influx["token"].as<std::string>();
                }
                if (influx["batch_size"]) {
                    config.telemetry.batch_size = influx["batch_size"].as<size_t>();
                }
                if (influx["flush_interval_ms"]) {
                    config.telemetry.flush_interval_ms = influx["flush_interval_ms"].as<int>();
                }
                if (influx["max_retry_buffer_size"]) {
                    config.telemetry.max_retry_buffer_size = influx["max_retry_buffer_size"].as<size_t>();
                }
                if (influx["queue_size"]) {
                    config.telemetry.queue_size = influx["queue_size"].as<size_t>();
                }
            }

            // Environment fallback is used only when telemetry is enabled and
            // the config file did not provide a token explicitly.
            if (config.telemetry.enabled && config.telemetry.influx_token.empty()) {
#ifdef _WIN32
                char *token_env = nullptr;
                size_t token_len = 0;
                if (_dupenv_s(&token_env, &token_len, "INFLUXDB_TOKEN") == 0 && token_env != nullptr) {
                    config.telemetry.influx_token = token_env;
                    std::free(token_env);
                }
#else
                const char *token_env = std::getenv("INFLUXDB_TOKEN");
                if (token_env != nullptr) {
                    config.telemetry.influx_token = token_env;
                }
#endif
            }
        }

        // Load logging config
        if (yaml["logging"]) {
            if (!ensure_mapping(yaml["logging"], "logging", error)) {
                return false;
            }
            warn_unknown_keys(yaml["logging"], "logging", {"level"});
            if (yaml["logging"]["level"]) {
                config.logging.level = yaml["logging"]["level"].as<std::string>();
            }
        }

        // Load safety config. Parsed unconditionally (independent of automation)
        // so a pure-manual machine can still declare a software safe-state.
        if (yaml["safety"]) {
            if (!ensure_mapping(yaml["safety"], "safety", error)) {
                return false;
            }
            warn_unknown_keys(yaml["safety"], "safety", {"safe_state", "on_startup", "stop_chain"});

            if (yaml["safety"]["on_startup"]) {
                const auto on_startup = yaml["safety"]["on_startup"].as<std::string>();
                if (on_startup == "safe_state") {
                    config.safety.on_startup = StartupOutputs::SafeState;
                } else if (on_startup == "leave") {
                    config.safety.on_startup = StartupOutputs::Leave;
                } else {
                    error = "safety.on_startup must be safe_state or leave, got '" + on_startup + "'";
                    return false;
                }
            }

            if (yaml["safety"]["safe_state"]) {
                const auto &safe_state_node = yaml["safety"]["safe_state"];
                if (!ensure_mapping(safe_state_node, "safety.safe_state", error)) {
                    return false;
                }
                warn_unknown_keys(safe_state_node, "safety.safe_state", {"hooks", "setpoints", "zero_is_safe"});

                if (safe_state_node["hooks"] && !parse_call_list(safe_state_node["hooks"], "safety.safe_state.hooks",
                                                                 config.safety.safe_state.hooks, error)) {
                    return false;
                }
                if (safe_state_node["setpoints"] &&
                    !parse_call_list(safe_state_node["setpoints"], "safety.safe_state.setpoints",
                                     config.safety.safe_state.setpoints, error)) {
                    return false;
                }
                if (safe_state_node["zero_is_safe"]) {
                    config.safety.safe_state.zero_is_safe = safe_state_node["zero_is_safe"].as<bool>();
                }
            }

            if (yaml["safety"]["stop_chain"] &&
                !parse_stop_chain(yaml["safety"]["stop_chain"], config.safety.stop_chain, error)) {
                return false;
            }
        }

        // Load automation config
        if (yaml["automation"]) {
            if (!ensure_mapping(yaml["automation"], "automation", error)) {
                return false;
            }
            // The old name of `behavior_tree` is no longer read
            // (anolishq/.github#205). Refuse it, so a config that still uses it
            // fails at load and does not run with automation unconfigured.
            if (yaml["automation"]["behavior_tree_path"]) {
                error = "automation.behavior_tree_path is no longer accepted; use automation.behavior_tree";
                return false;
            }
            warn_unknown_keys(yaml["automation"], "automation",
                              {"enabled", "behavior_tree", "tick_rate_hz", "manual_gating_policy", "on_terminal",
                               "max_consecutive_call_failures", "parameters", "mode_transition_hooks"});

            if (yaml["automation"]["enabled"]) {
                config.automation.enabled = yaml["automation"]["enabled"].as<bool>();
            }
            if (yaml["automation"]["behavior_tree"]) {
                config.automation.behavior_tree = yaml["automation"]["behavior_tree"].as<std::string>();
            }
            if (yaml["automation"]["tick_rate_hz"]) {
                config.automation.tick_rate_hz = yaml["automation"]["tick_rate_hz"].as<int>();
            }
            if (yaml["automation"]["manual_gating_policy"]) {
                auto policy_str = yaml["automation"]["manual_gating_policy"].as<std::string>();
                auto policy = parse_gating_policy(policy_str);
                if (!policy) {
                    error = "Invalid manual_gating_policy: must be BLOCK or OVERRIDE";
                    return false;
                }
                config.automation.manual_gating_policy = *policy;
            }
            if (yaml["automation"]["on_terminal"]) {
                const auto on_terminal = yaml["automation"]["on_terminal"].as<std::string>();
                if (on_terminal == "repeat") {
                    config.automation.on_terminal = OnTerminal::REPEAT;
                } else if (on_terminal == "stop") {
                    config.automation.on_terminal = OnTerminal::STOP;
                } else {
                    error = "Invalid automation.on_terminal: must be repeat or stop";
                    return false;
                }
            }
            if (yaml["automation"]["max_consecutive_call_failures"]) {
                config.automation.max_consecutive_call_failures =
                    yaml["automation"]["max_consecutive_call_failures"].as<int>();
            }

            // Parameter parsing is type-directed: the declared parameter type
            // controls how the default value and constraints are interpreted.
            if (yaml["automation"]["parameters"]) {
                if (!ensure_sequence(yaml["automation"]["parameters"], "automation.parameters", error)) {
                    return false;
                }

                config.automation.parameters.clear();
                size_t param_index = 0;
                for (const auto &param_node : yaml["automation"]["parameters"]) {
                    const std::string param_path = "automation.parameters[" + std::to_string(param_index) + "]";
                    if (!param_node.IsMap()) {
                        error = "'" + param_path + "' must be a map";
                        return false;
                    }
                    warn_unknown_keys(param_node, param_path,
                                      {"name", "type", "default", "min", "max", "allowed_values"});

                    ParameterConfig param;

                    if (param_node["name"]) {
                        param.name = param_node["name"].as<std::string>();
                    }

                    if (!param_node["type"]) {
                        error = "Parameter '" + param.name + "' missing type";
                        return false;
                    }
                    {
                        const std::string type_str = param_node["type"].as<std::string>();
                        const auto parsed_type = automation::parameter_type_from_string(type_str);
                        if (!parsed_type.has_value()) {
                            error = "Parameter '" + param.name + "' has invalid type: " + type_str;
                            return false;
                        }
                        param.type = parsed_type.value();
                    }

                    // Start from a typed zero/default so omitted defaults still
                    // produce a value consistent with the declared type.
                    // validate_config holds it to the constraints like any default.
                    param.default_omitted = !param_node["default"];
                    switch (param.type) {
                        case automation::ParameterType::DOUBLE:
                            param.default_value = 0.0;
                            break;
                        case automation::ParameterType::INT64:
                            param.default_value = int64_t{0};
                            break;
                        case automation::ParameterType::BOOL:
                            param.default_value = false;
                            break;
                        case automation::ParameterType::STRING:
                            param.default_value = std::string{};
                            break;
                    }

                    // Parse default value based on typed parameter definition.
                    if (param_node["default"]) {
                        try {
                            switch (param.type) {
                                case automation::ParameterType::DOUBLE:
                                    param.default_value = param_node["default"].as<double>();
                                    break;
                                case automation::ParameterType::INT64:
                                    param.default_value = param_node["default"].as<int64_t>();
                                    break;
                                case automation::ParameterType::BOOL:
                                    param.default_value = param_node["default"].as<bool>();
                                    break;
                                case automation::ParameterType::STRING:
                                    param.default_value = param_node["default"].as<std::string>();
                                    break;
                            }
                        } catch (const YAML::Exception &e) {
                            error =
                                "Parameter '" + param.name + "' default value parse failed: " + std::string(e.what());
                            return false;
                        }
                    }

                    // Parse constraints (numeric types)
                    if (param_node["min"]) {
                        param.min = param_node["min"].as<double>();
                    }
                    if (param_node["max"]) {
                        param.max = param_node["max"].as<double>();
                    }
                    // Bounds are held as double: an int64 bound a double cannot
                    // hold exactly would be rounded, so it is refused (#755).
                    if (param.type == automation::ParameterType::INT64) {
                        for (const char *key : {"min", "max"}) {
                            if (!param_node[key]) {
                                continue;
                            }
                            int64_t as_int = 0;
                            if (!YAML::convert<int64_t>::decode(param_node[key], as_int)) {
                                continue;
                            }
                            const double as_double = static_cast<double>(as_int);
                            if (as_double >= 9223372036854775808.0 || static_cast<int64_t>(as_double) != as_int) {
                                error = "Parameter '" + param.name + "' " + key + " " + std::to_string(as_int) +
                                        " cannot be held exactly as a bound";
                                return false;
                            }
                        }
                    }

                    // Parse allowed_values (string enums)
                    if (param_node["allowed_values"]) {
                        if (!ensure_sequence(param_node["allowed_values"], param_path + ".allowed_values", error)) {
                            return false;
                        }
                        for (const auto &val : param_node["allowed_values"]) {
                            param.allowed_values.push_back(val.as<std::string>());
                        }
                    }

                    config.automation.parameters.push_back(param);
                    ++param_index;
                }
            }

            if (yaml["automation"]["mode_transition_hooks"]) {
                const auto &hooks_node = yaml["automation"]["mode_transition_hooks"];
                if (!ensure_mapping(hooks_node, "automation.mode_transition_hooks", error)) {
                    return false;
                }
                warn_unknown_keys(hooks_node, "automation.mode_transition_hooks",
                                  {"before_transition", "after_transition"});

                const auto parse_hook_group = [&](const YAML::Node &group_node, const std::string &group_path,
                                                  std::vector<ModeTransitionHookConfig> &out) -> bool {
                    out.clear();
                    if (!group_node || group_node.IsNull()) {
                        return true;
                    }
                    if (!ensure_sequence(group_node, group_path, error)) {
                        return false;
                    }

                    size_t hook_index = 0;
                    for (const auto &hook_node : group_node) {
                        const std::string hook_path = group_path + "[" + std::to_string(hook_index) + "]";
                        if (!hook_node.IsMap()) {
                            error = std::format("'{}' must be a map", hook_path);
                            return false;
                        }
                        warn_unknown_keys(hook_node, hook_path, {"from", "to", "fail_on_error", "calls"});

                        ModeTransitionHookConfig hook;
                        if (hook_node["from"]) {
                            hook.from = hook_node["from"].as<std::string>();
                        }
                        if (hook_node["to"]) {
                            hook.to = hook_node["to"].as<std::string>();
                        }
                        if (hook_node["fail_on_error"]) {
                            hook.fail_on_error = hook_node["fail_on_error"].as<bool>();
                        }

                        if (!hook_node["calls"]) {
                            error = std::format("'{}.calls' is required", hook_path);
                            return false;
                        }
                        if (!parse_call_list(hook_node["calls"], hook_path + ".calls", hook.calls, error)) {
                            return false;
                        }

                        out.push_back(std::move(hook));
                        ++hook_index;
                    }

                    return true;
                };

                if (!parse_hook_group(hooks_node["before_transition"],
                                      "automation.mode_transition_hooks.before_transition",
                                      config.automation.mode_transition_hooks.before_transition)) {
                    return false;
                }
                if (!parse_hook_group(hooks_node["after_transition"],
                                      "automation.mode_transition_hooks.after_transition",
                                      config.automation.mode_transition_hooks.after_transition)) {
                    return false;
                }
            }
        }

        // The latch and the run journal live under data_dir, so it must not
        // depend on the directory the runtime was started from (#562). A
        // default or relative data_dir is resolved against the config file's
        // directory, as config_dir already is.
        {
            const std::filesystem::path data_dir = config.runtime.data_dir.empty()
                                                       ? std::filesystem::path("anolis-data")
                                                       : std::filesystem::path(config.runtime.data_dir);
            config.runtime.data_dir =
                (data_dir.is_absolute() ? data_dir : std::filesystem::path(config.config_dir) / data_dir)
                    .lexically_normal()
                    .string();
        }

        // A relative behavior_tree is looked up beside the config file first,
        // as data_dir is (#804), then from the start directory, as provider
        // args are. The second step serves paths written for where the runtime
        // starts: the project path token (`../anolis-projects/projects/<p>/...`)
        // in a source run, configs launched from a checkout's root, and older
        // workbench packages (anolishq/.github#205).
        if (!config.automation.behavior_tree.empty()) {
            const std::filesystem::path tree(config.automation.behavior_tree);
            if (!tree.is_absolute()) {
                const auto from_config = (std::filesystem::path(config.config_dir) / tree).lexically_normal();
                std::error_code ec;
                const auto from_cwd = std::filesystem::absolute(tree, ec).lexically_normal();
                // Only a file beside the config is a tree there: a directory of
                // that name hid a real tree under the start directory (review of
                // #898).
                if (!std::filesystem::is_regular_file(from_config, ec) && !from_cwd.empty() &&
                    std::filesystem::is_regular_file(from_cwd, ec)) {
                    LOG_INFO("[Config] automation.behavior_tree '"
                             << config.automation.behavior_tree << "' was found relative to the start directory ("
                             << from_cwd.string() << "), not beside the config file.");
                    config.automation.behavior_tree = from_cwd.string();
                } else {
                    // A tree beside the config wins. A different file under the
                    // start directory may be the one the config meant, so say
                    // which was chosen (review of #892), when automation will
                    // load it and the two differ (review of #898).
                    if (config.automation.enabled && std::filesystem::is_regular_file(from_config, ec) &&
                        !from_cwd.empty() && std::filesystem::is_regular_file(from_cwd, ec) &&
                        !std::filesystem::equivalent(from_config, from_cwd, ec) &&
                        !same_file_contents(from_config, from_cwd)) {
                        LOG_WARN("[Config] automation.behavior_tree '"
                                 << config.automation.behavior_tree << "' exists beside the config file ("
                                 << from_config.string() << ") and relative to the start directory ("
                                 << from_cwd.string() << "); using the one beside the config file.");
                    }
                    config.automation.behavior_tree = from_config.string();
                }
            }
        }

        // Structural YAML checks above guarantee node shape; centralized
        // validation here enforces cross-field and semantic constraints.
        if (!validate_config(config, error)) {
            return false;
        }

        LOG_INFO("[Config] Loaded " << config.providers.size() << " provider(s)");

        if (!config.runtime.name.empty()) {
            LOG_INFO("[Config] Runtime name: " << config.runtime.name);
        }

        std::stringstream http_msg;
        http_msg << "[Config] HTTP: " << (config.http.enabled ? "enabled" : "disabled");
        if (config.http.enabled) {
            http_msg << " (" << (config.http.tls_cert_path.empty() ? "http" : "https") << "://" << config.http.bind
                     << ":" << config.http.port << ", auth " << (config.http.auth_enabled ? "on" : "off") << ")";
        }
        LOG_INFO(http_msg.str());

        LOG_INFO("[Config] Polling interval: " << config.polling.interval_ms << "ms");

        std::stringstream telemetry_msg;
        telemetry_msg << "[Config] Telemetry: " << (config.telemetry.enabled ? "enabled" : "disabled");
        if (config.telemetry.enabled) {
            telemetry_msg << " (" << config.telemetry.influx_url << "/" << config.telemetry.influx_bucket << ")";
        }
        LOG_INFO(telemetry_msg.str());

        LOG_INFO("[Config] Data dir: " << config.runtime.data_dir);
        LOG_INFO("[Config] Log level: " << config.logging.level);

        std::stringstream automation_msg;
        automation_msg << "[Config] Automation: " << (config.automation.enabled ? "enabled" : "disabled");
        if (config.automation.enabled) {
            automation_msg << " (BT: " << config.automation.behavior_tree
                           << ", tick rate: " << config.automation.tick_rate_hz << " Hz, "
                           << config.automation.parameters.size() << " parameters, hooks: before="
                           << config.automation.mode_transition_hooks.before_transition.size()
                           << ", after=" << config.automation.mode_transition_hooks.after_transition.size() << ")";
        }
        LOG_INFO(automation_msg.str());

        return true;
    } catch (const YAML::BadFile &) {
        error = "Cannot open config file: " + config_path;
        return false;
    } catch (const YAML::ParserException &e) {
        error = "YAML parse error: " + std::string(e.what());
        return false;
    } catch (const std::exception &e) {
        error = "Config load error: " + std::string(e.what());
        return false;
    }
}

}  // namespace runtime
}  // namespace anolis
