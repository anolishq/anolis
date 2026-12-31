/**
 * influx_sink_test.cpp - InfluxDB Telemetry Sink unit tests
 *
 *
 * Tests:
 * 1. Tag escaping (comma, equals, space)
 * 2. Field string escaping (quotes, backslash)
 * 3. Line protocol formatting for different value types
 * 4. Special float values (NaN, Inf)
 * 5. Quality field always present
 * 6. Mode change event formatting
 * 7. Parameter change event formatting
 * 8. InfluxConfig validation
 *
 * 9. Write responses (#572), against an in-process mock of /api/v2/write
 */

#include "telemetry/influx_sink.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <httplib.h>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "events/event_emitter.hpp"
#include "events/event_types.hpp"
#include "health/health_reports.hpp"
#include "mocks/mock_provider_handle.hpp"
#include "registry/device_registry.hpp"
#include "registry/provider_registry.hpp"
#include "state/state_cache.hpp"
#include "telemetry/health_snapshot_task.hpp"

using namespace anolis::telemetry;
using namespace anolis::events;

// ============================================================================
// Escape Function Tests
// ============================================================================

TEST(InfluxEscapeTest, EscapeTagHandlesComma) {
    std::string input = "value,with,commas";
    std::string expected = "value\\,with\\,commas";
    EXPECT_EQ(escape_tag(input), expected);
}

TEST(InfluxEscapeTest, EscapeTagHandlesEquals) {
    std::string input = "key=value";
    std::string expected = "key\\=value";
    EXPECT_EQ(escape_tag(input), expected);
}

TEST(InfluxEscapeTest, EscapeTagHandlesSpace) {
    std::string input = "value with spaces";
    std::string expected = "value\\ with\\ spaces";
    EXPECT_EQ(escape_tag(input), expected);
}

TEST(InfluxEscapeTest, EscapeTagHandlesAllSpecialChars) {
    std::string input = "tag,with=multiple special";
    std::string expected = "tag\\,with\\=multiple\\ special";
    EXPECT_EQ(escape_tag(input), expected);
}

// #1029: a backslash is written as it is, since InfluxDB unescapes only `,`, `=`
// and space. One just before an escape or the end gets a character after it.
// The table is what tests/observability writes to a real InfluxDB.
TEST(InfluxEscapeTest, EscapeTagWritesWhatInfluxStores) {
    std::ifstream in(std::filesystem::path(ANOLIS_SOURCE_DIR) / "tests/contracts/telemetry-timeseries/tag-values.json");
    const auto cases = nlohmann::json::parse(in).at("cases");
    ASSERT_GE(cases.size(), 14u);
    for (const auto &c : cases) {
        EXPECT_EQ(escape_tag(c.at("id").get<std::string>()), c.at("written").get<std::string>()) << c.at("id");
    }
    // It can come to stand there once a control byte is dropped.
    EXPECT_EQ(escape_tag("dev\\\x01"), "dev\\_");
    EXPECT_EQ(escape_tag("a\\\x01 b"), "a\\_\\ b");
}

// #578: line protocol has no empty tag value; one such line loses its batch.
TEST(InfluxEscapeTest, EscapeTagIsNeverEmpty) {
    EXPECT_EQ(escape_tag(""), "(invalid)");
    EXPECT_EQ(escape_tag("\x01\x7f"), "(invalid)");
}

TEST(InfluxEscapeTest, EscapeTagHandlesNoSpecialChars) {
    std::string input = "normalvalue123";
    EXPECT_EQ(escape_tag(input), input);
}

TEST(InfluxEscapeTest, EscapeFieldStringHandlesQuotes) {
    std::string input = "value\"with\"quotes";
    std::string expected = "value\\\"with\\\"quotes";
    EXPECT_EQ(escape_field_string(input), expected);
}

TEST(InfluxEscapeTest, EscapeFieldStringHandlesBackslash) {
    std::string input = "path\\to\\file";
    std::string expected = "path\\\\to\\\\file";
    EXPECT_EQ(escape_field_string(input), expected);
}

TEST(InfluxEscapeTest, EscapeFieldStringHandlesBoth) {
    std::string input = "value\\with\"both";
    std::string expected = "value\\\\with\\\"both";
    EXPECT_EQ(escape_field_string(input), expected);
}

TEST(InfluxEscapeTest, EscapeFieldStringHandlesEmptyString) { EXPECT_EQ(escape_field_string(""), ""); }

TEST(InfluxEscapeTest, EscapeFieldStringHandlesNormal) {
    std::string input = "normal_value_123";
    EXPECT_EQ(escape_field_string(input), input);
}

// ============================================================================
// Line Protocol Formatting Tests - Double Values
// ============================================================================

