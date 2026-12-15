# RFC: actuation authority when a provider loses its controller

**Status:** proposed, open for review; not implemented, and not tracked until
it is accepted. In user-facing docs the mechanism is the *controller-loss
action*; this RFC calls it a *will*, its name on the wire.

The anolis runtime drives hardware through providers: child processes it
starts and talks to over stdin and stdout, in the Anolis Device Provider
Protocol (ADPP, specified in anolishq/anolis-protocol). A provider exposes
devices, their signals and their functions; the runtime reads the signals,
calls the functions, and decides everything else. It runs in one of four
modes, IDLE, MANUAL, AUTO and FAULT, and in AUTO a behaviour tree ticks
([safety.md](../safety.md), [automation.md](../automation.md)). Its safe
state is a ladder of calls declared in `safety.safe_state` ([safety.md](../safety.md),
[configuration-schema.md](../configuration-schema.md)), run at startup and by
the software stop (`POST /v0/estop`).

## The problem

A provider never notices that its controller is gone, and a working device
link is no evidence that the controller is working. A hung tick thread leaves
the poll threads reading, and the polls keep every poll-fed watchdog fed.

How the runtime can go away, and what a provider sees:

| Runtime | What the provider sees | What runs today |
| --- | --- | --- |
| Orderly stop | stdin EOF; SIGKILL to its process group after `runtime.shutdown_timeout_ms` (default 2000) | the provider's own exit path, if it exits in time |
| Restart of one provider after an exchange outran `timeout_ms` | stdin EOF, then SIGKILL as above | the provider's own exit path; a new provider starts |
| Crash | stdin EOF (the pipe's write end closes); under systemd, SIGTERM as well, since the unit stops | the provider's own exit path |
| `systemctl stop` | SIGTERM to every process in the unit's cgroup (systemd's default `KillMode`) | the Python and Rust SDKs end the session in order; the C++ SDK has no SIGTERM handler and dies |
| Hang of the tick thread | nothing: stdin stays open, and the poll threads keep reading | nothing: no SDK has a silence timer, and ADPP has no heartbeat |
| Hang of the whole process | nothing: stdin stays open, and the reads stop too | nothing in the provider |

What each provider then does, as built:

| Provider | On exit | On crash or SIGKILL | While the tick thread hangs | While the whole runtime hangs |
| --- | --- | --- | --- | --- |
| bread | outputs hold (no `on_shutdown`) | outputs hold | the opt-in commands-only lease (`command_watchdog_lease`, with `command_watchdog_ms` above 0 and firmware that offers it), if set | also the firmware command watchdog (`command_watchdog_ms`, default 0, off), which polls feed |
| sparkfun | stops the boards, also on a malformed frame, a broken pipe or a serving-loop error | the SCMD's own failsafe (`failsafe_ms`, default 2000) | nothing: polls feed the failsafe | the SCMD failsafe |
| adafruit | brakes, also on a malformed frame, a broken pipe or a serving-loop error | motors keep their last throttle | nothing | nothing |
| ezo | nothing (sensors only) | nothing | nothing | nothing |
| modulino (unreleased) | puts each board in its safe state | outputs hold; a latch relay keeps its contacts without power | nothing | nothing |

Nobody decided this. Providers have run as stdio children since the first
runtime commit. The rule that a provider "MUST exit cleanly (code `0`) on stdin
EOF" (`anolis-executable-profile-v1.md` §4) came in with the conformance
harness, and nothing records a reason for it. ADPP has no session id,
keepalive or comm-loss action, and its one lease is a per-function hint
(`FunctionPolicy.requires_lease`) that the runtime does not implement. Each
provider repo wrote its own exit behaviour.

Two questions follow:

1. **What should a provider do when it loses its controller?** Run an action
   the machine declared.
2. **Who may actuate, from the loss until an operator has recovered the
   machine?** Nobody but the declared action. Today nothing enforces that:
   FAULT allows manual calls ([safety.md](../safety.md)), and the call
   router's gate for leaving AUTO refuses behaviour-tree calls only.

## Prior art

The sources are EtherCAT and PROFINET I/O, WAGO, Beckhoff, Rockwell (CIP),
CODESYS, and the OPC UA, MQTT 5.0 and ROS 2 specifications. The fieldbus points
come from vendor manuals; the primary fieldbus specifications are not freely
available. Not every source covers every point.

- **Fieldbus I/O declares the action on loss of communication as data, per
  output**: hold, zero or off, a substitute value, or a value for a time T
  and then a final value. Beckhoff documents configurable watchdogs and
  substitute output states.
- **Which action is right depends on the process.** Off is the common
  default, and safety profiles allow only off, but an output that keeps a
  process alive may be better left on.
- **The controller sets the timeout when it connects**, and the I/O owner
  enforces it.
- **Idle and lost are separate.** A controller that is alive but idle is not a
  lost controller. ROS 2 and DDS separate liveliness from deadlines.
- **Nothing is restored on reconnect.** The controller sends its outputs again
  itself.
- **MQTT 5.0's will** is the closest analogue: a client hands the broker a
  message at connect, with an optional delay, and the broker publishes it if
  the client disappears and does not return within the delay. Unlike a will
  here, it is one message, not a sequence of physical operations.

## The proposal

The runtime gives each provider a **will**: an ordered list of ADPP calls,
each with a delay from the loss of the controller. The provider runs it when
it loses its controller. From the moment of loss, the provider and the runtime
both withhold **actuation authority**, the permission to send state-changing
calls, until an operator has recovered the machine. The will is the only thing
that actuates in between.

