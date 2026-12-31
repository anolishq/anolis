#include "runtime/config.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "automation/parameter_manager.hpp"

namespace fs = std::filesystem;
using namespace anolis::runtime;

class ConfigTest : public ::testing::Test {
protected:
    fs::path temp_dir;

    void SetUp() override {
        // A directory per test: ctest runs tests as parallel processes, and a
        // shared name lets one test's TearDown remove another's files.
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        temp_dir =
            fs::temp_directory_path() /
            ("anolis_config_test-" + std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()) +
             "-" + std::to_string(nonce));
        fs::create_directories(temp_dir);
    }

    void TearDown() override {
        // Clean up temporary files
        if (fs::exists(temp_dir)) {
            fs::remove_all(temp_dir);
        }
    }

    std::string create_config_file(const std::string& name, const std::string& content) {
        fs::path config_path = temp_dir / name;
        std::ofstream file(config_path);
        file << content;
        file.close();
        return config_path.string();
    }
};

TEST_F(ConfigTest, ValidMinimalConfig) {
    std::string config_content = R"(
runtime:

http:
  enabled: true
  port: 8080

providers:
  - id: test
    command: /path/to/provider

logging:
  level: info
)";

    std::string config_path = create_config_file("minimal.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    EXPECT_EQ(config.http.port, 8080);
    EXPECT_EQ(config.providers.size(), 1);
    EXPECT_EQ(config.providers[0].id, "test");
}

TEST_F(ConfigTest, RuntimeModeRejected) {
    std::string config_content = R"(
runtime:
  mode: MANUAL

http:
  enabled: false

providers:
  - id: test
    command: /path/to/provider

logging:
  level: info
)";

    std::string config_path = create_config_file("mode_rejected.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("no longer configurable"), std::string::npos);
}

TEST_F(ConfigTest, InvalidLogLevel) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test
    command: /path/to/provider

logging:
  level: INVALID_LEVEL
)";

    std::string config_path = create_config_file("invalid_log.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("log level"), std::string::npos);
}

TEST_F(ConfigTest, NestedTelemetryStructure) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test
    command: /path/to/provider

logging:
  level: info

telemetry:
  enabled: true
  influxdb:
    url: http://localhost:8086
    org: testorg
    bucket: testbucket
    token: testtoken
    batch_size: 50
    flush_interval_ms: 500
)";

    std::string config_path = create_config_file("nested_telemetry.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    EXPECT_TRUE(config.telemetry.enabled);
    EXPECT_EQ(config.telemetry.influx_url, "http://localhost:8086");
    EXPECT_EQ(config.telemetry.influx_org, "testorg");
    EXPECT_EQ(config.telemetry.influx_bucket, "testbucket");
    EXPECT_EQ(config.telemetry.batch_size, 50);
    EXPECT_EQ(config.telemetry.flush_interval_ms, 500);
}

// The flat telemetry keys were renamed under `telemetry.influxdb`
// (anolishq/.github#205). Each is refused, naming its nested key, and a value
// set under `telemetry.influxdb` as well does not let it through.
TEST_F(ConfigTest, EachFlatTelemetryKeyIsRefused) {
    const std::vector<std::pair<std::string, std::string>> flat_keys = {
        {"influx_url: http://influx.example:9999",
         "telemetry.influx_url is no longer accepted; use telemetry.influxdb.url"},
        {"influx_org: flatorg", "telemetry.influx_org is no longer accepted; use telemetry.influxdb.org"},
        {"influx_bucket: flatbucket", "telemetry.influx_bucket is no longer accepted; use telemetry.influxdb.bucket"},
        {"influx_token: flat-token", "telemetry.influx_token is no longer accepted; use telemetry.influxdb.token"},
        {"influx_token:", "telemetry.influx_token is no longer accepted; use telemetry.influxdb.token"},
        {"batch_size: 7", "telemetry.batch_size is no longer accepted; use telemetry.influxdb.batch_size"},
        {"flush_interval_ms: 333",
         "telemetry.flush_interval_ms is no longer accepted; use telemetry.influxdb.flush_interval_ms"},
    };
    for (const auto& nested : {std::string(), std::string("  influxdb:\n    url: http://nested.example:8086\n")}) {
        for (const auto& [line, expected] : flat_keys) {
            SCOPED_TRACE(line + (nested.empty() ? "" : " with telemetry.influxdb"));
            RuntimeConfig config;
            std::string error;
            const auto path = create_config_file(
                "flat_telemetry.yaml",
                "providers:\n  - id: test\n    command: /path/to/provider\ntelemetry:\n  enabled: true\n  " + line +
                    "\n" + nested);
            std::ostringstream log;
            std::streambuf* old = std::cerr.rdbuf(log.rdbuf());
            const bool loaded = load_config(path, config, error);
            std::cerr.rdbuf(old);
            EXPECT_FALSE(loaded);
            EXPECT_EQ(error, expected);
            // Refused before the unknown-key pass, so not also logged as ignored.
            EXPECT_EQ(log.str().find("will be ignored"), std::string::npos) << log.str();
        }
    }
}

namespace {

// Holds an environment variable at `value` (unset if nullopt) for one scope,
// and leaves it unset afterwards.
class ScopedEnv {
public:
    ScopedEnv(std::string name, const std::optional<std::string>& value) : name_(std::move(name)) { apply(value); }
    ~ScopedEnv() { apply(std::nullopt); }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

private:
    void apply(const std::optional<std::string>& value) const {
#ifdef _WIN32
        _putenv_s(name_.c_str(), value.value_or("").c_str());
#else
        if (value) {
            setenv(name_.c_str(), value->c_str(), 1);
        } else {
            unsetenv(name_.c_str());
        }
#endif
    }

    std::string name_;
};

// Every way YAML writes a null scalar, with the empty value first.
const std::vector<std::string> kNullValues = {"", "~", "null", "Null", "NULL", "!!null null", "!!null ~"};

// Scalars that spell null but are strings, each with the token it configures.
const std::vector<std::pair<std::string, std::string>> kNullLookingStrings = {
    {"\"null\"", "null"}, {"'null'", "null"}, {"\"~\"", "~"}, {"!!str null", "null"}};

// The key that holds the InfluxDB token, up to the value.
const std::string kInfluxTokenKey = "  influxdb:\n    token: ";

// `value` is what follows `auth_token:`; nullopt leaves the key out.
std::string http_auth_yaml(const std::optional<std::string>& value, bool auth_enabled = true) {
    std::string yaml = "providers:\n  - id: test\n    command: /path/to/provider\n";
    yaml += "http:\n  enabled: true\n  bind: 127.0.0.1\n";
    yaml += std::string("  auth_enabled: ") + (auth_enabled ? "true" : "false") + "\n";
    if (value) {
        yaml += "  auth_token: " + *value + "\n";
    }
    return yaml;
}

std::string telemetry_yaml(const std::string& token_lines) {
    return "providers:\n  - id: test\n    command: /path/to/provider\ntelemetry:\n  enabled: true\n" + token_lines;
}

}  // namespace

TEST_F(ConfigTest, NullHttpAuthTokenUsesTheEnvironmentToken) {
    const ScopedEnv env("ANOLIS_API_TOKEN", "env-token");
    for (const auto& value : kNullValues) {
        SCOPED_TRACE("auth_token: " + value);
        RuntimeConfig config;
        std::string error;
        EXPECT_TRUE(load_config(create_config_file("null_token.yaml", http_auth_yaml(value)), config, error)) << error;
        EXPECT_EQ(config.http.auth_token, "env-token");
    }
}

TEST_F(ConfigTest, NullHttpAuthTokenStaysEmptyWithAuthOff) {
    const ScopedEnv env("ANOLIS_API_TOKEN", "env-token");
    for (const auto& value : kNullValues) {
        SCOPED_TRACE("auth_token: " + value);
        RuntimeConfig config;
        std::string error;
        const auto path = create_config_file("null_token_auth_off.yaml", http_auth_yaml(value, false));
        EXPECT_TRUE(load_config(path, config, error)) << error;
        EXPECT_EQ(config.http.auth_token, "");
    }
}

TEST_F(ConfigTest, AuthWithANullTokenAndNoEnvironmentTokenIsRefused) {
    const ScopedEnv env("ANOLIS_API_TOKEN", std::nullopt);
    for (const auto& value : kNullValues) {
        SCOPED_TRACE("auth_token: " + value);
        RuntimeConfig config;
        std::string error;
        EXPECT_FALSE(load_config(create_config_file("null_token_no_env.yaml", http_auth_yaml(value)), config, error));
        EXPECT_NE(error.find("requires http.auth_token"), std::string::npos) << error;
    }
}

// The refusal above matches what an unset token gets.
TEST_F(ConfigTest, AuthWithAnUnsetTokenAndNoEnvironmentTokenIsRefused) {
    const ScopedEnv env("ANOLIS_API_TOKEN", std::nullopt);
    for (const auto& value : std::vector<std::optional<std::string>>{std::nullopt, "\"\""}) {
        SCOPED_TRACE(value.value_or("(no auth_token key)"));
        RuntimeConfig config;
        std::string error;
        EXPECT_FALSE(load_config(create_config_file("unset_token.yaml", http_auth_yaml(value)), config, error));
        EXPECT_NE(error.find("requires http.auth_token"), std::string::npos) << error;
    }
}

TEST_F(ConfigTest, QuotedNullHttpAuthTokenIsAConfiguredToken) {
    const ScopedEnv env("ANOLIS_API_TOKEN", "env-token");
    for (const auto& [value, expected] : kNullLookingStrings) {
        SCOPED_TRACE("auth_token: " + value);
        RuntimeConfig config;
        std::string error;
        EXPECT_TRUE(load_config(create_config_file("quoted_null.yaml", http_auth_yaml(value)), config, error)) << error;
        EXPECT_EQ(config.http.auth_token, expected);
    }
}

TEST_F(ConfigTest, NullInfluxTokensUseTheEnvironmentToken) {
    const ScopedEnv env("INFLUXDB_TOKEN", "env-token");
    for (const auto& value : kNullValues) {
        SCOPED_TRACE(kInfluxTokenKey + value);
        RuntimeConfig config;
        std::string error;
        const auto path = create_config_file("null_influx.yaml", telemetry_yaml(kInfluxTokenKey + value + "\n"));
        EXPECT_TRUE(load_config(path, config, error)) << error;
        EXPECT_EQ(config.telemetry.influx_token, "env-token");
    }
}

TEST_F(ConfigTest, NullInfluxTokensStayEmptyWithNoEnvironmentToken) {
    const ScopedEnv env("INFLUXDB_TOKEN", std::nullopt);
    for (const auto& value : kNullValues) {
        SCOPED_TRACE(kInfluxTokenKey + value);
        RuntimeConfig config;
        std::string error;
        const auto path = create_config_file("null_influx_no_env.yaml", telemetry_yaml(kInfluxTokenKey + value + "\n"));
        EXPECT_TRUE(load_config(path, config, error)) << error;
        EXPECT_EQ(config.telemetry.influx_token, "");
    }
}

