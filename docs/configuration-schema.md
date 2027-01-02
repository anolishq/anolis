# Runtime Configuration Schema (Narrative)

This is a compact human map of runtime YAML sections.

Authoritative contract behavior comes from:

1. `schemas/runtime/runtime-config.schema.json`
2. `tests/contracts/runtime-config/validate-runtime-configs.py`
3. `anolis-runtime --check-config`

## Top-Level Sections

Supported runtime YAML sections:

1. `runtime`
2. `http`
3. `providers`
4. `polling`
5. `telemetry`
6. `logging`
7. `automation`
8. `safety`
9. `health`

Unknown keys at the top level and in every section are warned about and
ignored. The schema allows unknown keys everywhere, as the runtime does.

The YAML merge key `<<` is refused wherever it is, since the runtime does not
merge. The runtime accepts anchors and aliases; `install.sh` refuses a config
with an alias ([decoupling.md](decoupling.md)).

## `runtime`

Purpose: runtime identity and startup/shutdown timing.

Fields:

1. `name` (string, optional)
2. `shutdown_timeout_ms` (int, bounded)
3. `startup_timeout_ms` (int, optional, bounded): the budget for the whole
   startup. The providers start one after another and share it: each `Hello`
   and `WaitReady` waits for the smaller of its own timeout and what is left.
   Unset, it is the sum of every provider's `hello_timeout_ms +
   ready_timeout_ms`, plus 30 s for the other steps. An explicit value below
   that sum is accepted with a warning.
4. `data_dir` (string, optional)
5. `data_dir_must_exist` (bool, optional, default `false`)

Notes:

1. Startup mode is always `IDLE` and not configurable via YAML.
2. Runtime mode changes are done through HTTP (`POST /v0/mode`).
3. `name` is the machine's identity. Give each machine its own name, and use
   the same name in all of that machine's config variants. The runtime does not
   check this. Left out or empty, it is recorded as `default`.
4. These are keyed by `name`:
   - telemetry: the `runtime_name` tag on every row, which the bundled
     dashboards filter on and a generated process dashboard is built for;
   - runs: each run's id is `<name>-<ULID>`.
5. Two machines with one name that write to the same bucket cannot be told
   apart. Changing a machine's name splits its telemetry history at the change:
   rows already written keep the old name.
6. The software-stop latch is not keyed by `name`. It is keyed by the directory
   the config file is in.

## `http`

Purpose: API server binding, CORS policy, authentication and TLS.

Fields:

1. `enabled` (bool, default `true`)
2. `bind` (string, default `127.0.0.1`)
3. `port` (int, default `8080`)
4. `cors_allowed_origins` (string or string array)
5. `cors_allow_credentials` (bool, default `false`)
6. `thread_pool_size` (int, default `40`)
7. `auth_enabled` (bool, default `false`): require a Bearer token on
   incoming requests.
8. `auth_token` (string, default unset): the shared Bearer secret. When unset
   or `null`, the `ANOLIS_API_TOKEN` environment variable supplies it.
9. `auth_exempt_loopback` (bool, default `false`): with auth on, skip the
   token for requests from the runtime's own host.
10. `allow_insecure_bind` (bool, default `false`): allow a non-loopback `bind`
    with auth off.
11. `tls_cert_path` (string, default unset): PEM certificate (chain) path.
12. `tls_key_path` (string, default unset): PEM private key path.

Key invariants:

1. Port must be valid TCP port range, and `thread_pool_size` at least 1.
2. `cors_allowed_origins` defaults to none, and `[]` means none: no browser
   origin may call the API. `"*"` allows any origin.
3. Wildcard origin (`*`) is invalid when credentials are enabled.
4. `auth_enabled: true` needs a token, from `auth_token` or
   `ANOLIS_API_TOKEN`.
5. A non-loopback `bind` is refused unless `auth_enabled` is true or
   `allow_insecure_bind` is true. Loopback is a full address in
   `127.0.0.0/8`, `::1`, or `localhost`; any other name is non-loopback.
6. `tls_cert_path` and `tls_key_path` are set together or not at all. Both
   set serves HTTPS; neither serves plain HTTP. An empty path counts as unset.
7. The checks in items 1 to 6 apply unless `enabled` is explicitly `false`;
   an omitted `enabled` counts as `true`.

The schema checks the types of all twelve fields, the port and thread pool
bounds, the wildcard-with-credentials rule and the cert and key pairing. It
does not check items 4 and 5, which depend on the bind address and the
environment: only `anolis-runtime --check-config` does. See
[security.md](security.md) for how to set these safely.

## `providers`

Purpose: runtime-managed provider process list.

Per-provider fields:

1. `id` (unique string)
2. `command` (required string)
3. `args` (string array)
4. `timeout_ms` (int)
5. `hello_timeout_ms` (int)
6. `ready_timeout_ms` (int)
7. `restart_policy` (optional object)
8. `controller_loss` (optional object)

Controller loss fields:

1. `executor_failures` (int, optional, >= 1, default 3): how many reads and calls
   in a row the provider may leave unanswered for `timeout_ms` before the runtime
   ends its session. They are counted together over all its devices, and reads and
   calls apart for each device. Health requests have a count of their own. With 1,
   the first one ends it. One is also enough for every other request (`Hello`,
   `WaitReady` and discovery), for one that the provider has not taken in whole by
   then, while a software stop, a re-assert or a mode
   change's hooks run, and until startup has run its safe state.
   See [Provider Supervision](providers.md#provider-supervision).
2. `policy` (`observe` or `disabled`, default `observe`): with `observe`, a
   provider that supports it reports when the runtime's heartbeats stop. No
   output changes. See [Watching the runtime](providers.md#watching-the-runtime).
3. `heartbeat_timeout_ms` (int, optional, >= 300, default three times the
   provider's `timeout_ms`): how long the provider waits for a heartbeat. The
   runtime sends one every third of it.
4. `progress_timeout_ms` (int, optional): how long the main loop, or in `AUTO`
   the tick loop, may go without progress before the runtime sends no heartbeat.
   At least 200, and at least twice the tick period. The default is a third of
   the heartbeat timeout, or that least value when it is longer. The schema
   checks only the 200.

Restart policy fields:

1. `enabled` (bool)
2. `max_attempts` (int)
3. `backoff_ms` (int array)
4. `timeout_ms` (int, optional, >= 1000): the budget for one whole restart
   attempt, from starting the new process through `Hello`, `WaitReady` and
   device discovery. `Hello` and `WaitReady` share it: each waits for the
   smaller of its own timeout and what is left. Unset, it is
   `hello_timeout_ms + ready_timeout_ms`. An explicit value below that sum is
   accepted with a warning. It does not apply at boot. See
   [Provider Supervision](providers.md#provider-supervision).
5. `success_reset_ms` (int)

Key invariants:

1. `providers` must be non-empty.
2. `id` values must be unique.
3. `len(backoff_ms) == max_attempts` when restart policy is enabled.

## `polling`

Purpose: state-cache polling cadence.

Fields:

1. `interval_ms` (int, lower-bounded)
2. `min_rates` array (optional, default empty): the slowest rate the project
   accepts for a signal. Each entry:
   - `device_handle` (`provider_id/device_id`, its provider in `providers`)
   - `signal_id` (string); each signal may appear once
   - `min_hz` (number, above 0)

The runtime refuses to start on an entry it cannot meet; see
[Configuration](configuration.md#minimum-sample-rates).

## `telemetry`

Purpose: optional runtime telemetry export configuration.

Fields:

1. `enabled` (bool)
2. `influxdb` object:
   - `url`, `org`, `bucket`, `token`
     With telemetry enabled, `url` must be one the runtime can write to:
     `http://host[:port]` or `https://host[:port]`, without a user name or
     password. `host[:port]` alone means `http`. A `url` it cannot use fails to
     load, and the error does not repeat it.
   - `batch_size`, `flush_interval_ms`
   - `max_retry_buffer_size`: lines kept from failed writes for the next
     flush, when the failure may pass (a connection error, 429 or 5xx). A
     write InfluxDB rejects with another 4xx (malformed lines, a token
     without write access, no such bucket) is dropped and logged with the
     status and the server's error, not retried.
