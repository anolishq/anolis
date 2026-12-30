/**
 * health_line_protocol_test.cpp - Health snapshot line-protocol tests (#203)
 *
 * Tests:
 * 1. Provider line formatting (nominal, without reported block)
 * 2. Device line formatting with the typed metrics allowlist
 * 3. Strict parsing: malformed values and unknown keys are skipped
 * 4. staleness_ms omitted for never-polled devices
 * 5. Tag escaping and timestamp placement
 *
 * The snapshot collector itself is exercised end-to-end through the
 * /v0/providers/health contract examples and conformance suite; these tests
 * cover the formatting/parsing layer, which is where ingestion-specific risk
 * lives.
 */

#include "telemetry/health_line_protocol.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
#include <string>

using namespace anolis::telemetry;
using anolis::health::DeviceHealthSnapshot;
using anolis::health::ProviderHealthSnapshot;
using anolis::health::ReportedDeviceHealth;
using anolis::health::ReportedProviderHealth;

namespace {

ProviderHealthSnapshot base_provider() {
    ProviderHealthSnapshot ps;
    ps.provider_id = "bread0";
    ps.state = "AVAILABLE";
    ps.lifecycle_state = "RUNNING";
    ps.uptime_seconds = 42;
    ps.device_count = 2;
    return ps;
}

}  // namespace

// ============================================================================
// Strict metric parsing
// ============================================================================

TEST(HealthMetricParseTest, ParsesPlainIntegers) {
    int64_t v = 0;
    EXPECT_TRUE(parse_metric_int("0", v));
    EXPECT_EQ(v, 0);
    EXPECT_TRUE(parse_metric_int("12345", v));
    EXPECT_EQ(v, 12345);
}

TEST(HealthMetricParseTest, RejectsMalformedIntegers) {
    int64_t v = 0;
    EXPECT_FALSE(parse_metric_int("", v));
    EXPECT_FALSE(parse_metric_int("-", v));
    // All allowlisted keys are counters/durations (contract minimum 0): a
    // negative value is skipped, never written as a schema-illegal row.
    EXPECT_FALSE(parse_metric_int("-5", v));
    EXPECT_FALSE(parse_metric_int("abc", v));
    EXPECT_FALSE(parse_metric_int("12x", v));
    EXPECT_FALSE(parse_metric_int(" 12", v));
    EXPECT_FALSE(parse_metric_int("12 ", v));
    EXPECT_FALSE(parse_metric_int("--5", v));
    EXPECT_FALSE(parse_metric_int("1.5", v));
    EXPECT_FALSE(parse_metric_int("0x1F", v));
    // Overflows int64 -> rejected, not wrapped
    EXPECT_FALSE(parse_metric_int("99999999999999999999", v));
}

TEST(HealthMetricParseTest, ParsesOnlyExactBooleans) {
    bool v = false;
    EXPECT_TRUE(parse_metric_bool("true", v));
    EXPECT_TRUE(v);
    EXPECT_TRUE(parse_metric_bool("false", v));
    EXPECT_FALSE(v);
    EXPECT_FALSE(parse_metric_bool("TRUE", v));
    EXPECT_FALSE(parse_metric_bool("1", v));
    EXPECT_FALSE(parse_metric_bool("", v));
    EXPECT_FALSE(parse_metric_bool("yes", v));
}

// ============================================================================
// Provider line
// ============================================================================

TEST(HealthLineProtocolTest, ProviderLineNominal) {
    auto ps = base_provider();
    auto lines = format_health_lines(ps, "bioreactor", 1700000000000);

    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines[0],
              "anolis_provider_health,runtime_name=bioreactor,provider_id=bread0 "
              "state=\"AVAILABLE\",lifecycle_state=\"RUNNING\",degraded=false,failed_device_count=0i,"
              "device_count=2i,uptime_seconds=42i,supervision_enabled=false,attempt_count=0i,"
              "crash_detected=false,circuit_open=false 1700000000000");
}

