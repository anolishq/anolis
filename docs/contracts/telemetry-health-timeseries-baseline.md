# Telemetry Health Timeseries Baseline

Status: Locked (`v1`), additive companion to the telemetry timeseries baseline.

## Purpose

Freeze the row contracts for runtime health ingestion into InfluxDB
(anolishq/anolis#203): the `anolis_provider_health`, `anolis_device_health` and
`anolis_automation_health` measurements written by the runtime's health
snapshot task. The first two are the retained/dashboardable form of the same
view `GET /v0/providers/health` serves; both derive from one collector
(`core/health/health_snapshot.cpp`) so they cannot drift. The third is
`tick_lateness` of `GET /v0/automation/status` (#1106), from the same snapshot
of the automation engine.

## Canonical Artifacts

1. Machine schema: `schemas/telemetry/telemetry-health-timeseries.schema.v1.json`
2. Contract fixtures: `tests/contracts/telemetry-health-timeseries/examples/`
3. Fixture manifest: `tests/contracts/telemetry-health-timeseries/examples/manifest.yaml`
4. Contract validator: `tests/contracts/telemetry-timeseries/validate-telemetry-timeseries.py`
   (shared; pass `--manifest tests/contracts/telemetry-health-timeseries/examples/manifest.yaml`)
5. Runtime emission implementation: `core/telemetry/health_line_protocol.hpp`,
   `core/telemetry/health_snapshot_task.cpp`
6. Runtime emission unit coverage: `tests/unit/health_line_protocol_test.cpp`

## Locked Contract Summary

### `anolis_provider_health`

1. Tags (exactly): `runtime_name`, `provider_id` — non-empty strings.
2. Required fields: `state` (`AVAILABLE|UNAVAILABLE`), `lifecycle_state`
   (`RUNNING|RECOVERING|RESTARTING|CIRCUIT_OPEN|DOWN`), `degraded` (bool),
   `failed_device_count`, `device_count`, `uptime_seconds`,
   `supervision_enabled`, `attempt_count`, `crash_detected`, `circuit_open`.
3. Optional fields (present when the provider reports them):
   `startup_configured_devices`, `startup_initialized_devices`,
   `startup_failed_devices`.

### `anolis_device_health`

1. Tags (exactly): `runtime_name`, `provider_id`, `device_id` — non-empty
   strings.
2. Required fields: `health` (`OK|WARNING|STALE|FAULT|UNAVAILABLE|UNKNOWN`),
   `registered` (bool).
3. `staleness_ms`, `stale_signal_count`, and `fault_signal_count` are present
   only once the device has actually been polled: a missing/never-polled device
   must not read as 0 ms fresh with zero degraded signals. The two counts
   (integers, ≥ 0) tally cached signals that are freshness-stale (degraded
   or unset quality, or older than their effective `stale_after_ms`) vs `QUALITY_FAULT`;
   a non-zero `fault_signal_count` is why a freshly-polled device reads `FAULT`
   (#220).
4. `type_version` (string, non-empty) is present when the provider declared one
   in its inventory descriptor, and omitted entirely otherwise — never written
   empty. Per the device-provider protocol this is the device **type schema**
   version, which identifies the type contract and is *not* required to track
   the firmware build; do not read it as a firmware revision. A provider that
   wants its firmware attributable reports it as an allowlisted identity string
   (below).
5. Identity is carried as **fields, not tags**. As tags they would fork the
   series on every firmware change, orphaning exactly the history they exist to
   connect. The provider's wider descriptor tag map is deliberately *not*
   written here — those keys are provider-chosen and unbounded, and line
   protocol keys must not be. It is served on `GET /v0/providers/health`,
   bounded: at most 32 tags, keys over 128 bytes dropped, and values truncated
   to 128 bytes on a UTF-8 boundary.
6. Optional typed metric fields, parsed from the provider's `metrics` map
   using a strict allowlist:
   - integers: `io_ok`, `io_failed`, `io_retried_attempts`,
     `watchdog_timeout_ms`, `watchdog_trip_count`, `watchdog_status_age_ms`,
     `sample_success_count`, `sample_failure_count`, `call_success_count`,
     `call_failure_count`. `watchdog_status_age_ms` is the age of the reading
     the other `watchdog_*` fields carry: a provider may report a cached
     reading, and keeps reporting its last good one after later reads fail, so
     an armed or tripped value is current only while its age is small.
   - booleans: `watchdog_armed`, `watchdog_tripped`, `missing`, `excluded`
   - identity strings: `startup_firmware`, `startup_product_code`,
     `firmware_version` — non-empty, truncated to at most 128 bytes
     between UTF-8 characters, omitted when absent or empty. `firmware_version` is in the SDK's reserved-key
     vocabulary (`docs/metrics.md`, Identity strings); `startup_firmware` and
     `startup_product_code` are unreserved, with no decision on them yet.
7. Every provider-supplied string is escaped for line protocol — **tag values
   as well as string fields**, since `device_id` and `signal_id` are
   provider-chosen and unvalidated, and `provider_id` (runtime config
   `providers[].id`) is checked only for being non-empty and unique. In field
   values `"` and `\` are backslash-escaped; in tag values `,`, `=` and space are. In both, `\n`,
   `\r` and `\t` are rewritten to their two-character forms and other C0/DEL
   bytes are dropped: line protocol is newline-delimited, so a raw newline
   would split one row into two malformed ones and cost the whole batch. A
   backslash in a tag value is written as it is, and one at the end or just
   before a `,`, `=` or space gets an `_` after it, since it would pair with what
   follows it. A tag value
   with nothing left after that is written as `(invalid)`, since an empty one
   would cost the batch too, and a string field with nothing left is omitted.

### `anolis_automation_health`

1. Tag (exactly): `runtime_name`, a non-empty string.
2. Required fields:
   - `execution_status` (string), as in `GET /v0/automation/status`
   - integers: `period_ms`, `window_ticks`, `ticks`, `missed_ticks`
   - floats, in milliseconds: `p50_ms`, `p99_ms`, `max_ms`, `run_max_ms`,
     `overdue_ms`
3. Lateness is how far a tick started after its nominal time. `p50_ms`,
   `p99_ms` and `max_ms` are over the run's latest `window_ticks` ticks, at most
   60 s' worth; `ticks`, `missed_ticks` and `run_max_ms` are over the run, one
   entry to AUTO.
4. `missed_ticks` counts the ticks that had not started when the next was due.
   Those a stall held up still ran, late. Those due while a transition out of
   AUTO waited for its before-hooks, and was then refused, never ran. It can
   exceed `ticks`.
5. **Live or stale.** The numbers are current while `execution_status` is
   `running` or `blocked`. In any other row they are the last run's, repeated
   until AUTO is entered again: filter those rows out to chart lateness. The
   first row after AUTO is entered can still carry them, if it was sampled
   before the new run's first tick, normally at most one `period_ms`. The
   exception is `overdue_ms`, which is measured at each row. On a healthy
   runtime it can be a fraction of a millisecond, more often at a high tick
   rate. With `execution_status` `idle`, a value that grows from row to row
   means that AUTO was left and its last tick still hangs. One row with a high
   value does not: for up to one period after a transition out of AUTO that
   waited for its hooks, it still gives the time they took.
6. No row is written before the first tick, or without automation.
7. A stall in the run's last tick is in `run_max_ms` and `missed_ticks` once
   that tick returns or throws, not in `max_ms`, but only if the mode was still
   AUTO then. If AUTO was left while the tick hung, the stall is in `overdue_ms`
   only, and only if a row was sampled while it lasted; `mode_change` marks the
   end of the run. The same holds for ticks passed over during a transition out
   of AUTO that went through.
8. On Linux, time the machine spends suspended is in no field: the clock used,
   `CLOCK_MONOTONIC`, does not count it (`clock_gettime(2)`).

### Allowlist rule

Provider metrics arrive as an untyped string-to-string map. Only allowlisted
keys are written, parsed strictly to their declared type (base-10 integers;
exactly `true`/`false` booleans). Unknown keys and unparseable values are
skipped, never stringly dumped — schema and series cardinality stay honest.
The allowlist follows the reserved-key vocabulary in
`anolis-provider-sdk docs/metrics.md`, watchdog keys included. The
counter semantics (cumulative, monotonic per provider-process lifetime,
magnitudes not comparable across providers) are defined there.

### Tag cardinality guard

The tag key-sets are closed (`additionalProperties: false`): adding any tag
(e.g. `run_id`) is a breaking change, mirroring the `anolis_signal` rule.

### Timestamp

One snapshot timestamp (epoch milliseconds) is applied to every provider and
device row of a snapshot. The automation row is sampled and queued before the
provider round-trips, which a hung provider can delay, and has its own, earlier
timestamp.

### Cadence

Controlled by `telemetry.health_interval_ms` (default 15000, `0` disables).
Each snapshot is a live ADPP GetHealth round-trip per provider — a provider
may answer with a live device query per device — so the cadence is a
deliberate cost decision, not a free parameter.

## Compatibility Rule

1. Additive optional fields are backward-compatible.
2. Removing required keys, changing key semantics, or widening the tag
   key-set is breaking.

## Validation Gate

```bash
python3 tests/contracts/telemetry-timeseries/validate-telemetry-timeseries.py \
  --manifest tests/contracts/telemetry-health-timeseries/examples/manifest.yaml
```

The gate must remain green in CI.

## Distribution Note

Ships inside the same release artifact as the signal contract
(`anolis-<version>-telemetry-schema.tar.gz`). The `anolis_signal` v1 schema
file is untouched by this baseline; consumers pinning it by checksum are
unaffected.

## Change Rule

Update this baseline only in the same change that updates:

1. machine schema,
2. fixtures/validator expectations,
3. runtime emission behavior (if behavior changed).