TEST_F(ConfigTest, QuotedNullInfluxTokensAreConfiguredTokens) {
    const ScopedEnv env("INFLUXDB_TOKEN", "env-token");
    for (const auto& [value, expected] : kNullLookingStrings) {
        SCOPED_TRACE(kInfluxTokenKey + value);
        RuntimeConfig config;
        std::string error;
        const auto path = create_config_file("quoted_influx.yaml", telemetry_yaml(kInfluxTokenKey + value + "\n"));
        EXPECT_TRUE(load_config(path, config, error)) << error;
        EXPECT_EQ(config.telemetry.influx_token, expected);
    }
}

TEST_F(ConfigTest, UnknownKeysDoNotFailLoad) {
    // Unknown keys should generate warnings but not prevent loading
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test
    command: /path/to/provider

logging:
  level: info

unknown_top_level_key: some_value
another_unknown: 123
)";

    std::string config_path = create_config_file("unknown_keys.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    // Should load despite unknown keys
    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    EXPECT_EQ(config.providers.size(), 1);
}

// safety.on_startup (#362): absent means safe_state; leave is the explicit opt-out.
TEST_F(ConfigTest, SafetyOnStartupDefaultsToSafeState) {
    std::string config_path = create_config_file("on_startup_default.yaml", R"(
providers:
  - id: test
    command: /path/to/provider
)");
    RuntimeConfig config;
    std::string error;
    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    EXPECT_EQ(config.safety.on_startup, StartupOutputs::SafeState);
}

TEST_F(ConfigTest, SafetyOnStartupLeaveParses) {
    std::string config_path = create_config_file("on_startup_leave.yaml", R"(
providers:
  - id: test
    command: /path/to/provider
safety:
  on_startup: leave
)");
    RuntimeConfig config;
    std::string error;
    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    EXPECT_EQ(config.safety.on_startup, StartupOutputs::Leave);
}

TEST_F(ConfigTest, SafetyOnStartupRejectsUnknownValue) {
    std::string config_path = create_config_file("on_startup_bad.yaml", R"(
providers:
  - id: test
    command: /path/to/provider
safety:
  on_startup: zero
)");
    RuntimeConfig config;
    std::string error;
    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_NE(error.find("safety.on_startup"), std::string::npos) << error;
}

TEST_F(ConfigTest, MissingProvidersSection) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

logging:
  level: info
)";

    std::string config_path = create_config_file("no_providers.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    // Should load but validation might fail
    bool loaded = load_config(config_path, config, error);
    if (!loaded) {
        // If load fails, it should mention providers
        EXPECT_NE(error.find("provider"), std::string::npos);
    } else {
        // If load succeeds, providers should be empty
        EXPECT_TRUE(config.providers.empty());
    }
}

TEST_F(ConfigTest, HTTPBindAddressConfiguration) {
    std::string config_content = R"(
runtime:

http:
  enabled: true
  bind: 0.0.0.0
  port: 9090
  # A non-loopback bind requires auth or an explicit insecure override; this
  # test only exercises bind-address parsing.
  allow_insecure_bind: true

providers:
  - id: test
    command: /path/to/provider

logging:
  level: info
)";

    std::string config_path = create_config_file("http_bind.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    EXPECT_EQ(config.http.bind, "0.0.0.0");
    EXPECT_EQ(config.http.port, 9090);
}

TEST_F(ConfigTest, AutomationConfiguration) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test
    command: /path/to/provider

logging:
  level: info

automation:
  enabled: true
  behavior_tree: /path/to/tree.xml
  tick_rate_hz: 20
  manual_gating_policy: BLOCK
  parameters:
    - name: test_param
      type: double
      default: 10.5
      min: 0.0
      max: 100.0
)";

    std::string config_path = create_config_file("automation.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    EXPECT_TRUE(config.automation.enabled);
    // On Windows "/path/to/tree.xml" has no drive, so it is resolved onto the
    // config file's drive (#804); compare the part every platform keeps.
    EXPECT_TRUE(fs::path(config.automation.behavior_tree).has_root_directory()) << config.automation.behavior_tree;
    EXPECT_EQ(fs::path(config.automation.behavior_tree).relative_path().generic_string(), "path/to/tree.xml");
    EXPECT_EQ(config.automation.tick_rate_hz, 20);
    EXPECT_EQ(config.automation.parameters.size(), 1);
    EXPECT_EQ(config.automation.parameters[0].name, "test_param");
}

TEST_F(ConfigTest, AutomationBehaviorTreePathIsRefused) {
    // Alone, and beside the key it was renamed to, which used to win silently.
    for (const auto& beside : {std::string(), std::string("  behavior_tree: /path/to/other.xml\n")}) {
        SCOPED_TRACE(beside.empty() ? "alone" : "with automation.behavior_tree");
        RuntimeConfig config;
        std::string error;
        const auto path = create_config_file(
            "automation_old_key.yaml",
            "providers:\n  - id: test\n    command: /path/to/provider\nautomation:\n  enabled: true\n"
            "  behavior_tree_path: /path/to/tree.xml\n" +
                beside);
        std::ostringstream log;
        std::streambuf* old = std::cerr.rdbuf(log.rdbuf());
        const bool loaded = load_config(path, config, error);
        std::cerr.rdbuf(old);
        EXPECT_FALSE(loaded);
        EXPECT_EQ(error, "automation.behavior_tree_path is no longer accepted; use automation.behavior_tree");
        // Refused before the unknown-key pass, so not also logged as ignored.
        EXPECT_EQ(log.str().find("will be ignored"), std::string::npos) << log.str();
    }
}

TEST_F(ConfigTest, AutomationModeTransitionHooksConfiguration) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: bread0
    command: /path/to/provider

logging:
  level: info

automation:
  enabled: true
  behavior_tree: /path/to/tree.xml
  mode_transition_hooks:
    before_transition:
      - from: AUTO
        to: MANUAL
        fail_on_error: true
        calls:
          - device_handle: bread0/dcmt0
            function_name: set_open_loop
            args:
              motor1_pwm: 35
              motor2_pwm: 0
              brake: false
    after_transition:
      - from: MANUAL
        to: IDLE
        fail_on_error: false
        calls:
          - device_handle: bread0/dcmt0
            function_id: 1
)";

    std::string config_path = create_config_file("automation_hooks.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    ASSERT_EQ(config.automation.mode_transition_hooks.before_transition.size(), 1);
    ASSERT_EQ(config.automation.mode_transition_hooks.after_transition.size(), 1);

    const auto& before = config.automation.mode_transition_hooks.before_transition[0];
    EXPECT_EQ(before.from, "AUTO");
    EXPECT_EQ(before.to, "MANUAL");
    ASSERT_EQ(before.calls.size(), 1);
    EXPECT_EQ(before.calls[0].device_handle, "bread0/dcmt0");
    EXPECT_EQ(before.calls[0].function_name, "set_open_loop");
    ASSERT_EQ(before.calls[0].args.size(), 3u);
    EXPECT_TRUE(std::holds_alternative<int64_t>(before.calls[0].args.at("motor1_pwm")));
    EXPECT_TRUE(std::holds_alternative<bool>(before.calls[0].args.at("brake")));
}

// A quoted hook argument is a string whatever its text, so a function whose
// argument is declared string can be called with "1" or "true"; a plain
// scalar keeps the type its text gives it (#637).
TEST_F(ConfigTest, AQuotedHookArgumentIsAString) {
    std::string config_content = R"(
http:
  enabled: false

providers:
  - id: sim0
    command: /path/to/provider

automation:
  enabled: true
  behavior_tree: /path/to/tree.xml
  mode_transition_hooks:
    before_transition:
      - from: AUTO
        to: MANUAL
        calls:
          - device_handle: sim0/chaos_control
            function_name: inject_call_failure
            args:
              double_quoted: "1"
              single_quoted: '1'
              quoted_bool: "true"
              quoted_float: "1.5"
              tagged: !!str 7
              plain_int: 1
              plain_bool: true
              plain_float: 1.5
)";

    std::string config_path = create_config_file("quoted_hook_args.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    const auto& args = config.automation.mode_transition_hooks.before_transition.at(0).calls.at(0).args;
    EXPECT_EQ(std::get<std::string>(args.at("double_quoted")), "1");
    EXPECT_EQ(std::get<std::string>(args.at("single_quoted")), "1");
    EXPECT_EQ(std::get<std::string>(args.at("quoted_bool")), "true");
    EXPECT_EQ(std::get<std::string>(args.at("quoted_float")), "1.5");
    EXPECT_EQ(std::get<std::string>(args.at("tagged")), "7");
    EXPECT_EQ(std::get<int64_t>(args.at("plain_int")), 1);
    EXPECT_EQ(std::get<bool>(args.at("plain_bool")), true);
    EXPECT_EQ(std::get<double>(args.at("plain_float")), 1.5);
}

TEST_F(ConfigTest, AutomationModeTransitionHooksRejectInvalidModeName) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test
    command: /path/to/provider

logging:
  level: info

automation:
  enabled: true
  behavior_tree: /path/to/tree.xml
  mode_transition_hooks:
    before_transition:
      - from: AUTOISH
        to: MANUAL
        calls:
          - device_handle: bread0/dcmt0
            function_name: set_open_loop
)";

    std::string config_path = create_config_file("automation_hooks_bad_mode.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_NE(error.find("from must be one of"), std::string::npos) << "Error: " << error;
}

TEST_F(ConfigTest, ValidLogLevels) {
    const std::vector<std::string> valid_levels = {"debug", "info", "warn", "error"};

    for (const auto& level : valid_levels) {
        std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test
    command: /path/to/provider

logging:
  level: )" + level + R"(
)";

        std::string config_path = create_config_file("log_" + level + ".yaml", config_content);
        RuntimeConfig config;
        std::string error;

        EXPECT_TRUE(load_config(config_path, config, error)) << "Level: " << level << ", Error: " << error;
    }
}

TEST_F(ConfigTest, FileNotFound) {
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config("/nonexistent/path/config.yaml", config, error));
    EXPECT_FALSE(error.empty());
}

// ===== CORS Configuration Tests =====

TEST_F(ConfigTest, CorsWildcardWithCredentialsRejected) {
    std::string config_content = R"(
runtime:

http:
  enabled: true
  port: 8080
  cors_allowed_origins: ["*"]
  cors_allow_credentials: true

providers:
  - id: test
    command: /path/to/provider

logging:
  level: info
)";

    std::string config_path = create_config_file("cors_wildcard_credentials.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    // load_config calls validate_config internally
    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_NE(error.find("wildcard"), std::string::npos) << "Error: " << error;
    EXPECT_NE(error.find("credentials"), std::string::npos) << "Error: " << error;
}

TEST_F(ConfigTest, CorsWildcardWithoutCredentialsAllowed) {
    std::string config_content = R"(
runtime:

http:
  enabled: true
  port: 8080
  cors_allowed_origins: ["*"]
  cors_allow_credentials: false

providers:
  - id: test
    command: /path/to/provider

logging:
  level: info
)";

    std::string config_path = create_config_file("cors_wildcard_no_credentials.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    EXPECT_EQ(config.http.cors_allowed_origins.size(), 1);
    EXPECT_EQ(config.http.cors_allowed_origins[0], "*");
    EXPECT_FALSE(config.http.cors_allow_credentials);
}