TEST(HealthLineProtocolTest, ProviderLineIncludesAllowlistedStartupMetrics) {
    auto ps = base_provider();
    ps.degraded = true;
    ps.failed_device_count = 1;
    ReportedProviderHealth rp;
    rp.state = "STATE_DEGRADED";
    rp.metrics["startup_configured_devices"] = "3";
    rp.metrics["startup_initialized_devices"] = "2";
    rp.metrics["startup_failed_devices"] = "1";
    rp.metrics["impl"] = "bread";  // not allowlisted -> skipped
    ps.reported = rp;

    auto lines = format_health_lines(ps, "bioreactor", 5);
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines[0].find("degraded=true,failed_device_count=1i"), std::string::npos);
    EXPECT_NE(lines[0].find(",startup_configured_devices=3i,startup_initialized_devices=2i,startup_failed_devices=1i "),
              std::string::npos);
    EXPECT_EQ(lines[0].find("impl"), std::string::npos);
}

TEST(HealthLineProtocolTest, ProviderTagsAreEscaped) {
    auto ps = base_provider();
    ps.provider_id = "bread 0";
    auto lines = format_health_lines(ps, "my runtime", 5);
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines[0].rfind("anolis_provider_health,runtime_name=my\\ runtime,provider_id=bread\\ 0 ", 0), 0u);
}

// ============================================================================
// Device lines
// ============================================================================

TEST(HealthLineProtocolTest, DeviceLineWithTypedAllowlist) {
    auto ps = base_provider();
    DeviceHealthSnapshot ds;
    ds.device_id = "dcmt0";
    ds.health = "OK";
    ds.last_poll_ms = 1699999999000;
    ds.staleness_ms = 120;
    ReportedDeviceHealth rd;
    rd.metrics["io_ok"] = "142";
    rd.metrics["io_failed"] = "3";
    rd.metrics["io_retried_attempts"] = "7";
    rd.metrics["watchdog_armed"] = "true";
    rd.metrics["watchdog_timeout_ms"] = "5000";
    rd.metrics["watchdog_tripped"] = "false";
    rd.metrics["watchdog_trip_count"] = "2";
    rd.metrics["watchdog_status_age_ms"] = "1500";
    rd.metrics["address"] = "0x10";  // not allowlisted -> skipped
    ds.reported = rd;
    ps.devices.push_back(ds);

    auto lines = format_health_lines(ps, "bioreactor", 1700000000000);
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(lines[1],
              "anolis_device_health,runtime_name=bioreactor,provider_id=bread0,device_id=dcmt0 "
              "health=\"OK\",registered=true,staleness_ms=120i,stale_signal_count=0i,fault_signal_count=0i,"
              "io_ok=142i,io_failed=3i,io_retried_attempts=7i,"
              "watchdog_timeout_ms=5000i,watchdog_trip_count=2i,watchdog_status_age_ms=1500i,watchdog_armed=true,"
              "watchdog_tripped=false "
              "1700000000000");
}

TEST(HealthLineProtocolTest, DeviceLineSkipsMalformedValues) {
    auto ps = base_provider();
    DeviceHealthSnapshot ds;
    ds.device_id = "ph0";
    ds.health = "OK";
    ds.last_poll_ms = 1;
    ds.staleness_ms = 50;
    ReportedDeviceHealth rd;
    rd.metrics["io_ok"] = "abc";
    rd.metrics["io_failed"] = "12x";
    rd.metrics["io_retried_attempts"] = "-2";
    rd.metrics["sample_success_count"] = "9";
    rd.metrics["watchdog_armed"] = "TRUE";
    ds.reported = rd;
    ps.devices.push_back(ds);

    auto lines = format_health_lines(ps, "r", 5);
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(lines[1],
              "anolis_device_health,runtime_name=r,provider_id=bread0,device_id=ph0 "
              "health=\"OK\",registered=true,staleness_ms=50i,stale_signal_count=0i,fault_signal_count=0i,"
              "sample_success_count=9i 5");
}