TEST(InfluxLineProtocolTest, FormatDoubleValue) {
    StateUpdateEvent event;
    event.provider_id = "test_provider";
    event.device_id = "test_device";
    event.signal_id = "temperature";
    event.value = 23.5;
    event.quality = Quality::OK;
    event.timestamp_ms = 1234567890;

    std::string line = format_line_protocol(event);

    // Expected format: anolis_signal,provider_id=test_provider,device_id=test_device,signal_id=temperature
    // value_double=23.5,quality="OK" 1234567890
    EXPECT_TRUE(line.find("anolis_signal") != std::string::npos);
    EXPECT_TRUE(line.find("provider_id=test_provider") != std::string::npos);
    EXPECT_TRUE(line.find("device_id=test_device") != std::string::npos);
    EXPECT_TRUE(line.find("signal_id=temperature") != std::string::npos);
    EXPECT_TRUE(line.find("value_double=23.5") != std::string::npos);
    EXPECT_TRUE(line.find("quality=\"OK\"") != std::string::npos);
    EXPECT_TRUE(line.find("1234567890") != std::string::npos);
}

TEST(InfluxLineProtocolTest, FormatIncludesRuntimeNameTag) {
    StateUpdateEvent event;
    event.provider_id = "test_provider";
    event.device_id = "test_device";
    event.signal_id = "temperature";
    event.value = 23.5;
    event.quality = Quality::OK;
    event.timestamp_ms = 1234567890;

    std::string line = format_line_protocol(event, "bioreactor-telemetry");
    EXPECT_TRUE(line.find("runtime_name=bioreactor-telemetry") != std::string::npos);
}

TEST(InfluxLineProtocolTest, FormatNegativeDouble) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "signal";
    event.value = -15.75;
    event.quality = Quality::OK;
    event.timestamp_ms = 1000000;

    std::string line = format_line_protocol(event);
    EXPECT_TRUE(line.find("value_double=-15.75") != std::string::npos);
}

TEST(InfluxLineProtocolTest, FormatZeroDouble) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "signal";
    event.value = 0.0;
    event.quality = Quality::OK;
    event.timestamp_ms = 1000000;

    std::string line = format_line_protocol(event);
    EXPECT_TRUE(line.find("value_double=0") != std::string::npos);
}

namespace {

// The text format_line_protocol writes for `value`'s value_double field.
std::string written_double(double value) {
    StateUpdateEvent event;
    event.provider_id = "p";
    event.device_id = "d";
    event.signal_id = "s";
    event.value = value;
    event.quality = Quality::OK;
    event.timestamp_ms = 1;
    const std::string line = format_line_protocol(event);
    const std::string key = "value_double=";
    const auto start = line.find(key);
    if (start == std::string::npos) return "";
    const auto end = line.find(',', start);
    return line.substr(start + key.size(), end - start - key.size());
}

}  // namespace

// #573: the default stream precision kept 6 significant digits.
TEST(InfluxLineProtocolTest, DoubleValuesRoundTripExactly) {
    for (const double value : {123456.789, 1234567.0, 0.1234567, 1e20, 0.1 + 0.2, -9876.54321,
                               std::numeric_limits<double>::max(), std::numeric_limits<double>::denorm_min()}) {
        const std::string text = written_double(value);
        ASSERT_FALSE(text.empty()) << "no value_double field for " << value;
        EXPECT_EQ(std::strtod(text.c_str(), nullptr), value) << "written as " << text;
    }
}

TEST(InfluxLineProtocolTest, DoubleValuesStayCompact) {
    EXPECT_EQ(written_double(23.5), "23.5");
    EXPECT_EQ(written_double(-15.75), "-15.75");
    EXPECT_EQ(written_double(0.0), "0");
    EXPECT_EQ(written_double(1234567.0), "1234567");
    EXPECT_EQ(written_double(0.1234567), "0.1234567");
}

TEST(InfluxLineProtocolTest, FormatNaNSkipsValueField) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "signal";
    event.value = std::numeric_limits<double>::quiet_NaN();
    event.quality = Quality::FAULT;
    event.timestamp_ms = 1000000;

    std::string line = format_line_protocol(event);

    // NaN should be skipped, but quality should still be present
    EXPECT_TRUE(line.find("value_double=") == std::string::npos);
    EXPECT_TRUE(line.find("quality=\"FAULT\"") != std::string::npos);
}

TEST(InfluxLineProtocolTest, FormatInfinitySkipsValueField) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "signal";
    event.value = std::numeric_limits<double>::infinity();
    event.quality = Quality::FAULT;
    event.timestamp_ms = 1000000;

    std::string line = format_line_protocol(event);

    // Infinity should be skipped, but quality should still be present
    EXPECT_TRUE(line.find("value_double=") == std::string::npos);
    EXPECT_TRUE(line.find("quality=\"FAULT\"") != std::string::npos);
}