// #540: no origin is allowed unless the config names it; "*" is an opt-in.
TEST_F(ConfigTest, CorsAllowedOriginsDefaultsToNone) {
    EXPECT_TRUE(HttpConfig{}.cors_allowed_origins.empty());

    for (const std::string& origins_line : {std::string(), std::string("  cors_allowed_origins: []\n")}) {
        SCOPED_TRACE(origins_line.empty() ? "key omitted" : "empty list");
        const std::string config_content = "runtime:\n\nhttp:\n  enabled: true\n  port: 8080\n" + origins_line +
                                           "\nproviders:\n  - id: test\n    command: /path/to/provider\n";
        const std::string config_path = create_config_file("cors_default.yaml", config_content);
        RuntimeConfig config;
        std::string error;
        ASSERT_TRUE(load_config(config_path, config, error)) << error;
        EXPECT_TRUE(config.http.cors_allowed_origins.empty());
    }
}

TEST_F(ConfigTest, CorsSpecificOriginWithCredentialsAllowed) {
    std::string config_content = R"(
runtime:

http:
  enabled: true
  port: 8080
  cors_allowed_origins: ["https://example.com", "https://app.example.com"]
  cors_allow_credentials: true

providers:
  - id: test
    command: /path/to/provider

logging:
  level: info
)";

    std::string config_path = create_config_file("cors_specific_credentials.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    EXPECT_EQ(config.http.cors_allowed_origins.size(), 2);
    EXPECT_TRUE(config.http.cors_allow_credentials);
}

// ===== Restart Policy Tests =====

TEST_F(ConfigTest, RestartPolicyEnabled) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test_provider
    command: /path/to/provider
    restart_policy:
      enabled: true
      max_attempts: 3
      backoff_ms: [100, 1000, 5000]
      timeout_ms: 30000
      success_reset_ms: 1200

logging:
  level: info
)";

    std::string config_path = create_config_file("restart_policy_enabled.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    ASSERT_EQ(config.providers.size(), 1);

    const auto& rp = config.providers[0].restart_policy;
    EXPECT_TRUE(rp.enabled);
    EXPECT_EQ(rp.max_attempts, 3);
    ASSERT_EQ(rp.backoff_ms.size(), 3);
    EXPECT_EQ(rp.backoff_ms[0], 100);
    EXPECT_EQ(rp.backoff_ms[1], 1000);
    EXPECT_EQ(rp.backoff_ms[2], 5000);
    EXPECT_EQ(rp.timeout_ms, 30000);
    EXPECT_EQ(rp.success_reset_ms, 1200);
}

TEST_F(ConfigTest, RestartPolicyDefaults) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test_provider
    command: /path/to/provider

logging:
  level: info
)";

    std::string config_path = create_config_file("restart_policy_defaults.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    ASSERT_EQ(config.providers.size(), 1);

    const auto& rp = config.providers[0].restart_policy;
    EXPECT_FALSE(rp.enabled);  // Default disabled
    EXPECT_EQ(rp.max_attempts, 3);
    ASSERT_EQ(rp.backoff_ms.size(), 3);
    EXPECT_FALSE(rp.timeout_ms.has_value());
    // hello_timeout_ms + ready_timeout_ms with their defaults (#556)
    EXPECT_EQ(anolis::provider::restart_timeout_ms(config.providers[0]), 5000 + 60000);
    EXPECT_EQ(rp.success_reset_ms, 1000);
}

TEST_F(ConfigTest, RestartPolicyBackoffMismatch) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test_provider
    command: /path/to/provider
    restart_policy:
      enabled: true
      max_attempts: 3
      backoff_ms: [100, 1000]
      timeout_ms: 30000

logging:
  level: info
)";

    std::string config_path = create_config_file("restart_policy_mismatch.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("backoff_ms array length"), std::string::npos);
    EXPECT_NE(error.find("must match max_attempts"), std::string::npos);
}

TEST_F(ConfigTest, RestartPolicyNegativeBackoff) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test_provider
    command: /path/to/provider
    restart_policy:
      enabled: true
      max_attempts: 2
      backoff_ms: [100, -500]
      timeout_ms: 30000

logging:
  level: info
)";

    std::string config_path = create_config_file("restart_policy_negative.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("backoff_ms"), std::string::npos);
    EXPECT_NE(error.find("must be >= 0"), std::string::npos);
}

TEST_F(ConfigTest, TelemetryNegativeHealthIntervalRejected) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test_provider
    command: /path/to/provider

telemetry:
  enabled: true
  health_interval_ms: -1

logging:
  level: info
)";

    std::string config_path = create_config_file("telemetry_negative_health_interval.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_NE(error.find("health_interval_ms"), std::string::npos);
    EXPECT_NE(error.find("must be >= 0"), std::string::npos);
}

// The runtime started on these and crashed at the first telemetry write (#1123).
// The error must not repeat the URL, which can hold a password (#96).
TEST_F(ConfigTest, TelemetryUrlThatCannotBeUsedIsRefused) {
    const auto yaml = [](const std::string& enabled, const std::string& url) {
        return "providers:\n  - id: test\n    command: /path/to/provider\ntelemetry:\n  enabled: " + enabled +
               "\n  influxdb:\n    url: \"" + url + "\"\n";
    };
    for (const std::string url :
         {"http://influx.example:notaport", "http://influx.example:99999", "http://admin:hunter2@influx.example:8086",
          "http://admin@influx.example:8086", "http://admin:12/hunter2@influx.example", "ftp://influx.example:8086",
          "HTTP://influx.example:8086", "http://", "http://:8086", ""}) {
        SCOPED_TRACE(url);
        RuntimeConfig config;
        std::string error;
        EXPECT_FALSE(load_config(create_config_file("bad_url.yaml", yaml("true", url)), config, error));
        EXPECT_NE(error.find("telemetry.influxdb.url"), std::string::npos) << error;
        EXPECT_EQ(error.find("hunter2"), std::string::npos) << error;
        EXPECT_EQ(error.find("influx.example"), std::string::npos) << error;

        // Nothing uses the URL while telemetry is off.
        error.clear();
        EXPECT_TRUE(load_config(create_config_file("bad_url_off.yaml", yaml("false", url)), config, error)) << error;
    }
    for (const std::string url : {"http://localhost:8086", "https://influx.example", "http://[::1]:8086",
                                  "http://influx.example:8086/", "influx.example:8086"}) {
        SCOPED_TRACE(url);
        RuntimeConfig config;
        std::string error;
        EXPECT_TRUE(load_config(create_config_file("good_url.yaml", yaml("true", url)), config, error)) << error;
        EXPECT_EQ(config.telemetry.influx_url, url);
    }
}

TEST_F(ConfigTest, TelemetryHealthIntervalDefaultAndOverride) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test_provider
    command: /path/to/provider

telemetry:
  enabled: false
  health_interval_ms: 30000

logging:
  level: info
)";

    std::string config_path = create_config_file("telemetry_health_interval.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    ASSERT_TRUE(load_config(config_path, config, error)) << error;
    EXPECT_EQ(config.telemetry.health_interval_ms, 30000);

    RuntimeConfig defaults;
    EXPECT_EQ(defaults.telemetry.health_interval_ms, 15000);
}

TEST_F(ConfigTest, RestartPolicyInvalidMaxAttempts) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test_provider
    command: /path/to/provider
    restart_policy:
      enabled: true
      max_attempts: 0
      backoff_ms: []
      timeout_ms: 30000

logging:
  level: info
)";

    std::string config_path = create_config_file("restart_policy_invalid_attempts.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("max_attempts must be >= 1"), std::string::npos);
}

TEST_F(ConfigTest, ProvidersSectionMustBeSequence) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  id: test_provider
  command: /path/to/provider

logging:
  level: info
)";

    std::string config_path = create_config_file("providers_not_sequence.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_EQ(error, "'providers' must be a sequence");
}

TEST_F(ConfigTest, ProviderArgsMustBeSequence) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test_provider
    command: /path/to/provider
    args: --bad

logging:
  level: info
)";

    std::string config_path = create_config_file("provider_args_not_sequence.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_EQ(error, "'providers[0].args' must be a sequence");
}

TEST_F(ConfigTest, RestartPolicyMustBeMap) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test_provider
    command: /path/to/provider
    restart_policy: true

logging:
  level: info
)";

    std::string config_path = create_config_file("restart_policy_not_map.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_EQ(error, "'providers[0].restart_policy' must be a map");
}

TEST_F(ConfigTest, RestartPolicyBackoffMustBeSequence) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test_provider
    command: /path/to/provider
    restart_policy:
      enabled: true
      max_attempts: 1
      backoff_ms: 100
      timeout_ms: 30000

logging:
  level: info
)";

    std::string config_path = create_config_file("restart_policy_backoff_not_sequence.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_EQ(error, "'providers[0].restart_policy.backoff_ms' must be a sequence");
}

TEST_F(ConfigTest, TelemetryInfluxdbMustBeMap) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test_provider
    command: /path/to/provider

logging:
  level: info

telemetry:
  enabled: true
  influxdb: http://localhost:8086
)";

    std::string config_path = create_config_file("telemetry_influxdb_not_map.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_EQ(error, "'telemetry.influxdb' must be a map");
}

TEST_F(ConfigTest, AutomationParametersMustBeSequence) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test_provider
    command: /path/to/provider

logging:
  level: info

automation:
  enabled: true
  behavior_tree: /path/to/tree.xml
  parameters: bad
)";

    std::string config_path = create_config_file("automation_parameters_not_sequence.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_EQ(error, "'automation.parameters' must be a sequence");
}

TEST_F(ConfigTest, AutomationAllowedValuesMustBeSequence) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test_provider
    command: /path/to/provider

logging:
  level: info

automation:
  enabled: true
  behavior_tree: /path/to/tree.xml
  parameters:
    - name: mode
      type: string
      default: "normal"
      allowed_values: normal
)";

    std::string config_path = create_config_file("automation_allowed_values_not_sequence.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_EQ(error, "'automation.parameters[0].allowed_values' must be a sequence");
}

namespace {

std::string automation_parameters_config(const std::string& parameters) {
    return R"(
http:
  enabled: false

providers:
  - id: test_provider
    command: /path/to/provider

automation:
  enabled: true
  behavior_tree: /path/to/tree.xml
  parameters:
)" + parameters;
}

}  // namespace