TEST(HealthLineProtocolTest, NeverPolledDeviceOmitsStaleness) {
    // A never-polled device (last_poll_ms == 0) omits staleness_ms AND the two
    // per-signal counts: they must not read as 0-fresh / zero-degraded (#220).
    auto ps = base_provider();
    DeviceHealthSnapshot ds;
    ds.device_id = "dcmt9";
    ds.health = "UNKNOWN";
    ds.registered = false;
    ReportedDeviceHealth rd;
    rd.state = "STATE_UNREACHABLE";
    rd.metrics["missing"] = "true";
    ds.reported = rd;
    ps.devices.push_back(ds);

    auto lines = format_health_lines(ps, "r", 5);
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(lines[1],
              "anolis_device_health,runtime_name=r,provider_id=bread0,device_id=dcmt9 "
              "health=\"UNKNOWN\",registered=false,missing=true 5");
}

TEST(HealthLineProtocolTest, DeviceLineEmitsFaultHealthAndCounts) {
    auto ps = base_provider();
    ps.provider_id = "ezo0";
    DeviceHealthSnapshot ds;
    ds.device_id = "ph0";
    ds.health = "FAULT";
    ds.last_poll_ms = 1;
    ds.staleness_ms = 160;
    ds.stale_signal_count = 2;
    ds.fault_signal_count = 1;
    ps.devices.push_back(ds);

    auto lines = format_health_lines(ps, "r", 7);
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(lines[1],
              "anolis_device_health,runtime_name=r,provider_id=ezo0,device_id=ph0 "
              "health=\"FAULT\",registered=true,staleness_ms=160i,stale_signal_count=2i,fault_signal_count=1i 7");
}

TEST(HealthLineProtocolTest, ExcludedDeviceCarriesIoCountersAndFlag) {
    auto ps = base_provider();
    ps.provider_id = "ezo0";
    DeviceHealthSnapshot ds;
    ds.device_id = "orp0";
    ds.health = "UNKNOWN";
    ds.last_poll_ms = 0;
    ReportedDeviceHealth rd;
    rd.metrics["excluded"] = "true";
    rd.metrics["io_ok"] = "0";
    rd.metrics["io_failed"] = "6";
    rd.metrics["io_retried_attempts"] = "0";
    ds.reported = rd;
    ps.devices.push_back(ds);

    auto lines = format_health_lines(ps, "r", 7);
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(lines[1],
              "anolis_device_health,runtime_name=r,provider_id=ezo0,device_id=orp0 "
              "health=\"UNKNOWN\",registered=true,io_ok=0i,io_failed=6i,io_retried_attempts=0i,excluded=true 7");
}

TEST(HealthLineProtocolTest, OneLinePerDevicePlusProvider) {
    auto ps = base_provider();
    for (int i = 0; i < 3; ++i) {
        DeviceHealthSnapshot ds;
        ds.device_id = "d" + std::to_string(i);
        ps.devices.push_back(ds);
    }
    auto lines = format_health_lines(ps, "r", 1);
    ASSERT_EQ(lines.size(), 4u);
    EXPECT_EQ(lines[0].rfind("anolis_provider_health,", 0), 0u);
    for (size_t i = 1; i < lines.size(); ++i) {
        EXPECT_EQ(lines[i].rfind("anolis_device_health,", 0), 0u);
    }
}

// --- bread#126: device identity reaches the timeseries ---