The responsibilities split three ways:

- **The runtime and the project** decide what should happen to the machine:
  the will's content, the timeouts, and recovery.
- **The provider** executes the will correctly on its hardware, and enforces
  authority on its own session.
- **The device** keeps the protection that must work when both processes have
  failed: its watchdog or lease, or the power cut.

A provider still acts only on calls it was given (`semantics.md` §1.2:
providers do not encode orchestration policy). That principle is not the same
as "a provider never actuates on its own": a provider that brakes a motor
before it reconfigures the driver keeps a device invariant, not a machine
policy. That line is drawn under Providers, below.

### The session state machine

The state of one provider session, as both sides track it:

| State | Will | Authority | Enters on | Leaves on |
| --- | --- | --- | --- | --- |
| **Legacy** | none ever accepted | as today | session start | an accepted SetWill → Armed |
| **Armed** | armed | granted | an accepted SetWill; a Resume; a heartbeat in Lost before any call started | silence, or EOF without a release → Lost; Release → Released |
| **Lost** | armed, calls pending | revoked | silence; EOF without a release; a SIGTERM wait that expires | the first call starts → Executing; a will with no calls → Done at once; a heartbeat before any call starts → Armed; Release → Released |
| **Executing** | running | revoked | the first call starts | the last call ends → Done; Release → Released |
| **Done** | ran | revoked | the last call ends | Resume → Armed; Release → Released |
| **Released** | ended; a Release runs any calls left first | revoked | an accepted Release | the process exits (terminal) |

In every state a provider answers Hello, health and reads, and a call marked
`safe_state` (below) is accepted in every state but Released. Heartbeat is
answered in every state; in Legacy and Released it reports the state, and a
`report_only` session also reports a loss (below).
SetWill and Release are refused in Released; Release is refused in Legacy, so
a session that was never armed ends exactly as it does today.

The invariants the conformance tests check:

1. Installing a will does not grant authority; SetWill leaves authority as it
   was. A Legacy session acts as today, and an Armed one has authority until a
   loss.
2. Declaring loss revokes authority at once, before the first call runs.
3. No ordinary call changes state while authority is revoked: Lost, Executing,
   Done and Released all refuse it. Calls to READ functions, protocol requests,
   the will's own calls and calls marked `safe_state` still run (Released
   refuses those too).
4. A will that has started runs to its end. A heartbeat that returns does not
   cancel it.
5. Once a will call has started, a heartbeat that returns is not recovery.
   Only Resume, which the runtime sends after an operator recovers the
   machine, restores authority. A heartbeat before any call has started or
   been superseded cancels the will and restores Armed, since nothing was
   actuated.
6. A will runs at most once per incident.
7. A released session never regains authority, and the process ends.

### Positions

These are the positions this RFC takes. Each is open to review; the main
alternatives to the larger ones are under Questions for reviewers.

1. The will goes over the existing stdio session. Detaching and reattaching
   (providers as long-lived services, fencing, a reconcile step) is a later,
   separate feature.
2. A project declares the will per device in its own block, and the runtime
   sends each provider one ordered list. Without a declaration, a device's
   part is its safe-state calls, at once. Where the safe state is declared as
   `hooks`, the list keeps the hook order within each provider; order across
   providers is lost, since each provider acts alone.
3. Each device with actuating (`ACTUATE`) functions must have at least one
   call in the will, or an explicit decline (position 4). Function by
   function, the runtime reports in health which actuating functions no will
   call targets, without refusing anything: a device often makes an output
   safe through a dedicated stop function, not by calling the one that
   energises it. Neither check proves that the machine reaches a safe state.
   CONFIG functions and functions with no category are not checked.
4. A will for a device with actuating functions has at least one call, and
   every delay is finite. Keeping an output on is a call that keeps it on; a
   device whose will must do nothing says so explicitly (`calls: []` with
   `decline: true`), and the runtime reports that protection was declined.
5. Liveness follows the runtime's progress: its main loop, and in AUTO its tick
   loop, not the polls. Three timeouts are kept apart: the runtime's progress
   timeout, the provider's heartbeat timeout, and a per-call execution budget.
   Only two paths mark their calls `safe_state`: the software stop
   (`POST /v0/estop`) and `safety.on_shutdown`. The provider accepts those
   whatever its authority, so the operator's stop still reaches a device whose
   provider is in a loss that the runtime has not yet seen. A `safe_state`
   call cancels the will's calls still pending for its device, and takes the
   device out of the armed will until the next SetWill, so neither a delayed
   will call nor a later loss can undo the stop. The runtime sends no SetWill
   while the software stop is latched, and re-arms after it is cleared. FAULT hooks, the startup safe state and
   the device-loss re-assert are not marked: they are automatic, and a
   provider in an incident refuses them.
6. The heartbeat timeout defaults to three times the provider's `timeout_ms`.
   That is a heuristic, not a guarantee; the timing bounds are stated below.
7. Each device has one will, the same in every mode.
8. Loss revokes authority at once (invariant 2). A heartbeat before any call
   has started cancels the pending calls, restores Armed, and is reported and
   logged; the run carries on. Once a call has started, the will runs to its
   end. A will with no calls (every device declined, or every device taken
   out by a software stop) goes straight to Done, and counts as a will that
   ran. So does a loss in which a `safe_state` call cancelled the pending
   calls: the report must not read as the controller coming back.
9. A will that ran puts the whole run into FAULT, and a controller-loss latch
   withholds authority on that provider until an operator recovers it. FAULT
   alone does not: it allows manual calls.