// #567: a parameter the runtime would refuse to define at startup is refused
// here, so --check-config cannot pass a config that does not start as written.
TEST_F(ConfigTest, AutomationParameterDefaultMustSatisfyItsConstraints) {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"    - { name: setpoint, type: double, default: 150.0, min: 0.0, max: 100.0 }\n",
         "Parameter 'setpoint' default value invalid: Value 150 exceeds maximum 100"},
        {"    - { name: floor, type: int64, default: -1, min: 0 }\n",
         "Parameter 'floor' default value invalid: Value -1 is below minimum 0"},
        // Values print as written: shortest round-trip, so close values stay apart.
        {"    - { name: tiny, type: double, default: 1.0e-9, min: 1.0e-8 }\n",
         "Parameter 'tiny' default value invalid: Value 1e-09 is below minimum 1e-08"},
        // 2^53 + 1 has no double; an int64 prints as the integer it is.
        {"    - { name: big, type: int64, default: 9007199254740993, max: 0 }\n",
         "Parameter 'big' default value invalid: Value 9007199254740993 exceeds maximum 0"},
        // #755: an int64 is compared with its bounds exactly, not as a double,
        // above 2^53 too.
        {"    - { name: big_max, type: int64, default: 9007199254740993, max: 9007199254740992 }\n",
         "Parameter 'big_max' default value invalid: Value 9007199254740993 exceeds maximum 9007199254740992"},
        // #755: NaN is no default and no bound.
        {"    - { name: nan_default, type: double, default: .nan, min: 0.0, max: 10.0 }\n",
         "Parameter 'nan_default' default value is NaN"},
        {"    - { name: nan_min, type: double, default: 1.0, min: .nan }\n", "Parameter 'nan_min' min is NaN"},
        {"    - { name: nan_max, type: double, default: 1.0, max: .nan }\n", "Parameter 'nan_max' max is NaN"},
        // #755: an int64 bound a double cannot hold is refused, not rounded.
        {"    - { name: odd_max, type: int64, default: 0, max: 9007199254740993 }\n",
         "Parameter 'odd_max' max 9007199254740993 cannot be held exactly as a bound"},
        {"    - { name: inverted, type: double, default: 5.0, min: 10.0, max: 0.0 }\n",
         "Parameter 'inverted' has invalid constraints: min > max"},
        {"    - { name: mode_sel, type: string, default: turbo, allowed_values: [eco, normal] }\n",
         "Parameter 'mode_sel' default value invalid: Value 'turbo' not in allowed values: [eco, normal]"},
        // An omitted default is the type's zero, and is held to the same rules.
        {"    - { name: period_s, type: int64, min: 1, max: 60 }\n",
         "Parameter 'period_s' default value invalid: Value 0 is below minimum 1 "
         "(no default given, so the default is the type's zero)"},
        {"    - { name: mode_sel, type: string, allowed_values: [eco, normal] }\n",
         "Parameter 'mode_sel' default value invalid: Value '' not in allowed values: [eco, normal] "
         "(no default given, so the default is the type's zero)"},
        // A fault in the constraints themselves says nothing about the default.
        {"    - { name: flag, type: bool, min: 0 }\n", "Parameter 'flag' min/max constraints require numeric type"},
        {"    - { name: dup, type: int64, default: 1 }\n    - { name: other, type: bool, default: true }\n"
         "    - { name: dup, type: int64, default: 2 }\n",
         "automation.parameters[2] names 'dup', already defined at automation.parameters[0]"},
    };
    for (size_t i = 0; i < cases.size(); ++i) {
        SCOPED_TRACE(cases[i].first);
        const auto path = create_config_file("parameter_bad_" + std::to_string(i) + ".yaml",
                                             automation_parameters_config(cases[i].first));
        RuntimeConfig config;
        std::string error;
        EXPECT_FALSE(load_config(path, config, error));
        EXPECT_EQ(error, cases[i].second);
    }
}

TEST_F(ConfigTest, AutomationParameterDefaultsOnTheirBoundsAreAccepted) {
    const auto path = create_config_file("parameter_bounds.yaml", automation_parameters_config(R"(
    - { name: at_max, type: double, default: 100.0, min: 0.0, max: 100.0 }
    - { name: at_min, type: int64, default: 1, min: 1, max: 5 }
    - { name: zero_in_range, type: int64, min: 0, max: 5 }
    - { name: allowed, type: string, default: eco, allowed_values: [eco, normal] }
    - { name: empty_allowed, type: string, allowed_values: ["", eco] }
    - { name: flag, type: bool }
)"));
    RuntimeConfig config;
    std::string error;
    ASSERT_TRUE(load_config(path, config, error)) << error;
    EXPECT_EQ(config.automation.parameters.size(), 6u);
}

// #567: config validation and ParameterManager::define apply one set of
// rules, so every definition gets the same verdict from both.
TEST(ParameterDefinitionRules, ConfigValidationAndDefineAgree) {
    using anolis::automation::ParameterType;
    using anolis::automation::ParameterValue;
    const auto param = [](ParameterType type, ParameterValue default_value, std::optional<double> min,
                          std::optional<double> max, std::vector<std::string> allowed, std::string name = "p") {
        ParameterConfig p;
        p.name = std::move(name);
        p.type = type;
        p.default_value = std::move(default_value);
        p.min = min;
        p.max = max;
        p.allowed_values = std::move(allowed);
        return p;
    };
    struct Case {
        const char* what;
        ParameterConfig param;
        bool valid;
    };
    const std::vector<Case> cases = {
        {"double inside its range", param(ParameterType::DOUBLE, 5.0, 0.0, 10.0, {}), true},
        {"double on its max", param(ParameterType::DOUBLE, 10.0, 0.0, 10.0, {}), true},
        {"double above its max", param(ParameterType::DOUBLE, 10.5, 0.0, 10.0, {}), false},
        {"int64 below its min", param(ParameterType::INT64, int64_t{0}, 1.0, std::nullopt, {}), false},
        {"string in allowed_values", param(ParameterType::STRING, std::string("a"), std::nullopt, std::nullopt, {"a"}),
         true},
        {"string not in allowed_values",
         param(ParameterType::STRING, std::string("c"), std::nullopt, std::nullopt, {"a", "b"}), false},
        {"bool", param(ParameterType::BOOL, true, std::nullopt, std::nullopt, {}), true},
        {"min/max on a bool", param(ParameterType::BOOL, true, 0.0, 1.0, {}), false},
        {"allowed_values on a double", param(ParameterType::DOUBLE, 1.0, std::nullopt, std::nullopt, {"1"}), false},
        {"min above max", param(ParameterType::DOUBLE, 5.0, 10.0, 0.0, {}), false},
        {"default of another type", param(ParameterType::DOUBLE, int64_t{5}, std::nullopt, std::nullopt, {}), false},
        {"empty name", param(ParameterType::DOUBLE, 1.0, std::nullopt, std::nullopt, {}, ""), false},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.what);
        RuntimeConfig config;
        anolis::provider::ProviderConfig provider;
        provider.id = "test0";
        provider.command = "./provider-test";
        config.providers.push_back(provider);
        config.automation.enabled = true;
        config.automation.behavior_tree = "./tree.xml";
        config.automation.parameters = {c.param};
        std::string error;
        EXPECT_EQ(validate_config(config, error), c.valid) << error;

        anolis::automation::ParameterManager manager;
        EXPECT_EQ(manager.define(c.param.name, c.param.type, c.param.default_value, c.param.min, c.param.max,
                                 c.param.allowed_values_constraint()),
                  c.valid);
    }
}
// Sprint 2.1.3: Negative configuration tests for idempotency and strict validation

TEST_F(ConfigTest, InvalidRuntimeMode) {
    std::string config_content = R"(
runtime:
  mode: MANUAL

http:
  enabled: false

providers:
  - id: test
    command: /path/to/provider

logging:
  level: info
)";

    std::string config_path = create_config_file("invalid_mode.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("no longer configurable"), std::string::npos);
}

TEST_F(ConfigTest, InvalidRuntimeModeCaseSensitive) {
    std::string config_content = R"(
runtime:
  mode: manual

http:
  enabled: false

providers:
  - id: test
    command: /path/to/provider

logging:
  level: info
)";

    std::string config_path = create_config_file("invalid_mode_lowercase.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("no longer configurable"), std::string::npos);
}
TEST_F(ConfigTest, DuplicateProviderIDs) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: duplicate_id
    command: /path/to/provider1
  - id: duplicate_id
    command: /path/to/provider2

logging:
  level: info
)";

    std::string config_path = create_config_file("duplicate_provider_ids.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("Duplicate provider ID"), std::string::npos);
}
TEST_F(ConfigTest, IdempotentParsing) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: provider1
    command: /path/to/provider1
  - id: provider2
    command: /path/to/provider2

automation:
  enabled: true
  behavior_tree: test.xml
  parameters:
    - name: param1
      type: double
      default: 1.0
    - name: param2
      type: int64
      default: 100

logging:
  level: info
)";

    std::string config_path = create_config_file("idempotent.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    // First load
    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    EXPECT_EQ(config.providers.size(), 2);
    EXPECT_EQ(config.automation.parameters.size(), 2);

    // Second load should replace, not accumulate
    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    EXPECT_EQ(config.providers.size(), 2) << "Providers should be replaced, not accumulated";
    EXPECT_EQ(config.automation.parameters.size(), 2) << "Parameters should be replaced, not accumulated";

    // Third load with different content
    std::string config_content2 = R"(
runtime:

http:
  enabled: false

providers:
  - id: provider_new
    command: /path/to/new_provider

automation:
  enabled: true
  behavior_tree: test.xml
  parameters:
    - name: param_new
      type: string
      default: "test"

logging:
  level: info
)";

    std::string config_path2 = create_config_file("idempotent2.yaml", config_content2);
    ASSERT_TRUE(load_config(config_path2, config, error)) << "Error: " << error;
    EXPECT_EQ(config.providers.size(), 1) << "Old providers should be cleared";
    EXPECT_EQ(config.providers[0].id, "provider_new");
    EXPECT_EQ(config.automation.parameters.size(), 1) << "Old parameters should be cleared";
    EXPECT_EQ(config.automation.parameters[0].name, "param_new");
}

TEST_F(ConfigTest, OmittedSectionsResetToDefaultsOnReload) {
    std::string config_content = R"(
runtime:
  name: first

http:
  enabled: true
  port: 9090

providers:
  - id: provider1
    command: /path/to/provider1

telemetry:
  enabled: true
  influxdb:
    url: http://localhost:8086
    org: anolis
    bucket: anolis
    token: secret

automation:
  enabled: true
  behavior_tree: test.xml

logging:
  level: debug
)";

    std::string config_path = create_config_file("reload_with_sections.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    EXPECT_TRUE(config.telemetry.enabled);
    EXPECT_TRUE(config.automation.enabled);
    EXPECT_EQ(config.http.port, 9090);
    EXPECT_EQ(config.runtime.name, "first");

    std::string config_content2 = R"(
providers:
  - id: provider2
    command: /path/to/provider2

logging:
  level: info
)";

    std::string config_path2 = create_config_file("reload_without_sections.yaml", config_content2);
    ASSERT_TRUE(load_config(config_path2, config, error)) << "Error: " << error;
    EXPECT_EQ(config.runtime.name, "");
    EXPECT_EQ(config.http.port, 8080);
    EXPECT_FALSE(config.telemetry.enabled);
    EXPECT_FALSE(config.automation.enabled);
    EXPECT_TRUE(config.automation.behavior_tree.empty());
    ASSERT_EQ(config.providers.size(), 1);
    EXPECT_EQ(config.providers[0].id, "provider2");
}

