#pragma once

/**
 * @file health_snapshot.hpp
 * @brief Shared provider/device health snapshot collection (#203).
 *
 * Single source of truth for the health view served by
 * `GET /v0/providers/health` and ingested into InfluxDB as the
 * `anolis_provider_health` / `anolis_device_health` measurements. The HTTP
 * handler serializes these structs to JSON; the telemetry layer formats them
 * as line protocol. Both surfaces must derive from this collector so they
 * cannot drift.
 */

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace anolis {

namespace provider {
class ProviderSupervisor;
}  // namespace provider
namespace registry {
class ProviderRegistry;
}  // namespace registry

namespace registry {
class DeviceRegistry;
}

namespace state {
class StateCache;
}

namespace health {

/**
 * @brief `value` cut to at most `max_bytes` bytes, never inside a UTF-8 character.
 *
 * Half a character is invalid UTF-8. nlohmann::json::dump() throws
 * type_error.316 on it, which the HTTP layer turns into a 500 for the whole
 * /v0/providers/health response, and the telemetry sink would send a body that
 * does not match the charset it declares (#574).
 */
inline std::string truncate_utf8(const std::string &value, std::size_t max_bytes) {
    if (value.size() <= max_bytes) {
        return value;
    }
    std::size_t cut = max_bytes;
    // Walk back off any continuation bytes (0b10xxxxxx) to a boundary.
    while (cut > 0 && (static_cast<unsigned char>(value[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    return value.substr(0, cut);
}

/**
 * @brief Cadence-derived device-liveness staleness policy (#220, D7 phase 1).
 *
 * The device `health` liveness tiers were historically a hardcoded 2s/5s wall
 * clock on time-since-last-successful-poll. A healthy but *serialized* bus
 * (e.g. ~900ms + ~600-900ms per read => ~1.5-1.8s/cycle at N=2) structurally
 * exceeds a 2s wall clock and flapped STALE (observed live). The bound is now
 * derived from the poll cadence and the provider's device count so it scales
 * with the real cycle cost, with absolute overrides for odd buses.
 */
struct StalenessPolicy {
    StalenessPolicy() = default;
    // A constructor rather than aggregate init, so the three-int form callers
    // use does not leave excluded_signals as a "missing initializer".
    StalenessPolicy(int poll_interval, int warn_after, int stale_after)
        : poll_interval_ms(poll_interval), warn_after_ms(warn_after), stale_after_ms(stale_after) {}

    int poll_interval_ms = 500;  // background poll period (runtime `polling.interval_ms`)
    int warn_after_ms = 0;       // explicit override; 0 => derive from cadence
    int stale_after_ms = 0;      // explicit override; 0 => derive from cadence
    // Signals left out of the device health rollup, by `provider_id/device_id`
    // (#325, runtime `health.excluded_signals`). They are still polled, served
    // and sent to telemetry; only the health string and its counts skip them.
    std::map<std::string, std::set<std::string>> excluded_signals;
};

/** @brief Resolved WARNING/STALE liveness thresholds for one provider. */
struct StalenessBounds {
    int64_t warn_ms;
    int64_t stale_ms;
};

// Derivation constants (see resolve_staleness_bounds). Chosen so that the
// default policy at one device @ 500ms reproduces the historical 2000/5000
// ladder exactly (zero regression for fast buses); bounds only loosen as the
// serialized cycle grows.
inline constexpr int kStalenessWarnCycles = 3;
inline constexpr int kStalenessStaleCycles = 8;
inline constexpr int64_t kStalenessWarnFloorMs = 2000;
inline constexpr int64_t kStalenessStaleFloorMs = 5000;

/**
 * @brief Resolve the WARNING/STALE liveness thresholds for a provider.
 *
 * cycle_budget = poll_interval_ms * max(1, device_count)  (serialized worst case)
 * warn  = override>0 ? override : max(kStalenessWarnCycles  * cycle_budget, kStalenessWarnFloorMs)
 * stale = override>0 ? override : max(kStalenessStaleCycles * cycle_budget, kStalenessStaleFloorMs)
 * warn  = min(warn, stale)  (ordering clamp)
 */
StalenessBounds resolve_staleness_bounds(const StalenessPolicy &policy, size_t device_count);

/**
 * @brief Effective per-signal age bound in ms (#220, D7 phase 2).
 *
 * `max(declared_ms, liveness_stale_ms)`. The per-signal *age* freshness check
 * must never fire before the cadence-derived liveness STALE bound, or it would
 * re-introduce the false-STALE storm phase 1 fixed (a serialized bus whose
 * signals are legitimately ~one cycle old). So the liveness stale bound is the
 * floor; a provider's declared `stale_after_ms` only *extends* trust beyond it.
 * The age path therefore adds STALE only for a genuinely stuck/old cached
 * sample (signal age >> poll age); a proto3-unset (0) declared value simply
 * inherits the liveness bound (never instant-stale). Degraded *quality*
 * (STALE/UNKNOWN/FAULT) is provider-authoritative and handled separately.
 */
int64_t effective_signal_stale_after_ms(uint32_t declared_ms, int64_t liveness_stale_ms);

/** @brief Provider-reported ADPP DeviceHealth entry (#185). */
struct ReportedDeviceHealth {
    std::string state;  // adpp DeviceHealth::State name, e.g. "STATE_OK"
    std::string message;
    std::map<std::string, std::string> metrics;
    std::optional<int64_t> last_seen_epoch_ms;
};

struct DeviceHealthSnapshot {
    std::string device_id;
    std::string health = "UNKNOWN";  // OK | WARNING | STALE | FAULT | UNAVAILABLE | UNKNOWN
    uint64_t last_poll_ms = 0;
    uint64_t staleness_ms = 0;
    bool registered = true;
    // Per-signal freshness/quality rollup (#220 phase 2): how many cached
    // signals are FAULT-quality vs freshness-stale (degraded quality or older
    // than their effective stale_after_ms). Populated whenever a DeviceState
    // exists; they explain the FAULT/STALE health string.
    uint32_t stale_signal_count = 0;
    uint32_t fault_signal_count = 0;
    // Device identity as the provider declared it in its inventory descriptor
    // (bread#126). The runtime used to read exactly two tags — hw.bus_path and
    // hw.i2c_address, for ownership validation — and drop the rest, so a
    // provider that published its device's firmware revision had it discarded
    // on arrival. A bench result then could not be attributed to a firmware
    // build at all. Carried through verbatim: no key here means anything
    // particular to the runtime, which must hold no provider-specific
    // knowledge.
    std::string type_version;
    std::map<std::string, std::string> descriptor_tags;
    std::optional<ReportedDeviceHealth> reported;
};

/** @brief Provider-reported ADPP ProviderHealth block (#185). */
struct ReportedProviderHealth {
    std::string state;  // adpp ProviderHealth::State name
    std::string message;
    std::map<std::string, std::string> metrics;
};

struct SupervisionView {
    bool enabled = false;
    int attempt_count = 0;
    int max_attempts = 0;
    bool crash_detected = false;
    bool circuit_open = false;
    std::optional<int64_t> next_restart_in_ms;
};

struct ProviderHealthSnapshot {
    std::string provider_id;
    std::string state;  // AVAILABLE | UNAVAILABLE
    std::string lifecycle_state;
    std::optional<int64_t> last_seen_ago_ms;
    int64_t uptime_seconds = 0;
    size_t device_count = 0;
    bool degraded = false;
    int failed_device_count = 0;
    std::optional<ReportedProviderHealth> reported;
    SupervisionView supervision;
    std::vector<DeviceHealthSnapshot> devices;
};

/**
 * @brief Entries of `health.excluded_signals` that match nothing in the registry (#325).
 *
 * One line per device handle that is not registered, and one per signal id the
 * registered device does not declare. A typo otherwise excludes nothing and the
 * device keeps reading FAULT or STALE with no hint why. The caller logs them.
 */
std::vector<std::string> unmatched_excluded_signals(
    const std::map<std::string, std::set<std::string>> &excluded_signals, const registry::DeviceRegistry &registry);

/**
 * @brief How long collect_providers_health() waits for a provider session
 * that another call holds before leaving that provider's report out (#411).
 *
 * Long enough for an ordinary in-flight read on a serialized bus, short
 * enough that a call stuck until its timeout does not hold up the health
 * endpoint or the health snapshot task.
 */
inline constexpr std::chrono::milliseconds kGetHealthSessionWait{250};

/**
 * @brief Collect the full health view across all providers.
 *
 * Performs a live ADPP GetHealth round-trip per available provider (a
 * provider may answer with a live device query per device), so callers
 * choose the cadence deliberately.
 *
 * A provider whose session another call still holds after
 * kGetHealthSessionWait has no `reported` block; its state and device rows
 * still come from availability and the state cache (#411).
 *
 * Each provider's availability and the clock are read after its GetHealth
 * returns, so a provider that goes unavailable while the call waits is
 * reported UNAVAILABLE and ages are measured at the answer, not the request.
 *
 * @param supervisor may be nullptr when supervision is disabled.
 * @param staleness_policy cadence-derived liveness bounds (#220).
 * @param fixed_now fixed time for deterministic tests; unset reads the clock.
 */
std::vector<ProviderHealthSnapshot> collect_providers_health(
    registry::ProviderRegistry &provider_registry, registry::DeviceRegistry &device_registry,
    state::StateCache &state_cache, provider::ProviderSupervisor *supervisor, const StalenessPolicy &staleness_policy,
    std::optional<std::chrono::system_clock::time_point> fixed_now = std::nullopt);

/**
 * @brief Devices with an ACTUATE function whose provider reports the
 *        SDK-reserved `watchdog_armed` health metric as "false" (#297).
 *
 * The firmware command watchdog is the backstop when the runtime or a provider
 * is lost. A disarmed one on a device that can actuate is worth a startup
 * warning. Absence of the key is "unknown" by the SDK contract
 * (anolis-provider-sdk docs/metrics.md), so only the exact value "false"
 * counts. A provider reports the key only for a configured watchdog it has
 * read, so a watchdog that was never configured is silent here too.
 *
 * The reading may be cached: `watchdog_status_age_ms`, when present, is its
 * age, and a provider keeps reporting its last good reading after later reads
 * fail (#732). A reading older than kWatchdogReadingMaxAgeMs, or whose age does
 * not parse, says nothing about the watchdog now. It is not checked, and an
 * actuating device with one is listed in `too_old` instead. A reading with no
 * age key is checked as before. One live GetHealth round-trip per available
 * provider. Report-only.
 */
inline constexpr int64_t kWatchdogReadingMaxAgeMs = 30000;

struct WatchdogArmedPreflight {
    std::vector<std::string> disarmed;  ///< "provider/device"
    std::vector<std::string> too_old;   ///< "provider/device (watchdog_status_age_ms=<value>)"
};

WatchdogArmedPreflight actuating_devices_with_watchdog_disarmed(registry::ProviderRegistry &provider_registry,
                                                                const registry::DeviceRegistry &device_registry);

/**
 * @brief Startup warnings for devices whose reported `watchdog_timeout_ms` is
 *        under twice `polling.interval_ms` (#599).
 *
 * Polling is what keeps a device's firmware watchdog fed once the runtime is
 * running, so a timeout that one late poll can outrun trips the device in
 * ordinary running, and every later SET is refused until an operator clears
 * it. A trip is the safe direction, so this only warns. A missing, zero or
 * unparseable value makes no claim and stays quiet. One live GetHealth
 * round-trip per available provider. Report-only.
 *
 * @return one line per device, naming it, both values and what to change.
 */
std::vector<std::string> watchdog_timeouts_under_poll_margin(registry::ProviderRegistry &provider_registry,
                                                             const registry::DeviceRegistry &device_registry,
                                                             int polling_interval_ms);

/**
 * @brief The shortest `watchdog_timeout_ms` each provider's registered devices
 *        report, keyed by provider id (#831).
 *
 * The runtime gives StateCache half of it as the longest gap that provider may
 * go between polls: `polling.interval_ms` is the shortest gap, and a slow call
 * or read can stretch it. Values are read as watchdog_timeouts_under_poll_margin
 * reads them; a provider with no device reporting one is absent. One live
 * GetHealth round-trip per available provider.
 */
std::map<std::string, int64_t> shortest_watchdog_timeouts(registry::ProviderRegistry &provider_registry,
                                                          const registry::DeviceRegistry &device_registry);

}  // namespace health
}  // namespace anolis