10. Recovery is separate from re-arming. SetWill installs a will; Resume
    restores authority. The runtime sends Resume only after the operator's
    recovery (FAULT → MANUAL, or clearing the software-stop latch), and only
    once the report is complete: the runtime refuses that recovery while any
    provider's will is still running, and says why.
11. Without `automation.enabled`, a will that ran engages the software-stop
    latch in place of FAULT. An operator clears it.
12. Release is terminal and applies only to a session that has accepted a
    will. It ends authority, runs any calls left of a will in progress, and
    the provider exits within a bound. A lost reply proves nothing either way;
    the runtime writes the request again before it closes stdin.
13. The runtime releases a provider only for a planned end: an orderly stop,
    or a restart an operator or a config change asked for. A failure on an
    Armed provider's session (an exchange that timed out, a provider that
    stopped answering) is an incident on that provider, whether or not
    supervised restart is enabled: the runtime sends no release, and the old
    provider runs its will on silence or on EOF. A Legacy provider's failure
    is handled as it is today.
14. An orderly stop of the runtime runs `safety.on_shutdown`: `safe_state`, the
    default, runs the safe-state ladder before the providers are released;
    `leave` runs nothing. It does not follow `safety.on_startup`. This changes
    every project at upgrade, Legacy providers included: a project that keeps
    its outputs across `systemctl restart` today (with `on_startup: leave`)
    must also set `on_shutdown: leave`. (Today only bread holds its outputs
    across a restart; sparkfun and adafruit stop on exit whatever
    `on_startup` says.) The runtime warns at config load when
    `on_startup` is `leave` and `on_shutdown` is unset, and the release notes
    say so.
15. A provider that has never accepted a will keeps every protection it has
    today. Only an accepted will supersedes a provider's own exit stops, and
    only on that session. Device invariants stay in the provider for good.
16. A will-capable provider that cannot be armed, a replacement provider that
    cannot be armed, and an actuating device with no will call and no decline
    are quarantined: readable, refused ordinary state-changing calls, and
    still reached by calls marked `safe_state`, with the reason in health. A
    device absent at arming is left out of the will, not counted against it,
    and is quarantined only once it registers, until the runtime arms it. A
    valid will that is replaced by an invalid one stays armed, and the
    rejection is reported. Quarantine clears by itself once the provider or
    device is armed; it needs no operator. The installation stays
    observable.
17. A provider that does not support wills runs as today. The runtime reports
    the gap.
18. Will calls must be synchronous: a call to a function the provider runs
    asynchronously (one that returns an `operation_id`) is refused at SetWill.
19. The will is an optional ADPP capability, `supports_will`, with its own
    conformance tests, not a conformance level. Process behaviour (stdin EOF,
    SIGTERM) goes in the executable profile, and a provider that declares the
    capability may not waive those clauses. The harness gains a capability
    marker driven by the conformance manifest, as levels are; today it gates
    on levels only.
20. The wire name is *will* (`SetWill`). User-facing docs call it the
    *controller-loss action*, and the config key is `controller_loss`.
21. This RFC lives in `anolis/docs/rfcs/controller-loss.md`, beside
    provider-declared safe state. Once it is accepted, its protocol clauses go
    into anolis-protocol's `semantics.md` and the executable profile in their
    own PR.

### Protocol (anolis-protocol)

Four requests are added to the `Request` and `Response` oneofs, and one field
to `CallRequest`:

```proto
// Added to the existing CallRequest.
//   bool safe_state = 7;  // the controller's safe-state path; see Authority

message SetWillRequest {
  // Chosen by the runtime; rises with each SetWill on a session.
  uint64 generation = 1;
  // 0: no heartbeat. The will runs only on EOF without a release, and a
  // SIGTERM waits for stdin with no time limit.
  uint32 heartbeat_timeout_ms = 2;
  // Run in order. Delays do not decrease along the list.
  repeated WillCall calls = 3;
  // Time silence and report a loss in heartbeat replies, and nothing else:
  // the session stays Legacy, with every behaviour it has today.
  bool report_only = 4;
}

message WillCall {
  // Time from the loss of the controller to this call. 0 runs it at once.
  uint32 delay_ms = 1;
  // Time after which the call's outcome is reported unknown; 0 means the
  // provider's default.
  uint32 budget_ms = 2;
  // `deadline` and `idempotency_key` must be unset.
  CallRequest call = 3;
}

message SetWillResponse {}

message HeartbeatRequest {}

message HeartbeatResponse {
  SessionState state = 1;
  uint64 generation = 2;
  // Set from the start of an incident until Resume or Release.
  WillReport report = 3;
}

message ResumeRequest {
  // The incident the operator recovered.
  uint64 incident = 1;
}

message ResumeResponse {}

message ReleaseRequest {}

message ReleaseResponse {
  // Set when the release came during an incident.
  WillReport report = 1;
}

enum SessionState {
  SESSION_STATE_UNSPECIFIED = 0;
  SESSION_STATE_LEGACY = 1;
  SESSION_STATE_ARMED = 2;
  SESSION_STATE_LOST = 3;
  SESSION_STATE_EXECUTING = 4;
  SESSION_STATE_DONE = 5;
  SESSION_STATE_RELEASED = 6;
}

message WillReport {
  // Counts incidents on this session, from 1.
  uint64 incident = 1;
  uint64 generation = 2;
  enum Trigger {
    TRIGGER_UNSPECIFIED = 0;
    TRIGGER_HEARTBEAT_SILENCE = 1;
    TRIGGER_EOF_WITHOUT_RELEASE = 2;
    TRIGGER_SIGTERM_WAIT_EXPIRED = 3;
  }
  Trigger trigger = 3;
  // For people and telemetry; `incident` identifies it.
  google.protobuf.Timestamp lost_at = 4;
  // True once every call has an outcome.
  bool complete = 5;
  repeated WillCallOutcome outcomes = 6;
}

message WillCallOutcome {
  // The call's position in the will.
  uint32 index = 1;
  enum Result {
    RESULT_UNSPECIFIED = 0;
    RESULT_PENDING = 1;     // not started
    RESULT_COMPLETED = 2;   // the call returned CODE_OK
    RESULT_FAILED = 3;      // the call returned an error; see status
    RESULT_UNKNOWN = 4;     // it outran its budget, or the provider ended
    RESULT_CANCELLED = 5;   // a heartbeat returned before it started
    RESULT_SUPERSEDED = 6;  // a safe_state call to its device came first
  }
  Result result = 2;
  Status status = 3;
  google.protobuf.Timestamp ran_at = 4;
}
```