TEST_F(ConfigTest, MissingProviderCommand) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test_provider
    # Missing command field

logging:
  level: info
)";

    std::string config_path = create_config_file("missing_command.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("missing 'command' field"), std::string::npos);
}

TEST_F(ConfigTest, PollingIntervalTooSmall) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test
    command: /path/to/provider

polling:
  interval_ms: -100

logging:
  level: info
)";

    std::string config_path = create_config_file("invalid_polling.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("polling interval"), std::string::npos);
}
TEST_F(ConfigTest, RestartPolicyShortTimeout) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test_provider
    command: /path/to/provider
    restart_policy:
      enabled: true
      max_attempts: 1
      backoff_ms: [100]
      timeout_ms: 500

logging:
  level: info
)";

    std::string config_path = create_config_file("restart_policy_short_timeout.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("timeout_ms must be >= 1000ms"), std::string::npos);
}

// ===== YAML merge keys (#1096) =====

// yaml-cpp does not merge, so the keys a `<<` brings in would be left at their
// defaults. Refused wherever it is, naming the place.
TEST_F(ConfigTest, AMergeKeyIsRefusedNamingItsPlace) {
    const std::string providers = "providers:\n  - id: p\n    command: /path/to/provider\n";
    const std::vector<std::pair<std::string, std::string>> cases = {
        {providers + "base: &b {port: 9191}\nhttp:\n  <<: *b\n", "http (line 6)"},
        {providers + "base: &b {port: 9191}\nhttp: {<<: *b}\n", "http (line 5)"},
        {providers + "base: &b {url: http://x:1}\ntelemetry:\n  influxdb:\n    <<: [*b]\n",
         "telemetry.influxdb (line 7)"},
        {"base: &b {command: /path/to/provider}\nproviders:\n  - id: p\n    <<: *b\n", "providers[0] (line 4)"},
        {providers + "base: &b {http: {enabled: false}}\n<<: *b\n", "the top level (line 5)"},
        {providers + "http: &h\n  enabled: false\n  <<: *h\n", "http (line 6)"},
    };
    for (const auto& [yaml, place] : cases) {
        SCOPED_TRACE(yaml);
        RuntimeConfig config;
        std::string error;
        EXPECT_FALSE(load_config(create_config_file("merge_key.yaml", yaml), config, error));
        EXPECT_NE(error.find("merge key '<<' in " + place), std::string::npos) << error;
    }
}

// Anchors and aliases are resolved by yaml-cpp and stay allowed; so does a
// quoted "<<", which YAML reads as an ordinary key, and an alias to a mapping
// that is still open.
TEST_F(ConfigTest, AnchorsWithoutAMergeKeyStillLoad) {
    const auto path = create_config_file("anchors.yaml", R"(
providers:
  - id: p
    command: &cmd /path/to/provider
  - id: q
    command: *cmd
shared: &http {enabled: false}
http: *http
loop: &loop {again: *loop, "<<": 1}
)");
    RuntimeConfig config;
    std::string error;
    ASSERT_TRUE(load_config(path, config, error)) << error;
    EXPECT_EQ(config.providers.at(1).command, "/path/to/provider");
    EXPECT_FALSE(config.http.enabled);
}

// ===== Restart budget (#556), startup budget (#754) =====

namespace {

// load_config with the log captured, for its warnings.
bool load_capturing_log(const std::string& path, RuntimeConfig& config, std::string& error, std::string& log) {
    std::ostringstream captured;
    std::streambuf* old = std::cerr.rdbuf(captured.rdbuf());
    const bool ok = load_config(path, config, error);
    std::cerr.rdbuf(old);
    log = captured.str();
    return ok;
}

std::string restart_budget_config(const std::string& timeouts, const std::string& restart_timeout) {
    return R"(
http:
  enabled: false

providers:
  - id: slow_ready
    command: /path/to/provider
)" + timeouts +
           R"(    restart_policy:
      enabled: true
      max_attempts: 1
      backoff_ms: [100]
)" + restart_timeout +
           R"(
logging:
  level: info
)";
}

}  // namespace

// ===== controller_loss.executor_failures (#986) =====

TEST_F(ConfigTest, ExecutorFailuresIsReadAndMustBeAtLeastOne) {
    const std::string base = "providers:\n  - id: p\n    command: /path/to/provider\n    controller_loss:\n      ";
    RuntimeConfig config;
    std::string error;
    ASSERT_TRUE(load_config(create_config_file("ef5.yaml", base + "executor_failures: 5\n"), config, error)) << error;
    EXPECT_EQ(config.providers[0].executor_failures, 5);

    RuntimeConfig refused;
    EXPECT_FALSE(load_config(create_config_file("ef0.yaml", base + "executor_failures: 0\n"), refused, error));
    EXPECT_NE(error.find("'p' controller_loss.executor_failures must be >= 1"), std::string::npos) << error;
}

TEST_F(ConfigTest, AnUnknownControllerLossKeyWarns) {
    const auto path = create_config_file(
        "ef_unknown.yaml",
        "providers:\n  - id: p\n    command: /path/to/provider\n    controller_loss:\n      polcy: observe\n");
    RuntimeConfig config;
    std::string error;
    std::string log;
    ASSERT_TRUE(load_capturing_log(path, config, error, log)) << error;
    EXPECT_NE(log.find("polcy"), std::string::npos) << log;
    EXPECT_EQ(config.providers[0].executor_failures, 3);
}

// ===== controller_loss: heartbeats (#987) =====

TEST_F(ConfigTest, HeartbeatTimeoutsFollowTheProvidersTimeoutUnlessSet) {
    const std::string base = "providers:\n  - id: p\n    command: /path/to/provider\n    timeout_ms: 2000\n";
    RuntimeConfig config;
    std::string error;
    ASSERT_TRUE(load_config(create_config_file("hb_default.yaml", base), config, error)) << error;
    EXPECT_EQ(config.providers[0].controller_loss_policy, "observe");
    EXPECT_EQ(anolis::provider::heartbeat_timeout_ms(config.providers[0]), 6000);
    EXPECT_EQ(anolis::provider::progress_timeout_ms(config.providers[0], 100), 2000);
    // A slow tick loop is not stalled between two ticks.
    EXPECT_EQ(anolis::provider::progress_timeout_ms(config.providers[0], 1500), 3000);

    RuntimeConfig set;
    ASSERT_TRUE(load_config(create_config_file("hb_set.yaml", base + "    controller_loss:\n      policy: disabled\n"
                                                                     "      heartbeat_timeout_ms: 9000\n"
                                                                     "      progress_timeout_ms: 700\n"),
                            set, error))
        << error;
    EXPECT_EQ(set.providers[0].controller_loss_policy, "disabled");
    EXPECT_EQ(anolis::provider::heartbeat_timeout_ms(set.providers[0]), 9000);
    EXPECT_EQ(anolis::provider::progress_timeout_ms(set.providers[0], 100), 700);
}

TEST_F(ConfigTest, HeartbeatSettingsThatCannotWorkAreRefused) {
    const std::string base = "providers:\n  - id: p\n    command: /path/to/provider\n    controller_loss:\n      ";
    const std::vector<std::pair<std::string, std::string>> refused = {
        {"policy: required\n", "controller_loss.policy must be 'observe' or 'disabled', not 'required'"},
        {"heartbeat_timeout_ms: 299\n", "controller_loss.heartbeat_timeout_ms must be >= 300"},
        {"progress_timeout_ms: 199\n", "controller_loss.progress_timeout_ms must be >= 200"},
    };
    for (const auto& [line, message] : refused) {
        RuntimeConfig config;
        std::string error;
        EXPECT_FALSE(load_config(create_config_file("hb_refused.yaml", base + line), config, error)) << line;
        EXPECT_NE(error.find(message), std::string::npos) << error;
    }
}

TEST_F(ConfigTest, RestartTimeoutUnsetIsHelloPlusReadyTimeout) {
    const auto path =
        create_config_file("restart_timeout_unset.yaml",
                           restart_budget_config("    hello_timeout_ms: 2000\n    ready_timeout_ms: 45000\n", ""));
    RuntimeConfig config;
    std::string error;
    std::string log;

    ASSERT_TRUE(load_capturing_log(path, config, error, log)) << error;
    EXPECT_FALSE(config.providers[0].restart_policy.timeout_ms.has_value());
    EXPECT_EQ(anolis::provider::restart_timeout_ms(config.providers[0]), 47000);
    EXPECT_EQ(log.find("restart_policy.timeout_ms"), std::string::npos) << log;
}

// Existing configs, such as the integration suite's timeout_ms: 1000, keep
// loading; the warning names the value and the sum it falls short of.
TEST_F(ConfigTest, RestartTimeoutBelowHelloPlusReadyWarnsAndLoads) {
    const auto path =
        create_config_file("restart_timeout_short.yaml", restart_budget_config("", "      timeout_ms: 1000\n"));
    RuntimeConfig config;
    std::string error;
    std::string log;

    ASSERT_TRUE(load_capturing_log(path, config, error, log)) << error;
    EXPECT_EQ(config.providers[0].restart_policy.timeout_ms, 1000);
    EXPECT_EQ(anolis::provider::restart_timeout_ms(config.providers[0]), 1000);
    EXPECT_NE(log.find("[WARN]"), std::string::npos) << log;
    EXPECT_NE(log.find("Provider 'slow_ready' restart_policy.timeout_ms (1000 ms) is less than "
                       "hello_timeout_ms + ready_timeout_ms (5000 + 60000 = 65000 ms)"),
              std::string::npos)
        << log;
}

TEST_F(ConfigTest, RestartTimeoutCoveringHelloPlusReadyDoesNotWarn) {
    const auto path = create_config_file(
        "restart_timeout_covering.yaml",
        restart_budget_config("    hello_timeout_ms: 1000\n    ready_timeout_ms: 4000\n", "      timeout_ms: 5000\n"));
    RuntimeConfig config;
    std::string error;
    std::string log;

    ASSERT_TRUE(load_capturing_log(path, config, error, log)) << error;
    EXPECT_EQ(anolis::provider::restart_timeout_ms(config.providers[0]), 5000);
    EXPECT_EQ(log.find("restart_policy.timeout_ms"), std::string::npos) << log;
}

namespace {

std::string startup_budget_config(const std::string& startup_timeout) {
    return "runtime:\n  name: budget\n" + startup_timeout + R"(
http:
  enabled: false

providers:
  - id: defaults
    command: /path/to/provider
  - id: quick
    command: /path/to/provider
    hello_timeout_ms: 2000
    ready_timeout_ms: 10000

logging:
  level: info
)";
}

}  // namespace

TEST_F(ConfigTest, StartupTimeoutUnsetCoversEveryProvidersTimeouts) {
    const auto path = create_config_file("startup_timeout_unset.yaml", startup_budget_config(""));
    RuntimeConfig config;
    std::string error;
    std::string log;

    ASSERT_TRUE(load_capturing_log(path, config, error, log)) << error;
    EXPECT_FALSE(config.runtime.startup_timeout_ms.has_value());
    EXPECT_EQ(anolis::runtime::startup_budget(config).count(), 65000 + 12000 + 30000);
    EXPECT_EQ(log.find("startup_timeout_ms"), std::string::npos) << log;
}