3. `health_interval_ms` (int, default 15000, `0` disables): cadence of
   provider/device health snapshot ingestion into InfluxDB
   (`anolis_provider_health` / `anolis_device_health`, and with automation
   `anolis_automation_health`). Each snapshot performs
   a live provider GetHealth round-trip (a provider may answer with a live
   device query per device), so raise/lower deliberately.

Refused keys: the flat `telemetry.influx_url`, `influx_org`, `influx_bucket`,
`influx_token`, `batch_size` and `flush_interval_ms`. A config that has one
fails to load, and the error names its key under `telemetry.influxdb`.

## `health`

Purpose: device-health liveness staleness policy and signal exclusions.

Fields:

1. `staleness` object (all `0` = derive from cadence):
   - `warn_after_ms` (int, `>= 0`, default `0`): absolute age at which liveness
     health becomes `WARNING`. `0` derives `max(3 x polling.interval_ms x device_count, 2000)`.
   - `stale_after_ms` (int, `>= 0`, default `0`): absolute age at which liveness
     health becomes `STALE`. `0` derives `max(8 x polling.interval_ms x device_count, 5000)`.

   When both overrides are positive, `stale_after_ms` must be `> warn_after_ms`. The
   derivation keeps the historic `2000`/`5000` behavior at one device @ 500ms while
   letting a serialized multi-device bus loosen proportionally instead of false-flapping.