`RESULT_COMPLETED` means the provider's call returned, not that the device
reached a state: no result verifies a physical condition. Verification by a
read-back is later work.

The wire change is a MINOR release: new messages, and new oneof fields with
new numbers. A provider advertises the capability with the Hello metadata key
`supports_will` (`"true"` or `"false"`; absent means `"false"`), and declares it
in its conformance manifest. A provider that advertises `"true"` takes on the
clauses below, tagged **[cap: will]**, at any conformance level. The runtime
sends these requests only to such a provider; others answer them with an
error today (`CODE_INVALID_ARGUMENT` in the Python and Rust SDKs), and the
clauses do not change that. `CallRequest.safe_state` is ignored by a provider
without the capability, as an unknown field is.

- **SetWill.** Each call is validated as in §8.3, without running it. One bad
  call refuses the whole SetWill with the §8.3 code, and any previous will
  stays armed. These are also `CODE_INVALID_ARGUMENT`: a call with `deadline`
  or `idempotency_key` set, delays that decrease along the list, a call to a
  function the provider runs asynchronously, and a generation not above the
  last one. SetWill is accepted in Legacy, Armed and Done; it replaces the
  will without changing authority. In Lost and Executing it is refused with
  `CODE_FAILED_PRECONDITION`.
- **Authority.** In Lost, Executing and Done the provider refuses every Call
  to a function that is not READ with `CODE_FAILED_PRECONDITION` ("controller
  lost"), unless the call is marked `safe_state`. In Released it refuses those
  too. It serves reads, Hello, health and the requests here, and runs the
  will's calls itself. The `safe_state` mark is the controller's word that a
  call is an operator's or a shutdown's safe-state path; the provider does
  not check what the call does, as it does not today. A `safe_state` call that
  arrives during a loss marks the will's calls still pending for the same
  device `RESULT_SUPERSEDED`, and the rest of the will runs to its end; once
  nothing is pending and no will call is running the session is Done, and the
  incident counts as a will that ran. In any state, it also takes its device out
  of the armed will until the next SetWill: a software stop followed by a
  runtime crash must not run a will call that turns the device back on.
- **Silence.** With `heartbeat_timeout_ms` above 0, an Armed provider is in
  loss when no HeartbeatRequest has arrived for that long, on a monotonic
  clock. Other requests do not count: the poll threads can keep reading while
  the tick thread is stuck. Before it declares loss, the provider reads the
  complete frames already buffered, without waiting for more; a complete
  HeartbeatRequest among them counts, a partial frame does not, and several
  count as one.
- **Running.** Calls run in list order, each once its delay has passed since
  the loss. A call that outruns its budget is reported `RESULT_UNKNOWN` at
  once; the provider cannot abandon a handler partway through a bus
  transfer, so the next call runs when the handler returns, and the outcome is
  updated then. A failed call does not stop the calls after it. Between will
  calls the provider keeps serving requests.
- **report_only.** A SetWill with `report_only` set leaves the session in
  Legacy: the provider times silence and reports a loss in its heartbeat
  replies, and keeps its own fallbacks, its exit stops and its refusal of
  Release. It revokes nothing and runs nothing.
- **Heartbeat in Lost.** Before any call has started or been superseded, a
  HeartbeatRequest
  cancels the pending calls (`RESULT_CANCELLED`), returns the session to
  Armed, and the reply carries the report once. After a call has started, the
  will runs on; every reply carries the report, and the session stays without
  authority until Resume.
- **Resume.** Accepted in Done for the incident it names; the session returns
  to Armed under the will armed now. In Lost or Executing it is refused with
  `CODE_FAILED_PRECONDITION` ("will still running"), and the runtime sends it
  again when the report is complete. In any other state, or for another
  incident, `CODE_FAILED_PRECONDITION`.
- **Release.** Accepted in Armed, Lost, Executing and Done, and terminal;
  refused in Legacy, where the session ends as it does today, and in
  Released, so a repeated Release changes nothing. Pending and delayed calls
  run at once, and the reply carries the report. The provider
  then refuses every state-changing call, and exits `0` on EOF or after
  `heartbeat_timeout_ms` (2 s if 0), whichever comes first. It must not fail
  if the reply cannot be written. A runtime that gets no reply knows nothing
  about the release.
- **At most once.** A will runs at most once per incident in one provider
  process. A provider that dies mid-call leaves the effect unknown; nothing
  here promises exactly-once physical effects.

The executable profile §4 keeps its rule for every provider: exit `0` on stdin
EOF. It gains clauses tagged [cap: will]:

- **EOF without a release** in Armed: loss (`TRIGGER_EOF_WITHOUT_RELEASE`). In
  Armed, Lost and Executing the provider runs the calls left at once, ignoring
  delays, writes the report to stderr, and exits `0`. A restarting runtime
  starts new providers on the same bus, so an old provider still waiting out
  a delay would fire into the new run. In Legacy it exits as it does today.
- **SIGTERM** defers to stdin. Under systemd the runtime and its providers
  receive SIGTERM together, on a stop and after a crash, so the provider keeps
  reading: a release then EOF is an orderly end, and EOF without a release is
  handled as above. If neither arrives within `heartbeat_timeout_ms`
  (`TRIGGER_SIGTERM_WAIT_EXPIRED`), it runs the calls left at once and exits
  `0`. With a timeout of 0 the wait has no limit: a hung runtime that is
  stopped is killed with its providers at the unit's stop timeout, and one
  that nobody stops stays hung, since the shipped unit sets no `WatchdogSec`.
  A timeout of 0 gives up the hang case. In Legacy, SIGTERM acts as today.
- **SIGKILL, a provider crash, the host.** Nothing runs. That is the device's
  own protection, below this layer.

### Timing

Three timeouts, each owned by one side:

| Timeout | Owner | Bounds |
| --- | --- | --- |
| progress timeout, `T_p` (`controller_loss.progress_timeout_ms`, default `T_h / 3`) | runtime | how long the runtime waits for progress before it stops sending heartbeats |
| heartbeat timeout, `T_h` | provider | how long the provider waits for a heartbeat before it declares loss |
| call budget, `budget_ms` | provider | how long one will call may take before its outcome is reported unknown |

The runtime sends a heartbeat every `T_h / 3` while it is making progress. The
provider's bound is on *receipt*: the longest gap between two heartbeats it
receives is one send interval, plus one exchange it waits behind, plus jitter:
`T_h / 3 + T_e + J`, where `T_e` is the provider's `timeout_ms`. The heartbeat's
own exchange does not count, since the provider has the request when it starts.
At the defaults, `T_h` = 15 s and `T_e` = 5 s, that gap is 10 s plus jitter.
The runtime can wait up to `T_e` to write a frame and again to read the reply,
but the write blocks only on a full pipe, so the bound uses one `T_e`.
The default is a heuristic for that, not a guarantee; a project with slow
exchanges raises `T_h`, and the runtime warns when `T_h` is below
`T_h / 3 + T_e`.

Detection is not immediate. A tick that stalls is declared lost by the provider
up to `T_p + T_e + T_h` after it stalls, since the last heartbeat can wait
behind an exchange: 25 s at the defaults. A tick stuck waiting on a lock
counts as progress for up to `T_h` first, which makes it up to
`T_h + T_p + T_e + T_h`: 40 s. A will's delays come on top. The bench tests in
Staging measure these.

### SDKs (anolis-provider-sdk, anolis-provider-sdk-python, anolis-provider-sdk-rust)

The SDKs carry the machinery: the session states and their call gate, storing
the will, the silence timer (which fires while the SDK waits for input as well
as between requests), running calls through the provider's own handler within
their budgets, Resume and Release, EOF with and without a release, SIGTERM that
defers to stdin (the C++ SDK has no SIGTERM handler today), and advertising
`supports_will`. Each SDK's serving loop is its own, so one shared conformance
corpus runs against all three, with real elapsed time as well as a
controllable clock.

### Runtime (anolis)

- **Declaration.** It sits under each provider in the project config:

  <!-- validate: none -->
  ```yaml
  providers:
    - id: board0
      timeout_ms: 5000
      controller_loss:
        heartbeat_timeout_ms: 15000  # default: 3 x this provider's timeout_ms
        devices:
          heater0: {}                # its safe calls at once (also the default)
          mixer0:
            delay_ms: 60000          # hold a minute, then its safe calls
          pump0:
            calls:                   # keep it running: a call that keeps it on
              - { function_name: set_speed, args: { rpm: 30 } }
  ```

  A device entry may set one `delay_ms` for its planned calls, or list `calls`
  of its own, each with its own `delay_ms` and `budget_ms`. Without `calls`,
  the runtime plans the device's calls from the `safety.safe_state` ladder, as
  it does for `POST /v0/estop`. The runtime merges the devices' calls into one
  list per provider, ordered by delay and, within one delay, by hook order or
  by the order of the declaration. Only devices registered at arming are in
  the list (position 16).
- **Authority.** The runtime keeps a new controller-loss latch per provider,
  beside the device-loss latch, which differs from it: that latch is per
  device, refuses only the tree's calls, and clears on MANUAL → AUTO. While
  the controller-loss latch is set, the runtime refuses every ordinary
  state-changing call to that provider, from the tree, FAULT hooks and an
  operator alike, and still sends calls marked `safe_state`. It is set by an
  incident on an Armed provider (a report of a will that ran, or a session
  failure, position 13). It is cleared by the operator's recovery once the
  report is complete; a failed session's report counts as complete at once,
  since nothing more will arrive. After recovery the runtime sends Resume to
  the same session, resending it while that session reports the incident as
  still running. A replacement session has no incident and gets no Resume:
  clearing the latch is enough. Quarantine (position 16) is a separate refusal with the same
  effect on calls; it clears when the provider or device is armed.
- **Arming.** SetWill goes to every provider once the runtime's main loop is
  running, after all providers are discovered, so that no provider is armed
  while the runtime is still starting the others. A provider is published for
  ordinary actuation only once its will is accepted. SetWill goes again after
  a supervised restart, when a device registers or returns, and when the
  config changes; it is not sent to a provider whose latch is set until the
  report is complete, nor to any provider while the software stop is latched.
  Clearing the software stop re-arms every provider, which restores the
  devices the stop took out of their wills.
- **Feeding.** A sender for each provider sends HeartbeatRequest every
  `T_h / 3`, and only while the runtime is making progress: its main loop
  (`Runtime::run`, every 100 ms in every mode) has turned within `T_p`, and in
  AUTO its tick loop has too. The tick loop turns once per tick period
  whether or not it runs a tick, as it does after a run ends or while AUTO is
  being left. It calls providers itself, so a tick in a provider call counts
  as progress until that call's `timeout_ms` has passed, counted from when the
  exchange starts; waiting for the call router or the session lock before
  that counts for at most `T_h`. The session lock is a `std::timed_mutex`
  with no priority, so the provider session gets a scheduler of its own:
  heartbeats go ahead of queued exchanges, an exchange in progress is not
  interrupted, and polling cannot starve a heartbeat. The sender also sends
  SetWill, Resume and Release, so the main loop never blocks on provider I/O.
  The existing `ProviderSupervisor::record_heartbeat` names a different thing,
  the provider's liveness as the runtime sees it; one of the two is renamed in
  the implementation.
- **On a report.** A loss reported by a `report_only` session is an event and
  nothing more; such a provider has no will calls and is not quarantined for
  it (positions 3 and 16 apply to sessions with a will). A report with at
  least one call, every one cancelled, means the controller came back before
  any call ran: the runtime publishes an event and carries on. Otherwise it
  sets the provider's controller-loss
  latch, enters FAULT and runs the FAULT hooks, and publishes an event naming
  the provider, the incident and the outcomes. The latch refuses the hooks'
  calls to that provider, and their results say so: the will has already
  driven it. Without automation it engages the software-stop latch in place of FAULT. A
  report repeated on later heartbeats carries the same `incident` and is
  handled once.
- **Shutdown.** An orderly stop runs in this order: stop the behaviour tree;
  close the operator's API except the software stop (today
  `Runtime::shutdown()` stops the HTTP server after the tree), so that calls,
  mode requests and clearing the software stop all end; run
  `safety.on_shutdown`; send ReleaseRequest to every provider; stop the
  providers one by one. No SetWill goes out once `on_shutdown` has run, since
  re-arming would restore the devices it took out of the wills. Once the tree has stopped, and until the release, the
  sender feeds the heartbeat without the progress gate, since `Runtime::run`
  has already left its loop. Before then the gate follows the tick loop alone:
  stopping the tree joins the tick thread with no time limit, so a hung tick
  hangs the shutdown too, the heartbeat stays silent, and the wills run as
  they would without the stop. `on_shutdown`'s calls are marked `safe_state`,
  so they reach a provider already in an incident and cancel its pending calls
  for those devices; its release then runs whatever is left. The shutdown
  reports both. Release goes only to sessions that accepted a will; a Legacy
  provider gets EOF and ends with its own exit path, as today. The sender
  writes ReleaseRequest outside the exchange path, so it does not need a
  healthy session, and reads the reply with a timeout of its own; a release
  whose reply times out during shutdown is not a failed session and not an
  incident. It writes the request again before it closes stdin. The runtime
  always sets `budget_ms` on will calls (default: the provider's
  `timeout_ms`), so it knows each will's bound. Stopping a provider in an
  incident waits for its will, up to the sum of its calls' budgets, in
  addition to `runtime.shutdown_timeout_ms`, before the SIGKILL. A handler that
  outruns its budget is cut by that SIGKILL, and its outcome stays unknown.
  Providers are stopped one by one, so these waits add up; the shipped unit's
  `TimeoutStopSec` must cover the total, so `install.sh` will set it from the
  config (today the unit sets none). Under systemd the providers'
  SIGTERM wait runs from the signal, so the sequence up to the release should
  fit inside `T_h`; if it does not, a provider runs its calls left and exits
  before its release arrives.
