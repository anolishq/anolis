# Providers

## What a Provider Is

A provider is an external process that:

1. Talks to specific hardware.
2. Exposes devices via ADPP.
3. Communicates with runtime over framed stdio.

The runtime remains hardware-agnostic; hardware specifics live in providers.

## Protocol Boundary (ADPP)

Transport:

1. `stdin/stdout`
2. `uint32_le` length-prefixed protobuf messages

Baseline operations expected by runtime integration:

1. `Hello`
2. `ListDevices`
3. `DescribeDevice`
4. `ReadSignals`
5. `Call`

Recommended operations:

1. `GetHealth`
2. `WaitReady`

Schema source: `proto/anolis/deviceprovider/v1/envelope.proto` in the anolis-protocol repository, fetched at configure time with CMake FetchContent (at the release pinned in `core/CMakeLists.txt`; set `FETCHCONTENT_SOURCE_DIR_ANOLIS_PROTOCOL` to use a local clone).

## Runtime/Provider Contract

1. Provider owns hardware IO and protocol state.
2. Runtime owns shared machine state (`StateCache`) and call validation (`CallRouter`).
3. External layers (HTTP/UI/automation) must go through runtime APIs, never directly to provider processes.

Practical consequences:

1. Provider crashes isolate to that provider.
2. Runtime can keep operating other providers.
3. Recovery behavior is driven by restart policy and supervision state.
4. A restart runs beside the runtime's main loop, so the stop chain, the
   other providers and a shutdown signal are still handled while a provider
   comes back up. Restarts run one at a time: a second provider that is down
   waits for the first restart to finish. At its end a restart asks the
   provider it restarted for its health, once, and waits up to its
   `timeout_ms`. It asks no other provider.
