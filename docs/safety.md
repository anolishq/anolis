# Safety Operations Guide

This guide defines safe operating procedures for Anolis-managed hardware systems.

## Core Principles

1. Startup: with `automation.enabled` the runtime starts in `IDLE`, which blocks
   new control calls and does not by itself change any output; without
   automation there is no mode and manual calls are not mode-gated (the
   software-stop latch still refuses actuating calls). What happens to
   outputs depends on `safety.on_startup` (see Outputs at startup below): by
   default the runtime runs `safety.safe_state` once before it accepts requests.
2. Explicit control: on automation machines an operator changes mode with
   `POST /v0/mode`, and `POST /v0/estop` also enters `FAULT`; the runtime enters
   `FAULT` on its own only in the cases listed under Runtime Mode Safety
   Semantics.
3. Controlled automation: in `AUTO`, manual calls are policy-gated (`BLOCK` or `OVERRIDE`).
4. Visibility first: read-only diagnostics remain available across modes.
5. Hardware safety remains external: software controls do not replace interlocks
   or emergency-stop systems. The runtime can only command devices that remain
   powered — see Stop categories below. Which protection belongs in hardware,
   a device, a provider or the runtime is set out in
   [control placement](rfcs/control-placement.md), R3; runtime interlocks
   (its R4) are not implemented.

## Stop categories: what software can and cannot be

Read this before any other section. Most confusion about this system's safety
behaviour comes from using one word, "e-stop", for three unrelated mechanisms.

IEC 60204-1:2005 §9.2.2 defines three stop categories. ISO 13850:2015 §4.1.3
requires an emergency stop to be Category 0 or 1 — never Category 2 — with the
choice between them determined by risk assessment:

| Category | Behaviour | Power to actuators |
| -------- | --------- | ------------------ |
| **0** | immediate power removal, uncontrolled stop | removed immediately |
| **1** | controlled stop, then power removal | available during the stop, then removed |
| **2** | controlled stop, power maintained | never removed |

**A bus command to a powered device is, at best, a Category 2 stop:** power is
never removed from the actuators. In practice it is weaker than that. It has no
determined performance level (ISO 13849-1) and no standstill monitoring, it is
not necessarily a *controlled* stop in the standard's sense — `set_open_loop{0,0}`
on a motor initiates a coast, not a controlled deceleration — and it does not
execute at all if the runtime, a provider, or the bus has failed.

Treat it as an operational stop with a latch, not as a rated safety function.
That is the whole of what this runtime can do on its own, and it means:

> `POST /v0/estop` is a **software stop**, not an emergency stop. It cannot
> remove power, and no amount of runtime work makes it compliant as one. The
> machine's emergency stop is external hardware, and it always is.

That is still a legitimate and useful thing — it is the right response to an
automation fault, a guard opening, or an operator deciding to halt a process that
is going wrong. It is just not the emergency stop, and it must never be presented
as one.

### The three mechanisms, kept apart

Stop categories classify a machine's stop **function as a whole**. The column
below is what each mechanism does to actuator power — an approximation for
orientation, not a compliance claim about any one layer.

| Mechanism | Effect on actuator power | Authority | Observable after? |
| --------- | ------------------------ | --------- | ----------------- |
| Button + contactor cutting device power | removed at the board | hardware | no — devices are gone |
| Hardware stop input to a device, device self-safes | removed at the output stage | firmware | yes |
| Firmware command watchdog (bus goes quiet) | removed at the output stage | firmware | yes |
| `POST /v0/estop` / `safety.safe_state` ladder | **maintained** — commands only | provider + runtime | yes |

At startup the runtime warns about each device that has ACTUATE functions
and whose provider reports the SDK health metric `watchdog_armed` as
`false`. A provider reports that key only when the device has a command
watchdog that is configured and has been read; a device without one and a
watchdog that was never configured leave the key out, and the runtime says
nothing about them. The reading may be cached: a provider can report its last
good reading after later reads fail, with `watchdog_status_age_ms` giving its
age (anolis-provider-sdk `docs/metrics.md`). A reading older than 30 s, or
whose age does not parse, is not checked: the runtime logs at INFO that it did
not check that device's watchdog, whether the reading said armed or not. A
reading with no age, from a provider that reads the status live, is checked as
before. No warning is therefore not evidence that a watchdog is armed.

Authority matters: every layer above can fail, so a stop is only as reliable as
the lowest layer that can enforce it alone. The runtime is the weakest layer in
this table, which is why it must never be the sole stop path on a machine that
can hurt someone or destroy a batch.

### Consequences that surprise people

- **Under Category 0 there is nothing to read back.** Every device disappears at
  once. That is the *success* signal, not a fault. With `safety.stop_chain`
  configured, a device in its scope that goes unreachable while the stop is in
  force is reported as the stop (`stop_chain.expected_losses` in
  `GET /v0/runtime/status`); without it, the runtime reads the blackout as a
  fleet of device failures.
- **Under Category 0 a motor coasts, by construction.** Power is gone, so an
  H-bridge cannot brake. If a coast is unacceptable for the hazard, the options
  are a power-off-engaged (spring-applied) mechanical brake, a Category 1 stop
  (controlled deceleration *then* power removal — a contactor **plus** a signal
  path, not one instead of the other), or a guard interlock timed to the run-down.
  Note the mechanical brake is the only one of the three that still works when
  the control system is the thing that failed. Which to use is a risk-assessment
  question, not a software one.