2. `excluded_signals` array (optional, default empty). Each entry:
   - `device_handle` (string, required): `provider_id/device_id`, of a provider
     in `providers[]`. Listed at most once.
   - `signals` (array of non-empty strings, required, at least one): signal ids
     left out of that device's health rollup. They are still polled, served and
     sent to telemetry.

   A handle or signal id that matches nothing after discovery is logged as a
   warning at startup.

## `logging`

Purpose: runtime log verbosity.

Fields:

1. `level` in `debug|info|warn|error`

## `automation`

Purpose: behavior-tree runtime wiring and parameter declaration.

Fields:

1. `enabled` (bool)
2. `behavior_tree` (string; required when enabled). A relative path is
   looked up beside the config file first, then from the start directory,
   as provider paths are.
3. `tick_rate_hz` (int)
4. `manual_gating_policy` (`BLOCK|OVERRIDE`)
5. `on_terminal` (`repeat|stop`, default `repeat`): what the tick loop does once
   the tree's root returns `SUCCESS` or `FAILURE`. `repeat` ticks it again from
   the root, as a control-loop tree needs. `stop` ends the run: no more ticks or
   calls, and `execution_status` is `completed` or `failed` until AUTO is
   entered again or a definition is loaded. Either way the result is logged
   once per change.
