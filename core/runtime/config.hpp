#pragma once

/**
 * @file config.hpp
 * @brief Runtime configuration types and YAML load/validation entry points.
 */

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../provider/provider_config.hpp"
#include "control/safety_config.hpp"
#include "http/http_config.hpp"
#include "values/parameter_types.hpp"

namespace anolis {
namespace runtime {

/**
 * @brief Policy for manual calls while automation owns the runtime.
 */
enum class GatingPolicy { BLOCK, OVERRIDE };

// What the tick loop does once the tree's root returns SUCCESS or FAILURE
// (#596). REPEAT re-ticks it, as a control-loop tree needs; STOP ends the run.
enum class OnTerminal { REPEAT, STOP };

/**
 * @brief One `polling.min_rates` entry: the slowest rate a project accepts for
 *        a signal (#981).
 */
struct MinRateConfig {
    std::string device_handle;  // provider_id/device_id
    std::string signal_id;
    double min_hz = 0.0;
};

/** @brief Polling scheduler settings for background state refresh. */
struct PollingConfig {
    int interval_ms = 500;  // Default 500ms
    std::vector<MinRateConfig> min_rates;
};

/** @brief Runtime logging settings. */
struct LoggingConfig {
    std::string level = "info";  // debug, info, warn, error
};

/**
 * @brief Device-health liveness staleness thresholds (#220).
 *
 * Both default to 0 = "derive from the poll cadence and device count"
 * (health::resolve_staleness_bounds). A positive value is an absolute ms
 * override for buses the cadence heuristic does not fit.
 */
struct HealthStalenessConfig {
    int warn_after_ms = 0;   // 0 => derive
    int stale_after_ms = 0;  // 0 => derive
};

/** @brief Device/provider health surface policy. */
struct HealthConfig {
    HealthStalenessConfig staleness;
    // `health.excluded_signals` (#325): per device handle (provider_id/device_id),
    // signals left out of the device health rollup. Which signals a machine uses
    // is a fact about the machine, not the provider.
    std::map<std::string, std::set<std::string>> excluded_signals;
};

/**
 * @brief Core runtime lifecycle settings from the `runtime` YAML section.
 *
 * The current runtime mode is intentionally not configurable here. Startup
 * always begins in IDLE and mode transitions happen through the control plane.
 */
struct RuntimeModeConfig {
    std::string name;                // Instance identifier (optional, for multi-runtime deployments)
    int shutdown_timeout_ms = 2000;  // Provider graceful shutdown timeout (500-30000ms)
    // Budget for the whole startup (5000-300000ms); unset, see startup_budget()
    std::optional<int> startup_timeout_ms;
    std::string data_dir;              // Runtime data directory (latch, run journal); load_config resolves a
                                       // default (anolis-data) or relative one against config_dir (#562)
    bool data_dir_must_exist = false;  // data_dir counts only with its .anolis-store marker (#1077)
};

/**
 * @brief Telemetry sink settings after YAML parsing.
 *
 * The canonical YAML shape uses nested `telemetry.influxdb.*` keys. The runtime
 * stores the resolved values in this flat struct for simpler downstream use.
 */
struct TelemetryConfig {
    bool enabled = false;  // Enable telemetry sink

    // InfluxDB settings
    std::string influx_url = "http://localhost:8086";  // InfluxDB URL
    std::string influx_org = "anolis";                 // InfluxDB organization
    std::string influx_bucket = "anolis";              // InfluxDB bucket
    std::string influx_token;                          // InfluxDB API token (from env)

    // Batching configuration
    size_t batch_size = 100;       // Flush when batch reaches this size
    int flush_interval_ms = 1000;  // Flush every N milliseconds

    // Queue settings
    size_t queue_size = 10000;            // Event queue size
    size_t max_retry_buffer_size = 1000;  // Max events to buffer on write failure