TEST(InfluxLineProtocolTest, FormatNegativeInfinitySkipsValueField) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "signal";
    event.value = -std::numeric_limits<double>::infinity();
    event.quality = Quality::FAULT;
    event.timestamp_ms = 1000000;

    std::string line = format_line_protocol(event);
    EXPECT_TRUE(line.find("value_double=") == std::string::npos);
    EXPECT_TRUE(line.find("quality=\"FAULT\"") != std::string::npos);
}

// ============================================================================
// Line Protocol Formatting Tests - Integer Values
// ============================================================================

TEST(InfluxLineProtocolTest, FormatInt64Value) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "signal";
    event.value = static_cast<int64_t>(12345);
    event.quality = Quality::OK;
    event.timestamp_ms = 1000000;

    std::string line = format_line_protocol(event);

    // int64 values should have 'i' suffix
    EXPECT_TRUE(line.find("value_int=12345i") != std::string::npos);
    EXPECT_TRUE(line.find("quality=\"OK\"") != std::string::npos);
}

TEST(InfluxLineProtocolTest, FormatNegativeInt64) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "signal";
    event.value = static_cast<int64_t>(-9999);
    event.quality = Quality::OK;
    event.timestamp_ms = 1000000;

    std::string line = format_line_protocol(event);
    EXPECT_TRUE(line.find("value_int=-9999i") != std::string::npos);
}

TEST(InfluxLineProtocolTest, FormatUint64Value) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "signal";
    event.value = static_cast<uint64_t>(67890);
    event.quality = Quality::OK;
    event.timestamp_ms = 1000000;

    std::string line = format_line_protocol(event);

    // uint64 values should have 'u' suffix
    EXPECT_TRUE(line.find("value_uint=67890u") != std::string::npos);
}

// ============================================================================
// Line Protocol Formatting Tests - Boolean Values
// ============================================================================

TEST(InfluxLineProtocolTest, FormatBoolTrue) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "signal";
    event.value = true;
    event.quality = Quality::OK;
    event.timestamp_ms = 1000000;

    std::string line = format_line_protocol(event);
    EXPECT_TRUE(line.find("value_bool=true") != std::string::npos);
}

TEST(InfluxLineProtocolTest, FormatBoolFalse) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "signal";
    event.value = false;
    event.quality = Quality::OK;
    event.timestamp_ms = 1000000;

    std::string line = format_line_protocol(event);
    EXPECT_TRUE(line.find("value_bool=false") != std::string::npos);
}

// ============================================================================
// Line Protocol Formatting Tests - String Values
// ============================================================================

TEST(InfluxLineProtocolTest, FormatStringValue) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "signal";
    event.value = std::string("hello_world");
    event.quality = Quality::OK;
    event.timestamp_ms = 1000000;

    std::string line = format_line_protocol(event);
    EXPECT_TRUE(line.find("value_string=\"hello_world\"") != std::string::npos);
}

// The v1 contract has no field for bytes, so the row has the quality alone (#500).
TEST(InfluxLineProtocolTest, BytesValueIsNotWritten) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "blob";
    event.value = BytesValue{std::string("\x00\x01\x02\x41\x0a\xff\x1f", 7)};
    event.quality = Quality::STALE;
    event.timestamp_ms = 1000000;

    EXPECT_EQ(format_line_protocol(event),
              "anolis_signal,runtime_name=default,provider_id=provider,device_id=device,signal_id=blob "
              "quality=\"STALE\" 1000000");
}

// A reading with no value: line protocol has no null, so the row has the
// quality alone (#1063). It used to write value_string="<unknown>".
TEST(InfluxLineProtocolTest, NoValueIsNotWritten) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "temp";
    event.value = std::monostate{};
    event.quality = Quality::FAULT;
    event.timestamp_ms = 1000000;

    EXPECT_EQ(format_line_protocol(event),
              "anolis_signal,runtime_name=default,provider_id=provider,device_id=device,signal_id=temp "
              "quality=\"FAULT\" 1000000");
}

TEST(InfluxLineProtocolTest, FormatStringWithQuotes) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "signal";
    event.value = std::string("value\"with\"quotes");
    event.quality = Quality::OK;
    event.timestamp_ms = 1000000;

    std::string line = format_line_protocol(event);
    EXPECT_TRUE(line.find("value_string=\"value\\\"with\\\"quotes\"") != std::string::npos);
}

TEST(InfluxLineProtocolTest, FormatStringWithBackslash) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "signal";
    event.value = std::string("path\\to\\file");
    event.quality = Quality::OK;
    event.timestamp_ms = 1000000;

    std::string line = format_line_protocol(event);
    EXPECT_TRUE(line.find("value_string=\"path\\\\to\\\\file\"") != std::string::npos);
}

TEST(InfluxLineProtocolTest, FormatEmptyString) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "signal";
    event.value = std::string("");
    event.quality = Quality::OK;
    event.timestamp_ms = 1000000;

    std::string line = format_line_protocol(event);
    EXPECT_TRUE(line.find("value_string=\"\"") != std::string::npos);
}