TEST_F(ConfigTest, StartupTimeoutBelowTheProvidersTimeoutsWarnsAndLoads) {
    for (const int timeout_ms : {76999, 77000}) {
        SCOPED_TRACE(timeout_ms);
        const auto path =
            create_config_file("startup_timeout_set.yaml",
                               startup_budget_config("  startup_timeout_ms: " + std::to_string(timeout_ms) + "\n"));
        RuntimeConfig config;
        std::string error;
        std::string log;

        ASSERT_TRUE(load_capturing_log(path, config, error, log)) << error;
        EXPECT_EQ(anolis::runtime::startup_budget(config).count(), timeout_ms);
        EXPECT_EQ(log.find("runtime.startup_timeout_ms (76999 ms) is less than the providers' hello_timeout_ms + "
                           "ready_timeout_ms (77000 ms in all)") != std::string::npos,
                  timeout_ms == 76999)
            << log;
    }
}

TEST_F(ConfigTest, RestartTimeoutDefaultSaturates) {
    anolis::provider::ProviderConfig provider;
    provider.hello_timeout_ms = 2'000'000'000;
    provider.ready_timeout_ms = 2'000'000'000;
    EXPECT_EQ(anolis::provider::restart_timeout_ms(provider), INT_MAX);
}

TEST_F(ConfigTest, RestartPolicyNegativeSuccessResetWindow) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test_provider
    command: /path/to/provider
    restart_policy:
      enabled: true
      max_attempts: 1
      backoff_ms: [100]
      timeout_ms: 30000
      success_reset_ms: -1

logging:
  level: info
)";

    std::string config_path = create_config_file("restart_policy_negative_success_reset.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("success_reset_ms must be >= 0"), std::string::npos);
}

TEST_F(ConfigTest, StartupTimeoutTooLow) {
    std::string config_content = R"(
runtime:
  startup_timeout_ms: 4000  # Below minimum of 5000ms

http:
  enabled: false

providers:
  - id: test
    command: /path/to/provider

logging:
  level: info
)";

    std::string config_path = create_config_file("startup_timeout_low.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("startup_timeout_ms must be between 5000 and 300000"), std::string::npos);
}

TEST_F(ConfigTest, StartupTimeoutTooHigh) {
    std::string config_content = R"(
runtime:
  startup_timeout_ms: 400000  # Above maximum of 300000ms

http:
  enabled: false

providers:
  - id: test
    command: /path/to/provider

logging:
  level: info
)";

    std::string config_path = create_config_file("startup_timeout_high.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("startup_timeout_ms must be between 5000 and 300000"), std::string::npos);
}

TEST_F(ConfigTest, StartupTimeoutValid) {
    std::string config_content = R"(
runtime:
  startup_timeout_ms: 60000  # Valid value

http:
  enabled: false

providers:
  - id: test
    command: /path/to/provider

logging:
  level: info
)";

    std::string config_path = create_config_file("startup_timeout_valid.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    EXPECT_EQ(config.runtime.startup_timeout_ms, 60000);
}

TEST_F(ConfigTest, TelemetryQueueSizeValid) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test
    command: /path/to/provider

logging:
  level: info

telemetry:
  enabled: true
  influxdb:
    url: http://localhost:8086
    org: testorg
    bucket: testbucket
    token: testtoken
    queue_size: 50000
)";

    std::string config_path = create_config_file("telemetry_queue_size.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    EXPECT_TRUE(config.telemetry.enabled);
    EXPECT_EQ(config.telemetry.queue_size, 50000);
}

TEST_F(ConfigTest, TelemetryQueueSizeDefaultWhenOmitted) {
    std::string config_content = R"(
runtime:

http:
  enabled: false

providers:
  - id: test
    command: /path/to/provider

logging:
  level: info

telemetry:
  enabled: true
  influxdb:
    url: http://localhost:8086
    org: testorg
    bucket: testbucket
    token: testtoken
)";

    std::string config_path = create_config_file("telemetry_no_queue_size.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    EXPECT_TRUE(config.telemetry.enabled);
    EXPECT_EQ(config.telemetry.queue_size, 10000);  // Default value
}

// --- Health staleness overrides (#220) ---------------------------------------

TEST_F(ConfigTest, HealthStalenessDefaultsToDerive) {
    std::string config_content = R"(
runtime:
providers:
  - id: test
    command: /path/to/provider
)";
    std::string config_path = create_config_file("health_default.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    EXPECT_EQ(config.health.staleness.warn_after_ms, 0);   // 0 => derive
    EXPECT_EQ(config.health.staleness.stale_after_ms, 0);  // 0 => derive
}

TEST_F(ConfigTest, HealthStalenessExplicitOverrides) {
    std::string config_content = R"(
runtime:
providers:
  - id: test
    command: /path/to/provider

health:
  staleness:
    warn_after_ms: 4000
    stale_after_ms: 12000
)";
    std::string config_path = create_config_file("health_override.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    EXPECT_EQ(config.health.staleness.warn_after_ms, 4000);
    EXPECT_EQ(config.health.staleness.stale_after_ms, 12000);
}

TEST_F(ConfigTest, HealthStalenessNegativeRejected) {
    std::string config_content = R"(
runtime:
providers:
  - id: test
    command: /path/to/provider

health:
  staleness:
    stale_after_ms: -1
)";
    std::string config_path = create_config_file("health_negative.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
}

// --- Declared minimum sample rates (#981) --------------------------------------

namespace {

std::string min_rates_yaml(int interval_ms, const std::string& entries) {
    return "providers:\n  - id: test\n    command: /path/to/provider\npolling:\n  interval_ms: " +
           std::to_string(interval_ms) + "\n  min_rates:\n" + entries;
}

}  // namespace

TEST_F(ConfigTest, MinRatesLoadWhenTheIntervalMeetsThem) {
    // 2500 ms is exactly 0.4 Hz, and 100 ms exactly 10 Hz: equal is met.
    for (const auto& [interval_ms, min_hz] : std::vector<std::pair<int, double>>{{2500, 0.4}, {100, 10.0}}) {
        const std::string config_path = create_config_file(
            "min_rates.yaml", min_rates_yaml(interval_ms, "    - device_handle: test/dev0\n      signal_id: raw\n" +
                                                              std::format("      min_hz: {}\n", min_hz)));
        RuntimeConfig config;
        std::string error;
        ASSERT_TRUE(load_config(config_path, config, error)) << error;
        ASSERT_EQ(config.polling.min_rates.size(), 1u);
        EXPECT_EQ(config.polling.min_rates[0].device_handle, "test/dev0");
        EXPECT_EQ(config.polling.min_rates[0].signal_id, "raw");
        EXPECT_DOUBLE_EQ(config.polling.min_rates[0].min_hz, min_hz);
    }
}

TEST_F(ConfigTest, MinRatesShortfallNamesEverySignalItsRequirementAndTheRate) {
    const std::string config_path = create_config_file(
        "min_rates_short.yaml", min_rates_yaml(2500,
                                               "    - {device_handle: test/dev0, signal_id: raw, min_hz: 10}\n"
                                               "    - {device_handle: test/dev0, signal_id: slow, min_hz: 0.1}\n"
                                               "    - {device_handle: test/dev1, signal_id: level, min_hz: 1}\n"));
    RuntimeConfig config;
    std::string error;
    EXPECT_FALSE(load_config(config_path, config, error));
    EXPECT_NE(error.find("polling.interval_ms 2500 samples every signal at 0.4 Hz"), std::string::npos) << error;
    EXPECT_NE(error.find("test/dev0/raw needs 10 Hz"), std::string::npos) << error;
    EXPECT_NE(error.find("test/dev1/level needs 1 Hz"), std::string::npos) << error;
    EXPECT_EQ(error.find("slow"), std::string::npos) << error;
}

TEST_F(ConfigTest, MinRatesRejectMalformedEntries) {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"not a map", "    - test/dev0\n"},
        {"missing handle", "    - {signal_id: a, min_hz: 1}\n"},
        {"bare device id", "    - {device_handle: dev0, signal_id: a, min_hz: 1}\n"},
        {"undeclared provider", "    - {device_handle: other/dev0, signal_id: a, min_hz: 1}\n"},
        {"missing signal", "    - {device_handle: test/dev0, min_hz: 1}\n"},
        {"empty signal", "    - {device_handle: test/dev0, signal_id: \"\", min_hz: 1}\n"},
        {"missing rate", "    - {device_handle: test/dev0, signal_id: a}\n"},
        {"rate not a number", "    - {device_handle: test/dev0, signal_id: a, min_hz: fast}\n"},
        {"zero rate", "    - {device_handle: test/dev0, signal_id: a, min_hz: 0}\n"},
        {"negative rate", "    - {device_handle: test/dev0, signal_id: a, min_hz: -1}\n"},
        {"nan rate", "    - {device_handle: test/dev0, signal_id: a, min_hz: .nan}\n"},
        {"duplicate signal",
         "    - {device_handle: test/dev0, signal_id: a, min_hz: 1}\n"
         "    - {device_handle: test/dev0, signal_id: a, min_hz: 2}\n"},
    };
    for (const auto& [name, entries] : cases) {
        const std::string config_path = create_config_file("min_rates_bad.yaml", min_rates_yaml(100, entries));
        RuntimeConfig config;
        std::string error;
        EXPECT_FALSE(load_config(config_path, config, error)) << name;
        EXPECT_NE(error.find("polling.min_rates"), std::string::npos) << name << ": " << error;
    }
}

// --- Health signal exclusions (#325) ------------------------------------------

TEST_F(ConfigTest, HealthExcludedSignalsLoad) {
    std::string config_content = R"(
runtime:
providers:
  - id: test
    command: /path/to/provider

health:
  excluded_signals:
    - device_handle: test/dev0
      signals: [output2_state, input3_value]
    - device_handle: test/dev1
      signals: [input1_value]
)";
    std::string config_path = create_config_file("health_excluded.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    ASSERT_EQ(config.health.excluded_signals.size(), 2u);
    EXPECT_EQ(config.health.excluded_signals.at("test/dev0"), (std::set<std::string>{"output2_state", "input3_value"}));
    EXPECT_EQ(config.health.excluded_signals.at("test/dev1"), (std::set<std::string>{"input1_value"}));
}

TEST_F(ConfigTest, HealthExcludedSignalsDefaultEmpty) {
    std::string config_content = R"(
runtime:
providers:
  - id: test
    command: /path/to/provider
)";
    std::string config_path = create_config_file("health_excluded_default.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    ASSERT_TRUE(load_config(config_path, config, error)) << "Error: " << error;
    EXPECT_TRUE(config.health.excluded_signals.empty());
}

