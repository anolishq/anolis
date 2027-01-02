# Automation

Automation in Anolis is a behavior-tree layer above core runtime services. To write
a tree, start with [Write an automation tree](automation-authoring.md): this page is
the reference for modes, parameters and what each node does.

## Contract and Build Context

1. Runtime config contract: `schemas/runtime/runtime-config.schema.json`
2. Runtime HTTP contract: `schemas/http/runtime-http.openapi.v0.yaml`
3. Runtime mode/parameter endpoints:
   - `GET/POST /v0/mode`
   - `GET/POST /v0/parameters`
   - `GET /v0/automation/status`
   - `GET /v0/automation/tree`
4. Node model for tree editors: `schemas/automation/node-model.xml`

Build-time option:

```bash
cmake -DANOLIS_ENABLE_AUTOMATION=OFF ...
```

When compiled out, automation endpoints return `UNAVAILABLE`.

## Architecture Boundaries

Automation is a consumer of kernel services, not a replacement for them.

1. Reads: through `StateCache`.
2. Writes: through `CallRouter`.
3. Inventory/capabilities: not read by the BT; `CallRouter` validates each call
   against `DeviceRegistry` and dispatches it through `ProviderRegistry`.
4. Parameters: through `ParameterManager`.
5. No provider-specific behavior is encoded in the BT runtime engine.

## Runtime Modes

| Mode | Automation | Manual Calls | Control Behavior |
| --- | --- | --- | --- |
| `IDLE` | Stopped | Blocked | Startup mode; outputs set by `safety.on_startup` |
| `MANUAL` | Stopped | Allowed | Operator control |
| `AUTO` | Running | Policy-gated | Automated control |
| `FAULT` | Stopped | Allowed | Manual recovery state |

Transition rules:

1. `IDLE <-> MANUAL`
2. `MANUAL <-> AUTO`
3. `Any -> FAULT` (valid transition target)
4. `FAULT -> MANUAL`
5. `FAULT -> AUTO` is not allowed directly.
6. `AUTO -> IDLE` is not allowed directly.

Startup is always `IDLE`.