// ============================================================================
// Line Protocol Quality Field Tests
// ============================================================================

TEST(InfluxLineProtocolTest, FormatQualityOK) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "signal";
    event.value = 100.0;
    event.quality = Quality::OK;
    event.timestamp_ms = 1000000;

    std::string line = format_line_protocol(event);
    EXPECT_TRUE(line.find("quality=\"OK\"") != std::string::npos);
}

TEST(InfluxLineProtocolTest, FormatQualitySTALE) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "signal";
    event.value = 100.0;
    event.quality = Quality::STALE;
    event.timestamp_ms = 1000000;

    std::string line = format_line_protocol(event);
    EXPECT_TRUE(line.find("quality=\"STALE\"") != std::string::npos);
}

TEST(InfluxLineProtocolTest, FormatQualityUNAVAILABLE) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "signal";
    event.value = 100.0;
    event.quality = Quality::UNAVAILABLE;
    event.timestamp_ms = 1000000;

    std::string line = format_line_protocol(event);
    EXPECT_TRUE(line.find("quality=\"UNAVAILABLE\"") != std::string::npos);
}

TEST(InfluxLineProtocolTest, FormatQualityFAULT) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "signal";
    event.value = 100.0;
    event.quality = Quality::FAULT;
    event.timestamp_ms = 1000000;

    std::string line = format_line_protocol(event);
    EXPECT_TRUE(line.find("quality=\"FAULT\"") != std::string::npos);
}

// ============================================================================
// Line Protocol Tag Escaping Tests
// ============================================================================

TEST(InfluxLineProtocolTest, AnIdWithNothingPrintableKeepsItsRow) {
    for (const std::string id : {"", "\x01\x02"}) {
        StateUpdateEvent event;
        event.provider_id = id;
        event.device_id = id;
        event.signal_id = id;
        event.value = 1.5;
        event.quality = Quality::OK;
        const std::string line = format_line_protocol(event, id);
        EXPECT_EQ(line.rfind("anolis_signal,runtime_name=(invalid),provider_id=(invalid),device_id=(invalid),"
                             "signal_id=(invalid) value_double=1.5,",
                             0),
                  0U)
            << line;
    }
}

TEST(InfluxLineProtocolTest, FormatTagsWithSpecialChars) {
    StateUpdateEvent event;
    event.provider_id = "provider,with,commas";
    event.device_id = "device=with=equals";
    event.signal_id = "signal with spaces";
    event.value = 50.0;
    event.quality = Quality::OK;
    event.timestamp_ms = 1000000;

    std::string line = format_line_protocol(event);

    EXPECT_TRUE(line.find("provider_id=provider\\,with\\,commas") != std::string::npos);
    EXPECT_TRUE(line.find("device_id=device\\=with\\=equals") != std::string::npos);
    EXPECT_TRUE(line.find("signal_id=signal\\ with\\ spaces") != std::string::npos);
}

// ============================================================================
// Mode Change Event Tests
// ============================================================================

TEST(InfluxLineProtocolTest, FormatModeChangeEvent) {
    ModeChangeEvent event;
    event.previous_mode = "MANUAL";
    event.new_mode = "AUTO";
    event.timestamp_ms = 1234567890;

    std::string line = format_mode_change_line_protocol(event);

    EXPECT_TRUE(line.find("mode_change") != std::string::npos);
    EXPECT_TRUE(line.find("previous_mode=\"MANUAL\"") != std::string::npos);
    EXPECT_TRUE(line.find("new_mode=\"AUTO\"") != std::string::npos);
    EXPECT_TRUE(line.find("1234567890") != std::string::npos);
}

TEST(InfluxLineProtocolTest, FormatModeChangeWithSpecialChars) {
    ModeChangeEvent event;
    event.previous_mode = "mode\"with\"quotes";
    event.new_mode = "mode\\with\\backslash";
    event.timestamp_ms = 1000000;

    std::string line = format_mode_change_line_protocol(event);

    EXPECT_TRUE(line.find("previous_mode=\"mode\\\"with\\\"quotes\"") != std::string::npos);
    EXPECT_TRUE(line.find("new_mode=\"mode\\\\with\\\\backslash\"") != std::string::npos);
}

// ============================================================================
// Parameter Change Event Tests
// ============================================================================

TEST(InfluxLineProtocolTest, FormatParameterChangeEvent) {
    ParameterChangeEvent event;
    event.parameter_name = "test_param";
    event.old_value_str = "100";
    event.new_value_str = "200";
    event.timestamp_ms = 1234567890;

    std::string line = format_parameter_change_line_protocol(event);

    EXPECT_TRUE(line.find("parameter_change") != std::string::npos);
    EXPECT_TRUE(line.find("parameter_name=test_param") != std::string::npos);
    EXPECT_TRUE(line.find("old_value=\"100\"") != std::string::npos);
    EXPECT_TRUE(line.find("new_value=\"200\"") != std::string::npos);
    EXPECT_TRUE(line.find("1234567890") != std::string::npos);
}