TEST_F(ConfigTest, HealthExcludedSignalsRejectMalformedEntries) {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"bare device id", "    - device_handle: dev0\n      signals: [a]\n"},
        {"empty provider", "    - device_handle: /dev0\n      signals: [a]\n"},
        {"extra segment", "    - device_handle: test/dev0/x\n      signals: [a]\n"},
        {"missing signals", "    - device_handle: test/dev0\n"},
        {"empty signals", "    - device_handle: test/dev0\n      signals: []\n"},
        {"empty signal id", "    - device_handle: test/dev0\n      signals: [\"\"]\n"},
        {"duplicate device",
         "    - device_handle: test/dev0\n      signals: [a]\n    - device_handle: test/dev0\n      signals: [b]\n"},
    };
    for (const auto& [name, entries] : cases) {
        const std::string config_content =
            "providers:\n  - id: test\n    command: /path/to/provider\nhealth:\n  excluded_signals:\n" + entries;
        std::string config_path = create_config_file("health_excluded_bad.yaml", config_content);
        RuntimeConfig config;
        std::string error;
        EXPECT_FALSE(load_config(config_path, config, error)) << name;
        EXPECT_NE(error.find("health.excluded_signals"), std::string::npos) << name << ": " << error;
    }
}

// A call's handle is provider_id/device_id, as excluded_signals and min_rates
// require; it was only checked for empty, so `p/d/x` passed --check-config and
// failed as a missing device at startup or at the stop (#1061).
TEST_F(ConfigTest, CallHandlesMustBeProviderSlashDevice) {
    const std::vector<std::pair<std::string, std::string>> handles = {
        {"bare device id", "dev0"}, {"empty provider", "/dev0"}, {"extra segment", "test/dev0/x"}};
    for (const auto& [name, handle] : handles) {
        const std::vector<std::pair<std::string, std::string>> configs = {
            {"safety.safe_state.hooks[0].device_handle", "safety:\n  safe_state:\n    hooks:\n      - device_handle: " +
                                                             handle + "\n        function_name: stop\n"},
            {"safety.safe_state.setpoints[0].device_handle",
             "safety:\n  safe_state:\n    setpoints:\n      - device_handle: " + handle +
                 "\n        function_name: stop\n"},
            {"automation.mode_transition_hooks.before_transition[0].calls[0].device_handle",
             "automation:\n  enabled: true\n  behavior_tree: t.xml\n  mode_transition_hooks:\n"
             "    before_transition:\n      - from: AUTO\n        to: MANUAL\n        calls:\n"
             "          - device_handle: " +
                 handle + "\n            function_name: stop\n"},
        };
        for (const auto& [path, body] : configs) {
            const std::string config_path = create_config_file(
                "call_handle_bad.yaml", "providers:\n  - id: test\n    command: /path/to/provider\n" + body);
            RuntimeConfig config;
            std::string error;
            EXPECT_FALSE(load_config(config_path, config, error)) << name << " in " << path;
            EXPECT_NE(error.find(path + " must be provider_id/device_id"), std::string::npos)
                << name << " in " << path << ": " << error;
        }
    }
}

TEST_F(ConfigTest, HealthStalenessStaleNotGreaterThanWarnRejected) {
    std::string config_content = R"(
runtime:
providers:
  - id: test
    command: /path/to/provider

health:
  staleness:
    warn_after_ms: 5000
    stale_after_ms: 5000
)";
    std::string config_path = create_config_file("health_order.yaml", config_content);
    RuntimeConfig config;
    std::string error;

    EXPECT_FALSE(load_config(config_path, config, error));
}

// A handle on a provider that is not configured matches nothing at run time, so
// each place that takes one refuses it, naming the path and the handle (#1061,
// #1079).
TEST_F(ConfigTest, HandlesMustNameAConfiguredProvider) {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"polling.min_rates[0].device_handle 'nope/dev0'",
         "polling:\n  min_rates:\n    - {device_handle: nope/dev0, signal_id: a, min_hz: 1}\n"},
        {"safety.safe_state.hooks[0].device_handle 'nope/dev0'",
         "safety:\n  safe_state:\n    hooks:\n      - {device_handle: nope/dev0, function_name: stop}\n"},
        {"safety.safe_state.setpoints[0].device_handle 'nope/dev0'",
         "safety:\n  safe_state:\n    setpoints:\n      - {device_handle: nope/dev0, function_name: stop}\n"},
        {"automation.mode_transition_hooks.before_transition[0].calls[0].device_handle 'nope/dev0'",
         "automation:\n  enabled: true\n  behavior_tree: t.xml\n  mode_transition_hooks:\n"
         "    before_transition:\n      - from: AUTO\n        to: MANUAL\n        calls:\n"
         "          - {device_handle: nope/dev0, function_name: stop}\n"},
        {"safety.stop_chain.status.signal 'nope/estop0/open'",
         "safety:\n  stop_chain:\n    status: {signal: nope/estop0/open}\n"},
        {"safety.stop_chain.devices[1] 'nope/dev0'", "safety:\n  stop_chain:\n    devices: [test/dev0, nope/dev0]\n"},
        {"safety.stop_chain.devices[1] 'nope/dev0'",
         "safety:\n  stop_chain:\n    devices: [test/dev0, {handle: nope/dev0, expect: power_loss}]\n"},
        {"health.excluded_signals device_handle 'nope/dev0'",
         "health:\n  excluded_signals:\n    - {device_handle: test/dev0, signals: [a]}\n"
         "    - {device_handle: nope/dev0, signals: [a]}\n"},
    };
    for (const auto& [refused, body] : cases) {
        SCOPED_TRACE(body);
        const auto path = create_config_file("undeclared_provider.yaml",
                                             "providers:\n  - id: test\n    command: /path/to/provider\n" + body);
        RuntimeConfig config;
        std::string error;
        EXPECT_FALSE(load_config(path, config, error));
        EXPECT_EQ(error, refused + " names no provider in providers[]");
    }
}

// --- safety.stop_chain (#483) -----------------------------------------------

namespace {
std::string stop_chain_config(const std::string& stop_chain) {
    return std::string(R"(
providers:
  - id: bread0
    command: /path/to/provider
  - id: gpio0
    command: /path/to/provider
safety:
  stop_chain:
)") + stop_chain;
}
}  // namespace