- **Releasing an emergency stop must never restart the machine.** ISO 13850:2015
  §4.1.4: disengagement "shall not restart the machinery but only permit
  restarting". The second half is the actionable part — the runtime must come
  back able to be started, not started. Today the runtime does this per device
  (anolishq/anolis#285, #299). A device that went unreachable stays
  latched, and the behaviour tree may not actuate it until a read has succeeded
  and an operator then re-enters AUTO. Each entry to AUTO starts the tree
  from the root, so it re-sends the tree's gated commands rather than
  resuming the step it left (#811). Re-entering AUTO while it is still
  unreachable leaves it latched, and one that never reads successfully again, including one
  removed from the inventory, stays latched until the runtime restarts. When it
  answers again, the software safe state's
  calls for it are re-run (under `none` that does nothing), and
  `GET /v0/runtime/status` lists it under `device_loss_latched`. Until those calls
  have finished, whether or not they succeeded, an operator's entry to AUTO is
  refused, naming the device, and a re-arm does not release it (kernel RFC D9).
  A device lost at the transport again does not hold AUTO back: it stays latched.
  The latch does
  not hold manual calls or mode-transition hooks. Without automation there is
  no tree to hold, and a successful read releases the device (#565). The runtime tells a stop
  from a fault only for a stop it observes (see the stop chain below).
- **"Confirmed safe" is not always achievable.** Any reporting that claims it
  unconditionally is asserting something the system cannot observe.

### The machine profile already names this

`machine-profile.yaml` has carried a `safety.estop_topology` field since before
this section was written, with two values that are a useful proxy for this
distinction and an accurate description of each one's software signature:

- `power_cut` — the stop cuts actuator-board power. Signature: device blackout,
  I/O failures accruing, recovery on release.
- `signal` — the stop drives the boards' ESTOP inputs. Signature: `estop=true` in
  device state, bus stays alive.

Both are first-class supported wirings, and a machine that uses `power_cut` with
its signal inputs unwired is a deliberate, correct design — not every device has
a stop input, so the total-cut path has to exist.

Note what the field does **not** carry: it describes how the stop is *wired*, not
its stop category. A `signal` topology can be Category 0, 1, or 2 depending on
what the firmware does with the input. It is most of what the runtime needs to
predict a blackout, and it is not the model #283 asks for.

Two gaps, and they are the reason this distinction kept getting re-litigated:

1. The field is declared **informational**: "nothing may branch runtime behavior
   on these fields beyond presentation/interpretation". So the runtime knows the
   answer and is forbidden from acting on it.
2. It describes the whole machine with one value, but real machines are mixed,
   and the two values mix up *what* a stop de-energises (a board's actuators, or
   the whole board) with *how* (a contactor, or a board's stop input).

Device loss can be treated as an expected stop only when the stop is *observed*,
never on a declaration alone: a dead supply or an unplugged backplane looks the
same as a power-cut stop. The model in
[rfcs/stop-chain.md](rfcs/stop-chain.md) (anolishq/anolis#284) is the runtime
config `safety.stop_chain` (v0.1.53): an observed stop status and a per-device
scope. The machine profile's `estop_topology` field remains alongside it. With
`safety.stop_chain` configured, a stop status that reads `in_force` or
`unknown` holds the software-stop latch, and a device in its scope that goes
unreachable while the stop is in force is reported as the stop. The runtime also
[makes the calls of a stop](#a-stop-that-the-runtime-observes) to the devices that
still have power. Without it, device loss is handled as described under Runtime Mode Safety Semantics,
whatever caused it.

Design work on this model is tracked in anolishq/anolis#283.

### Power domains under a `power_cut` stop

A `power_cut` stop protects only what it de-energises. Under it, power a board
according to what it does, not who made it:

- **A board that moves or heats: logic and load both on the switched supply.**
  Cutting only its load supply (a motor or heater rail) is not enough. While the
  stop is in force, nothing writes to the board: an observed stop makes no calls
  to the devices in `safety.stop_chain.devices`, and its latch refuses all others.
  A board whose logic stays
  powered therefore keeps its last command, and drives it again the moment the
  stop releases and its load supply returns, with no operator action: the
  restart a stop's release must not cause. With its logic on the switched
  supply, the board comes back from a stop in its power-on state, not with its
  last command, and goes unreachable during the stop as the runtime expects of
  a `power_cut` device. This holds with or without `safety.stop_chain`.
- **A sensor: on a supply the stop does not cut.** A sensor on the switched
  supply gains no safety, and loses anything set on it at every stop. For
  example, an EZO circuit loses the compensation set with `set_compensation`,
  and its readings are uncompensated until the provider sends it again. Its
  readings may stop during the stop either way. On a bus shared with boards
  the stop powers down, the bus itself can fail while they are unpowered. On
  the reference rig, a 10 s `power_cut` stop failed every read on the shared
  I2C bus, a BME280 on the Pi's supply included, until power returned.

The same holds for third-party providers built on vendor driver libraries. A
motor driver or relay board on the Linux I2C bus is wired as an actuator, and a
temperature, humidity or ADC board as a sensor, whichever provider drives it.

## Runtime Mode Safety Semantics

| Runtime Mode | Automation Loop | Control Operations (`POST /v0/call`) | Notes                                                         |
| ------------ | --------------- | ------------------------------------ | ------------------------------------------------------------- |
| `IDLE`       | Stopped         | Blocked                              | Startup/standby mode; outputs are not changed by the mode     |
| `MANUAL`     | Stopped         | Allowed                              | Operator-driven commissioning/control                         |
| `AUTO`       | Running         | Manual calls policy-gated            | Automation calls continue normally                            |
| `FAULT`      | Stopped         | Allowed                              | Recovery/diagnostic mode; transition restrictions still apply |

`Stopped` takes effect from the moment a transition out of `AUTO` starts, before
it commits: the runtime stops ticking the tree and refuses any tree call that has
not reached its provider. A command already sent cannot be recalled. A hook call
to the same provider waits for it, so that hook has the last word on that provider.

After a transition out of `AUTO` commits, `MANUAL -> IDLE` is refused ("a transition
out of AUTO is still running its after-hooks") until the runtime has finished its
work on that transition, `after_transition` hooks included, because the `IDLE` gate
would refuse the calls of an `AUTO -> MANUAL` hook. A mode request returns after the
work it triggers itself, so a client meets this only when something else left `AUTO`:
the runtime's own FAULT, an e-stop, another client, or an earlier request it stopped
waiting for. Once that work is done, a retry of `MANUAL -> IDLE` is no longer refused
for this reason.

Once a FAULT has been requested, a transition that moves toward actuation, into
`AUTO`, `FAULT -> MANUAL` or `IDLE -> MANUAL`, that was requested before it has its
remaining hook calls refused ("a FAULT was requested during this transition"). If
it has not committed yet, it is refused at its commit as well ("during this
transition", or "during this recovery" from FAULT). If it already committed, its
remaining after-hooks are refused and the FAULT follows. A hook already sending to
its provider finishes first, and a FAULT hook to the same provider waits for it, so
FAULT's hooks have the last word on that provider. Hooks of a transition that
leaves `AUTO` or enters `IDLE` are never refused for this reason, because by
convention they make outputs safe and a FAULT from `MANUAL` may have no hook of
its own to do it. A config whose leave-`AUTO` hook drives an output to anything
but a safe value can therefore see that hook land after FAULT's.

Transition rules:

1. `IDLE <-> MANUAL`
2. `MANUAL <-> AUTO`
3. `Any -> FAULT` (valid transition target)
4. `FAULT -> MANUAL`
5. `FAULT -> AUTO` is invalid
6. `AUTO -> IDLE` is invalid

Note: FAULT is not globally auto-entered for every error condition in the current runtime;
it is a defined mode and transition target with strict recovery pathing.

The runtime does enter FAULT autonomously in three cases:

- **A behaviour-tree tick raises an exception** (#279). The control logic has reached a
  state its author did not model, so autonomous actuation is halted rather than continued.
  Note this is reachable from ordinary tree edits, not only from internal errors: BT nodes
  guard their inputs but not their outputs, and a script that reads a blackboard entry
  before anything has set it throws on that tick. A name nothing in the tree sets is
  refused when the tree loads (#809); one set by a node that has not run yet is not.
  The same path covers a device call that keeps going wrong: when calls to one device
  and function, or calls of one `CallDevice` node, are refused or fail
  `automation.max_consecutive_call_failures` times in a row in one run (default 3,
  #678, #1177), the node that makes the last of them raises, and that tick enters
  FAULT. A success resets the counts it belongs to; a call refused because AUTO is
  ending (#762), or because of a stop, pressed or observed (#1195, #1196), does not
  count.
- **A provider restart republishes an inventory that fails the refuse-hookless gate**
  while in AUTO (#233).
- **An observed stop chain changes to `in_force` or `unknown`** after startup, on
  an automation machine, whether or not the software-stop latch is already held (`safety.stop_chain`, #483). The latch
  is held at once, and the [calls of the stop](#a-stop-that-the-runtime-observes)
  follow in the background. A stop chain that holds at startup holds the latch and enters FAULT
  once automation is initialised (#547).

In each case the declared `*->FAULT` mode hooks run, unless the machine is already
in FAULT (in the third, they are among the calls of the stop), and recovery is the ordinary
`FAULT -> MANUAL` path. If FAULT is requested again between the recovery's request
and its commit, by the runtime, an e-stop press, a stop-chain change or a client,
the recovery is refused at its commit ("a FAULT was requested during this
recovery") and the machine stays in FAULT. Hooks the recovery already ran are not
undone. A recovery requested after the last such request is not refused for this
reason. An operator who finds a machine in FAULT should check the runtime
log and `GET /v0/automation/status` (`execution_reason: engine_fault` indicates the
engine faulted rather than an operator changing mode).

## Outputs at startup

`IDLE` refuses new control calls; it does not stop an output that was already
on. A restarted runtime finds the devices as the last runtime left them, so a
heater that was on in open loop is still on. `safety.on_startup` decides what
the runtime does about that:

| `safety.on_startup` | At startup |
| ------------------- | ---------- |
| `safe_state` (default) | Runs `safety.safe_state` once, after provider discovery and before the HTTP server opens. Same ladder and verdict as `POST /v0/estop`, without engaging the e-stop latch or changing mode. The log records the rung, the number of calls and `safe_state_achieved`. |
| `leave` | Leaves outputs as they were and logs that it did. |

With `safe_state` and no software safe state declared (`software_safe_state:
"none"`), there is nothing to run and the log says so. A run whose verdict is
not achieved is logged at ERROR, with one ERROR line per call that failed,
unless every call was skipped for an absent device (below); the runtime still
starts and does not latch. `GET /v0/runtime/status` reports the
outcome in `startup_safe_state` (`on_startup`, `ran`, `software_safe_state`,
`safe_state_achieved`, `failed_actions`, `skipped_actions`); `ran` is `false`
for `leave` and for no declared safe state. Each failed action carries a
`cause` (#616). `config` means the call could not be planned from the config on
these devices: the zero rung could not build its arguments, or the call was
refused before it reached its provider because its device or function does not
exist or an argument is invalid, or an actuating function has no setpoint or
zero that can be sent and is reported not driven, with nothing sent (#640).
It fails the same way on every run, and on
every `POST /v0/estop`, until `safety.safe_state` is fixed. `run` is anything
else, such as a provider that failed the call or a board that came up tripped.
`may_have_run` is `false` when the call did not reach the provider, or none was
made (#1179). Set `leave` only on a machine
where a restart must not interrupt a running process, such as a culture that
must keep its heater on.

A device can be absent at startup, for instance on a bus that is powered off.
A provider that answers and lists no devices is up with none registered,
and logs a WARN; the runtime starts. A call to a device its provider reports
`UNREACHABLE`, and that is not registered, is skipped rather than failed: it
is listed in `skipped_actions` with the provider's reason and logged at WARN,
and preflight warns `absent at startup` for it. Any other call that cannot be
resolved still fails, at ERROR. A call whose argument has the wrong type for
its function, or a value that type cannot hold, refuses startup instead, since it could never dispatch. `safe_state_achieved` is `true` only when at
least one call ran and every call that ran succeeded, so a boot with every
device absent reports `false` with no failed actions, logged at WARN. A
skipped device is not driven when it appears later.

`safety.on_startup` acts at runtime startup only. A supervised provider
restart (a provider crash, then the runtime starting it again) runs nothing:
the runtime does not run the safe state, and provider loss is not reported as
device loss, so the device-loss latch does not engage and nothing is
re-asserted when the devices come back. The exception is a device the restarted
provider no longer lists, as on a bus that is still dark: it latches when it is
dropped (anolishq/anolis#801), and if it is registered again, its first
successful read re-asserts its safe state. A device removed from the
provider's configuration latches the same way across a restart. Outputs stay
as the devices and the restarted provider leave them, and a provider that
makes its outputs safe when it starts (see the
[Safe Initialization Contract](providers.md#safe-initialization-contract))
turns them off on every supervised restart:

- anolis-provider-bread from 0.10.0 drives its outputs safe each time it
  starts (anolishq/anolis-provider-bread#195): DCMTs to open loop at PWM 0,
  RLHTs to setpoints 0, open loop and duty 0. Its config can opt out with
  `provider.outputs_on_startup: leave`; set that with `safety.on_startup: leave`
  on a machine where a restart must not interrupt a running process.
- anolis-provider-adafruit brakes all four terminals of a Motor HAT when it
  connects, and anolis-provider-sparkfun stops both channels of an SCMD when it
  connects. Neither has an opt-out, so on these boards a supervised restart
  stops the motors whatever `safety.on_startup` says.

## Standard Startup Sequence

With `automation.enabled: true`:

1. Start runtime. It enters `IDLE`, and with the default `safety.on_startup` it
   runs the safe state before the HTTP server opens.
2. Verify provider/device availability and safe initial states.
3. Transition to `MANUAL`.
4. Run manual verification/calibration checks.
5. Transition to `AUTO` only after operator acceptance.

With automation disabled, the default, there is no mode to start in: `GET
/v0/mode` and `POST /v0/mode` answer `503`, and a manual `POST /v0/call` is
dispatched from the first request the HTTP server accepts. Nothing holds the
machine idle for you:

1. Start runtime. With the default `safety.on_startup` it runs the safe state
   before the HTTP server opens; `startup_safe_state.safe_state_achieved` in
   `GET /v0/runtime/status` says whether it took.
2. If no actuating call may run until an operator is ready, engage the software
   stop with `POST /v0/estop`. Its latch refuses actuating calls until
   `POST /v0/estop/clear`.
3. Verify provider/device availability and safe initial states before anyone
   sends a call.
4. Run manual verification/calibration checks, clearing the stop first if you
   engaged it.

On an automation machine, use this canonical transition command:

```bash
curl -X POST http://127.0.0.1:8080/v0/mode \
  -H "Content-Type: application/json" \
  -d '{"mode":"MANUAL"}'
```

Use the same command shape for `AUTO`, `IDLE`, and `FAULT`. With auth on, as
`install.sh` sets it for a config that binds `127.0.0.1`, add the token
header; see [install-sh.md](deploy/install-sh.md#after-installing).

## Mode Procedure Checklist

### IDLE to MANUAL

1. Confirm providers are `AVAILABLE`.
2. Confirm actuator signals are in safe states.
3. Transition to `MANUAL`.

### MANUAL to AUTO

1. Validate behavior tree configuration and parameters: `anolis-runtime
   --check-config` loads the tree and checks the parameters. Whether the
   devices, functions and signals the tree names exist is in `preflight` of
   `GET /v0/automation/status` once the runtime is up
   ([automation.md](automation.md#names-checked-against-the-machine)).
2. Confirm manual verification is complete.
3. Transition to `AUTO`.
4. Monitor `/v0/automation/status` and `/v0/providers/health`.

> The runtime refuses `MANUAL -> AUTO` (returns `FAILED_PRECONDITION`) when the
> config has actuating outputs but no declared `mode_transition_hooks` entry
> covers the `AUTO -> FAULT` transition — autonomous actuation (which only runs
> in AUTO) must have a declared safe-state path that actually fires when a fault
> trips from AUTO. Declare a hook matching `AUTO -> FAULT` (`from: AUTO`/`"*"`/
> omitted **and** `to: FAULT`/`"*"`/omitted) that drives actuators to a safe
> value; a hook covering only another transition (e.g. `AUTO -> MANUAL`, or an
> `IDLE -> FAULT` hook that never fires from AUTO) does not satisfy the gate.
> Manual control and the software stop remain available in the refused state.
>
> **Satisfying this gate does not give you a software stop.** The gate asks
> only for the autonomous path; `POST /v0/estop` runs `safety.safe_state`, which
> is a separate declaration the gate never checks. Declaring only the hook
> leaves the software stop's ladder driving nothing. With nothing to drive, the
> stop makes the calls of the `-> FAULT` hooks itself
> ([below](#a-stop-without-a-declared-safe-state)) and reports
> `safe_state_achieved: false`: the runtime cannot
> tell whether those hooks make the machine safe. The same holds when
> `safety.safe_state` is declared but none of it can drive an actuating output
> (#640). A stop with a safe state of its own makes its calls first, and those of
> the `-> FAULT` hooks that it leaves out after them
> ([below](#a-safe-state-and-fault-hooks)). The refusal message says so when the stop
> would drive nothing.

### AUTO to MANUAL

1. Transition to `MANUAL` for planned operator takeover.
2. Verify actuators and signals settle to expected state.

### MANUAL to IDLE

1. Command actuators to safe outputs.
2. Verify safe state via `/v0/state`.
3. Transition to `IDLE`.

### Any to FAULT, then FAULT to MANUAL

1. Enter `FAULT` when explicit recovery isolation is needed.
2. Check the outputs, in `/v0/state` and on the machine. `POST /v0/mode` answers OK
   even when the hook's calls failed, and lists those in `failed_actions`. An empty
   list does not show that the outputs are off: another change to `FAULT` may have
   come first and made the calls. If an output that should be off is still on, or the
   device shows no reading, cut its power.
3. Diagnose and resolve root cause.
4. Transition `FAULT -> MANUAL`.
5. Re-verify before returning to `AUTO`.

## Emergency Response

**If there is a physical hazard — a person at risk, fire, a machine damaging
itself — hit the hardware emergency stop. First, not third.** It is the only
control that removes power, and it is the only one that works when the software
is the thing that has failed.

1. **Physical hazard → hardware emergency stop / power isolation.** This is the
   machine's emergency stop — Category 0 or 1 depending on how it is wired (see
   Stop categories above). No software involvement; works regardless of runtime
   or provider state.
2. **Process or control problem, no physical hazard →** `POST /v0/estop`. A
   software stop: it runs the declared safe-state ladder and
   refuses further actuating calls until `POST /v0/estop/clear`. It works whether
   or not automation is enabled; on an automation machine it also drives `FAULT`.
   Its calls, and those of the `FAULT` hooks that it makes, go
   ahead of every request that waits for the same provider: polls,
   the tree's calls and other clients' (#986). A request in progress is finished
   first, and normally at most one more comes in between two of the stop's.
   What a client or the behaviour tree asked for before the stop, or while its
   latch held, and that still waits when the stop is cleared, does not act after
   the clear: the clear says that the machine may be operated again, not that an
   earlier command still counts (#1196). That goes for an actuating call that
   waits for its provider, for the rest of a tree's tick, for a change to `AUTO`
   or from `FAULT` or `IDLE` to `MANUAL` with its hooks, and for a parameter.
   Each is refused, and has to be asked for again. A clear that was sent before
   another stop does not release that one: check why it came, make the machine
   safe, then clear again. It is the same for a stop observed through
   `safety.stop_chain`.
   Only what makes outputs safe still acts: a stop's own calls, the other
   safe-state calls, and the hooks of a
   change to `FAULT`, out of `AUTO` or into `IDLE`. By convention those turn
   outputs off, so do not let one turn an output on.
   A call that was sent before the stop is not recalled, and a provider that did
   not answer it in time may still carry it out. A request that a client sent
   behind an unanswered one on the same connection can also act after the clear;
   see note 2 on `POST /v0/estop` in the [HTTP API](http-api.md).
   It requires the runtime, the providers, and the bus to be working. A device
   the device-loss latch holds for a transport loss (it could not answer and
   has not come back) is called only after `FAULT` and the reply (#1221): its entry is
   reported not driven ("is unreachable; its return re-asserts the safe state"), so
   `safe_state_achieved` is `false`, and the stop does not wait out a timeout
   per call on a bus that is down (#679). See
   [Devices that may not answer](#devices-that-may-not-answer). When a read of the
   device succeeds again, its safe state is re-asserted too. Every other device is
   called at once, including one
   whose last read failed with an answer (a reply that did not decode). The
   startup run (`safety.on_startup: safe_state`) calls every device.
3. **Runtime misbehaving and unresponsive →** terminate the runtime process. On
   machines with a firmware command watchdog this also causes devices to self-safe
   once bus traffic stops; on machines without one it leaves outputs latched, so
   prefer step 1.
4. **After any incident:** inspect hardware, collect logs, and restart from the
   full startup checklist.

**If you are not certain whether step 1 or step 2 applies, use step 1.**

Per principle 5, the software stop does not replace the hardware emergency stop
or interlocks. A machine that declares no software safe-state
(`safety.safe_state`) reports `software_safe_state: "none"` and still latches,
but its ladder performs no safe-state actuation at all. On an automation machine
the stop makes the calls of the `-> FAULT` hooks instead; it does not count
them as a safe state.

### A stop without a declared safe state

On an automation machine whose `safety.safe_state` drives no actuating output, the
`-> FAULT` mode-transition hooks are what the stop has (#1195). It makes
their calls itself, `before_transition` first and then `after_transition`, in the
order of the config, and enters `FAULT` after the last one. They pass the gates that a
declared safe state's calls pass: the latch, `IDLE`, `allowed_modes` and
`min_interval_ms`. The latch refuses the hook calls of any other change to `FAULT`
that is under way, so each output gets the stop's call last.

- **Every press makes the calls**, also when the runtime is in `FAULT` already. That
  turns off an output someone turned on by hand in `FAULT`. After a provider came
  back, a second press sends the calls to it.
- **The calls have to be safe to repeat.** A hook that opens a valve for a moment or
  doses does so on every press.
- **A device held as lost is called too, after `FAULT` and the reply**
  ([below](#devices-that-may-not-answer)). Its return does not make the hooks' calls
  again.
- **Give a hook that turns outputs off `to: FAULT`.** A stop makes the calls of every
  hook that matches `to: FAULT`, whatever its `from`: one with `from: AUTO` counts in
  `MANUAL` too.
- **A hook that leaves `to` out, or has `"*"`, and has `from: IDLE` or `from: MANUAL`**
  may switch things on when leaving that mode. So a stop makes its calls only when the
  machine leaves that mode with the stop, or when the stop cut short the hooks of a
  change from that mode to `FAULT`. It leaves out a call that such a change would be
  refused, by `IDLE` or `allowed_modes`. When `FAULT` was entered before and its hooks
  are done, a press does not make these calls again. When an observed emergency stop
  cut the hooks short, a press makes them only until the clear. When no hook is left,
  the log says "E-stop drove nothing".
- **A call that switches something on when leaving `MANUAL` needs `to: AUTO`.**
  Without a `to` it is also made on a change to `FAULT`, by a stop or not, even within
  the function's `min_interval_ms` (#1201).
- **Of two hooks that contradict each other, the last one decides**, for example with
  `from: AUTO` and `from: MANUAL`: a stop can make the calls of both. The startup log
  names two such hooks that call one function with different arguments. Where an
  argument picks the output, as `relay_index` does, they may be for two outputs and
  not contradict each other.
- **A press takes as long as its calls**, in whatever mode it comes, with about one
  `timeout_ms` for each provider that does not answer. A provider that answers late
  for every device is not given up, so its times add up (#679). Presses queue: a second
  one starts when the first has ended, and then one device that
  [may not answer](#devices-that-may-not-answer) has had its calls.
- **Until its last call is made, a press shows little.** The latch holds from the start,
  but `GET /v0/mode` still gives the mode from before, unless the tree goes to `FAULT`
  itself or an emergency stop is observed meanwhile. `GET /v0/runtime/status` says at once
  that the latch holds, and so does the log, where a press that waits stands before the
  results of the one before it.
- **One physical device behind two providers** can get its calls in either order. The
  runtime orders the calls to each provider, not between them.

The reply lists the calls that did not succeed in `failed_actions` (#1193): an output
such a call turns off may still be on, so check it on the machine and cut its power if
it is. `may_have_run` says whether the call may have reached the device. A call that
ends in an internal error is listed too, with `may_have_run: true`, and the stop goes on
with the next one and enters `FAULT`. The calls to
[devices that are called after the reply](#devices-that-may-not-answer) are in it as not
called yet. **An empty list does not show that the outputs are
off.** It is empty when the calls worked, and also when no hook matched. The reply is
the same in both cases, so check the outputs.

### A stop that the runtime observes

When the hardware emergency stop comes in force, or the runtime can no longer read whether
it is (`safety.stop_chain`), the runtime does what a press does, for the devices that may
still have power (#1197). The latch holds and `FAULT` is entered at once. Then the calls of
a press follow, in the same order: the safe state's, and on an automation machine those of
the `-> FAULT` hooks. What differs:

- **With the stop in force, the devices in `safety.stop_chain.devices` get no calls.** The
  stop makes them safe, and a call to a board without power costs a `timeout_ms`.
- **With the status `unknown`, every device gets its calls, those in `devices` last.** A
  signal that is lost does not say that the power is off. So **as soon as the stop's signal
  cannot be read, the whole machine stops, and every output that the safe state or a hook
  turns off goes off**, those in `devices` too. One bad poll is enough: a read that fails, a
  reading whose quality is not `OK`, or a provider that crashes. A provider that hangs counts
  after three poll intervals, at least a second, so after 1.5 s with the default interval.
- **The status counts when a device's turn comes.** When it turns from `unknown` to
  `in_force` before, the devices in `devices` that are left get no calls. When the stop is
  released before, they do get theirs. When it goes from `in_force` to `unknown` later,
  they get them then.
- **A stop that is pressed and released between two polls is not seen.** The signal is read
  every `polling.interval_ms`, 500 ms by default. Use a stop that latches.
- **These calls can switch something on**, as those of a press can: a fan that a
  `to: FAULT` hook starts now runs after an emergency stop, also when only the signal was
  lost. A hook for leaving `MANUAL` or `IDLE` without a `to` can leave a pump on. The latch
  refused both before.
- **List a device in `devices` only if the stop makes it safe.** One with
  `expect: reports_estop` gets no calls either while the stop is in force, for now, although
  its controller keeps its power. A device that the stop does not reach, for example a pump
  on another supply, belongs outside the list.
- **A change of the status does not repeat the calls**, until the clear. The exception is
  `devices`: when one of them was left out because the stop was in force, and the signal is
  lost after that, all devices in `devices` get their calls, those too that had them before.
  So a hook that doses there can dose twice. A press makes all calls again, to the devices in `devices` too, but to those
  [after `FAULT`](#devices-that-may-not-answer) while the stop is in force. When it comes
  before the others are done, it takes over: they end after the call in progress, or after the
  safe state's calls that follow a hook's. A device held as lost that is being called gets
  [all its calls](#devices-that-may-not-answer) first.
- **A call that failed is not tried again.** When the provider is back, press the stop.
- **Nobody gets a reply.** `estop.background_calls` in `GET /v0/runtime/status` says how
  far they are, which devices were left out and which calls failed. An output that such a
  call turns off may still be on. The list of failed calls fills in when the devices
  outside `devices` are done, and again at the end. A press empties it: look at its
  reply then.
- **Devices held as lost come after all others**, as with a press
  ([below](#devices-that-may-not-answer)).
- **A clear waits for them**, as for those of a press. Of the devices held as lost it waits
  only for the one being called, and cancels the others.
- **A stop that is found at startup makes none until its status changes.** Until then
  [`safety.on_startup`](#outputs-at-startup) has decided about the outputs. After the
  first change, from `in_force` to `unknown` for example, the calls are made as above, also
  with `on_startup: leave`, and also when the latch is still held from before the restart.
- **A shutdown waits for the calls to the devices outside `devices`** and drops the others.
  Those to devices held as lost it [drops too](#devices-that-may-not-answer).
  It waits about one `timeout_ms` for each provider that does not answer. One that answers
  late for every call is not given up, so its times add up. The runtime has no limit of its
  own for this; systemd ends it after 90 s, unless the unit says otherwise.
- **That needs providers that still run.** `systemctl stop` sends `SIGTERM` to the
  providers as well, in the unit as shipped. Those that end at once cannot take the calls,
  which are then reported as failed, and the outputs are as the providers leave them. The
  [controller-loss RFC](rfcs/controller-loss.md#the-problem) has what each does, and plans
  to change the unit. Do not count on a shutdown to turn an output off.

### Devices that may not answer

A call to a device without power can take a `timeout_ms`, and a stop with seven such
devices once took 33 s to enter `FAULT` (#679). So a stop sets aside:

- **each device that is held as lost**, whether the stop is pressed or observed (#1221). Only
  its reads may fail, as with a broken sensor, and then a call still turns its outputs off;
- **with a press while the emergency stop is in force: each device in
  `safety.stop_chain.devices`** (#1231). The stop may have cut its power. If it has not, the
  press turns it off. With the status `unknown` a press calls them at once, with all others,
  as they may well have power.

The stop makes all its other calls, enters `FAULT` and answers. Then it calls the devices that
it set aside in the background, one after the other, lost ones last. This has a price:

- **An output on a lost device can go off later than in the versions up to 0.21.0**, behind
  boards that take long. Behind three that answer after 1 s it was after 6 s instead
  of 3 s.
- **It does not go off at all when a clear or a shutdown comes before its turn.**
- **Do not press in a loop until `safe_state_achieved` is `true`.** While the safe state has
  such a device, it is not, until the device is back or the emergency stop is released. Wait until `estop.background_calls` in `GET /v0/runtime/status`
  is no longer `running`, and look at its `failed_actions`.

How it works:

- **They get the same calls in the same order**: the safe state's, and where a `FAULT` hook
  does something else, the hook's and then the safe state's again.
- **A device is given up at its first call that is not answered**, that is, one that fails
  with `UNAVAILABLE` or `DEADLINE_EXCEEDED`. After any other failure its next call is still
  made. anolis-provider-bread also answers `UNAVAILABLE` when only the board's acknowledgement,
  or the reading of it before the call, failed. So a bread board whose reads fail gets one
  try, which bread does not send when the reading before it failed, and none of the calls for
  its other outputs.
- **Once a hook's call may have reached a device, all of the safe state's calls for it
  follow**, whether or not it answers them. So a hook's value does not stay on any of its
  outputs.
- **A device that is being called gets all its calls**, unless it is given up or the runtime
  shuts down, or the emergency stop comes in force and the calls are an observed stop's to a
  device in `safety.stop_chain.devices`. A press, a clear and the calls of an observed stop
  wait for that. **A press calls no other device before, also none with power.** With a
  `timeout_ms` of 1500 the wait was:

  | The device being called | Press or clear |
  | --- | --- |
  | does not answer | 1.5 s |
  | answers each of four calls after 0.4 s | 1.6 s |
  | stops answering at a hook's call, three safe-state calls follow | 6.0 s |
  | the same, with ten other clients waiting | 8.0 s |
  | answers each of four calls at once, and each reading after 1.4 s | 8.4 s |
  | answers each of four calls and each reading after 1.4 s | 14.0 s |

  After each call that works the runtime reads the device, and then lets one other request
  through, a poll or a client's. Each of the three can take a `timeout_ms`. The calls are the
  safe state's, and where a hook adds something, the hook's and the safe state's again.
- **After each press one of these devices has its turn before the next press**, also when
  presses overlap. So each gets its calls, however fast somebody presses. Once all of them
  have failed to answer, that stops: they get their next turn when no press waits any more. A
  press waits for the presses before it, and for one device after each of them. So does a
  clear. Once no press waits, a clear that does comes before the devices that are left. Of ten
  presses 0.05 s apart, with two such devices, the last took:

  | The two devices | The last press |
  | --- | --- |
  | do not answer, and fail after 1 s | 2.6 s |
  | answer, with three calls of 0.3 s each | 8.7 s |

- **The outcome is in the status, not in the reply.** The reply names these devices in
  `called_later`, and their calls in `actions` and `failed_actions` as not called yet.
  `safe_state_achieved` is `false` if the safe state has one of them, also when its calls
  work a moment later, and says nothing of one that only a hook names. So **a press while the
  emergency stop is in force no longer answers `safe_state_achieved: true`** on a machine
  whose safe state has a device in `safety.stop_chain.devices`. `estop.background_calls` in
  `GET /v0/runtime/status` says how far they are and which calls failed or were not made.
- **These calls give way to the polls.** They go ahead of the other requests that wait, but
  let one of those through after a call and the reading that follows it, and between two
  devices the runtime pauses for as long as the calls to the first took. One that is not
  answered does not count towards the end of its provider's session, which the polls still
  notice.
- **Slow calls to one device can make the emergency stop's signal stale** when both are on the
  same provider. The signal's limit is three poll intervals, at least a second. One call that
  takes longer does it, and so do several that take longer together, as each holds up a poll
  and the pause comes only between two devices: four calls of 0.45 s did it with a limit of
  1 s in some runs. The status reads `unknown` then, and the devices in `safety.stop_chain.devices` get
  their calls although the stop is in force. When the emergency stop is not pressed, a press of
  the software stop can do it too, and a clear is refused until the signal is read again. Any
  other slow calls do the same. Put the signal on a provider that has no such devices.
- **A clear cancels the calls to the devices whose turn has not come, those in
  `safety.stop_chain.devices` included.** An output on them stays as it is, also if the device
  has power. A clear is refused while the emergency stop is in force, so for a listed device
  that takes a release and a clear before its turn. The status then says `dropped` and names
  the calls, and the log names the devices. So look at the status before you clear a stop whose
  reply has `called_later`. A clear that is refused cancels nothing.
- **A second press starts again**, with the devices that have not had a turn since the latch
  engaged, and then with the one whose turn was the longest ago. Those that did not answer
  come last: while somebody goes on pressing, such a device may get no further try, also when
  it works again.
- **A device that comes back before its turn** gets the safe state's calls from its return,
  and here only what a hook does besides. `estop.background_calls` names it in
  `left_to_reassert`. Whether its calls worked is only in the log.
- **A shutdown cancels them too**, and the rest of the calls to the device being called. It
  waits for the call in progress, and if a hook's went out, for the safe state's after it.

### A safe state and FAULT hooks

A stop does at least what a change to `FAULT` does (#1198). On an automation machine
whose `safety.safe_state` drives outputs, it makes its calls in this order:

1. **The safe state's calls**, all of them. No hook delays them or keeps one from being
   made.
2. **For each device where a hook does something that the safe state does not: the hooks'
   calls for it, in their order, and then the safe state's calls for it again.** So a mode
   that a hook sets before an output stays before it, and the safe state has the last
   word.
3. **The hook calls for devices that only hooks name.**
4. **All of this for devices held as lost**, after `FAULT` and the reply
   ([above](#devices-that-may-not-answer)). The safe state's calls follow the hooks' here
   too: a device whose reads alone fail can carry out a call, and never return.

Which hooks count is the same as [above](#a-stop-without-a-declared-safe-state), and so
is all that is said there about a press. **The stop keeps the hooks' order within a
device, not between devices.**

A device gets no extra call when the safe state covers its hooks: every call that a
change to `FAULT` sends it stands in the safe state's calls for it, in the same order.
Others may stand between them, so do not let one of those undo what the hook set before.
The same call twice in a row counts once. With `zero_is_safe` the runtime picks the order
of a device's zeros; if the startup log names the device, put the hook's calls in the
order of the safe state, or declare `setpoints` or `hooks` instead. Two calls are the same when they go to the same function
with the same arguments, where `0` is `0.0`. An argument that only one of the two gives
makes them differ. The order counts because a board can ignore an output in the wrong
mode.

A hook call that only reads is left out, unless it stands among others that are made for
that device. So one that wakes device A for a call to device B is left out if A has
nothing else to do.

- **An output that the safe state leaves running on purpose goes off if a `FAULT` hook
  turns it off.** Take it out of the hook if it has to go on.
- **What a `FAULT` hook switches on, a stop switches on too**, such as a vent, unless the
  safe state sets that output.
- **Where the two disagree on an output, it changes more than once**: the safe state's
  value, the hook's, and the safe state's again. The startup log names a function that
  both call with different arguments, and a device whose same calls stand in a different
  order. Where an argument picks the output, as `relay_index` does, they may be for two
  outputs.
- **Do not let a `FAULT` hook leave a device worse off than the safe state at any point
  of its sequence.** That is a worse value, but also a mode: a hook that sets the mode
  first can bring an output back that the safe state had turned off, until its next call
  turns it off again. If a call to that provider is not answered before the safe state
  is sent again, the provider is given up and the device stays as the hook left it.
  `safe_state_achieved` is `false` then.
- **A change to `FAULT` still waits for a device that is really gone.** It makes the hooks'
  calls to it, and with boards that answered "no ack" after 1 s and two hook calls each
  that took 2 s for one board and 6 s for three. A stop does not wait for them.
- **The safe state's calls have to be safe to repeat** here, within one press.
- **`safe_state_achieved` speaks for the safe state only.** It is `false` when its call
  could not be repeated after a hook's, since the hook's value may be on the output. The
  call's entry in `actions` says so. Hook calls that did not succeed are in
  `failed_actions`, except one the safe state makes too, whose entry is in `actions`. The
  safe state is not repeated when no call of the hooks for that device was sent.
- **At startup, and when a lost device returns, only the safe state's calls are made.** So
  it is best to have every output in `safety.safe_state`: `uncovered_functions` in
  `GET /v0/runtime/status` names those that it does not drive. A machine without
  automation runs no hooks at all.

## Common Risks and Mitigations

1. Skipping IDLE checks:
   - Always validate safe initial state before `MANUAL`.
2. Unsafe power-on assumptions:
   - Providers must actively drive safe defaults on startup.
3. Invalid FAULT recovery path:
   - Never attempt `FAULT -> AUTO`; recover through `MANUAL`.
4. Manual interference in AUTO:
   - Prefer `manual_gating_policy: BLOCK` for production.
5. Ignored provider health degradation:
   - Monitor `/v0/providers/health` and supervision fields continuously.

## Hardware Integration Safety Checklist

### Provider safety

1. Provider startup sets actuators to safe defaults.
2. Communication failures surface as degraded quality/error status.
3. Restart behavior does not create unsafe transient outputs.
4. Under a `power_cut` stop, each actuator board's logic is on the switched
   supply with its load, and each sensor is on a supply the stop does not cut
   (see Power domains under a `power_cut` stop).

### Capability and limits

1. Function argument constraints match physical limits.
2. Signals represent actionable safety state.
3. Device fault conditions are exposed clearly.

### Operational readiness

1. Startup/recovery SOP exists and is tested.
2. Emergency stop SOP exists and is tested.
3. Site-specific hazard analysis is complete.

## Development vs Production Policy

Development/testing:

1. A runtime with automation enabled still starts in `IDLE`.
2. Faster workflows are acceptable after minimal safety verification.
3. `OVERRIDE` may be acceptable for controlled bench testing.

Production/hardware operation:

1. Keep the full startup checklist, with explicit IDLE verification on
   automation machines. Without automation, nothing refuses a manual call at
   startup: engage the software stop if the machine must not move until an
   operator is ready.
2. Use `manual_gating_policy: BLOCK` unless a written override policy exists.
3. Require documented recovery steps for FAULT entry and exit.

## Related Documentation

1. [Provider Safe Initialization Contract](providers.md#safe-initialization-contract)
2. [Automation Layer](automation.md)
3. [Runtime Configuration](configuration.md)
4. [HTTP API Reference](http-api.md)
5. [anolis-provider-sim fault injection reference](https://github.com/anolishq/anolis-provider-sim/blob/main/README.md#fault-injection-api)
6. [anolis-provider-sim safe initialization reference](https://github.com/anolishq/anolis-provider-sim/blob/main/README.md#safe-initialization-in-provider-sim)