TEST(InfluxLineProtocolTest, FormatParameterChangeWithSpecialChars) {
    ParameterChangeEvent event;
    event.parameter_name = "param,with=special chars";
    event.old_value_str = "value\"with\"quotes";
    event.new_value_str = "value\\with\\backslash";
    event.timestamp_ms = 1000000;

    std::string line = format_parameter_change_line_protocol(event);

    // Parameter name is a tag (should use tag escaping)
    EXPECT_TRUE(line.find("parameter_name=param\\,with\\=special\\ chars") != std::string::npos);

    // Values are fields (should use field string escaping)
    EXPECT_TRUE(line.find("old_value=\"value\\\"with\\\"quotes\"") != std::string::npos);
    EXPECT_TRUE(line.find("new_value=\"value\\\\with\\\\backslash\"") != std::string::npos);
}

// ============================================================================
// Runtime tag on mode and parameter events (#478): dashboards scope by it
// ============================================================================

TEST(InfluxLineProtocolTest, ModeChangeCarriesRuntimeNameTag) {
    ModeChangeEvent event;
    event.previous_mode = "MANUAL";
    event.new_mode = "AUTO";
    event.timestamp_ms = 1234567890;

    EXPECT_EQ(format_mode_change_line_protocol(event, "bioreactor-1"),
              "mode_change,runtime_name=bioreactor-1 previous_mode=\"MANUAL\",new_mode=\"AUTO\" 1234567890");
    EXPECT_EQ(format_mode_change_line_protocol(event).rfind("mode_change,runtime_name=default ", 0), 0U);
}

TEST(InfluxLineProtocolTest, ParameterChangeCarriesRuntimeNameTag) {
    ParameterChangeEvent event;
    event.parameter_name = "setpoint";
    event.old_value_str = "37.0";
    event.new_value_str = "37.5";
    event.timestamp_ms = 1234567890;

    EXPECT_EQ(format_parameter_change_line_protocol(event, "bioreactor-1"),
              "parameter_change,runtime_name=bioreactor-1,parameter_name=setpoint "
              "old_value=\"37.0\",new_value=\"37.5\" 1234567890");
    EXPECT_EQ(format_parameter_change_line_protocol(event).rfind("parameter_change,runtime_name=default,", 0), 0U);
}

TEST(InfluxLineProtocolTest, RuntimeNameTagIsEscapedOnEventRows) {
    ModeChangeEvent mode;
    mode.previous_mode = "IDLE";
    mode.new_mode = "MANUAL";
    mode.timestamp_ms = 1;
    ParameterChangeEvent param;
    param.parameter_name = "p";
    param.old_value_str = "1";
    param.new_value_str = "2";
    param.timestamp_ms = 1;

    EXPECT_EQ(format_mode_change_line_protocol(mode, "lab a,b=c").rfind("mode_change,runtime_name=lab\\ a\\,b\\=c ", 0),
              0U);
    EXPECT_EQ(format_parameter_change_line_protocol(param, "lab a,b=c")
                  .rfind("parameter_change,runtime_name=lab\\ a\\,b\\=c,parameter_name=p ", 0),
              0U);
}

// ============================================================================
// InfluxConfig Tests
// ============================================================================

TEST(InfluxConfigTest, DefaultValues) {
    InfluxConfig config;

    EXPECT_FALSE(config.enabled);
    EXPECT_EQ(config.url, "http://localhost:8086");
    EXPECT_EQ(config.org, "anolis");
    EXPECT_EQ(config.bucket, "anolis");
    EXPECT_TRUE(config.token.empty());
    EXPECT_EQ(config.runtime_name, "default");
    EXPECT_EQ(config.batch_size, 100);
    EXPECT_EQ(config.flush_interval_ms, 1000);
    EXPECT_EQ(config.timeout_ms, 5000);
    EXPECT_EQ(config.queue_size, 10000);
}

TEST(InfluxConfigTest, CustomValues) {
    InfluxConfig config;
    config.enabled = true;
    config.url = "https://influxdb.example.com:8086";
    config.org = "my_org";
    config.bucket = "my_bucket";
    config.token = "my_secret_token";
    config.batch_size = 500;
    config.flush_interval_ms = 5000;

    EXPECT_TRUE(config.enabled);
    EXPECT_EQ(config.url, "https://influxdb.example.com:8086");
    EXPECT_EQ(config.org, "my_org");
    EXPECT_EQ(config.bucket, "my_bucket");
    EXPECT_EQ(config.token, "my_secret_token");
    EXPECT_EQ(config.batch_size, 500);
    EXPECT_EQ(config.flush_interval_ms, 5000);
}

TEST(InfluxConfigTest, RetryBufferDefaultValue) {
    InfluxConfig config;
    EXPECT_EQ(config.max_retry_buffer_size, 1000);
}