- **A failed session.** When an Armed provider's session fails (an exchange
  outran `timeout_ms`), the runtime can no longer send it heartbeats, and the
  provider runs its will on silence. The runtime sets the provider's latch at
  once and handles it as a report whose outcomes are unknown: FAULT, or the
  software-stop latch without automation. With `heartbeat_timeout_ms` 0 the
  provider runs nothing until EOF. Supervised restart is opt-in
  (`restart_policy.enabled`); without it the session stays failed, as today,
  and the provider stays refused until the runtime restarts, though the run
  can be recovered for the other providers.
- **Restart of one provider.** A planned restart releases the old provider
  first. A restart after a failure sends no release (position 13): the old
  provider gets EOF and runs its calls left, and the runtime waits for them,
  up to the sum of their budgets, before the SIGKILL. Its stderr is all that
  records the outcomes. The replacement follows the existing two-phase
  replacement in `restart_provider`, extended: start and discover it,
  validate its inventory, arm it (only once the software stop is clear; until
  then it stays Legacy), and publish it, with its latch still set until an
  operator recovers. A Legacy provider restarts as it does today.
- **No support.** A provider whose Hello lacks `supports_will="true"` runs as
  today, Legacy. The runtime logs it at startup and reports a health key,
  `controller_loss: unsupported`.

