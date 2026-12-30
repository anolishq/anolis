// Every `default` in the runtime-config schema is the value load_config applies
// when the key is absent (#293). Clients read those defaults to explain a
// config, so a default that drifts from the runtime misleads them.

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <string>

#include "runtime/config.hpp"

namespace fs = std::filesystem;
using anolis::runtime::GatingPolicy;
using anolis::runtime::OnTerminal;
using anolis::runtime::RuntimeConfig;
using anolis::runtime::StartupOutputs;
using nlohmann::json;

namespace {

// JSON pointer of each property that declares a default -> that default.
// Properties inside if/then/else/not only constrain ones declared elsewhere.
void collect_defaults(const json &node, const std::string &where, std::map<std::string, json> &out) {
    if (node.is_array()) {
        for (std::size_t i = 0; i < node.size(); ++i) {
            collect_defaults(node[i], where + "/" + std::to_string(i), out);
        }
        return;
    }
    if (!node.is_object()) {
        return;
    }
    if (const auto properties = node.find("properties"); properties != node.end() && properties->is_object()) {
        for (const auto &[name, prop] : properties->items()) {
            if (prop.is_object() && prop.contains("default")) {
                out[where + "/properties/" + name] = prop["default"];
            }
        }
    }
    for (const auto &[key, child] : node.items()) {
        if (key != "if" && key != "then" && key != "else" && key != "not") {
            collect_defaults(child, where + "/" + key, out);
        }
    }
}

// What the runtime applies, for each schema default. A default added to the
// schema needs an entry here, and an entry here needs its default.
const std::map<std::string, std::function<json(const RuntimeConfig &)>> &applied() {
    static const std::map<std::string, std::function<json(const RuntimeConfig &)>> table = {
        {"#/$defs/runtime/properties/shutdown_timeout_ms", [](const auto &c) { return c.runtime.shutdown_timeout_ms; }},
        {"#/$defs/runtime/properties/data_dir_must_exist", [](const auto &c) { return c.runtime.data_dir_must_exist; }},
        {"#/$defs/http/properties/enabled", [](const auto &c) { return c.http.enabled; }},
        {"#/$defs/http/properties/bind", [](const auto &c) { return c.http.bind; }},
        {"#/$defs/http/properties/port", [](const auto &c) { return c.http.port; }},
        {"#/$defs/http/properties/cors_allowed_origins", [](const auto &c) { return c.http.cors_allowed_origins; }},
        {"#/$defs/http/properties/cors_allow_credentials", [](const auto &c) { return c.http.cors_allow_credentials; }},
        {"#/$defs/http/properties/thread_pool_size", [](const auto &c) { return c.http.thread_pool_size; }},
        {"#/$defs/http/properties/auth_enabled", [](const auto &c) { return c.http.auth_enabled; }},
        {"#/$defs/http/properties/auth_exempt_loopback", [](const auto &c) { return c.http.auth_exempt_loopback; }},
        {"#/$defs/http/properties/allow_insecure_bind", [](const auto &c) { return c.http.allow_insecure_bind; }},
        {"#/$defs/provider/properties/timeout_ms", [](const auto &c) { return c.providers.at(0).timeout_ms; }},
        {"#/$defs/provider/properties/hello_timeout_ms",
         [](const auto &c) { return c.providers.at(0).hello_timeout_ms; }},
        {"#/$defs/provider/properties/ready_timeout_ms",
         [](const auto &c) { return c.providers.at(0).ready_timeout_ms; }},
        {"#/$defs/controller_loss/properties/executor_failures",
         [](const auto &c) { return c.providers.at(0).executor_failures; }},
        {"#/$defs/controller_loss/properties/policy",
         [](const auto &c) { return c.providers.at(0).controller_loss_policy; }},
        {"#/$defs/restart_policy/properties/enabled",
         [](const auto &c) { return c.providers.at(0).restart_policy.enabled; }},
        {"#/$defs/restart_policy/properties/max_attempts",
         [](const auto &c) { return c.providers.at(0).restart_policy.max_attempts; }},
        {"#/$defs/restart_policy/properties/backoff_ms",
         [](const auto &c) { return c.providers.at(0).restart_policy.backoff_ms; }},
        {"#/$defs/restart_policy/properties/success_reset_ms",
         [](const auto &c) { return c.providers.at(0).restart_policy.success_reset_ms; }},
        {"#/$defs/polling/properties/interval_ms", [](const auto &c) { return c.polling.interval_ms; }},
        {"#/$defs/health/properties/staleness/properties/warn_after_ms",
         [](const auto &c) { return c.health.staleness.warn_after_ms; }},
        {"#/$defs/health/properties/staleness/properties/stale_after_ms",
         [](const auto &c) { return c.health.staleness.stale_after_ms; }},
        {"#/$defs/telemetry/properties/enabled", [](const auto &c) { return c.telemetry.enabled; }},
        {"#/$defs/telemetry/properties/health_interval_ms",
         [](const auto &c) { return c.telemetry.health_interval_ms; }},
        {"#/$defs/influxdb/properties/url", [](const auto &c) { return c.telemetry.influx_url; }},
        {"#/$defs/influxdb/properties/org", [](const auto &c) { return c.telemetry.influx_org; }},
        {"#/$defs/influxdb/properties/bucket", [](const auto &c) { return c.telemetry.influx_bucket; }},
        {"#/$defs/influxdb/properties/batch_size", [](const auto &c) { return c.telemetry.batch_size; }},
        {"#/$defs/influxdb/properties/flush_interval_ms", [](const auto &c) { return c.telemetry.flush_interval_ms; }},
        {"#/$defs/influxdb/properties/max_retry_buffer_size",
         [](const auto &c) { return c.telemetry.max_retry_buffer_size; }},
        {"#/$defs/influxdb/properties/queue_size", [](const auto &c) { return c.telemetry.queue_size; }},
        {"#/$defs/logging/properties/level", [](const auto &c) { return c.logging.level; }},
        {"#/$defs/automation/properties/enabled", [](const auto &c) { return c.automation.enabled; }},
        {"#/$defs/automation/properties/tick_rate_hz", [](const auto &c) { return c.automation.tick_rate_hz; }},
        {"#/$defs/automation/properties/manual_gating_policy",
         [](const auto &c) { return c.automation.manual_gating_policy == GatingPolicy::BLOCK ? "BLOCK" : "OVERRIDE"; }},
        {"#/$defs/automation/properties/on_terminal",
         [](const auto &c) { return c.automation.on_terminal == OnTerminal::REPEAT ? "repeat" : "stop"; }},
        {"#/$defs/automation/properties/max_consecutive_call_failures",
         [](const auto &c) { return c.automation.max_consecutive_call_failures; }},
        {"#/$defs/mode_transition_hook/properties/fail_on_error",
         [](const auto &c) { return c.automation.mode_transition_hooks.before_transition.at(0).fail_on_error; }},
        {"#/$defs/safety/properties/on_startup",
         [](const auto &c) { return c.safety.on_startup == StartupOutputs::SafeState ? "safe_state" : "leave"; }},
        {"#/$defs/safety/properties/stop_chain/properties/status/properties/active",
         [](const auto &c) { return c.safety.stop_chain.status.value().active; }},
        {"#/$defs/safe_state/properties/zero_is_safe", [](const auto &c) { return c.safety.safe_state.zero_is_safe; }},
    };
    return table;
}

}  // namespace

