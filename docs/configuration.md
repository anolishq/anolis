# Runtime Configuration

Anolis runtime is configured with YAML.

Contract authority is machine-validated:

1. `schemas/runtime/runtime-config.schema.json`
2. `tests/contracts/runtime-config/validate-runtime-configs.py`
3. `anolis-runtime --check-config` (semantic/load-time checks)

Use this document for authoring workflow and operational guidance.

## Where Runtime YAML Lives

1. Checked-in examples: `examples/**/anolis-runtime*.yaml`
2. Machine realization configs: `anolis-projects/projects/{name}/config/anolis-runtime*.yaml`
3. Commissioning-generated outputs are managed in
   [`anolis-workbench`](https://github.com/anolishq/anolis-workbench)
   and are intentionally not tracked in this repository.

Out of scope for this contract:

1. Provider-local YAML (`provider-*.yaml`)
2. Telemetry-export tool YAML (`telemetry-export*.yaml`)

## Authoring Workflow

1. Start from a known profile (`manual`, `telemetry`, `automation`, `full` variants when available).
2. Edit runtime concerns only in runtime YAML.
3. Validate schema fixtures:
   - `python3 tests/contracts/runtime-config/validate-runtime-configs.py`
4. Validate runtime semantics:
   - `anolis-runtime --check-config <path>`
5. Run runtime normally after both checks pass.

## Minimal Runtime Skeleton

<!-- validate: runtime-config -->

```yaml
runtime:
  name: anolis-main

http:
  enabled: true
  bind: 127.0.0.1
  port: 8080

providers:
  - id: sim0
    command: ../anolis-provider-sim/build/dev-release/anolis-provider-sim
    args: ["--config", "../anolis-provider-sim/config/minimal.yaml"]

polling:
  interval_ms: 500

logging:
  level: info

telemetry:
  enabled: false

automation:
  enabled: false
```

## Operational Notes

### Runtime modes

1. With `automation.enabled: true`, startup mode is always `IDLE` (not YAML-configurable).
   With automation disabled (the default) there is no mode machine: manual
   control is permitted from startup, and `/v0/mode` returns `503`.
2. Mode changes happen at runtime via `POST /v0/mode`.
3. `IDLE` blocks control operations; `AUTO` applies manual-call gating policy.
   `IDLE` does not change outputs. At startup, `safety.on_startup` does:
   `safe_state` (default) runs `safety.safe_state` once after provider
   discovery and before the HTTP server opens; `leave` leaves outputs as
   they were. See [safety.md](safety.md#outputs-at-startup).
4. `FAULT` is a recovery mode with constrained transitions (`FAULT -> MANUAL` only).
5. See [automation.md](automation.md) for full mode semantics.

### Data directory

1. `runtime.data_dir` holds the e-stop latch and the run journal. Without it
   the runtime uses `anolis-data` beside the config file, and a relative path
   is resolved against the config file's directory, never the working
   directory, so a restart from anywhere finds the same latch (#562). The
   resolved path is logged at startup as `[Config] Data dir:`.
2. `install.sh` writes `<prefix>/anolis-data` into the installed config, and
   adds it on upgrade to a kept config that has none. It also writes the
   `.anolis-store` marker and sets `runtime.data_dir_must_exist: true`
   (item 3) where it can vouch for the store: the prefix default, unless fstab
   mounts a disk there that is not mounted; a directory with a disk mounted on
   it; or one that already holds a latch or a non-empty run index. Elsewhere
   it leaves the key as it is and warns how to turn it on. A value the config
   already sets, `false` included, is kept, and a marker that is a symbolic
   link is never written through.
3. With `runtime.data_dir_must_exist: true`, `data_dir` counts as the store
   only if it holds a file named `.anolis-store`. A `data_dir` that is missing,
   or has no marker, is treated as a disk that is not mounted (#1077): the
   runtime starts latched, with `estop.restored_reason` saying why, refuses
   `POST /v0/estop/clear`, keeps no run journal (`/v0/runs` answers `503` with
   the reason), and writes nothing under `data_dir`. Mount the disk and restart
   the runtime. To start a new store on an empty disk on purpose, create the
   marker: `touch <data_dir>/.anolis-store`. Without the key, a missing
   `data_dir` is created, as before.

### HTTP and CORS

1. `http.cors_allowed_origins` lists the browser origins allowed to call the
   API. It defaults to none, and `[]` means none. `*` allows any origin and is
   an explicit opt-in. A POST to `/v0/` from a browser origin not listed is
   refused with `403` before it is routed.
2. Wildcard origin (`*`) cannot be combined with `cors_allow_credentials: true`.

### Providers and supervision

1. Provider IDs must be unique.
2. Provider command is required.
3. Restart policy is optional but recommended for hardware processes.

### Telemetry

1. Telemetry is off by default.
2. Use nested `telemetry.influxdb.*` settings.
3. Flat `telemetry.influx_*`, `telemetry.batch_size` and `telemetry.flush_interval_ms`
   keys are refused: a config that has one fails to load, naming the key to use
   under `telemetry.influxdb`.
4. When telemetry is enabled, provider/device health is also ingested every
   `telemetry.health_interval_ms` (default 15000; `0` disables).

### Minimum sample rates

Every signal is polled at `polling.interval_ms`. A project that needs a signal
sampled at some rate can declare it, and the runtime refuses to start when it
cannot be met:

<!-- validate: runtime-config fragment -->

```yaml
polling:
  interval_ms: 500
  min_rates:
    - device_handle: sim0/tempctl0   # provider_id/device_id
      signal_id: tc1_temp
      min_hz: 2
```

1. An `interval_ms` too slow for an entry is a config error, so `--check-config`
   reports it too. The error names each such signal, the rate it needs and the
   rate it would get.
2. A device its provider does not know, a signal its device does not declare, or
   one its provider gives no `poll_hint_hz` (so it is never polled) refuses
   startup once providers have reported their devices. `--check-config` starts no
   provider and cannot see it.
3. A device its provider reports missing is a warning, and the runtime starts
   without it. After a provider restart, problems with that provider's entries
   are logged, not refused.

The rate compared is the configured one. A provider whose poll takes longer than
the interval samples more slowly, and the runtime logs `took longer than
interval` when that happens.

### Health staleness

Device-health liveness (`OK`/`WARNING`/`STALE` in `/v0/providers/health` and the
`anolis_device_health` timeseries) is derived from *time since the last successful
poll*. The `WARNING`/`STALE` thresholds are **cadence-derived** by default so a
healthy but serialized bus does not false-flap:

- `warn_after_ms  = max(3 x polling.interval_ms x device_count, 2000)`
- `stale_after_ms = max(8 x polling.interval_ms x device_count, 5000)`

At the default `interval_ms: 500` with a single device this is exactly `2000` /
`5000` (unchanged from prior releases). A multi-device serialized bus (e.g. a
chain of slow sensors where a full poll cycle exceeds 2s) gets proportionally
looser bounds and stops flapping. Supply absolute overrides only when the heuristic does not fit:

<!-- validate: runtime-config fragment -->

```yaml
health:
  staleness:
    warn_after_ms: 0    # 0 (default) => derive from cadence; a positive value overrides
    stale_after_ms: 0   # 0 (default) => derive; when both set, must be > warn_after_ms
```

Beyond liveness, device health also folds in **per-signal quality and freshness**:
a device serving a cached `QUALITY_FAULT` sample reads `FAULT`, and a signal of
degraded quality (`QUALITY_STALE`/`QUALITY_UNKNOWN`) reads `STALE` — even when the
poll itself is fresh (this is the false-green the hardcoded liveness check missed).
The per-signal *age* check is deliberately conservative: it uses
`max(stale_after_ms, <liveness stale bound>)`, so it never flags `STALE` before the
cadence-derived liveness bound and therefore cannot re-introduce the false-STALE
storm — a provider's declared `stale_after_ms` (from its capability descriptor) only
*extends* trust, and an unset value simply inherits the liveness bound. The age path
adds `STALE` only for a genuinely stuck/old cached sample (signal age far exceeding
poll age). Per-device precedence is `UNAVAILABLE > FAULT > STALE > WARNING > OK`, and
the `stale_signal_count` / `fault_signal_count` fields on `/v0/providers/health`
explain the result.

### Signals left out of device health

A device type has a fixed signal set, but a machine may not use all of it. An
output the machine leaves disabled can read `QUALITY_UNKNOWN`, and an input
channel with nothing connected can read `QUALITY_FAULT`, on a correctly built
rig. Both would mark the device `STALE` or `FAULT`. List such signals per device
under `health.excluded_signals`:

<!-- validate: runtime-config fragment -->

```yaml
health:
  excluded_signals:
    - device_handle: sim0/tempctl0   # provider_id/device_id
      signals: [relay2_state]
```

Excluded signals are still polled, served by `/v0/state` and sent to telemetry.
Only the device health string and its `stale_signal_count` /
`fault_signal_count` skip them. Each `device_handle` may appear once, and needs
at least one signal. Device health is display-only: nothing in the runtime acts
on it, so an exclusion changes what is reported, not what the runtime does.

Loading fails when a `device_handle` names a provider that is not in
`providers[]`. After provider discovery the runtime logs a warning for each one
that names no registered device, and for each signal id the device does not
declare, since such an entry excludes nothing.

### Compatibility behavior

1. Unknown keys are ignored for forward compatibility, with a warning naming each one.
   The JSON schema allows unknown keys everywhere, as the runtime does.
2. `automation.behavior_tree_path`, the old name of `automation.behavior_tree`,
   is refused: loading fails and names the key to use.
   A relative tree path is looked up beside the config file first, as
   `runtime.data_dir` is, then from the working directory, as provider paths
   are; the second step is logged as information. That serves paths written
   for where the runtime starts: the project path token
   (`../anolis-projects/projects/<project>/behaviors/...`) in a source run,
   configs launched from a checkout's root, and workbench packages exported
   by 0.33.4 and earlier. A tree that exists in both places loads from beside the
   config file, with a warning naming both.
3. `runtime.mode` in YAML is rejected.

## Related References

1. [configuration-schema.md](configuration-schema.md) - compact section-by-section schema narrative.
2. [docs/contracts/runtime-config-baseline.md](contracts/runtime-config-baseline.md) - locked behavior baseline.
3. [schemas/README.md](https://github.com/anolishq/anolis/blob/main/schemas/README.md) - canonical schema and validator map.