TEST(InfluxSinkTest, HealthAccessorsBeforeStart) {
    // A constructed-but-not-started sink reports its config and zeroed counters.
    // This exercises the accessors backing GET /v0/telemetry/status without any
    // network or running flush thread.
    InfluxConfig config;
    config.enabled = true;
    config.url = "http://influx.example:8086";
    config.org = "my_org";
    config.bucket = "my_bucket";
    config.token = "secret";  // not exposed by any accessor

    InfluxSink sink(config);

    EXPECT_TRUE(sink.enabled());
    EXPECT_FALSE(sink.is_running());
    EXPECT_FALSE(sink.is_connected());
    EXPECT_EQ(sink.total_written(), 0u);
    EXPECT_EQ(sink.total_failed(), 0u);
    EXPECT_EQ(sink.current_batch_size(), 0u);
    EXPECT_EQ(sink.queue_depth(), 0u);     // no subscription before start()
    EXPECT_EQ(sink.dropped_events(), 0u);  // no subscription before start()

    EXPECT_EQ(sink.url(), "http://influx.example:8086");
    EXPECT_EQ(sink.org(), "my_org");
    EXPECT_EQ(sink.bucket(), "my_bucket");
}

// httplib::Client has no implementation, or throws, for these, and the first
// write then took the process down (#1123).
TEST(InfluxSinkTest, DoesNotStartOnAUrlItCannotUse) {
    for (const char *url : {"http://127.0.0.1:notaport", "http://user:hunter2@127.0.0.1:1", "ftp://127.0.0.1:1"}) {
        SCOPED_TRACE(url);
        InfluxConfig config;
        config.enabled = true;
        config.url = url;
        config.token = "secret";

        InfluxSink sink(config);
        EXPECT_FALSE(sink.start(std::make_shared<EventEmitter>()));
        EXPECT_FALSE(sink.is_running());
    }
}

TEST(InfluxConfigTest, RetryBufferCustomValue) {
    InfluxConfig config;
    config.max_retry_buffer_size = 5000;
    EXPECT_EQ(config.max_retry_buffer_size, 5000);
}

// ============================================================================
// Line Protocol Format Validation Tests
// ============================================================================

TEST(InfluxLineProtocolTest, ValidateFormatStructure) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "signal";
    event.value = 42.0;
    event.quality = Quality::OK;
    event.timestamp_ms = 1234567890;

    std::string line = format_line_protocol(event);

    // Format: measurement,tag1=val1,tag2=val2 field1=val1,field2=val2 timestamp
    // Should have: measurement name, at least one comma (tags), one space (before fields), one space (before timestamp)

    size_t first_space = line.find(' ');
    EXPECT_NE(first_space, std::string::npos);

    size_t second_space = line.find(' ', first_space + 1);
    EXPECT_NE(second_space, std::string::npos);

    // No third space (timestamp is last)
    size_t third_space = line.find(' ', second_space + 1);
    EXPECT_EQ(third_space, std::string::npos);
}

TEST(InfluxLineProtocolTest, ValidateMeasurementFirst) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "signal";
    event.value = 42.0;
    event.quality = Quality::OK;
    event.timestamp_ms = 1234567890;

    std::string line = format_line_protocol(event);

    // Line should start with measurement name
    EXPECT_EQ(line.substr(0, 14), "anolis_signal,");
}

TEST(InfluxLineProtocolTest, ValidateTimestampLast) {
    StateUpdateEvent event;
    event.provider_id = "provider";
    event.device_id = "device";
    event.signal_id = "signal";
    event.value = 42.0;
    event.quality = Quality::OK;
    event.timestamp_ms = 9876543210;

    std::string line = format_line_protocol(event);

    // Line should end with timestamp
    EXPECT_TRUE(line.find("9876543210") != std::string::npos);
    EXPECT_TRUE(line.rfind("9876543210") == line.length() - 10);  // Last 10 characters
}

// ---------------------------------------------------------------------------
// Write responses (#572): a mock /api/v2/write answers with scripted statuses
// and records every body it receives.
// ---------------------------------------------------------------------------
//
// Skipped under ThreadSanitizer, as http_handlers_test.cpp's suite is:
// cpp-httplib's server crashes there.
#if defined(__SANITIZE_THREAD__)
#define ANOLIS_SKIP_INFLUX_WRITE_TESTS 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define ANOLIS_SKIP_INFLUX_WRITE_TESTS 1
#else
#define ANOLIS_SKIP_INFLUX_WRITE_TESTS 0
#endif
#else
#define ANOLIS_SKIP_INFLUX_WRITE_TESTS 0
#endif

#if !ANOLIS_SKIP_INFLUX_WRITE_TESTS