TEST(HealthLineProtocolTest, DeviceLineCarriesTypeVersion) {
    // A stored result has to be attributable to what was actually installed.
    auto ps = base_provider();
    DeviceHealthSnapshot ds;
    ds.device_id = "dcmt0";
    ds.health = "OK";
    ds.last_poll_ms = 1699999999000;
    ds.staleness_ms = 120;
    ds.type_version = "1";
    // Descriptor tags are deliberately NOT forwarded to line protocol: the keys
    // are provider-chosen and unbounded.
    ds.descriptor_tags["module_version"] = "1.0.0";
    ps.devices.push_back(ds);

    auto lines = format_health_lines(ps, "bioreactor", 1700000000000);
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_NE(lines[1].find("type_version=\"1\""), std::string::npos);
    EXPECT_EQ(lines[1].find("module_version"), std::string::npos);
}

TEST(HealthLineProtocolTest, DeviceLineOmitsEmptyTypeVersion) {
    // A provider that declares no version must not add an empty field.
    auto ps = base_provider();
    DeviceHealthSnapshot ds;
    ds.device_id = "ph0";
    ds.health = "OK";
    ds.last_poll_ms = 1699999999000;
    ps.devices.push_back(ds);

    auto lines = format_health_lines(ps, "bioreactor", 1700000000000);
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(lines[1].find("type_version"), std::string::npos);
}

