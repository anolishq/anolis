# Runtime Config Baseline

Status: Locked.

## Purpose

Freeze runtime YAML behavior used by `anolis-runtime --config` and `--check-config` so schema and validator changes stay aligned with implementation.

## Canonical Artifacts

1. Runtime model/defaults: `core/runtime/config.hpp`
2. Runtime loader/validation: `core/runtime/config.cpp`
3. CLI semantic gate: `core/src/main.cpp` (`--check-config`)
4. Runtime schema: `schemas/runtime/runtime-config.schema.json`
5. Contract validator: `tests/contracts/runtime-config/validate-runtime-configs.py`
6. Contract fixtures: `tests/contracts/runtime-config/`
7. Unit coverage: `tests/unit/config_test.cpp`

## Locked Behavior Summary

### Scope

1. Applies to runtime YAML consumed by `anolis-runtime`.
2. Targets `examples/**/anolis-runtime*.yaml` and `config/**/anolis-runtime*.yaml`.
3. Excludes provider-local YAML and telemetry-export YAML.

### Supported Top-Level Sections

1. `runtime`
2. `http`
3. `providers`
4. `polling`
5. `telemetry`
6. `logging`
7. `automation`
8. `safety`
9. `health`

### Compatibility Commitments

1. Unknown keys are warn-and-ignore (forward compatibility).
2. No deprecated alias is accepted.
3. Rejected legacy keys: `runtime.mode`, `automation.behavior_tree_path`, and
   the flat telemetry keys under `telemetry.*` (`influx_*`, `batch_size`,
   `flush_interval_ms`).
4. Runtime parser behavior (`yaml-cpp`) is authoritative for semantic edge cases.

### Key Validation Invariants

1. Runtime timeout bounds:
   - `500 <= shutdown_timeout_ms <= 30000`
   - `5000 <= startup_timeout_ms <= 300000`
2. HTTP invariants:
   - valid port range, `thread_pool_size >= 1`
   - wildcard origin forbidden when credentials are enabled
   - `tls_cert_path` and `tls_key_path` set together or not at all
   - these apply unless `http.enabled` is explicitly `false`
3. Providers:
   - non-empty provider list, unique IDs, required command
   - timeout lower bounds (`timeout_ms`, `hello_timeout_ms`, `ready_timeout_ms`)
4. Restart policy:
   - `max_attempts >= 1`
   - `backoff_ms` length equals `max_attempts`
5. Polling/logging validity:
   - `polling.interval_ms >= 100`
   - `polling.min_rates` entries name a `provider_id/device_id` handle of a
     declared provider and a signal id, each signal at most once, with
     `min_hz > 0`, and `1000 / polling.interval_ms >= min_hz`
   - logging level in `debug|info|warn|error`
   - `health.staleness.warn_after_ms`/`stale_after_ms` are `>= 0` (`0` = derive
     from cadence); when both are positive, `stale_after_ms > warn_after_ms`
   - `health.excluded_signals` entries name a `provider_id/device_id` handle of a
     declared provider at most once, with at least one non-empty signal id
6. Automation:
   - behavior tree path required when enabled
   - `tick_rate_hz` bounded
   - `max_consecutive_call_failures` at least 1
   - parameter type/default consistency
   - mode-transition-hook structure and enum validation
7. Safety:
   - `safety.on_startup` in `safe_state|leave` (default `safe_state`)
   - the `safety.stop_chain` status signal and devices name a declared provider

## Validation Gates

Run both layers:

1. Schema and fixture validation:
   - `python3 tests/contracts/runtime-config/validate-runtime-configs.py`
2. Runtime semantic validation:
   - `anolis-runtime --check-config <runtime-yaml>`

CI must keep these green together.

The release's runtime-config bundle holds the validator and its fixtures. Run
from an extracted bundle, it checks the fixtures against the schema, and also
runs `--check-config` on them when given `--runtime-bin <path>`.

## Drift Notes and Change Rule

1. Do not change schema-only behavior without matching runtime loader semantics.
2. Do not change runtime loader semantics without updating schema/tests/baseline in the same change.
3. Additive compatibility is preferred; tightening validation requires explicit migration notes.