6. `max_consecutive_call_failures` (int, at least 1, default 3): how many
   calls in a row may be refused or fail in one run before the runtime enters
   FAULT. It is the limit for two counts: the calls of one device and function,
   and the calls of one `CallDevice` node of the tree
   ([Failed calls](automation.md#failed-calls)). FAULT runs the
   `AUTO -> FAULT` hooks, and the reason names the call, its node, its arguments
   and its last error. A success resets the counts it belongs to, and entering
   AUTO resets all. Each failure is an `automation_call_failed` event and counts
   in `GET /v0/automation/status`'s `call_failures`.
7. `parameters` (array)
8. `mode_transition_hooks` (optional object)

Parameter entry fields:

1. `name` (unique among the parameters)
2. `type` (`double|int64|bool|string`)
3. `default` (required by the schema; the runtime reads an omitted default
   as the type's zero: `0.0`, `0`, `false` or `""`)
4. `min` / `max` (numeric types only)
5. `allowed_values` (string type only)

With `automation.enabled: true`, the default, given or zero, must satisfy
the entry's own `min`, `max` and `allowed_values`. `--check-config` and
startup refuse a config with a default that breaks them, or with two
parameters of one name, and name the parameter and the constraint. So a
numeric parameter whose range excludes zero needs a default, and so does a
string one whose `allowed_values` is non-empty and leaves out `""`. An empty
`allowed_values: []` is no constraint.

`mode_transition_hooks` fields:

1. `before_transition` (array of hook objects)
2. `after_transition` (array of hook objects)

Refused: `behavior_tree_path`, the old name of `behavior_tree`.

## `safety`

Declares the software safe-state consumed by `POST /v0/estop`. Parsed
independently of `automation`, so a pure-manual machine can declare one.

`safety.safe_state` fields (all optional):

1. `hooks` (array of call objects) - when present, these are the whole safe
   state: `setpoints` and `zero_is_safe` are not used.
2. `setpoints` (array of call objects) - per-actuator safe setpoints.
3. `zero_is_safe` (boolean, default `false`) - permits driving an actuating
   output to zero. Only numeric required arguments are zeroed. A function
   with a required boolean, string or bytes argument has no zero: the runtime
   cannot know which boolean value is safe.

Without hooks, the stop plans each actuating (`ACTUATE`) function on its own:

1. its setpoint, if one targets it and dispatches: the device and function
   exist and the arguments pass validation (type, range, required, allowed
   values) against the inventory as it stands;
2. else its zero, if `zero_is_safe` is set and the zero call dispatches;
3. else it is not driven. The stop reports it as a failed action with
   `cause: config`, naming why, and sends nothing for it.

A setpoint that names a function but cannot dispatch is never sent. The
startup preflight logs it at ERROR, and what the stop reports depends on the
function:

- Another setpoint for the same function dispatches: one function can drive
  several outputs, one setpoint per index (`motor_index: 1` and `2`), so the
  refused setpoint is reported in `actions` as not driven, `cause: config`.
- No setpoint for the function dispatches and its zero does: the zero drives
  the function, and the stop reports nothing for the refused setpoint. The
  run can be achieved.
- Nothing drives the function: it is reported not driven, as in step 3.

The runtime cannot tell that such a function drives several outputs
([One function per output](providers.md#one-function-per-output)). An output with
no setpoint of its own is therefore not reported, and stays as it is.

A not-driven entry makes `safe_state_achieved` false. In the startup run
(`safety.on_startup: safe_state`), `install.sh` fails the install on it.

A setpoint that targets no actuating function (another category, or a device
that is not present) is sent as declared, alongside a zero plan too. `software_safe_state` says how the actuating
outputs are driven: `setpoints` or `zero` when every driven output gets that,
`mixed` when some get their setpoint and others their zero. A setpoint sent to
anything else does not count. When no output is driven, it is `setpoints` if
any are declared, else `zero`. It is `none` only when nothing is declared.

`safety.on_startup` (`safe_state` or `leave`, default `safe_state`) - what
happens to outputs at startup. `safe_state` runs `safety.safe_state` once,
after provider discovery and before the HTTP server opens, with the same
ladder and verdict as `POST /v0/estop` but without engaging the latch.
`leave` leaves outputs as they were. Any other value fails config load.

`safety.stop_chain` - observing the emergency stop
([rfcs/stop-chain.md](rfcs/stop-chain.md)). The runtime only observes it, and
no stop's effect depends on it. Absent means no stop is observed.

<!-- validate: runtime-config fragment -->

```yaml
safety:
  stop_chain:
    status:
      signal: gpio0/estop/chain_open  # provider/device/signal, a bool
      active: true                    # the value meaning "stop in force" (default true)
    devices:                          # provider/device handles in scope
      - bread0/rlht0                  # held; no expectation
      - handle: bread0/dcmt0
        expect: reports_estop         # stays on the bus, reports estop=true
      - handle: relay0/heater0
        expect: power_loss            # its controller loses power: goes silent
```

Loading fails when the status signal or a device names a provider that is not in
`providers[]`.

1. The status reads `in_force`, `clear` or `unknown`. A signal that is stale
   (three poll intervals old, at least one second), reported with any quality
   other than `OK` (including `UNSPECIFIED`), unregistered or not a bool is
   `unknown`, never `clear`. A stop that is pressed and released between two
   polls (`polling.interval_ms`, 500 ms by default) is not seen, so use one
   that latches.
2. On `in_force` or `unknown`, at startup after the first poll or at any
   time after, the software stop's latch engages. An automation machine also
   enters `FAULT`, at startup once automation is initialised, and `AUTO` is
   refused while the latch holds. The runtime then makes the calls of a
   software stop in the background, but not to the devices in `devices`
   while the status is `in_force`; with `unknown` those come last. For a stop
   found at startup it does so only once the status changes
   ([safety.md](safety.md#a-stop-that-the-runtime-observes)). List a device
   only if the stop makes it safe. A `POST /v0/estop` while the status is
   `in_force` calls the devices in `devices` too, but only after its reply
   ([safety.md](safety.md#devices-that-may-not-answer)).

   **As soon as the stop's signal cannot be read, the machine stops, and
   every output that the safe state or a hook turns off goes off, those in
   `devices` too.** One bad poll is enough: a read that fails, a reading whose
   quality is not `OK`, or a provider that crashes. A provider that hangs
   counts after three poll intervals, at least one second.
3. While `in_force` or `unknown`, `POST /v0/estop/clear` is refused. Releasing
   the stop never clears the latch: the operator clears it once it reads
   `clear`.
4. A device in `devices` that goes unreachable while the stop is in force is
   logged as the stop, not as a device fault, and listed under
   `stop_chain.expected_losses` in `GET /v0/runtime/status`.
5. `safety.on_startup: safe_state` with the stop in force at boot skips the
   calls to devices in `devices`, reported in `startup_safe_state.skipped_actions`
   with the reason `stop chain in force`, and still drives the devices outside
   the scope, which are powered. With the status `unknown` it runs in full: the
   status source may be down while the devices are powered.
6. At startup the runtime warns when the status device is itself in
   `devices`, is not registered, has actuating functions, or its signal has no
   poll hint (it is then never polled, and the status reads `unknown`).
7. A device's optional `expect` says what it does when the stop is in force.
   Use `power_loss` only when the stop removes power from the device's
   controller itself; a device whose controller stays powered while its
   output is cut is `reports_estop`, or has no `expect` if it has no `estop`
   signal. A bread DCMT or RLHT behind a stop that cuts only the motor and
   relay paths stays on the bus and reports `estop`.
   Once the stop has been in force for the status signal's stale bound, a
   `power_loss` device that still has a fresh reading of any signal, or a
   `reports_estop` device whose `estop` signal reads a fresh `false` with
   `QUALITY_OK`, raises
   "Stop not reaching *device*": a WARN in the log, an entry in
   `stop_chain.mismatches` in `GET /v0/runtime/status`, and a
   `stop_chain_mismatch` event. It is resolved, with another event, when the
   device behaves as expected or the stop is released. The hold is the same
   either way. For `power_loss`, a reading with STALE, FAULT or UNKNOWN
   quality is not fresh; any other quality, unset included, is. A
   `reports_estop` device with no fresh, OK `estop` reading does not raise it:
   it may have lost power. A device with no `expect` never raises
   it. At startup the runtime warns when a registered `reports_estop` device
   has no polled bool `estop` signal, or a `power_loss` device has no polled
   signal: a mismatch is then never raised for it.

A `status` without `signal`, a handle of the wrong shape, a `devices` mapping
without `handle`, an `expect` other than `power_loss` or `reports_estop`, or a
handle listed twice in `devices`, in either form, fails config load.

Call objects use the same shape as `mode_transition_hooks` calls
(`device_handle`, `function_id` or `function_name`, `args`). Each call requires
`device_handle`, as `provider_id/device_id`, and a function selector. An `args` value is typed by its YAML
scalar: a quoted value (`"1"`, `'true'`) or one tagged `!!str` is a string,
and a plain value is a bool, an integer, a number or a string by its text.
Quote a string argument that looks like a number or a bool, and leave a
number or a bool unquoted. A declared call whose argument has the wrong type
for its function (`pwm: "0"` for an int64 `pwm`) refuses startup once the
providers report their functions, naming the call, the argument and both
types. So does a value the type cannot hold (`duty: -1` for a uint64, or an
integer beyond 2^53 for a double). `--check-config` cannot catch it: it runs before any provider does. When none of the three apply,
`POST /v0/estop` reports `software_safe_state: "none"` and latches without
running a ladder. On an automation machine the stop also makes the calls of the
`-> FAULT` mode-transition hooks that the safe state does not make, whether one is
declared or not ([safety.md](safety.md#a-safe-state-and-fault-hooks)).

## Validation Model

Use both layers together:

1. Schema-level structure validation.
2. Runtime load-time semantic validation.

Example commands:

```bash
python3 tests/contracts/runtime-config/validate-runtime-configs.py
anolis-runtime --check-config examples/anolis-runtime.yaml
```

## Change Rule

1. Runtime loader behavior (`yaml-cpp`) is authoritative when parser behavior differs across toolchains.
2. Contract/schema updates must stay synchronized with runtime semantics and tests.