    // Health snapshot ingestion cadence (#203). Each snapshot is a live ADPP
    // GetHealth round-trip per provider (a provider may answer with a live
    // device query per device). 0 disables ingestion.
    int health_interval_ms = 15000;
};

/**
 * @brief Runtime-defined automation parameter with optional validation rules.
 */
struct ParameterConfig {
    std::string name;
    automation::ParameterType type = automation::ParameterType::DOUBLE;
    automation::ParameterValue default_value = 0.0;
    // The YAML entry had no `default`, so default_value is the type's zero.
    // Only the error message for a default that breaks a constraint reads it.
    bool default_omitted = false;

    // Constraints
    std::optional<double> min;
    std::optional<double> max;
    std::vector<std::string> allowed_values;  // For string enums

    /// allowed_values as ParameterManager takes it: an empty list is no constraint.
    std::optional<std::vector<std::string>> allowed_values_constraint() const {
        if (allowed_values.empty()) {
            return std::nullopt;
        }
        return allowed_values;
    }
};

/**
 * @brief Automation subsystem settings from the `automation` YAML section.
 *
 * `behavior_tree` is the config key; the loader refuses its old name,
 * `behavior_tree_path`.
 */
struct AutomationConfig {
    bool enabled = false;
    std::string behavior_tree;                                // Path to BT XML file
    int tick_rate_hz = 10;                                    // BT tick rate (1-1000 Hz)
    GatingPolicy manual_gating_policy = GatingPolicy::BLOCK;  // BLOCK or OVERRIDE
    OnTerminal on_terminal = OnTerminal::REPEAT;              // repeat or stop
    int max_consecutive_call_failures = 3;                    // Failed calls in a row that fault (#678)
    std::vector<ParameterConfig> parameters;                  // Runtime parameters
    ModeTransitionHooksConfig mode_transition_hooks;          // Generic mode transition hooks
};

/**
 * @brief Fully resolved runtime configuration with defaults applied.
 */
struct RuntimeConfig {
    RuntimeModeConfig runtime;  // Runtime section (IDLE mode hardcoded, not configurable)
    HttpConfig http;
    std::vector<provider::ProviderConfig> providers;
    PollingConfig polling;
    TelemetryConfig telemetry;
    LoggingConfig logging;
    AutomationConfig automation;
    SafetyConfig safety;
    HealthConfig health;
    // Canonical directory of the file load_config read; empty for a config
    // built in code. The persisted software-stop latch is keyed by it: a
    // project's variants share their config/ directory, and the latch belongs
    // to the machine, not to one variant's runtime.name (#482).
    std::string config_dir;
};

/** @brief The behaviour tree's tick period, or 0 without automation. */
inline int tick_period_ms(const RuntimeConfig &config) {
    return config.automation.enabled && config.automation.tick_rate_hz > 0 ? 1000 / config.automation.tick_rate_hz : 0;
}

/**
 * @brief The longest `Hello` and `WaitReady` may take at boot, over all
 * providers: they start one after another (#754).
 */
std::int64_t providers_startup_ms(const RuntimeConfig &config);

/**
 * @brief The budget for the whole startup (#754).
 *
 * `runtime.startup_timeout_ms` when set. Otherwise `providers_startup_ms()` and
 * 30 s for everything else, so a provider that is ready within its own timeouts
 * is not refused for being slow.
 */
std::chrono::milliseconds startup_budget(const RuntimeConfig &config);

/**
 * @brief Load, normalize, and validate runtime configuration from YAML.
 *
 * Starts from `RuntimeConfig` defaults on every call so omitted sections do not
 * retain stale values from a previous load. The loader also accepts a limited
 * set of deprecated keys and malformed-shape diagnostics are reported through
 * `error`.
 *
 * @param config_path Path to the YAML file to load
 * @param config Output configuration populated on success
 * @param error Output error string on parse or validation failure
 * @return true if the file was parsed and the resulting configuration is valid
 */
bool load_config(const std::string &config_path, RuntimeConfig &config, std::string &error);

/**
 * @brief Validate an already-populated runtime configuration.
 *
 * This checks value ranges, required sections, restart-policy consistency, and
 * cross-field constraints such as automation requiring a behavior tree path.
 *
 * @param config Configuration instance to validate
 * @param error Output error string on failure
 * @return true if the configuration is valid
 */
bool validate_config(const RuntimeConfig &config, std::string &error);

}  // namespace runtime
}  // namespace anolis