TEST(HealthLineProtocolTest, TypeVersionFieldIsEscaped) {
    auto ps = base_provider();
    DeviceHealthSnapshot ds;
    ds.device_id = "dev0";
    ds.health = "OK";
    ds.last_poll_ms = 1699999999000;
    ds.type_version = R"(1.0 "beta"\x)";
    ps.devices.push_back(ds);

    auto lines = format_health_lines(ps, "bioreactor", 1700000000000);
    ASSERT_EQ(lines.size(), 2u);
    // A raw quote would terminate the field and corrupt the line.
    EXPECT_NE(lines[1].find(R"(type_version="1.0 \"beta\"\\x")"), std::string::npos) << lines[1];
}

TEST(HealthLineProtocolTest, ProviderFieldStringCannotSplitARow) {
    // Line protocol is newline-delimited, so a raw newline in a
    // provider-supplied value does not corrupt one row — it ends it and starts
    // another. A value crafted to close this row and open a well-formed second
    // one would inject a whole measurement with attacker-chosen tags.
    auto ps = base_provider();
    DeviceHealthSnapshot ds;
    ds.device_id = "dev0";
    ds.health = "OK";
    ds.last_poll_ms = 1699999999000;
    ds.type_version =
        "1.0\nanolis_device_health,runtime_name=prod,provider_id=x,device_id=forged registered=true 1700000000000\nz";
    ps.devices.push_back(ds);

    auto lines = format_health_lines(ps, "bioreactor", 1700000000000);
    ASSERT_EQ(lines.size(), 2u);
    // One row in, one row out: nothing the provider wrote may split the line.
    EXPECT_EQ(lines[1].find('\n'), std::string::npos) << lines[1];
    EXPECT_EQ(lines[1].find('\r'), std::string::npos) << lines[1];
    // ...and the forged measurement name survives only as inert escaped text.
    EXPECT_NE(lines[1].find("device_id=dev0"), std::string::npos);
    EXPECT_NE(lines[1].find("\\n"), std::string::npos) << lines[1];
}

TEST(HealthLineProtocolTest, ControlCharactersAreStrippedFromFields) {
    auto ps = base_provider();
    DeviceHealthSnapshot ds;
    ds.device_id = "dev0";
    ds.health = "OK";
    ds.last_poll_ms = 1699999999000;
    ds.type_version = std::string("1.0") + '\x01' + '\x7f' + "b";
    ps.devices.push_back(ds);

    auto lines = format_health_lines(ps, "bioreactor", 1700000000000);
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_NE(lines[1].find(R"(type_version="1.0b")"), std::string::npos) << lines[1];
}

TEST(HealthLineProtocolTest, DeviceLineCarriesAllowlistedIdentityStrings) {
    // Without a string category the runtime dropped every descriptive metric,
    // so a provider reporting its firmware the way the SDK vocabulary suggests
    // reached the HTTP surface and never the timeseries.
    auto ps = base_provider();
    DeviceHealthSnapshot ds;
    ds.device_id = "ph0";
    ds.health = "OK";
    ds.last_poll_ms = 1699999999000;
    ReportedDeviceHealth rd;
    rd.metrics["startup_firmware"] = "2.14";   // what ezo emits today
    rd.metrics["firmware_version"] = "0.4.5";  // what bread#126 proposes
    rd.metrics["last_error"] = "not allowlisted";
    rd.metrics["startup_product_code"] = "";  // empty -> omitted, not written blank
    // bread publishes module_version as a descriptor TAG, not a metric, and
    // descriptor tags are by design never written to line protocol. Allowlisting
    // it here would be dead code that reads as coverage.
    rd.metrics["module_version"] = "1.0.0";
    ds.reported = rd;
    ps.devices.push_back(ds);

    auto lines = format_health_lines(ps, "bioreactor", 1700000000000);
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_NE(lines[1].find(R"(startup_firmware="2.14")"), std::string::npos) << lines[1];
    EXPECT_NE(lines[1].find(R"(firmware_version="0.4.5")"), std::string::npos) << lines[1];
    EXPECT_EQ(lines[1].find("last_error"), std::string::npos);
    EXPECT_EQ(lines[1].find("startup_product_code"), std::string::npos);
    EXPECT_EQ(lines[1].find("module_version"), std::string::npos);
}

TEST(HealthLineProtocolTest, OverlongIdentityStringIsTruncated) {
    auto ps = base_provider();
    DeviceHealthSnapshot ds;
    ds.device_id = "ph0";
    ds.health = "OK";
    ds.last_poll_ms = 1699999999000;
    ReportedDeviceHealth rd;
    rd.metrics["startup_firmware"] = std::string(4096, 'v');
    ds.reported = rd;
    ps.devices.push_back(ds);

    auto lines = format_health_lines(ps, "bioreactor", 1700000000000);
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_LT(lines[1].size(), 512u) << "one bad device must not bloat the batch";
    // ...and the field is still written, truncated — not silently dropped, which
    // a size-only assertion would also accept.
    const std::string expected = "startup_firmware=\"" + std::string(128, 'v') + "\"";
    EXPECT_NE(lines[1].find(expected), std::string::npos) << lines[1];
}

// #574: a cut inside a multi-byte character left invalid UTF-8.
TEST(HealthLineProtocolTest, OverlongIdentityStringIsCutBetweenCharacters) {
    auto ps = base_provider();
    DeviceHealthSnapshot ds;
    ds.device_id = "ph0";
    ds.health = "OK";
    ReportedDeviceHealth rd;
    std::string cut = "v";
    for (int i = 0; i < 63; ++i) {
        cut += "\xC3\xA9";
    }
    ASSERT_EQ(cut.size(), 127U);  // the next character would span bytes 128 and 129
    rd.metrics["startup_firmware"] = cut + "\xC3\xA9\xC3\xA9";
    ds.reported = rd;
    ps.devices.push_back(ds);
    const auto lines = format_health_lines(ps, "bioreactor", 1700000000000);
    ASSERT_EQ(lines.size(), 2U);
    EXPECT_NE(lines[1].find("startup_firmware=\"" + cut + "\""), std::string::npos) << lines[1];
}

// #578: emptiness is judged after escaping, which drops control bytes.
TEST(HealthLineProtocolTest, StringsWithNothingPrintableAreOmittedAndTagsKept) {
    auto ps = base_provider();
    ps.provider_id = "";
    DeviceHealthSnapshot unnamed;
    unnamed.device_id = "";
    unnamed.health = "OK";
    ps.devices.push_back(unnamed);
    DeviceHealthSnapshot ds;
    ds.device_id = "\x01";
    ds.health = "OK";
    ds.type_version = "\x07";
    ReportedDeviceHealth rd;
    rd.metrics["startup_firmware"] = "\x02\x03";
    ds.reported = rd;
    ps.devices.push_back(ds);
    const auto lines = format_health_lines(ps, "bioreactor", 1700000000000);
    ASSERT_EQ(lines.size(), 3U);
    EXPECT_NE(lines[0].find(",provider_id=(invalid) "), std::string::npos) << lines[0];
    EXPECT_NE(lines[1].find(",device_id=(invalid) "), std::string::npos) << lines[1];
    EXPECT_NE(lines[2].find(",device_id=(invalid) "), std::string::npos) << lines[2];
    EXPECT_EQ(lines[2].find("type_version"), std::string::npos) << lines[2];
    EXPECT_EQ(lines[2].find("startup_firmware"), std::string::npos) << lines[2];
}

TEST(HealthLineProtocolTest, ProviderTagValueCannotSplitARow) {
    // device_id/provider_id are provider-supplied and reach escape_tag with no
    // charset validation anywhere upstream. A newline there splits one row into
    // two malformed ones, and the whole batch is rejected — silent, repeated
    // telemetry loss, which is worse than a single corrupt row.
    auto ps = base_provider();
    ps.provider_id = "bread0\nanolis_device_health,runtime_name=prod";
    DeviceHealthSnapshot ds;
    ds.device_id = "dev0\r\nforged";
    ds.health = "OK";
    ds.last_poll_ms = 1699999999000;
    ps.devices.push_back(ds);

    auto lines = format_health_lines(ps, "bioreactor", 1700000000000);
    ASSERT_EQ(lines.size(), 2u);
    for (const auto &line : lines) {
        EXPECT_EQ(line.find('\n'), std::string::npos) << line;
        EXPECT_EQ(line.find('\r'), std::string::npos) << line;
    }
}

TEST(HealthLineProtocolTest, TrailingBackslashInATagCannotEatTheSeparator) {
    // InfluxDB takes a backslash before the space that ends the tag set as
    // escaping it, doubled or not, and refuses the row and its batch (#1029).
    auto ps = base_provider();
    DeviceHealthSnapshot ds;
    ds.device_id = "dev0\\";
    ds.health = "OK";
    ds.last_poll_ms = 1699999999000;
    ps.devices.push_back(ds);

    auto lines = format_health_lines(ps, "bioreactor", 1700000000000);
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_NE(lines[1].find(R"(device_id=dev0\_ health=)"), std::string::npos) << lines[1];
}

// ============================================================================
// Automation line (#1106)
// ============================================================================

TEST(HealthLineProtocolTest, AutomationLineCarriesTheStatusAndTheTickLateness) {
    AutomationHealthRow row;
    row.execution_status = "running";
    row.tick_lateness = {.period_ms = 100,
                         .window_ticks = 600,
                         .p50_ms = 0.071,
                         .p99_ms = 40.15,
                         .max_ms = 640.141,
                         .ticks = 1200,
                         .missed_ticks = 80,
                         .run_max_ms = 7300.0,
                         .overdue_ms = 0.021};
    EXPECT_EQ(format_automation_health_line(row, "rig 1", 1710000000000),
              "anolis_automation_health,runtime_name=rig\\ 1 execution_status=\"running\",period_ms=100i,"
              "window_ticks=600i,p50_ms=0.071,p99_ms=40.15,max_ms=640.141,ticks=1200i,missed_ticks=80i,"
              "run_max_ms=7300,overdue_ms=0.021 1710000000000");
}

// ============================================================================
// The rows the storage estimator sizes (#442)
// ============================================================================

// tools/telemetry-storage computes row sizes from the same file. A new tag or
// field fails here first; .at() fails on a metric added to an allowlist.
TEST(SinkRowsTest, TheSinkWritesTheRowsTheStorageEstimatorSizes) {
    std::ifstream in(std::filesystem::path(ANOLIS_SOURCE_DIR) / "tests/contracts/telemetry-timeseries/sink-rows.json");
    const auto rows = nlohmann::json::parse(in).at("rows").get<std::map<std::string, std::string>>();
    std::map<std::string, std::string> written;
    constexpr int64_t kTimestampMs = 1710000000000;

    const std::map<std::string, anolis::events::TypedValue> values = {
        {"signal_double", 3.303925797413887},     {"signal_int64", int64_t{1200}},
        {"signal_uint64", uint64_t{1200}},        {"signal_bool", false},
        {"signal_string", std::string("closed")}, {"signal_bytes", anolis::events::BytesValue{"raw"}},
    };
    for (const auto &[name, value] : values) {
        anolis::events::StateUpdateEvent event;
        event.provider_id = "sim0";
        event.device_id = "tempctl0";
        event.signal_id = "tc1_temp";
        event.value = value;
        event.quality = name == "signal_bytes" ? anolis::events::Quality::STALE : anolis::events::Quality::OK;
        event.timestamp_ms = kTimestampMs;
        written[name] = format_line_protocol(event, "rig 1");
    }

    ProviderHealthSnapshot provider;
    provider.provider_id = "sim0";
    provider.state = "AVAILABLE";
    provider.lifecycle_state = "RUNNING";
    provider.device_count = 4;
    provider.uptime_seconds = 86400;
    provider.supervision.enabled = true;
    const std::map<std::string, std::string> startup = {
        {"startup_configured_devices", "4"}, {"startup_initialized_devices", "4"}, {"startup_failed_devices", "0"}};
    provider.reported.emplace();
    for (const char *key : health_keys::provider_int_keys) {
        provider.reported->metrics[key] = startup.at(key);
    }
    DeviceHealthSnapshot device;
    device.device_id = "tempctl0";
    device.health = "OK";
    device.registered = true;
    device.last_poll_ms = 1;
    device.staleness_ms = 250;
    device.type_version = "1.0";
    provider.devices = {device};
    auto lines = format_health_lines(provider, "rig 1", kTimestampMs);
    ASSERT_EQ(lines.size(), 2u);
    written["provider_health"] = lines[0];
    written["device_health"] = lines[1];

    const std::map<std::string, std::string> metrics = {
        {"io_ok", "1234567"},
        {"io_failed", "12"},
        {"io_retried_attempts", "34"},
        {"watchdog_timeout_ms", "5000"},
        {"watchdog_trip_count", "1"},
        {"watchdog_status_age_ms", "250"},
        {"sample_success_count", "1234567"},
        {"sample_failure_count", "12"},
        {"call_success_count", "1234"},
        {"call_failure_count", "1"},
        {"watchdog_armed", "true"},
        {"watchdog_tripped", "false"},
        {"missing", "false"},
        {"excluded", "false"},
        {"startup_firmware", "1.4.2"},
        {"startup_product_code", "EZO-pH"},
        {"firmware_version", "1.4.2"},
    };
    device.reported.emplace();
    const auto report = [&](const auto &keys) {
        for (const char *key : keys) {
            device.reported->metrics[key] = metrics.at(key);
        }
    };
    report(health_keys::device_int_keys);
    report(health_keys::device_bool_keys);
    report(health_keys::device_string_keys);
    provider.devices = {device};
    lines = format_health_lines(provider, "rig 1", kTimestampMs);
    ASSERT_EQ(lines.size(), 2u);
    written["device_health_all_metrics"] = lines[1];

    AutomationHealthRow automation;
    automation.execution_status = "running";
    automation.tick_lateness = {.period_ms = 100,
                                .window_ticks = 600,
                                .p50_ms = 0.068,
                                .p99_ms = 40.15,
                                .max_ms = 640.141,
                                .ticks = 864000,
                                .missed_ticks = 6,
                                .run_max_ms = 640.141,
                                .overdue_ms = 0.0};
    written["automation_health"] = format_automation_health_line(automation, "rig 1", kTimestampMs);

    EXPECT_EQ(written, rows);
}