namespace {

class MockInfluxWrite {
public:
    // `statuses` answers the requests in order; past its end, 204.
    explicit MockInfluxWrite(std::vector<int> statuses) : statuses_(std::move(statuses)) {
        server_.Post("/api/v2/write", [this](const httplib::Request &req, httplib::Response &res) {
            std::lock_guard<std::mutex> lock(mutex_);
            const size_t i = bodies_.size();
            bodies_.push_back(req.body);
            res.status = i < statuses_.size() ? statuses_[i] : 204;
            if (res.status >= 400) {
                res.set_content(R"({"code":"invalid","message":"unable to parse 'bad line': missing fields"})",
                                "application/json");
            }
        });
        port_ = server_.bind_to_any_port("127.0.0.1");
        thread_ = std::thread([this] { server_.listen_after_bind(); });
        // A stop() that runs before the listener starts is lost, and the
        // destructor's join() then waits forever.
        server_.wait_until_ready();
    }
    ~MockInfluxWrite() {
        server_.stop();
        thread_.join();
    }
    MockInfluxWrite(const MockInfluxWrite &) = delete;
    MockInfluxWrite &operator=(const MockInfluxWrite &) = delete;

    std::string url() const { return "http://127.0.0.1:" + std::to_string(port_); }

    // The request bodies so far, once at least `count` have arrived (or 5 s).
    std::vector<std::string> bodies(size_t count) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (bodies_.size() >= count) {
                    return bodies_;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        std::lock_guard<std::mutex> lock(mutex_);
        return bodies_;
    }

private:
    httplib::Server server_;
    std::vector<int> statuses_;
    std::vector<std::string> bodies_;
    std::mutex mutex_;
    int port_ = 0;
    std::thread thread_;
};

anolis::telemetry::InfluxConfig mock_config(const std::string &url) {
    anolis::telemetry::InfluxConfig config;
    config.enabled = true;
    config.url = url;
    config.token = "test-token";
    config.flush_interval_ms = 50;
    config.timeout_ms = 2000;
    return config;
}

// Writes `first`, waits for its request, then writes `second` and returns the
// bodies of the first two requests.
std::vector<std::string> write_two_batches(MockInfluxWrite &mock, const std::string &first, const std::string &second) {
    auto emitter = std::make_shared<anolis::events::EventEmitter>();
    anolis::telemetry::InfluxSink sink(mock_config(mock.url()));
    EXPECT_TRUE(sink.start(emitter));
    sink.enqueue_lines({first});
    EXPECT_GE(mock.bodies(1).size(), 1u);
    sink.enqueue_lines({second});
    const auto bodies = mock.bodies(2);
    sink.stop();
    return bodies;
}

}  // namespace

// #1106: the automation row does not wait for the providers, whose health
// round-trip here hangs until the row has arrived.
TEST(HealthSnapshotTaskTest, TheAutomationRowIsWrittenBeforeAHungProviderAnswers) {
    using ::testing::_;
    MockInfluxWrite mock({});
    auto emitter = std::make_shared<anolis::events::EventEmitter>();
    anolis::telemetry::InfluxSink sink(mock_config(mock.url()));
    ASSERT_TRUE(sink.start(emitter));

    anolis::registry::DeviceRegistry devices;
    anolis::state::StateCache state_cache(devices, 100);
    anolis::registry::ProviderRegistry providers{devices};
    std::promise<void> release;
    const auto released = release.get_future().share();
    auto provider = std::make_shared<::testing::NiceMock<anolis::tests::MockProviderHandle>>();
    ON_CALL(*provider, is_available()).WillByDefault(::testing::Return(true));
    ON_CALL(*provider, get_health(_)).WillByDefault(::testing::Invoke([released](auto &) {
        released.wait();
        return true;
    }));
    providers.add_provider("sim0", provider);

    anolis::health::HealthReports reports;
    anolis::telemetry::HealthSnapshotTask task(20, "rig", providers, state_cache, nullptr, sink, reports,
                                               anolis::health::StalenessPolicy{100, 0, 0}, [] {
                                                   anolis::telemetry::AutomationHealthRow row;
                                                   row.execution_status = "blocked";
                                                   return std::optional(row);
                                               });
    task.start();
    const auto bodies = mock.bodies(1);
    release.set_value();
    task.stop();
    sink.stop();
    ASSERT_GE(bodies.size(), 1u) << "no row while the provider hung";
    EXPECT_TRUE(bodies[0].starts_with("anolis_automation_health,runtime_name=rig execution_status=\"blocked\","))
        << bodies[0];
    EXPECT_EQ(bodies[0].find("anolis_provider_health"), std::string::npos) << bodies[0];
}