5. Each provider runs in its own process group (a job object on Windows).
   Stopping a provider ends anything it started too, such as a wrapper
   script's worker, and a restart does not start the replacement while any
   of the old one is still running: that attempt fails, and supervision
   retries (#563). A provider gets no terminal signals such as Ctrl+C; the
   runtime catches them and stops each provider by closing its stdin.

## Provider Supervision

Configure per provider:

<!-- validate: runtime-config -->

```yaml
providers:
  - id: hardware0
    command: ./my-provider
    restart_policy:
      enabled: true
      max_attempts: 3
      backoff_ms: [200, 500, 1000]
      # timeout_ms: unset, so hello_timeout_ms + ready_timeout_ms
```

Behavior:

1. A provider that crashes, closes its pipe or sends a damaged reply is marked
   unavailable at once. One that does not answer a request within `timeout_ms`
   fails that request and keeps its session, until
   `controller_loss.executor_failures` reads and calls in a row (3 by default)
   have gone unanswered, over all its devices or for one device's reads or its
   calls (#986). While a software stop, a re-assert of the safe state or a mode
   change's hooks send their calls, and until startup has run its safe state,
   one is enough: the other providers' calls wait for it. The calls to devices that a
   stop has set aside because they may not answer do not count (#1221). One is also
   enough in discovery, and when the provider has not taken in the whole request within
   `timeout_ms`, whether it hangs or reads slowly (#1232). That takes a request
   larger than the room left in the pipe to it, which holds 64 KiB. The provider
   has not acted on that one. A device whose reading got no answer is unavailable until the next
   good one. That is not a device loss, but a device that carries
   `safety.stop_chain.status` makes the stop chain `unknown`. A reply that comes
   late is discarded, and does not start the count again. A call that timed out
   may still have been carried out, and a tree sends a failed call again: for
   one that is not safe to repeat, such as a dose, set `timeout_ms` longer than
   it takes, or `executor_failures: 1`.
2. Runtime applies backoff then attempts restart. Each restart stops the old
   process before it starts the new one. The stop first waits for any request
   already in flight to the old process to finish, which can take up to twice
   that request's timeout (one for the write, one for the response: the
   provider's `timeout_ms`, `hello_timeout_ms` or `ready_timeout_ms`). It then closes
   stdin, waits up to `runtime.shutdown_timeout_ms`, force-kills the provider's
   PID and waits up to 500 ms. The new process starts after that whether or not
   the old one has exited, so a process stuck in uninterruptible I/O, or a
   child the provider spawned, can still be running beside it. The restart
   policy's `timeout_ms` starts once the stop returns, so none of the stop time
   counts against it.
3. `restart_policy.timeout_ms` bounds the rest of the attempt: starting the new
   process, `Hello`, `WaitReady` and rediscovering its devices (#556). `Hello`
   and `WaitReady` share it. Each waits for the smaller of its own timeout
   (`hello_timeout_ms`, `ready_timeout_ms`) and what is left of `timeout_ms`,
   so a replacement that cannot be ready in time is refused while it starts,
   not after it is up. Discovery is not cut short: an attempt that has run past
   `timeout_ms` once its devices are listed is refused then. A refused
   replacement is stopped and reaped before the attempt ends, and the attempt
   counts as a failure.
   Unset, `timeout_ms` is `hello_timeout_ms + ready_timeout_ms`, the longest
   `Hello` and `WaitReady` can take at boot. Starting the process and
   discovery spend the same budget, so a provider whose `Hello` and
   `WaitReady` together use nearly all of both timeouts can still be refused
   after discovery, though boot would accept it; give such a provider a
   `timeout_ms` with room for discovery. An explicit value smaller than that
   sum is accepted, with a warning at load: a restart then fails whenever
   `Hello` and `WaitReady` together take longer than `timeout_ms`, even though
   each finishes within its own timeout and boot would accept it.
   Boot has no `restart_policy` budget. There, `Hello` and `WaitReady` share
   `runtime.startup_timeout_ms` in the same way, across all providers; unset, it
   leaves room for each provider's own timeouts (#754).
4. Device inventory is rediscovered after restart.
5. Circuit opens after `max_attempts` consecutive failures.
6. While the circuit is open, the runtime makes one restart attempt (a
   half-open probe) every 60 seconds, with the same `timeout_ms` budget as any
   other attempt. The interval is fixed, not configurable.
   `supervision.circuit_open` stays `true` until a probe restarts the provider;
   a crash soon after that re-opens it.

Operational observability:

1. Use `GET /v0/providers/health` for lifecycle/supervision detail.
2. `GET /v0/runtime/status` is intentionally coarse (`AVAILABLE`/`UNAVAILABLE` only).

Key supervision fields:

1. `lifecycle_state`
2. `last_seen_ago_ms`
3. `uptime_seconds`
4. `supervision.attempt_count`
5. `supervision.circuit_open`
6. `supervision.next_restart_in_ms`

## Watching the runtime

The polls go on when the behavior tree hangs, so to a provider a stalled runtime
looks like a working one. A provider whose `Hello` says `supports_will: "true"`
can watch for it (#987). The runtime then sends it a heartbeat every third of
`controller_loss.heartbeat_timeout_ms`, and only while it makes progress:

- its main loop has turned within `progress_timeout_ms`;
- in `AUTO`, its tick loop has too. A tick that waits for a provider's reply makes
  progress for as long as that exchange may take, twice that provider's
  `timeout_ms`. One that waits behind other requests to a provider makes progress
  for the heartbeat timeout, or for the time of one exchange there if that is
  longer.

A tree that goes on calling devices without ever finishing its tick is not seen as
stalled, since each call is progress.

When no heartbeat has come for the heartbeat timeout, the provider reports the
loss of its controller in its answer to the next one, and the runtime logs a
warning. **Nothing else happens: no output changes, and the machine is not made
safe.** This is the first stage of the
[controller-loss RFC](rfcs/controller-loss.md), which measures how soon a stall is
noticed before a provider may act on one.

The runtime logs a warning when it withholds a provider's heartbeats, with the
loop that is stalled, and a line when they go on. When it stops, it logs how many heartbeats
each provider answered, the time between two, and how long each part of the
exchange took, and the longest time between two turns of each loop. The heartbeats end
with the main loop, so when the rest of a shutdown takes longer than the heartbeat
timeout, as it can while a stop's calls wait for a provider that hangs, a provider can
log the loss of its controller then.

A heartbeat goes ahead of the polls and calls that wait for the provider, and
behind a software stop's. It waits at most 100 ms for its answer; one that comes
later is taken in with the next exchange. So a provider that does not answer its
heartbeats keeps its session, they do not count towards `executor_failures`, and
one in progress holds up a software stop for that moment only. While three have no
answer no more are sent. A provider that answers one with an error gets no more.
While a software stop makes many slow calls to one provider, its heartbeats can wait
for all of them, and it can then report the loss of its controller although the runtime
is well.
`controller_loss.policy: disabled` sends the provider none.

## Building a Provider

Build it on [anolis-provider-sdk](https://github.com/anolishq/anolis-provider-sdk),
the C++ library the sim, BREAD and EZO providers use: it implements the framed
stdio transport and the ADPP request loop, and you implement the devices. Its
guide,
[Writing a provider](https://github.com/anolishq/anolis-provider-sdk/blob/main/docs/writing-a-provider.md),
walks through one. The
[executable profile](https://github.com/anolishq/anolis-protocol/blob/main/docs/profiles/anolis-executable-profile-v1.md)
sets the command-line flags a provider must accept, and the protocol's
[conformance harness](https://github.com/anolishq/anolis-protocol/blob/main/conformance/ADPP-CONFORMANCE.md)
checks the result.

Whatever it is built on, a provider must:

1. Speak framed stdio and the required ADPP operations.
2. Describe each device's functions with accurate argument constraints.
3. Set a `poll_hint_hz` above 0 on every signal the runtime should poll. The
   runtime polls only those signals, at `polling.interval_ms`, and serves
   state from what it polled, so a signal with no hint never appears in
   `/v0/state`.
4. Map hardware errors to meaningful status and quality outputs.
5. Give [each output its own function](#one-function-per-output).

Recommended quality bar:

1. Deterministic startup behavior.
2. Clear error propagation (no silent failure).
3. Bounded operation timeouts.
4. Predictable behavior under reconnect/restart.

### One function per output

An output that can fail on its own gets its own function, such as `set_relay_1`
and `set_relay_2`. Or one function sets all of a device's outputs in one call, such
as `set_duties(duty1, duty2)`. No argument picks which output a call is for, as
`relay_index` in `set_relay(relay_index, state)` does.

The runtime takes one function as one output, or as all of them at once, and
nothing in a function's description lets it notice an argument that picks one. With such a
function:

- **The failure count** goes by device and function
  (`automation.max_consecutive_call_failures`). A call that works for relay 2 sets
  it back for relay 1, which may never answer. A second count, by the tree's node,
  catches that only when each output has a node of its own
  ([automation](automation.md#failed-calls)).
- **The software stop's zero** (`safety.safe_state.zero_is_safe`) sends 0 for every
  required number, the index too. That is refused, or it drives only the output
  with index 0. A function that also requires a boolean or a text, such as
  `set_relay`, gets no zero at all.
- **The software stop's coverage** also goes by device and function. A setpoint or
  hook for relay 1 counts for the whole function: relay 2 is not listed as
  uncovered, and the stop can report `safe_state_achieved: true` while relay 2 is
  still on. Declare a call for each output. On an automation machine a `FAULT` hook that
  turns relay 2 off is still made
  ([safety](safety.md#a-safe-state-and-fault-hooks)).

The simulator's `set_relay` on `tempctl` and `set_motor_duty` on `motorctl` do not
follow this rule. Do not copy them.

## Testing a Provider

Use runtime with a provider entry in runtime YAML:

<!-- validate: runtime-config -->

```yaml
providers:
  - id: my_provider
    command: /path/to/my-provider
    args: ["--config", "/path/to/my-provider.yaml"]
```

The runtime starts `command` with exactly these `args`, and nothing else, so
pass the provider's own `--config` here. A relative `command` resolves against
the directory the runtime was started in, not `PATH`.

Then validate:

1. Discovery (`/v0/devices`, capabilities endpoint).
2. State quality/staleness (`/v0/state`, `/v0/providers/health`).
3. Call validation and control flow (`POST /v0/call`).
4. Restart/circuit behavior via forced provider failure.

## Safe Initialization Contract

What belongs in a provider, and what it may actuate on its own, is set out in
[control placement](rfcs/control-placement.md); this contract is its R6.

Providers must initialize hardware to safe defaults on process start.

Required startup guarantees:

1. No unintended actuation.
2. No heat/power outputs enabled by default.
3. Motion channels initialized to inactive state.
4. Hardware state is queried and normalized to safe outputs.

Typical safe defaults:

1. Relays: de-energized.
2. Motors: duty/setpoint zero, disabled where supported.
3. Thermal outputs: disabled.
4. Pressure/vacuum/high-voltage outputs: disabled or safe vent state per hardware policy.

This contract is mandatory for hardware deployments. The one exception is a
documented opt-out a provider offers for a machine whose process must survive
a provider restart, such as anolis-provider-bread's
`provider.outputs_on_startup: leave`. A provider without one makes its outputs
safe on every start, including a supervised restart; [Safety](safety.md)
lists which providers do.
