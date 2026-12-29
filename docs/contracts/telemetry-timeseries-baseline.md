# Telemetry Timeseries Baseline

Status: Locked (`v1`) with release-artifact distribution path implemented.

## Purpose

Freeze the telemetry row contract used between runtime emission (`anolis_signal`) and telemetry exporter query/normalization logic.

## Canonical Artifacts

1. Machine schema: `schemas/telemetry/telemetry-timeseries.schema.v1.json`
2. Contract fixtures: `tests/contracts/telemetry-timeseries/examples/`
3. Fixture manifest: `tests/contracts/telemetry-timeseries/examples/manifest.yaml`
4. Contract validator: `tests/contracts/telemetry-timeseries/validate-telemetry-timeseries.py`
5. Runtime emission implementation: `core/telemetry/influx_sink.hpp`
6. Runtime emission unit coverage: `tests/unit/influx_sink_test.cpp`

## Scope

This baseline covers only measurement `anolis_signal`.

Out of scope in this wave:

1. `mode_change`
2. `parameter_change`

The `anolis_provider_health` / `anolis_device_health` measurements have their
own companion baseline: `telemetry-health-timeseries-baseline.md`.

## Locked Contract Summary

## Measurement

1. `measurement` must be `anolis_signal`.

## Required tags

1. `runtime_name`
2. `provider_id`
3. `device_id`
4. `signal_id`

All required tags are non-empty strings. An id that is empty, or has
nothing left after escaping, is written as `(invalid)`. Escaping drops control
characters, except `\n`, `\r` and `\t`, which become two visible characters.
An id that ends in a backslash gets an `_` after it (`dev\` is stored as
`dev\_`), because InfluxDB refuses such a tag value and the whole batch with it.
Two ids that differ only in what is rewritten, such as `dev\` and `dev\_`, share
one series. An id with a backslash and a space, then `\=`, then a `"` still costs
its batch: InfluxDB reads that sequence as the start of a quoted string.

## Required fields

1. `quality` is required on every row.
2. `quality` values are limited to:
   - `OK`
   - `STALE`
   - `UNAVAILABLE`
   - `FAULT`

## Typed value fields

Typed value fields are:

1. `value_double`
2. `value_int`
3. `value_uint`
4. `value_bool`
5. `value_string`

Cardinality rule:

1. At most one typed value field may be present.
2. Zero typed value fields are allowed for exceptional runtime cases (for example non-finite doubles where runtime omits the value field and still emits quality).
3. A `bytes` signal's value is not written: its rows carry `quality` and no value field. Read the value over HTTP, which encodes it as base64.
4. A reading that arrives with no value is written the same way, `quality` and no value field, whether or not it sets the value's type. Releases up to 0.19.0 could write a value for one that had none: `value_string="<unknown>"` (#1063) or the type's zero (#1087).

## Timestamp

1. Runtime writes timestamp as epoch milliseconds (`timestamp_ms` in logical contract representation).

## Compatibility Rule

For this baseline wave:

1. Additive changes to optional metadata are backward-compatible.
2. Removing required keys or changing key semantics is breaking.

## Validation Gate

Run:

```bash
python3 tests/contracts/telemetry-timeseries/validate-telemetry-timeseries.py
```

The gate must remain green in CI.

## Distribution Note

Canonical source of truth:

1. `anolis` is schema source of truth.
2. release workflow publishes telemetry schema bundle and `telemetry-schema-manifest.json`.

Release-pinned consumer model (`anolis-telemetry-export`):

1. `scripts/sync-upstream-schema-from-release.py --tag vX.Y.Z` syncs vendored schema from release asset.
2. `scripts/verify-upstream-schema.py --require-release-artifact` validates lock, checksums, and asset parity.

Manual copy remains emergency-only fallback during transition.

## Change Rule

Update this baseline only in the same change that updates:

1. machine schema,
2. fixtures/validator expectations,
3. runtime/exporter contract behavior (if behavior changed).