### Providers

A provider's own actuation is of two kinds.

- **Device invariants** stay in the provider for good: actuation that keeps
  the device's own state coherent whatever the machine wants, such as braking
  a motor before reconfiguring its driver, or setting a chip up again after it
  lost its configuration.
- **Machine fallbacks** stop on an Armed session only: actuation that stands
  in for a missing controller decision. In a Legacy session, which is every
  session under a runtime that never sends SetWill, they run exactly as today.

| Fallback | Superseded on an Armed session by | Exists today? |
| --- | --- | --- |
| the exit stops in sparkfun, adafruit and modulino, on EOF and on adafruit's other session ends | `safety.on_shutdown` on an orderly stop; the will on a crash or hang | no |
| bread `outputs_on_startup`; the adafruit brake, the sparkfun stop and the modulino safe state when a board first connects | not superseded: they run when the process starts, before any SetWill, so every session is Legacy then, and they stay. A board that first connects later, on an Armed session, is set up the same way: that is a device invariant. | — |
| bread's safe outputs on a device's recovery; the adafruit brake and the sparkfun stop when a lost board answers again | the device-loss latch, which re-runs a device's safe-state calls when a latched device answers again | yes, for a loss the runtime sees; not for one between two polls |
| the re-brake after a chip restart (sparkfun, adafruit) | reboot detection in the runtime, entering FAULT | no |

