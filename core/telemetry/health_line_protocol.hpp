#pragma once

/**
 * @file health_line_protocol.hpp
 * @brief InfluxDB line-protocol formatting for health snapshots (#203).
 *
 * Formats `health::ProviderHealthSnapshot` into two measurements,
 * and the automation status into a third:
 *
 * - anolis_provider_health
 *   Tags: runtime_name, provider_id
 *   Fields: state, lifecycle_state, degraded, failed_device_count,
 *           device_count, uptime_seconds, supervision_enabled, attempt_count,
 *           crash_detected, circuit_open, plus allowlisted provider-reported
 *           startup counters.
 *
 * - anolis_device_health
 *   Tags: runtime_name, provider_id, device_id
 *   Fields: health, registered, staleness_ms + stale_signal_count +
 *           fault_signal_count (only once the device has been polled), plus
 *           allowlisted provider-reported metrics.
 *
 * - anolis_automation_health
 *   Tags: runtime_name
 *   Fields: execution_status and the tick lateness fields of
 *           `GET /v0/automation/status` (#1106).
 *
 * A new kind of row needs the storage estimator too
 * (tools/telemetry-storage/telemetry_storage.py): no test fails for one added.
 *
 * Provider-reported metrics arrive as an untyped string->string map. Only
 * keys in the allowlists below are written, parsed strictly to their declared
 * type; unknown keys and unparseable values are skipped so schema and series
 * cardinality stay honest. The counter allowlists follow the reserved-key
 * vocabulary in anolis-provider-sdk docs/metrics.md, watchdog keys included.
 * The identity-string allowlist does NOT — those keys are not reserved
 * upstream yet; see the note on device_string_keys.
 */

#include <array>
#include <cstdint>
#include <format>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "../automation/tick_lateness.hpp"
#include "../health/health_metrics.hpp"
#include "../health/health_snapshot.hpp"
#include "influx_sink.hpp"  // escape_tag / escape_field_string