Each entry to `AUTO` starts a new run of the tree, built afresh from the
definition as it was loaded and checked (#811): no file, included or not, is
read again, so editing one changes nothing until it is loaded again. No node is left `RUNNING` from the last run, and the
node that was is halted when the new run starts. Timers such as `Sleep` start
over, `RunOnce` runs again, `EmitOnChangeOrInterval` emits on its first tick,
pulse windows wait out their startup delay again, and blackboard entries the
last run wrote are gone. So every entry to `AUTO` re-sends the tree's gated
commands and restarts its schedules. A run ended by a tick exception already
restarted from the root (#387); leaving `AUTO` any other way now does too.

Stopping the runtime is not a change of mode. Ctrl+C, `systemctl stop`, a crash or a
hang in `AUTO` runs no transition hook and no safe state, so an output the tree left on can
stay on: what happens then is up to
[each provider](rfcs/controller-loss.md#the-problem). Go to `MANUAL` or `FAULT`, with
a hook that makes the outputs safe, and check the outputs before you stop it.

## Names checked against the machine

At startup, once the providers have reported their devices, the runtime checks
the devices, functions and signals the tree names (#824), and again after it
restarts a provider. The tree still loads, and `AUTO` is not refused:
a finding says that the tree and the machine do not fit, not that the run will fail.

| Node | Checked |
| --- | --- |
| `CallDevice` | the device, the function, whether the function may be called in `AUTO` at all, and literal `args`: names, types, ranges and allowed values |
| `ReadSignal`, `CheckQuality` | the device, the signal, and whether the runtime polls the signal |

Each finding is logged and listed in `preflight` of
`GET /v0/automation/status`, with its `cause`:

| `cause` | Meaning | Log |
| --- | --- | --- |
| `unknown_device` | the provider lists no such device | ERROR |
| `device_absent` | the provider reports the device unreachable, for instance on a bus that is powered off | WARN |
| `device_unverified` | the provider lists the device, but the runtime could not register it, for instance as `DescribeDevice` failed. Or the provider does not list it and its health is not known: it could not be read when the provider last started, or not yet since a restart began | WARN |
| `unknown_function`, `unknown_signal` | the device has no such function or signal | ERROR |
| `signal_not_polled` | the device has the signal, but its provider gives it no [poll hint](providers.md#building-a-provider), so the runtime does not poll it | WARN |
| `not_allowed_in_auto` | the function's [`allowed_modes`](#provider-declared-function-policy) leaves out `AUTO`, so every call from the tree is refused | ERROR |
| `invalid_arguments` | the function does not take these `args` | ERROR |

- A value from the blackboard (`{key}`) is only known while the tree runs, so
  it is not checked. That includes a literal on a `SubTree` element that a node
  inside reads through a port. `not_checked` in the reply counts these, and one
  INFO line in the log names them. If `args` comes from the blackboard, the
  device and the function are still checked.
- Every node of the loaded tree is checked, also one behind a condition or in a
  branch that never runs. **A tree that probes for an optional board gets the
  ERROR line at each start of a machine without it**, or a WARN when the
  provider reports the board unreachable.
- A tree in the file that nothing references is not checked, as it cannot run.
- A node that leaves out `device_handle`, `function_name` or `signal_id` names
  nothing to look up. It fails at each tick; the check counts it as not
  checked and the INFO line says that none is given.
- What a provider says of its missing devices is read when that provider has
  started, and stands until it has restarted, also if the board comes up: only
  a restart registers it. If that read failed, the device stays
  `device_unverified` until the health is next read, when any provider
  restarts.
- A node that reads a signal the runtime does not poll fails at each tick,
  unless the provider sends that signal along with one the runtime does poll. No
  setting makes the runtime poll it: its provider has to give the hint.

## Tick lateness

The tree is ticked at nominal times one period apart (1000 / `tick_rate_hz`, in
whole milliseconds). A tick starts late when the one before it ran long, in a
slow device call for instance. A late tick does not move the next one's nominal
time, so after a stall the runtime runs the ticks it owes one after the other
until it has caught up.

While a transition out of `AUTO` waits for its before-hooks, the tree is not
ticked and the ticks due are passed over: they never run. If a hook refuses the
transition, the run goes on, and those ticks were missed. They are counted when
the next tick starts, so not if a second try leaves `AUTO` before that.

`tick_lateness` in `GET /v0/automation/status` says how late they started, in
milliseconds. It is `null` until the current run has ticked, a run being one
entry to `AUTO` and not a run of `/v0/runs`.

| Field | Meaning |
| --- | --- |
| `period_ms` | the time between two nominal times |
| `p50_ms`, `p99_ms`, `max_ms` | the median, 99th percentile and largest lateness of the run's latest `window_ticks` ticks, at most 60 s' worth |
| `ticks` | ticks started this run |
| `missed_ticks` | ticks this run that had not started when the next was due: those a stall held up, which still ran, late, and those passed over, which never ran. It can exceed `ticks` |
| `run_max_ms` | the largest lateness this run |
| `overdue_ms` | how long the oldest tick not started has been due, now. It grows while a tick hangs or a transition out of `AUTO` waits, and is 0 when none is owed |

For example, a 740 ms stall at 10 Hz holds up seven ticks. They start 640, 540,
440, 340, 240, 140 and 40 ms late, and six of them count as missed. If a hook
instead holds an exit from `AUTO` for 2 s and refuses it, about 20 ticks never
run: they count as missed, and the next tick to start reads about 2000 ms late,
its lateness counted from the oldest tick passed over.

- Leaving `AUTO` keeps the last run's numbers until `AUTO` is entered again.
  They are current while `execution_status` is `running` or `blocked`. Right after
  `AUTO` is entered they can still be the last run's, normally for at most one
  period, or until a tick of the last run that still hangs returns. Then
  `tick_lateness` is `null` until the new run's first tick.
- When the last tick of a run holds up others and returns, or throws, while the
  mode is still `AUTO`, those due by then count in `missed_ticks` and
  `run_max_ms`. No later tick starts, so the window does not show it.
- **A tick still hanging when `AUTO` is left is not counted.** It shows in
  `overdue_ms` until it returns and in no other field after; the `mode_change`
  event marks the end of the run. Nor are ticks passed over during a transition
  that goes through: they show in `overdue_ms` until it does, and for up to one
  period after.
- On a healthy runtime `overdue_ms` can read a fraction of a millisecond above
  0: a read can fall between a tick's nominal time and its start. That is more
  likely at a high `tick_rate_hz`.
- On Linux, time the machine spends suspended leaves no trace: the clock used,
  `CLOCK_MONOTONIC`, does not count it (`clock_gettime(2)`).
- If `AUTO` is entered again while the loop is still behind, the new run's first
  ticks count as late.

With telemetry on, the same numbers go to InfluxDB with each health snapshot, as
`anolis_automation_health`
([contract](contracts/telemetry-health-timeseries-baseline.md)).

## Manual Gating Policy in AUTO

`automation.manual_gating_policy` controls manual calls while mode is `AUTO`.

1. `BLOCK` (default): manual `POST /v0/call` rejected.
2. `OVERRIDE`: manual calls allowed during AUTO.

Control-operation guardrails in current runtime:

1. `IDLE` blocks control operations at `CallRouter`. Exempt are safe-state calls and
   the hook calls of a change to `FAULT`, except those of a hook with `from: IDLE` or
   `from: MANUAL` and without `to: FAULT` (#1207).
2. `AUTO` applies manual-call gating policy (`BLOCK`/`OVERRIDE`).
3. `FAULT` is primarily a recovery mode; transition constraints apply, but control calls are not globally blocked by `CallRouter`.

## Provider-declared function policy

A provider's `FunctionPolicy` can restrict a function, and the runtime enforces
it in `CallRouter`, as the protocol requires (#566). `GET
/v0/devices/{provider_id}/{device_id}/capabilities` shows all three fields.

1. `allowed_modes`: a call in any other mode is refused with
   `FAILED_PRECONDITION`, naming the modes and the current one. This holds for
   manual calls, the behavior tree and mode-transition hooks, but not for most
   hooks on a change to `FAULT` (see below). Empty means every mode. A runtime
   without automation has no mode and judges calls as `MANUAL`.
2. `min_interval_ms`: a call that arrives sooner than this after the last one
   dispatched to that function is refused with `FAILED_PRECONDITION` and the
   time remaining, unless it is exempt (see below). It is refused, not deferred:
   retrying is the caller's decision.
3. `requires_lease`: protocol v1 leases are not implemented. Discovery logs a
   WARN naming each function that sets it, and the function is called without a
   lease.

Software-stop and startup safe-state calls are exempt from `allowed_modes` and
`min_interval_ms`, so the ladder can always drive outputs safe. The hook calls of a
change to `FAULT` are exempt too (#1201), with one exception: a hook with `from: IDLE`
or `from: MANUAL` and without `to: FAULT` still has to be allowed by `allowed_modes`.
A software stop makes its hook calls by the same rule.

The hook calls of `AUTO -> MANUAL` are exempt from `min_interval_ms` only (#1212), so an
operator can take over right after the tree wrote an output. That holds for every hook
that matches the change, also for one that switches something on. If such a call of a
`before_transition` hook works and a later one of it fails, the change is refused and the
tree goes on. Its calls to the first function are then refused for the rest of the
interval, and enough of them in a row put the runtime in `FAULT`.

An exempt call still counts: a call of the tree or a client within the interval after
it is refused, and so is one of a hook of a change that is not exempt. So a
`before_transition` hook on `FAULT -> MANUAL` that calls the same function vetoes the
recovery until the interval is over, unless it has `fail_on_error: false`. It is the same
for one on `MANUAL -> IDLE`. With `fail_on_error: false` that change is made and the
hook's call is not, so an output that was just switched on by hand stays on in `IDLE`. An
`after_transition` hook on `MANUAL -> IDLE` never makes its calls: `IDLE` refuses them.

## Runtime Parameters

Parameters are declared in runtime YAML and mutable via HTTP.

With `automation.enabled: true`, each default must satisfy its own `min`,
`max` and `allowed_values`, and each name must be unique. A config that
breaks either fails `--check-config`, and the runtime refuses to start on it
rather than run without the parameter
([configuration-schema.md](configuration-schema.md#automation)).

Values set over HTTP are not persisted. Every start begins at the config
defaults, and the startup log lists each parameter with its default value.
`GET /v0/parameters` reports `source: default` until a `POST` changes a value,
then `source: operator`. The runtime always starts in `IDLE`, so a value that
reverted on restart takes effect only once an operator re-enters `AUTO`.

[`examples/automation/`](https://github.com/anolishq/anolis/tree/main/examples/automation)
holds a complete config and tree for the simulator, and
[the simulator quickstart](quickstart-simulator.md#5-let-a-behavior-tree-control-it)
runs them. The part of a config that names a tree and its parameters, for a
config in `examples/`:

<!-- validate: runtime-config fragment -->

```yaml
automation:
  enabled: true
  behavior_tree: automation/temperature-ramp.xml
  parameters:
    - name: temp_setpoint
      type: double
      default: 25.0
      min: 10.0
      max: 50.0
    - name: control_enabled
      type: bool
      default: true
```

**Safe-state hooks (required to enter AUTO with actuators).** Automation that
drives actuating outputs must declare safe-state `mode_transition_hooks`; the
runtime refuses `MANUAL -> AUTO` (HTTP 409) without them — see
[safety.md](safety.md#manual-to-auto). Add a `*->FAULT` hook that drives actuators
to a safe value:

> This hook is **not** the software stop's safe state. `POST /v0/estop` runs
> `safety.safe_state`, which this gate does not check — declare both. A machine
> with the hook and no `safety.safe_state` passes the gate while its software stop
> has no safe state of its own: the stop then makes the calls of this hook itself, on
> every press and in any mode, IDLE and FAULT included, and
> reports `safe_state_achieved: false`. With a `safety.safe_state`, the stop makes the
> safe state's calls first and then those of this hook that the safe state leaves out.
> See [safety.md](safety.md#a-stop-without-a-declared-safe-state) for what such a hook
> has to allow for.

A hook of a transition into `AUTO`, `FAULT -> MANUAL` or `IDLE -> MANUAL` is also
refused once a FAULT has been requested since its transition was requested. If
that happens before the transition commits, the transition does not commit (#775,
see [safety.md](safety.md#runtime-mode-safety-semantics)).

<!-- validate: runtime-config fragment -->

```yaml
automation:
  mode_transition_hooks:
    before_transition:
      - to: FAULT
        fail_on_error: false
        calls:
          - device_handle: sim0/tempctl0
            function_name: set_mode
            args: { mode: open }
          - device_handle: sim0/tempctl0
            function_name: set_relay
            args: { relay_index: 1, state: false }
          - device_handle: sim0/tempctl0
            function_name: set_relay
            args: { relay_index: 2, state: false }
```

`fail_on_error` (default `true`) makes a failed `before_transition` call veto
the transition: the runtime issues none of the remaining calls and stays in the
current mode. On entry to `FAULT` it has no effect. FAULT cannot be vetoed, so
every call in every matching hook is attempted, each failure is logged at error
level, and the mode still changes to FAULT. `POST /v0/mode` then answers `200 OK` all
the same.

Its reply lists the hook calls of that change that did not succeed in
`failed_actions`, before and after the transition alike (#1184). An output such a
call turns off may still be on. Each entry has `device_handle`, `function` (its id
when the config gives no name), `error`, `cause` and `may_have_run`, which is
`false` when the call did not reach the provider, as for one the e-stop latch
holds.

**An empty list does not show that the outputs are off**, so check them after going
to `FAULT`. The list holds only this request's own hook calls. It is empty when
every call succeeded, when no hook matched, and when the runtime was in that mode
already. If another change to `FAULT` came first, also while this one was under
way, the hook calls that failed there are in the reply of that `POST /v0/mode` or
`POST /v0/estop`, whose `failed_actions` lists the `FAULT` hook calls it made (#1193).
They are only in the log if the runtime itself made the change, as for a fault in
the tree.

Supported types:

1. `double`
2. `int64`
3. `bool`
4. `string`

Constraint rules:

1. `min/max` are numeric-only.
2. `allowed_values` is string-only.

## Custom BT Nodes (Runtime)

[Automation nodes](automation-nodes.md) lists every node with its ports. A tree
editor reads the same from `schemas/automation/node-model.xml`, which each
release carries and `anolis-runtime --dump-node-model` prints
([contract](contracts/node-model-baseline.md)).

Core runtime nodes include the following. `CheckQuality` and `CheckBool` are
Conditions; the rest are Actions.

These inputs must be set: `device_handle`, `function_name`, `signal_id`, `param`,
`CheckBool`'s `value`, `RequestedPulseWindow`'s `request` and
`EmitOnChangeOrInterval`'s `key`. A node without one fails at every tick. Any
other input, and any output, may be left out; `BuildArgsJson` has a rule for
which go together.

1. `CallDevice`: calls `function_name` on `device_handle`. Its `args` is a
   JSON object after the `json:` prefix (`args='json:{"target":30.0}'`), or a
   blackboard reference holding one (`args="{target_args}"`); with no `args`,
   or an empty one, it sends no arguments. Literal `args` that are not a JSON object refuse the
   tree when it loads. Args that cannot be read at tick fail the node and count
   as a failed call, so they reach FAULT after
   `automation.max_consecutive_call_failures`. For an integer argument, write a
   number in digits alone: `7.0` and `1e3` are refused. An `int64` one takes -2^63
   to 2^63 - 1 and a `uint64` one 0 to 2^64 - 1, sent as written. A `double` one
   refuses a number in digits beyond 2^53 (about 9 × 10^15) either way, up to what
   64 bits hold. One that is larger still, or written with a fraction or an
   exponent, is read as a double and can be rounded.
2. `ReadSignal`: writes a signal's value to its `value` port as a double, and
   its quality to `quality` with the names HTTP and events use (`OK`, `STALE`,
   `FAULT`, `UNAVAILABLE`; a quality the provider did not set is
   `UNAVAILABLE`). It reads numeric and bool signals (a bool as 1.0 or 0.0); a
   string, bytes or unset signal fails the node with the reason logged. Every
   failure writes `quality`: the reading's own, or `UNAVAILABLE` when there is
   no reading, such as a signal the cache does not hold. `value` is written
   only on SUCCESS, so read it only after one.
3. `CheckQuality`: SUCCESS when a signal's quality is `expected_quality`
   (default `OK`): one of `OK`, `STALE`, `FAULT` or `UNAVAILABLE`, the names
   HTTP and events use (`UNKNOWN` is accepted for `UNAVAILABLE`). Any other
   name refuses the tree when it loads, or fails the node when it comes from
   the blackboard.
4. `GetParameter`: writes the runtime parameter `param` to `value` as a double.
   It reads `double` and `int64` parameters. Any other type, or a name
   `automation.parameters` does not declare, fails the node and leaves `value` as
   it was; the config check refuses both when `param` is a literal.
5. `GetParameterBool`: the same for a `bool` parameter, written as a bool.
6. `GetParameterInt64`: the same for an `int64` parameter, written as an int64.
7. `CheckBool`: SUCCESS when `value` equals `expected` (default `true`), and
   FAILURE when it does not or either cannot be read.
8. `PeriodicPulseWindow`: `active` is true for `pulse_s` at the start of
   each `interval_s`, or, with a positive `max_pulses_per_hour` (0, the
   default, is no cap), each 3600/`max_pulses_per_hour` seconds if that is
   longer. The schedule starts at the node's first enabled tick, and
   `startup_delay_s` counts from there. `enabled="false"` writes
   `active=false`, `pulse_index=-1` and `elapsed_ms=0` and restarts the
   schedule. The inputs are checked first, even when disabled: a schedule
   it refuses (`interval_s` or `pulse_s` 0 or less, `pulse_s` longer than
   `interval_s`, a negative `startup_delay_s` or `max_pulses_per_hour`)
   writes those same outputs and fails the node, keeping the schedule's
   start for when the inputs are valid again. A failing node stops a
   sequence, so catch the failure, for instance with a `Fallback`, where
   the tree must still command the output off.
9. `RequestedPulseWindow`: one pulse, `delay_s` after a request and
   `pulse_s` long, each time the `request` counter parameter increases.
   Requests that arrive while one runs wait their turn (`queued`), up to
   `max_queued` outstanding, the running one included (default 1): with
   the default, pressing again while a pulse is pending or running adds
   nothing. The
   counter's value when the tree starts is the baseline, so a start runs
   nothing. An operator panel increases the counter with an
   `operator.actions` button in the machine profile:

   ```xml
   <GetParameterInt64 param="sample_requests" value="{sample_requests}"/>
   <RequestedPulseWindow request="{sample_requests}" delay_s="{sample_delay_s}"
                         pulse_s="{sample_pulse_s}" active="{sample_active}" queued="{sample_queued}"/>
   ```

   `PeriodicPulseWindow` and `RequestedPulseWindow` both time a pulse on
   the tree's ticks, so a late tick can shorten, lengthen or miss one.
   Where a device offers a timed command, the pulse ends in the device;
   otherwise it is best effort, and the project states the error it
   tolerates and whether anything bounds the pulse
   ([control placement](rfcs/control-placement.md), R1).
   [Tick lateness](#tick-lateness) says how late the ticks ran.

10. `EmitOnChangeOrInterval`: writes `emit=true` on its first tick, when
    `key` changes (no sooner than `min_spacing_ms` after the last emit),
    every `keepalive_s` (0 is none), and when `force` is true. Wire `sent`
    to the `success` output of the call an emit drives, and a call that
    fails is sent again, `min_spacing_ms` after the last emit (1000 ms when
    that is 0), with `reason` `resend`, until one succeeds (#812). A call
    that keeps failing then reaches FAULT after
    `automation.max_consecutive_call_failures`, as an ungated call does.
    Only a write to `sent` since the emit counts: if the call did not run,
    `sent` still holds an earlier call's result, and the gate sends again,
    as it does when `sent` cannot be read, logging either at ERROR. So an
    emit that drives several calls in a `Sequence`, which stops at the first
    that fails, wires `sent` to the last one. Calls that each run under
    `ForceSuccess` run after a failure, so combine their results into the
    entry `sent` names, for instance with
    `<Script code="write_ok := ph_ok &amp;&amp; do_ok"/>` after them. A
    `sent` that nothing in the tree writes (no node's output, no script
    assignment and no literal `SetBlackboard` `output_key`), such as a
    literal or a misspelt name, refuses the tree when it loads. Without `sent`, the gate cannot tell a failed call
    from a sent one, and holds until the key changes or the keepalive:

    ```xml
    <EmitOnChangeOrInterval key="{pump_args}" keepalive_s="0" sent="{pump_ok}"
                            emit="{pump_emit}" reason="{pump_reason}"/>
    <Fallback>
      <Sequence>
        <CheckBool value="{pump_emit}" expected="true"/>
        <CallDevice device_handle="bread0/dcmt0" function_name="set_open_loop"
                    args="{pump_args}" success="{pump_ok}"/>
      </Sequence>
      <AlwaysSuccess/>
    </Fallback>
    ```

11. `BuildArgsJson`: writes the `args` of a `CallDevice` to `json`, from up to six
    slots, `arg1_` to `arg6_`. `argN_name` is the argument's name, and a slot with
    no name is skipped. A named slot takes its value from exactly one of
    `argN_num`, `argN_bool` and `argN_str`: with none, or more than one, the node
    fails. `argN_type` may be left out. If set, it is `double` or `int64` with
    `argN_num`, `bool` with `argN_bool`, or `string` with `argN_str`; anything else
    fails the node. Without it a number is sent as a double, so set `int64` for an
    integer argument; its value must then be a whole number that an int64 holds.
    With no named slot `json` is `{}`, which sends no arguments.

    `argN_num` is a double, which has these effects:

    - The output of `GetParameterInt64` cannot feed it: the types differ, and the
      tree is refused. Read the parameter with `GetParameter`.
    - A whole number above 2^53 (about 9 × 10^15) is rounded to one a double holds.
    - NaN or infinity as a double argument becomes `null`, and the `CallDevice` that
      reads it fails as a counted call.

    An input that cannot be read fails the node, also in a slot with no name. When
    two slots have the same name, the later one wins.

    A failure of this node is logged but does not count towards
    `automation.max_consecutive_call_failures`: in a `Sequence` the `CallDevice`
    after it is not reached, nothing is sent, and the runtime stays in `AUTO`.

    ```xml
    <BuildArgsJson arg1_name="motor_index" arg1_type="int64" arg1_num="1"
                   arg2_name="duty" arg2_num="{duty}" json="{pump_args}"/>
    ```

Use runtime capability metadata and parameter constraints to keep BT logic generic.

### Failed calls

Three failed calls in a row (`automation.max_consecutive_call_failures`) put the
runtime in `FAULT`: by then an output is out of the tree's control. A call that
the runtime refuses counts like one that fails, except one it refuses because of a
stop, pressed or observed, or because `AUTO` is ending. Two counts are kept, and
either one is enough:

- **By device and function**, whichever node made the calls. For a provider that
  gives [each output its own function](providers.md#one-function-per-output),
  this is a count for each output.
- **By `CallDevice` node**, whatever it calls. Some functions pick the output by an
  argument, such as `relay_index`, and the runtime cannot see that. There a call
  that works for relay 2 sets the first count back for relay 1. A node that fails
  three times in a row does not do its job, whatever other nodes do. A `SubTree`
  used twice has two nodes.

A success sets back both counts it belongs to, and a new `AUTO` run starts from
zero. An output that fails now and then but works in between stays in `AUTO`. How
far apart the failures are does not matter: at the default limit, three failed runs
hours apart are enough if none in between worked.

**Catching a failure does not keep the machine in `AUTO`.** A `Fallback`, a
`ForceSuccess` or a `RetryUntilSuccessful` can keep the tree going, and the call still
counts. A `Fallback` whose first way is a call that never works ends in `FAULT`, even
though the second one does.

**Give each output its own `CallDevice`.** One node that writes several outputs in
turn, with such a function, can miss both counts when one of them always fails. Two
nodes that write the same output within the function's `min_interval_ms` end in
`FAULT`, as the second is refused each time.

The log line of each failed call has both counts, the node and the arguments, and
`last_error` in `GET /v0/automation/status` has the one that was reached, the node
and the arguments after the `FAULT`. So do not put a secret in an argument. Arguments
over 160 bytes are cut there, but the error text that follows can quote them in full.
`call_failures` has only the first count, so it can say 1 when a node has ended the
run.

### Underscore attributes

Any node may carry these attributes, and no others that start with `_`:

- the pre and post conditions of the linked BehaviorTree.CPP. In 4.9.0,
  the version this runtime links, those are `_failureIf`, `_successIf`,
  `_skipIf`, `_while`, `_onSuccess`, `_onFailure`, `_onHalted` and `_post`;
- `_description`, and the `_uid` and `_fullpath` that BehaviorTree.CPP's
  writer adds to a tree saved with its metadata;
- `_autoremap`, which BehaviorTree.CPP accepts on any node and acts on only
  on a `SubTree`: on any other node it does nothing, and the check does not
  see it.

Any other underscore attribute on a node, such as a misspelt `_skipif` or
the `_onlyIf` that BehaviorTree.CPP 4.11 and Groot2 offer, refuses the tree
when it loads and at `--check-config`, naming the node and the attribute.
BehaviorTree.CPP alone would store such an attribute and ignore it, so a
misspelt guard would never stop the node. The check covers the nodes the
tree runs; an attribute on a `<BehaviorTree>` element itself, or in a tree
nothing references, is not checked.

### Scripts and conditions

A `Script`, `ScriptCondition` or `Precondition`, or a pre or post condition,
that reads a blackboard name nothing in the tree sets refuses the tree when
it loads and at `--check-config`, naming the node and the name. A name is set
when an output port writes it (`value="{name}"`), when `SetBlackboard`
names it with a literal `output_key="name"`, when a literal on a `SubTree`
port (or the port's model default) gives it a value as the tree is built,
or when a script creates it with `:=`. `=`, `+=` and the like assign only to
a name that exists: one a port declares, or one created with `:=`.
`SetBlackboard output_key="{name}"` does not set `name`: it reads the name of
the entry to write from `name`. Without the check the tree loaded and its
first tick in AUTO threw, which the runtime turns into FAULT.

The check follows the blackboard each node sees, so a name set in the main
tree does not count inside a `SubTree` that neither remaps it nor sets
`_autoremap`; a root name (`@name`) is seen from any SubTree. It does not
follow the order nodes run in: a name set anywhere in the tree counts as
set, so a script that reads a name before the node that sets it has run, or
after an `UnsetBlackboard` removed it, still throws at that tick. A name a
script creates with `:=`, or a literal `SetBlackboard` key, counts as set in
every SubTree. Some reads that throw at tick still load: `x := x + 1` where
nothing else sets `x`, and `x += 1` where a port declares `x` but nothing
writes it. A script passed into a `SubTree` through a port (`code="{code}"`,
with the script as a literal on the `SubTree` element) is read from that
literal.

### Inputs from the blackboard

A node input left out of the tree takes its default. An input given as a
blackboard reference (`enabled="{en}"`) must be readable when the node
ticks: an entry nothing has written, or one whose value cannot be converted
to the port's type (the string `soon` for a number), fails the node, naming
the port, instead of falling back to the default. A
`PeriodicPulseWindow` whose `enabled` entry was never written would
otherwise run on its default schedule.

When they fail, `EmitOnChangeOrInterval` writes `emit=false` and
`BuildArgsJson` writes an empty `json`, so a `Fallback` that catches the
failure acts on neither the last tick's emit nor its arguments. A
`CallDevice` whose `args` reads an empty value fails as a counted call
instead of sending one with no arguments.

### Empty attributes

An empty attribute on a port of an Anolis node (`arg1_num=""`) is read as the
port left out when the port has no default or an empty default, so the
node runs as if the attribute were not there. Groot2 1.10.0 with its default preferences
saves every port a node's model declares, writing `attr=""` for each one the
author left empty, and a tree saved that way loads. An empty attribute on a
port whose default is not empty (`interval_s=""` on `PeriodicPulseWindow`)
refuses the tree, naming the node and the port: leave the port out to take
the default, or give it a value.

Two cases keep an empty attribute as written, as before: an input the
node needs, with no fallback (`device_handle`, `function_name`,
`signal_id`, `param`, `CheckBool`'s `value`, `RequestedPulseWindow`'s
`request` and `EmitOnChangeOrInterval`'s `key`), which the config check or
the node treats as it did; and every port of a
BehaviorTree.CPP node, such as `SetBlackboard value=""`, which sets an
empty string.

The cost is that an empty attribute cannot pass an empty string: a lone
`arg1_str=""` on `BuildArgsJson` is a slot with a name and no value, and
the node fails. Pass an empty string from the blackboard instead
(`arg1_str="{empty}"`). Only the tree file the config names is read this
way; a file it brings in with `<include>` is not.

### SubTrees

Anolis nodes work in a `SubTree` at any depth, with or without
`_autoremap`: they take the runtime's services from the tree's root
blackboard. A SubTree's own blackboard still holds its own keys, so a value
one node writes inside a SubTree is seen outside it only through a port
remapping, `_autoremap="true"`, or a `{@key}` port, which BehaviorTree.CPP
writes to the root blackboard.

## Quick Walkthrough

### 1) Start runtime with automation enabled

`examples/automation/anolis-runtime.yaml` has automation on, with a tree, a
parameter, a fault hook and `safety.safe_state`. Without the hook, step 4 would
return HTTP 409. Its provider `command` is `./bin/anolis-provider-sim`, as the
simulator quickstart has it: in a source checkout, set it to your build of
anolis-provider-sim, and start from the repository root.

```bash
# Linux
./build/dev-release/core/anolis-runtime --config ./examples/automation/anolis-runtime.yaml

# Windows
.\build\dev-windows-release\core\Release\anolis-runtime.exe --config .\examples\automation\anolis-runtime.yaml
```

### 2) Verify startup mode

```bash
curl -s http://127.0.0.1:8080/v0/mode | jq
```

Expected mode at startup: `IDLE`.

### 3) Inspect and update parameters

```bash
curl -s http://127.0.0.1:8080/v0/parameters | jq

curl -s -X POST http://127.0.0.1:8080/v0/parameters \
  -H "Content-Type: application/json" \
  -d '{"name":"temp_setpoint","value":40.0}' | jq
```

### 4) Move into AUTO

```bash
curl -s -X POST http://127.0.0.1:8080/v0/mode \
  -H "Content-Type: application/json" \
  -d '{"mode":"MANUAL"}' | jq

curl -s -X POST http://127.0.0.1:8080/v0/mode \
  -H "Content-Type: application/json" \
  -d '{"mode":"AUTO"}' | jq
```

### 5) Check automation status

```bash
curl -s http://127.0.0.1:8080/v0/automation/status | jq
```

### 6) Optional: inspect loaded tree

```bash
curl -s http://127.0.0.1:8080/v0/automation/tree | jq
```

## Troubleshooting

1. `UNAVAILABLE` from automation endpoints:
   - automation disabled in config or compiled out.
2. BT load failure:
   - invalid tree path/XML, an unregistered node, a port type mismatch, an
     underscore attribute the runtime does not run (see
     [Underscore attributes](#underscore-attributes)), or a literal `param`
     or `device_handle` the config does not declare: a parameter missing
     from `automation.parameters` or of a type the node does not read
     (`GetParameter` reads double or int64, `GetParameterBool` bool,
     `GetParameterInt64` int64), a provider missing from `providers[]`, or
     a `device_handle` that is not `provider_id/device_id`.
     A name passed into a `SubTree` through a port is not checked. A device,
     function or signal the machine lacks does not stop the load (see
     [Names checked against the machine](#names-checked-against-the-machine)). A script
     or condition that reads a name nothing in the tree sets is refused too
     (see [Scripts and conditions](#scripts-and-conditions)).
     `anolis-runtime --check-config` loads the tree and reports these before
     a start. A relative `automation.behavior_tree` is resolved against the
     config file's directory.
3. Manual calls blocked unexpectedly:
   - verify mode and `manual_gating_policy`.
4. Parameter update rejected:
   - check type/constraint mismatch against declared parameter.

## Safety Reminder

Automation provides orchestration policy, not safety certification.
External safety systems (E-stop/interlocks/watchdogs) remain required for real hardware deployments.