TEST_F(ConfigTest, StopChainParsesStatusAndScope) {
    const auto path = create_config_file("stop_chain_ok.yaml", stop_chain_config(R"(    status:
      signal: gpio0/estop/chain_open
      active: false
    devices: [bread0/rlht0, bread0/dcmt0]
)"));
    RuntimeConfig config;
    std::string error;
    ASSERT_TRUE(load_config(path, config, error)) << error;
    ASSERT_TRUE(config.safety.stop_chain.status.has_value());
    EXPECT_EQ(config.safety.stop_chain.status->signal, "gpio0/estop/chain_open");
    EXPECT_FALSE(config.safety.stop_chain.status->active);
    EXPECT_EQ(config.safety.stop_chain.devices, (std::vector<std::string>{"bread0/rlht0", "bread0/dcmt0"}));
}

TEST_F(ConfigTest, StopChainParsesPerDeviceExpectations) {
    // #484: a bare handle has no expectation; a mapping may name one.
    const auto path = create_config_file("stop_chain_expect.yaml", stop_chain_config(R"(    status:
      signal: gpio0/estop/chain_open
    devices:
      - bread0/rlht0
      - handle: bread0/dcmt0
        expect: power_loss
      - handle: bread0/dcmt1
        expect: reports_estop
      - handle: bread0/rlht1
)"));
    RuntimeConfig config;
    std::string error;
    ASSERT_TRUE(load_config(path, config, error)) << error;
    EXPECT_EQ(config.safety.stop_chain.devices,
              (std::vector<std::string>{"bread0/rlht0", "bread0/dcmt0", "bread0/dcmt1", "bread0/rlht1"}));
    EXPECT_EQ(config.safety.stop_chain.expectations,
              (std::map<std::string, StopChainExpect>{{"bread0/dcmt0", StopChainExpect::PowerLoss},
                                                      {"bread0/dcmt1", StopChainExpect::ReportsEstop}}));
}

TEST_F(ConfigTest, StopChainAbsentMeansNoChain) {
    const auto path = create_config_file("stop_chain_absent.yaml", "providers:\n  - id: bread0\n    command: /p\n");
    RuntimeConfig config;
    std::string error;
    ASSERT_TRUE(load_config(path, config, error)) << error;
    EXPECT_FALSE(config.safety.stop_chain.status.has_value());
    EXPECT_TRUE(config.safety.stop_chain.devices.empty());
}

TEST_F(ConfigTest, StopChainActiveDefaultsToTrue) {
    const auto path = create_config_file("stop_chain_default.yaml", stop_chain_config(R"(    status:
      signal: gpio0/estop/chain_open
)"));
    RuntimeConfig config;
    std::string error;
    ASSERT_TRUE(load_config(path, config, error)) << error;
    EXPECT_TRUE(config.safety.stop_chain.status->active);
}

TEST_F(ConfigTest, StopChainRejectsMalformedEntries) {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"    status: {}\n", "safety.stop_chain.status.signal is required"},
        {"    status:\n      signal: gpio0/chain_open\n", "must be provider/device/signal, got 'gpio0/chain_open'"},
        {"    status:\n      signal: gpio0//chain_open\n", "must be provider/device/signal"},
        {"    devices: [bread0]\n", "safety.stop_chain.devices[0] must be provider/device, got 'bread0'"},
        {"    devices:\n      - handle: bread0/dcmt0\n        expect: sometimes\n",
         "safety.stop_chain.devices[0].expect must be power_loss or reports_estop, got 'sometimes'"},
        {"    devices:\n      - expect: power_loss\n", "safety.stop_chain.devices[0].handle is required"},
        {"    devices:\n      - handle: dcmt0\n",
         "safety.stop_chain.devices[0].handle must be provider/device, got 'dcmt0'"},
        {"    devices:\n      - [bread0/dcmt0]\n",
         "safety.stop_chain.devices[0] must be a provider/device handle or a mapping with handle"},
        // A handle listed twice, in either form: the second expect would win silently.
        {"    devices: [bread0/dcmt0, bread0/rlht0, bread0/dcmt0]\n",
         "safety.stop_chain.devices[2] lists bread0/dcmt0, already listed at devices[0]"},
        {"    devices:\n      - bread0/dcmt0\n      - handle: bread0/dcmt0\n        expect: reports_estop\n",
         "safety.stop_chain.devices[1] lists bread0/dcmt0, already listed at devices[0]"},
        {"    devices:\n      - handle: bread0/dcmt0\n        expect: power_loss\n"
         "      - handle: bread0/dcmt0\n        expect: reports_estop\n",
         "safety.stop_chain.devices[1] lists bread0/dcmt0, already listed at devices[0]"},
    };
    for (size_t i = 0; i < cases.size(); ++i) {
        SCOPED_TRACE(cases[i].first);
        const auto path =
            create_config_file("stop_chain_bad_" + std::to_string(i) + ".yaml", stop_chain_config(cases[i].first));
        RuntimeConfig config;
        std::string error;
        EXPECT_FALSE(load_config(path, config, error));
        EXPECT_NE(error.find(cases[i].second), std::string::npos) << error;
    }
}

// ===== Unknown keys under polling and logging (#546) =====

TEST_F(ConfigTest, UnknownKeysUnderPollingAndLoggingAreWarnedAbout) {
    const auto path = create_config_file("unknown_polling_logging.yaml", R"(
http:
  enabled: false
providers:
  - id: sim
    command: /path/to/provider
polling:
  interval_ms: 500
  interval: 50
logging:
  level: info
  lvl: debug
)");
    RuntimeConfig config;
    std::string error;
    std::string log;
    ASSERT_TRUE(load_capturing_log(path, config, error, log)) << error;
    EXPECT_NE(log.find("Unknown key 'polling.interval'"), std::string::npos) << log;
    EXPECT_NE(log.find("Unknown key 'logging.lvl'"), std::string::npos) << log;
}

TEST_F(ConfigTest, KnownKeysUnderPollingAndLoggingLoadWithoutWarning) {
    const auto path = create_config_file("known_polling_logging.yaml", R"(
http:
  enabled: false
providers:
  - id: sim
    command: /path/to/provider
polling:
  interval_ms: 250
logging:
  level: debug
)");
    RuntimeConfig config;
    std::string error;
    std::string log;
    ASSERT_TRUE(load_capturing_log(path, config, error, log)) << error;
    EXPECT_EQ(log.find("Unknown key"), std::string::npos) << log;
    EXPECT_EQ(config.polling.interval_ms, 250);
    EXPECT_EQ(config.logging.level, "debug");
}

namespace {

// Runs a scope from another working directory, as the runtime does when it is
// not started beside its config.
class InDirectory {
public:
    explicit InDirectory(const fs::path& cwd) : saved_(fs::current_path()) {
        fs::create_directories(cwd);
        fs::current_path(cwd);
    }
    ~InDirectory() { fs::current_path(saved_); }
    InDirectory(const InDirectory&) = delete;
    InDirectory& operator=(const InDirectory&) = delete;

private:
    fs::path saved_;
};

std::string automation_config(const std::string& tree) {
    return "providers:\n  - id: test\n    command: /path/to/provider\n\nautomation:\n  enabled: true\n"
           "  behavior_tree: " +
           tree + "\n";
}

void touch(const fs::path& path) {
    fs::create_directories(path.parent_path());
    std::ofstream(path) << "<root BTCPP_format=\"4\"/>\n";
}

}  // namespace

// #804: a relative behavior_tree is beside the config file, as data_dir is,
// whatever directory the runtime starts in.
TEST_F(ConfigTest, ARelativeBehaviorTreeIsResolvedAgainstTheConfigFile) {
    touch(temp_dir / "cfg" / "behaviors" / "tree.xml");
    fs::create_directories(temp_dir / "cfg");
    const auto path = create_config_file("cfg/runtime.yaml", automation_config("behaviors/tree.xml"));
    const InDirectory in(temp_dir / "elsewhere");
    RuntimeConfig config;
    std::string error;
    ASSERT_TRUE(load_config(path, config, error)) << error;
    std::error_code ec;
    EXPECT_TRUE(fs::equivalent(config.automation.behavior_tree, temp_dir / "cfg" / "behaviors" / "tree.xml", ec))
        << config.automation.behavior_tree;
}

// #804: a bare file name is beside the config file. It used to stay relative
// and fail at start with "cannot make absolute path".
TEST_F(ConfigTest, ABareBehaviorTreeFileNameIsBesideTheConfigFile) {
    touch(temp_dir / "cfg" / "tree.xml");
    const auto path = create_config_file("cfg/runtime.yaml", automation_config("tree.xml"));
    const InDirectory in(temp_dir / "elsewhere");
    RuntimeConfig config;
    std::string error;
    ASSERT_TRUE(load_config(path, config, error)) << error;
    EXPECT_TRUE(fs::path(config.automation.behavior_tree).is_absolute()) << config.automation.behavior_tree;
    std::error_code ec;
    EXPECT_TRUE(fs::equivalent(config.automation.behavior_tree, temp_dir / "cfg" / "tree.xml", ec))
        << config.automation.behavior_tree;
}

// #804: when the tree exists in neither place, the path the runtime reports is
// the config-relative one, the first step of the rule.
TEST_F(ConfigTest, AMissingBehaviorTreeIsReportedRelativeToTheConfigFile) {
    fs::create_directories(temp_dir / "cfg");
    const auto path = create_config_file("cfg/runtime.yaml", automation_config("behaviors/missing.xml"));
    const InDirectory in(temp_dir / "elsewhere");
    RuntimeConfig config;
    std::string error;
    ASSERT_TRUE(load_config(path, config, error)) << error;
    EXPECT_EQ(fs::path(config.automation.behavior_tree).filename(), "missing.xml");
    EXPECT_EQ(fs::path(config.automation.behavior_tree).parent_path().parent_path().filename(), "cfg")
        << config.automation.behavior_tree;
}

// Review of #892: a tree both beside the config and under the start
// directory. The config-side one is used, and the warning names both, so a
// stale copy beside the config does not replace the live tree silently.
TEST_F(ConfigTest, ATreeInBothPlacesUsesTheConfigSideOneAndSaysSo) {
    touch(temp_dir / "cfg" / "tree.xml");
    touch(temp_dir / "start" / "tree.xml");
    std::ofstream(temp_dir / "start" / "tree.xml", std::ios::app) << "<!-- the live one -->\n";
    const auto path = create_config_file("cfg/runtime.yaml", automation_config("tree.xml"));
    const InDirectory in(temp_dir / "start");
    std::ostringstream captured;
    std::streambuf* old = std::cerr.rdbuf(captured.rdbuf());
    RuntimeConfig config;
    std::string error;
    const bool ok = load_config(path, config, error);
    std::cerr.rdbuf(old);
    ASSERT_TRUE(ok) << error;
    std::error_code ec;
    EXPECT_TRUE(fs::equivalent(config.automation.behavior_tree, temp_dir / "cfg" / "tree.xml", ec))
        << config.automation.behavior_tree;
    EXPECT_NE(captured.str().find("exists beside the config file"), std::string::npos) << captured.str();
    EXPECT_NE(captured.str().find("using the one beside the config file"), std::string::npos) << captured.str();
}

namespace {

// Loads `yaml` from cfg/runtime.yaml with the start directory `start`, and
// returns what the loader logged.
std::string load_logging(const fs::path& temp_dir, const std::string& yaml, const fs::path& start,
                         RuntimeConfig& config) {
    const auto path = (temp_dir / "cfg" / "runtime.yaml").string();
    fs::create_directories(temp_dir / "cfg");
    std::ofstream(path) << yaml;
    const InDirectory in(start);
    std::ostringstream captured;
    std::streambuf* old = std::cerr.rdbuf(captured.rdbuf());
    std::string error;
    const bool ok = load_config(path, config, error);
    std::cerr.rdbuf(old);
    EXPECT_TRUE(ok) << error;
    return captured.str();
}

}  // namespace

// A tree found only from the start directory loads: the second step of the
// rule, kept for paths written for where the runtime starts
// (anolishq/.github#205). It is logged as information, and nothing is warned.
TEST_F(ConfigTest, ABehaviorTreeFoundOnlyFromTheStartDirectoryStillLoads) {
    touch(temp_dir / "start" / "projects" / "tree.xml");
    RuntimeConfig config;
    const auto log = load_logging(temp_dir, automation_config("projects/tree.xml"), temp_dir / "start", config);
    std::error_code ec;
    EXPECT_TRUE(fs::equivalent(config.automation.behavior_tree, temp_dir / "start" / "projects" / "tree.xml", ec))
        << config.automation.behavior_tree;
    // The message's own line carries the level: other INFO lines are logged on
    // every load.
    std::istringstream lines(log);
    std::string line;
    std::string found;
    while (std::getline(lines, line)) {
        if (line.find("relative to the start directory") != std::string::npos) {
            found = line;
        }
    }
    EXPECT_NE(found.find("[INFO]"), std::string::npos) << log;
    EXPECT_EQ(log.find("deprecated"), std::string::npos) << log;
    EXPECT_EQ(log.find("[WARN]"), std::string::npos) << log;
}

// Review of #898: the same tree copied to both places is not worth a warning.
TEST_F(ConfigTest, AnIdenticalTreeInBothPlacesIsNotWarnedAbout) {
    touch(temp_dir / "cfg" / "tree.xml");
    touch(temp_dir / "start" / "tree.xml");
    RuntimeConfig config;
    const auto log = load_logging(temp_dir, automation_config("tree.xml"), temp_dir / "start", config);
    EXPECT_EQ(log.find("exists beside the config file"), std::string::npos) << log;
}

// Review of #898: with automation off the tree is never loaded, so its
// location is not worth a warning.
TEST_F(ConfigTest, ATreeInBothPlacesIsNotWarnedAboutWithAutomationOff) {
    touch(temp_dir / "cfg" / "tree.xml");
    touch(temp_dir / "start" / "tree.xml");
    std::ofstream(temp_dir / "start" / "tree.xml", std::ios::app) << "<!-- different -->\n";
    std::string yaml = automation_config("tree.xml");
    yaml.replace(yaml.find("enabled: true"), 13, "enabled: false");
    RuntimeConfig config;
    const auto log = load_logging(temp_dir, yaml, temp_dir / "start", config);
    EXPECT_EQ(log.find("exists beside the config file"), std::string::npos) << log;
}

// Review of #898: a directory named like the tree beside the config is not a
// tree. It won silently over a real file under the start directory.
TEST_F(ConfigTest, ADirectoryBesideTheConfigDoesNotHideTheTreeUnderTheStartDirectory) {
    fs::create_directories(temp_dir / "cfg" / "tree.xml");
    touch(temp_dir / "start" / "tree.xml");
    RuntimeConfig config;
    const auto log = load_logging(temp_dir, automation_config("tree.xml"), temp_dir / "start", config);
    std::error_code ec;
    EXPECT_TRUE(fs::equivalent(config.automation.behavior_tree, temp_dir / "start" / "tree.xml", ec))
        << config.automation.behavior_tree;
    EXPECT_NE(log.find("relative to the start directory"), std::string::npos) << log;
}

// #1077: off unless the config sets it.
TEST_F(ConfigTest, DataDirMustExistIsReadAndOffByDefault) {
    const std::string base = "\nhttp:\n  enabled: false\nproviders:\n  - id: test\n    command: /path/to/provider\n";
    RuntimeConfig config;
    std::string error;
    ASSERT_TRUE(load_config(create_config_file("dd_default.yaml", "runtime:\n  name: a\n" + base), config, error))
        << error;
    EXPECT_FALSE(config.runtime.data_dir_must_exist);

    RuntimeConfig strict;
    ASSERT_TRUE(load_config(create_config_file("dd_strict.yaml", "runtime:\n  data_dir_must_exist: true\n" + base),
                            strict, error))
        << error;
    EXPECT_TRUE(strict.runtime.data_dir_must_exist);
}