namespace anolis {
namespace telemetry {

namespace health_keys {

// Device-level integer counters (SDK metrics.md vocabulary).
inline constexpr std::array<const char *, 10> device_int_keys = {
    "io_ok",
    "io_failed",
    "io_retried_attempts",
    "watchdog_timeout_ms",
    "watchdog_trip_count",
    "watchdog_status_age_ms",
    "sample_success_count",
    "sample_failure_count",
    "call_success_count",
    "call_failure_count",
};

// Device-level booleans.
inline constexpr std::array<const char *, 4> device_bool_keys = {
    "watchdog_armed",
    "watchdog_tripped",
    "missing",
    "excluded",
};

// Device-level identity strings. Distinct from the counters above: these are
// low-churn descriptive values, and the runtime had no string category at all,
// so a provider reporting its firmware through health metrics had it dropped on
// the floor: a startup_firmware value reached the HTTP surface and never the
// timeseries it needs to be attributable from.
//
// Unlike the counter allowlists above, these keys are NOT in the SDK's reserved
// vocabulary (anolis-provider-sdk docs/metrics.md). anolishq/anolis-provider-sdk#38
// reserves firmware_version; startup_firmware and startup_product_code are
// unreserved, with no decision on them yet. The list should move into
// metrics.md rather than grow here.
//
// Note what is deliberately absent: identity a provider publishes as
// descriptor *tags*, not metrics. Descriptor tags are by design never written
// to line protocol. Allowlisting them here would be dead code that reads as
// coverage.
inline constexpr std::array<const char *, 3> device_string_keys = {
    "startup_firmware",
    "startup_product_code",
    "firmware_version",
};

// Cap on any provider-supplied string written to line protocol. Values this
// long are a provider bug; truncating keeps one bad device from bloating every
// batch.
inline constexpr size_t kMaxStringFieldLen = 128;

// Provider-level integer counters (SDK startup diagnostics).
inline constexpr std::array<const char *, 3> provider_int_keys = {
    "startup_configured_devices",
    "startup_initialized_devices",
    "startup_failed_devices",
};

}  // namespace health_keys

namespace detail {

inline void append_allowlisted_metrics(std::ostringstream &line, const std::map<std::string, std::string> &metrics,
                                       const char *const *int_keys, size_t int_key_count, const char *const *bool_keys,
                                       size_t bool_key_count) {
    for (size_t i = 0; i < int_key_count; ++i) {
        auto it = metrics.find(int_keys[i]);
        if (it == metrics.end()) continue;
        int64_t value = 0;
        if (parse_metric_int(it->second, value)) {
            line << "," << int_keys[i] << "=" << value << "i";
        }
    }
    for (size_t i = 0; i < bool_key_count; ++i) {
        auto it = metrics.find(bool_keys[i]);
        if (it == metrics.end()) continue;
        bool value = false;
        if (parse_metric_bool(it->second, value)) {
            line << "," << bool_keys[i] << "=" << (value ? "true" : "false");
        }
    }
}

// A string field, left out when nothing of the value survives escaping.
inline void append_nonempty_string(std::ostringstream &line, const char *key, const std::string &value) {
    const std::string escaped = escape_field_string(value);
    if (!escaped.empty()) {
        line << "," << key << "=\"" << escaped << "\"";
    }
}

inline void append_allowlisted_strings(std::ostringstream &line, const std::map<std::string, std::string> &metrics,
                                       const char *const *string_keys, size_t string_key_count) {
    for (size_t i = 0; i < string_key_count; ++i) {
        auto it = metrics.find(string_keys[i]);
        if (it == metrics.end()) continue;
        append_nonempty_string(line, string_keys[i],
                               health::truncate_utf8(it->second, health_keys::kMaxStringFieldLen));
    }
}

}  // namespace detail

/**
 * @brief Format one provider snapshot (and its devices) as line protocol.
 *
 * @param timestamp_ms single snapshot timestamp applied to every line.
 */
inline std::vector<std::string> format_health_lines(const health::ProviderHealthSnapshot &ps,
                                                    const std::string &runtime_name, int64_t timestamp_ms) {
    std::vector<std::string> lines;
    lines.reserve(1 + ps.devices.size());

    {
        std::ostringstream line;
        line << "anolis_provider_health";
        line << ",runtime_name=" << escape_tag(runtime_name);
        line << ",provider_id=" << escape_tag(ps.provider_id);

        line << " state=\"" << escape_field_string(ps.state) << "\"";
        line << ",lifecycle_state=\"" << escape_field_string(ps.lifecycle_state) << "\"";
        line << ",degraded=" << (ps.degraded ? "true" : "false");
        line << ",failed_device_count=" << ps.failed_device_count << "i";
        line << ",device_count=" << ps.device_count << "i";
        line << ",uptime_seconds=" << ps.uptime_seconds << "i";
        line << ",supervision_enabled=" << (ps.supervision.enabled ? "true" : "false");
        line << ",attempt_count=" << ps.supervision.attempt_count << "i";
        line << ",crash_detected=" << (ps.supervision.crash_detected ? "true" : "false");
        line << ",circuit_open=" << (ps.supervision.circuit_open ? "true" : "false");

        if (ps.reported) {
            detail::append_allowlisted_metrics(line, ps.reported->metrics, health_keys::provider_int_keys.data(),
                                               health_keys::provider_int_keys.size(), nullptr, 0);
        }

        line << " " << timestamp_ms;
        lines.push_back(line.str());
    }

    for (const auto &ds : ps.devices) {
        std::ostringstream line;
        line << "anolis_device_health";
        line << ",runtime_name=" << escape_tag(runtime_name);
        line << ",provider_id=" << escape_tag(ps.provider_id);
        line << ",device_id=" << escape_tag(ds.device_id);

        line << " health=\"" << escape_field_string(ds.health) << "\"";
        line << ",registered=" << (ds.registered ? "true" : "false");
        // staleness_ms + per-signal counts only once the device has actually
        // been polled: a missing/never-polled device must not read as 0 ms
        // fresh with zero degraded signals.
        if (ds.last_poll_ms > 0) {
            line << ",staleness_ms=" << ds.staleness_ms << "i";
            line << ",stale_signal_count=" << ds.stale_signal_count << "i";
            line << ",fault_signal_count=" << ds.fault_signal_count << "i";
        }

        // Device identity, so a stored result can be attributed to what was
        // actually installed (bread#126). Fields rather than tags: making
        // identity a tag would fork the series on every firmware change,
        // orphaning the history it exists to connect.
        //
        // type_version is the device *type schema* version the provider
        // declares (protocol types.proto), not necessarily its firmware
        // revision — a provider that wants its firmware attributable reports it
        // through the allowlisted identity metrics below. The descriptor tag map
        // is deliberately not written here: those keys are provider-chosen and
        // unbounded, and line protocol keys must not be.
        detail::append_nonempty_string(line, "type_version", ds.type_version);

        if (ds.reported) {
            detail::append_allowlisted_metrics(
                line, ds.reported->metrics, health_keys::device_int_keys.data(), health_keys::device_int_keys.size(),
                health_keys::device_bool_keys.data(), health_keys::device_bool_keys.size());
            detail::append_allowlisted_strings(line, ds.reported->metrics, health_keys::device_string_keys.data(),
                                               health_keys::device_string_keys.size());
        }

        line << " " << timestamp_ms;
        lines.push_back(line.str());
    }

    return lines;
}

/// The automation status as the anolis_automation_health row carries it (#1106).
struct AutomationHealthRow {
    std::string execution_status;
    automation::TickLatenessView tick_lateness;
};

inline std::string format_automation_health_line(const AutomationHealthRow &row, const std::string &runtime_name,
                                                 int64_t timestamp_ms) {
    const auto &late = row.tick_lateness;
    return std::format(
        "anolis_automation_health,runtime_name={} execution_status=\"{}\",period_ms={}i,window_ticks={}i,p50_ms={},"
        "p99_ms={},max_ms={},ticks={}i,missed_ticks={}i,run_max_ms={},overdue_ms={} {}",
        escape_tag(runtime_name), escape_field_string(row.execution_status), late.period_ms, late.window_ticks,
        late.p50_ms, late.p99_ms, late.max_ms, late.ticks, late.missed_ticks, late.run_max_ms, late.overdue_ms,
        timestamp_ms);
}

}  // namespace telemetry
}  // namespace anolis