TEST(ConfigSchemaDefaults, EachSchemaDefaultIsWhatTheLoaderApplies) {
    std::ifstream schema_file(fs::path(ANOLIS_SOURCE_DIR) / "schemas/runtime/runtime-config.schema.json");
    ASSERT_TRUE(schema_file.is_open());
    const json schema = json::parse(schema_file);

    std::map<std::string, json> defaults;
    collect_defaults(schema, "#", defaults);
    ASSERT_FALSE(defaults.empty());

    std::set<std::string> in_schema;
    std::set<std::string> in_table;
    for (const auto &[pointer, value] : defaults) {
        in_schema.insert(pointer);
    }
    for (const auto &[pointer, read] : applied()) {
        in_table.insert(pointer);
    }
    EXPECT_EQ(in_schema, in_table) << "a schema default with no entry in applied(), or an entry with no default";

    // Only what the nested defaults need to exist: a provider with a restart
    // policy, a hook, a stop chain status and a safe state, each left to its
    // defaults.
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path dir = fs::temp_directory_path() / ("anolis_schema_defaults-" + std::to_string(nonce));
    fs::create_directories(dir);
    const fs::path config_path = dir / "runtime.yaml";
    {
        std::ofstream out(config_path);
        out << R"(
providers:
  - id: p0
    command: /path/to/provider
    restart_policy: {}
automation:
  mode_transition_hooks:
    before_transition:
      - calls:
          - device_handle: p0/d0
            function_name: f
safety:
  safe_state: {}
  stop_chain:
    status:
      signal: p0/d0/s
)";
    }
    RuntimeConfig config;
    std::string error;
    const bool loaded = anolis::runtime::load_config(config_path.string(), config, error);
    fs::remove_all(dir);
    ASSERT_TRUE(loaded) << error;

    for (const auto &[pointer, read] : applied()) {
        const auto it = defaults.find(pointer);
        if (it != defaults.end()) {
            EXPECT_EQ(read(config), it->second) << pointer;
        }
    }
}