TEST(InfluxSinkWriteTest, ARejectedBatchIsCountedAsRejected) {
    MockInfluxWrite mock({400});
    auto emitter = std::make_shared<anolis::events::EventEmitter>();
    anolis::telemetry::InfluxSink sink(mock_config(mock.url()));
    ASSERT_TRUE(sink.start(emitter));
    sink.enqueue_lines({"bad line", "also bad"});
    ASSERT_GE(mock.bodies(1).size(), 1u);
    sink.enqueue_lines({"good value=1 1"});
    ASSERT_GE(mock.bodies(2).size(), 2u);
    sink.stop();
    EXPECT_EQ(sink.total_rejected(), 2u);
    EXPECT_EQ(sink.total_failed(), 2u);
    EXPECT_EQ(sink.total_written(), 1u);
}

TEST(InfluxSinkWriteTest, ARejectedBatchIsNotSentAgainAheadOfNewRows) {
    MockInfluxWrite mock({400});
    const auto bodies = write_two_batches(mock, "bad line", "good,tag=a value=1 1");
    ASSERT_GE(bodies.size(), 2u);
    EXPECT_EQ(bodies[1], "good,tag=a value=1 1\n") << "the 400-rejected row was sent again with the new one";
}

TEST(InfluxSinkWriteTest, AnUnauthorizedBatchIsNotSentAgainAheadOfNewRows) {
    MockInfluxWrite mock({401});
    const auto bodies = write_two_batches(mock, "first value=1 1", "second value=2 2");
    ASSERT_GE(bodies.size(), 2u);
    EXPECT_EQ(bodies[1], "second value=2 2\n");
}

TEST(InfluxSinkWriteTest, AServerErrorIsRetriedAndTheRowsDelivered) {
    MockInfluxWrite mock({503});
    const auto bodies = write_two_batches(mock, "first value=1 1", "second value=2 2");
    ASSERT_GE(bodies.size(), 2u);
    EXPECT_EQ(bodies[1], "first value=1 1\nsecond value=2 2\n");
}

TEST(InfluxSinkWriteTest, TooManyRequestsIsRetriedNotRejected) {
    MockInfluxWrite mock({429});
    const auto bodies = write_two_batches(mock, "first value=1 1", "second value=2 2");
    ASSERT_GE(bodies.size(), 2u);
    EXPECT_EQ(bodies[1], "first value=1 1\nsecond value=2 2\n") << "a 429 was dropped instead of retried";
}

namespace {

// Polls `done` until it holds or 5 s pass; returns its last value.
bool wait_until(const std::function<bool()> &done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        if (done()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return done();
}

}  // namespace

TEST(InfluxSinkWriteTest, AFullRetryBufferKeepsTheOldestRowsAndCountsTheRest) {
    MockInfluxWrite mock({503, 503});
    auto config = mock_config(mock.url());
    config.max_retry_buffer_size = 3;
    auto emitter = std::make_shared<anolis::events::EventEmitter>();
    anolis::telemetry::InfluxSink sink(config);
    ASSERT_TRUE(sink.start(emitter));

    sink.enqueue_lines({"a value=1 1", "b value=2 2"});
    ASSERT_GE(mock.bodies(1).size(), 1u);
    sink.enqueue_lines({"c value=3 3", "d value=4 4"});
    ASSERT_GE(mock.bodies(2).size(), 2u);
    sink.enqueue_lines({"e value=5 5"});
    const auto bodies = mock.bodies(3);
    sink.stop();

    ASSERT_GE(bodies.size(), 3u);
    EXPECT_EQ(bodies[1], "a value=1 1\nb value=2 2\nc value=3 3\nd value=4 4\n");
    EXPECT_EQ(bodies[2], "a value=1 1\nb value=2 2\nc value=3 3\ne value=5 5\n")
        << "the buffer kept the wrong rows: it holds the oldest, and the newest past its size are dropped";
    EXPECT_EQ(sink.total_failed(), 1u);
    EXPECT_EQ(sink.total_rejected(), 0u);
    EXPECT_EQ(sink.total_written(), 4u);
}

TEST(InfluxSinkWriteTest, ARefusedConnectionFillsTheRetryBufferAndCountsTheOverflow) {
    std::string url;
    {
        MockInfluxWrite closed({});  // bind a free port, then release it
        url = closed.url();
    }
    auto config = mock_config(url);
    config.max_retry_buffer_size = 3;
    auto emitter = std::make_shared<anolis::events::EventEmitter>();
    anolis::telemetry::InfluxSink sink(config);
    ASSERT_TRUE(sink.start(emitter));

    sink.enqueue_lines({"a value=1 1", "b value=2 2", "c value=3 3", "d value=4 4", "e value=5 5"});
    EXPECT_TRUE(wait_until([&] { return sink.total_failed() >= 2; }));
    // stop() flushes once more: the three buffered rows fail again and fit
    // back in the buffer, so nothing more is counted.
    sink.stop();

    EXPECT_EQ(sink.total_failed(), 2u);
    EXPECT_EQ(sink.total_rejected(), 0u);
    EXPECT_EQ(sink.total_written(), 0u);
}

#endif  // !ANOLIS_SKIP_INFLUX_WRITE_TESTS