A provider stops a fallback only on an Armed session and only once its
replacement exists. The startup fallbacks stay, so the Safe Initialization
Contract in [providers.md](../providers.md#safe-initialization-contract) still
holds. Which of a provider's actions are invariants is set out in
each provider's docs when it adopts the capability.

### Project (anolis-projects)

bioreactor-v1 declares its `controller_loss` blocks. Its impeller and pump1
are the two motors of one board, `dcmt0`. Each DCMT call carries both motors,
but each motor has its own mode, and the impeller runs a closed speed loop
while pump1 runs open loop. If an open-loop call with 0 for both motors stops
pump1 and leaves the impeller's loop running, which the firmware has to
confirm, `dcmt0` can stage its will: that call at once, and the full safe
calls after a delay. Until that is confirmed, `dcmt0` runs its safe calls at
once, as the heater does. The runbook gains a section on what a runtime hang
does.

## What it does not solve

- **It is not a safety function.** It is an unrated controller-loss response
  through software-commanded outputs: a bus command to a powered device is at
  best a Category 2 stop (`safety.md`, stop categories). A will runs in the
  provider process, on the same host and the same bus as everything it
  protects. A host crash, a power loss, a provider crash, a hung provider and
  a bus fault all stop it. Protection that must hold through those stays in
  the device: its watchdog or lease, or the power cut.
- **A device's own watchdog can act first.** On a whole-runtime hang the polls
  stop too, so a poll-fed watchdog (bread's `command_watchdog_ms`, the SCMD's
  `failsafe_ms`) trips after its own timeout. A delay longer than that never
  applies on such a hang.
- **Coverage is structural.** Two functions can drive one output, one function
  can drive several, and a covered function can be called with the wrong
  arguments. Position 3 checks only that each actuating device has a will
  call; the rest is the project's.
- **A will is static.** It is a list fixed when the runtime arms the provider.
  It does not know what an operator did with ordinary calls before the loss:
  a will call that keeps a device on turns it on even if an operator had
  turned it off. Only a `safe_state` call takes a device out of the will.
- **It does not reattach.** A runtime that restarts starts new providers, and
  its startup safe state runs as it does today. Keeping a provider alive
  across a runtime restart is the later detach and attach feature.
- **It cannot report an EOF trigger to anyone.** The controller is gone by
  then. The outcomes go to stderr, and the next runtime starts from its own
  startup safe state.
- **A release ends protection by design.** After an accepted release the
  provider runs nothing more and exits; a runtime that crashes between the
  release and its own exit leaves the outputs as the release and
  `on_shutdown` left them. That is the ownership boundary.

## Relation to other work

- **Provider-declared safe state** (`anolis/docs/rfcs/provider-declared-safe-state.md`)
  argues that a request beats a call list, because a provider can sequence,
  read back and retry. A will is a call list for the reason that RFC's
  required revision 3 gives: the safe state belongs to the machine, not the
  device. Once EnterSafeState exists, a will call can ask for it instead.
- **Device watchdogs and leases.** A device's own watchdog sits below the will
  and covers the cases the will cannot. Most are fed by any traffic, polls
  included, so they act on a whole-runtime hang but not on a hung tick.
  bread's opt-in `command_watchdog_lease` is refreshed only by actuating
  commands, so it does act on a hung tick. Feeding a lease from the same
  progress the heartbeat follows is separate work.
- **One authority model.** The software-stop latch, the device-loss latch,
  mode-transition hooks, provider supervision, the startup safe state and this
  latch each decide who may actuate. This RFC adds one more latch beside them,
  with the same refusal path in the call router, so that they can later
  converge on one model of authority, machine policy and reconciliation.

## The model

[`tools/controller-loss/`](../../tools/controller-loss/README.md) holds a
bounded TLA+ model of one provider session, its will, the runtime's latch and
software stop, FAULT from other causes, and the ways the runtime can go away.
It checks five properties: from a loss until recovery only the will and
`safe_state` calls change an output; an output a `safe_state` call made safe
stays safe until recovery; a never-armed provider keeps its own exit stop;
once `on_shutdown: safe_state` has run every output stays safe; and an orderly
shutdown under it ends with every output safe. Eight rules of this RFC each
have a configuration that drops the rule and fails one of the properties.
Three of those rules came from the model, or from probing it in review: a
`safe_state` call takes its device out of the armed will; no provider is
armed while the software stop is latched, a replacement included; and the
operator's API, clearing the software stop included, closes before
`on_shutdown` runs. Without the first, a
software stop followed by a runtime crash turns a kept-on device back on. The
model is non-normative and says nothing about any implementation.

## Staging

1. **Detection only.** The progress gate, the heartbeat and its session
   scheduling, the silence timer and the Lost report, in the C++ SDK and the
   sim provider. SetWill carries `report_only`, so every session stays
   Legacy: the provider reports a loss and revokes nothing, the runtime logs
   it, and nothing in any provider's
   actuation changes. `report_only` stays afterwards as a way to observe a
   machine before arming it.
2. **Immediate wills and authority.** Delay-0 calls only, budgets, the
   provider's call gate and the runtime's controller-loss latch, Resume,
   quarantine, and incident reports; against a stateful sim provider.
3. **Lifecycle.** Terminal Release, `safety.on_shutdown`, planned against
   failure restarts, arming on restart and registration, and Legacy against
   Armed compatibility.
4. **Delayed and staged wills.** Delays, cancellation before the first call,
   and running to the end after it.
5. **Provider adoption.** The Python and Rust SDKs pass the same corpus;
   providers declare `supports_will`, sort their actuation into invariants and
   fallbacks, and stop the fallbacks on Armed sessions; bioreactor-v1 declares
   its blocks. Bench tests time each device's will on a stalled tick thread
   with the polls still reading, and on a SIGSTOPped runtime, where the
   device watchdogs may act first.

## Tests

A shared corpus, run against every SDK and the runtime, beside the bench tests:

| Area | Case | Expected |
| --- | --- | --- |
| Detection | tick thread stalls, polls continue | loss declared |
| Detection | main loop stalls; whole runtime SIGSTOPped | loss declared |
| Detection | healthy runtime idle, or one slow exchange within the budget | no loss |
| Detection | polling saturates the session | heartbeat not starved |
| Detection | a partial frame; several complete heartbeats buffered | the partial frame does not count; the complete ones count as one |
| Authority | software stop while the provider is Lost and the runtime does not know | reaches the device (`safe_state`) and cancels that device's pending will calls |
| Authority | FAULT hook or device-loss re-assert to a provider in an incident | refused |
| Authority | software stop, then a runtime crash, with a will that keeps a device on | the device stays off |
| Lifecycle | Release to a Legacy provider | refused; the provider ends as today |
| Lifecycle | a will longer than `shutdown_timeout_ms` on a failure restart | runs to its end before SIGKILL |
| Authority | ordinary call in Lost, Executing, Done or Released | refused |
| Authority | heartbeat before the first call; after it | cancelled to Armed; will runs on |
| Authority | operator call after a will ran | refused until recovery and Resume |
| Arming | SetWill rejected | previous will kept, rejection reported |
| Arming | new actuating device, or a replacement provider that cannot be armed | quarantined |
| Lifecycle | orderly stop | `on_shutdown` runs, then release, then exit |
| Lifecycle | crash before release; after release | will runs; nothing runs |
| Lifecycle | release reply lost | runtime assumes nothing |
| Lifecycle | malformed frame, broken pipe | defined end, fallback as the state says |
| Lifecycle | systemd stop and crash under the shipped unit | as specified |
| Compatibility | old runtime, new provider | Legacy: today's protection intact |
| Compatibility | new runtime, old provider | runs; `controller_loss: unsupported` |

## Questions for reviewers

Each names the choice this RFC makes, the main alternative, and what each
costs.

1. **A failed session is an incident.** When an Armed provider's exchange
   times out, its will runs and the run goes to FAULT. The alternative
   releases it and restarts it quietly, which avoids a FAULT on a flaky bus
   but drives nothing when the provider is truly wedged. Which?
2. **The whole run goes to FAULT.** A will that ran on any provider faults the
   whole run. The alternative faults only the devices affected, which keeps
   the rest of a run going but leaves the runtime to judge whether a partial
   machine is still safe and meaningful.
3. **Legacy by default.** A provider without wills runs, with the gap
   reported, and keeps its behaviour; `on_shutdown` (position 14) is the one
   change every project sees. The alternative requires wills unless the
   project opts out, which is stricter but stops every existing project at
   upgrade.
4. **One list per provider.** Order holds within a provider, not across
   providers, which have no common coordinator once the controller is gone. Is
   per-provider order enough?
5. **Declined protection.** A device whose will must do nothing says so with
   `decline: true`. Is an explicit decline the right escape, or should some
   devices be exempt by category?
6. **Detection time.** The defaults give up to 25 s to declare a stalled tick
   and up to 40 s for one stuck on a lock, before any delay. Should the
   defaults be tighter, at the cost of false losses on slow buses?

7. **A safe-state mark on the wire.** `CallRequest.safe_state` lets the
   software stop and the shutdown safe state reach a provider in a loss, and
   cancels the will's pending calls for that device. It is the controller's
   word; a provider does not check it. FAULT hooks and other automatic paths
   do not carry it. The alternative is a separate request for those calls,
   which is the same trust with more surface. Is a mark on CallRequest
   acceptable, and are these the right two paths?

## Open

None. A refused SetWill, a will that cannot be planned on a restart, and a
device registered after arming are answered by quarantine (position 16).
