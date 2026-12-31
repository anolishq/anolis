# RFC: actuation authority when a provider loses its controller

**Status:** accepted; stage 1 is implemented (the runtime, the C++ SDK and the
sim provider) and still to be measured on a rig, the rest is not. Tracked under anolishq/anolis#985,
in the stages below. A wire message's field numbers are final once a protocol
release carries it; its behaviour stays provisional until stage 2. In
user-facing docs the mechanism is the *controller-loss
action*; this RFC calls it a *will*, its name on the wire.

The anolis runtime drives hardware through providers: child processes it
starts and talks to over stdin and stdout, in the Anolis Device Provider
Protocol (ADPP, specified in anolishq/anolis-protocol). A provider exposes
devices, their signals and their functions; the runtime reads the signals,
calls the functions, and decides everything else. It runs in one of four
modes, IDLE, MANUAL, AUTO and FAULT, and in AUTO a behaviour tree ticks
([safety.md](../safety.md), [automation.md](../automation.md)). Its safe
state is a ladder of calls declared in `safety.safe_state`
([configuration-schema.md](../configuration-schema.md)), run at startup and
by the software stop (`POST /v0/estop`). An observed emergency stop
(`safety.stop_chain`) holds the same latch and makes the same calls, except to
the devices it cuts off.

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
| Hang of the tick thread | stdin stays open, and the poll threads keep reading; a provider in the observe regime gets no heartbeat | a provider that supports the observe regime (stage 1) reports the loss when heartbeats return; it changes no output |
| Hang of the whole process | nothing: stdin stays open, and the reads stop too | nothing in the provider |

What each provider then does, as built:

| Provider | On exit | On crash or SIGKILL | While the tick thread hangs | While the whole runtime hangs |
| --- | --- | --- | --- | --- |
| bread | outputs hold (no `on_shutdown`), unless `command_watchdog_ms` is set, when the board trips once nothing feeds it | the same | the opt-in commands-only lease (`command_watchdog_lease`, with `command_watchdog_ms` above 0 and firmware that offers it), if set | also the firmware command watchdog (`command_watchdog_ms`, default 0, off), which polls feed |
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
   machine?** Nobody but the declared action, and the operator's stop. Today
   nothing enforces that: FAULT allows manual calls ([safety.md](../safety.md)),
   and the call router's gate for leaving AUTO refuses behaviour-tree calls
   only.

## Prior art

- **EtherCAT I/O watchdogs.** On an interruption in process data, a terminal's
  watchdog switches its outputs to a defined state; the time and the state are
  configured per terminal ([Beckhoff EJ2502
  watchdog](https://infosys.beckhoff.com/content/1033/ej2502/2414677259.html),
  [EL2502-0005 watchdog
  function](https://infosys.beckhoff.com/content/1033/el2502-0005/13441053195.html)).
  Fieldbus I/O commonly offers hold, off, a substitute value, or a value for a
  time and then another; which is right depends on the process.
- **MQTT 5.0's will** ([OASIS MQTT Version
  5.0](https://docs.oasis-open.org/mqtt/mqtt/v5.0/mqtt-v5.0.html)) is the closest
  analogue: a client hands the broker a message at connect, with a Will Delay
  Interval, and the broker publishes it if the session ends and the client
  does not return within the delay. Unlike a will here, it is one message,
  not a sequence of physical operations.
- **Liveness is not activity.** ROS 2 and DDS separate liveliness from
  deadlines: a controller that is alive but idle is not a lost controller.
- **Process ends.** systemd separates an orderly stop from the forced kill that
  follows it, and by default signals every process in the unit's cgroup
  ([systemd.kill](https://www.freedesktop.org/software/systemd/man/latest/systemd.kill.html)).

## The proposal

The runtime gives each provider a **will**: an ordered list of ADPP calls,
each with a delay from the loss of the controller. The provider runs it when
it loses its controller. From the moment of loss, the provider and the runtime
both withhold **actuation authority**, the permission to send state-changing
calls, until an operator has recovered the machine. Only the will and the
operator's or the shutdown's **stop plan** actuate in between.

The responsibilities split three ways:

- **The runtime and the project** decide what should happen to the machine:
  the will's content, the stop plans, the timeouts, and recovery.
- **The provider** executes the will and stop plans correctly on its hardware,
  and enforces authority on its own session.
- **The device** keeps the protection that must work when both processes have
  failed: its watchdog or lease, or the power cut.

A provider still acts only on calls it was given (`semantics.md` §1.2:
providers do not encode orchestration policy). That principle is not the same
as "a provider never actuates on its own": a provider that brakes a motor
before it reconfigures the driver keeps a device invariant, not a machine
policy. That line is drawn under Providers, below.

A will commands substitute values. It cannot express "keep running only if
it was running"; to leave an output as it is, a project declines the will for
that device. Conditional continuation is not proposed: it would make the
provider a second automation engine.

### Regimes and states

Each provider session has a **regime**, which only rises:

- **legacy**: the session behaves exactly as today.
- **observe**: as legacy, plus a silence timer whose losses are reported. It
  revokes nothing and runs nothing, and keeps every fallback and exit stop.
- **enforce**: the session has accepted a will. From then on, the provider's
  own machine fallbacks (its exit stops) are superseded on that session, and
  authority follows the states below.

A session in legacy or observe is in state **Legacy**. An enforce session is in
one of these:

| State | Authority | Enters on | Leaves on |
| --- | --- | --- | --- |
| **Armed** | granted | the first accepted enforcing SetWill; a Resume; a heartbeat in Lost before any call has started | silence, EOF without a release, or a SIGTERM wait that expires → Lost; EnterStop → Stopped; Release → Released |
| **Lost** | revoked | the loss | the first call starts → Executing; a will with no calls → Done; a heartbeat before any call has started → Armed; a valid EnterStop → Stopped; Release → Released |
| **Executing** | revoked | the first will call starts | the last call ends → Done; a valid EnterStop → Stopped; Release → Released |
| **Stopped** | revoked | a valid EnterStop; any EnterStop from Armed | the plan's last call ends, then Resume → Armed; a further EnterStop; with the will still armed (an invalid plan), silence or EOF → Lost; Release → Released |
| **Done** | revoked | the last will call ends; a loss on a will with no calls | Resume → Armed; a valid EnterStop → Stopped; Release → Released |
| **Released** | revoked | an accepted Release | the process exits (terminal) |

In every state a provider answers Hello, health, reads and Heartbeat. SetWill
is accepted in Legacy, Armed, Done and Stopped; it installs a will without
changing authority. Release and EnterStop are refused in Legacy, so a session
that never accepted a will ends exactly as it does today.

The invariants the conformance tests check:

1. Installing a will does not grant authority; SetWill leaves authority as it
   was. From Legacy, an enforcing SetWill arms the will at once (the session
   already had authority); in Done and Stopped it installs a will that stays
   dormant until Resume, except in a Stopped session whose stop's plan failed
   validation, where the will is still armed and stays so.
2. Declaring a loss, or accepting a stop, revokes authority at once, before
   the first call runs.
3. No ordinary call changes a device while authority is revoked. Calls to READ
   functions, protocol requests, the will's own calls and the stop plan's
   calls still run.
4. A will that has started runs to its end unless a stop supersedes it. A
   heartbeat that returns does not cancel it.
5. Once a will call has started or a stop has been accepted, a returning
   heartbeat is not recovery. Only Resume, which the runtime sends after an
   operator recovers the machine, restores authority. A heartbeat before any
   call has started cancels the loss and restores Armed, since nothing was
   actuated, except on a session whose will has no calls: there the loss is
   terminal at once and counts as an episode that ran.
6. A will runs at most once per episode, and a stop's calls at most once.
7. After a stop whose plan was installed, no will call runs until recovery
   re-arms the provider. A later stop adds to the calls left; it never
   removes one. A stop whose plan failed validation installs nothing and
   leaves the will armed: from Armed the session becomes Stopped, so a later
   loss runs the will and Resume is accepted once nothing is pending; in
   Lost, Executing or Done the session keeps its state.
8. A regime never falls.
9. A released session never regains authority, and the process ends.
10. While a hold is in force, the provider starts no write to any device.
    A call already running when the hold arrives finishes. Device
    invariants a provider documents are outside this, as they are today.
11. Each accepted will or stop call runs at most once in one provider
    process, whatever is sent twice.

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
   call in the will, or an explicit decline. Function by function, the runtime
   reports in health which actuating functions no will call targets, without
   refusing anything. Neither check proves that the machine reaches a safe
   state. CONFIG functions and functions with no category are not checked.
4. Every delay is finite. A device whose will must do nothing says so
   explicitly (`decline: true`), and the runtime reports that protection was
   declined; it is distinct from a missing or invalid declaration.
5. Liveness follows the runtime's progress: its main loop, and in AUTO its tick
   loop, not the polls. Three timeouts are kept apart: the runtime's progress
   timeout, the provider's heartbeat timeout, and a per-call execution budget.
6. The heartbeat timeout defaults to three times the provider's `timeout_ms`.
   That is a provisional heuristic, to be set from what stage 1 measures.
7. Each device has one will, the same in every mode.
8. Loss revokes authority at once. A heartbeat before any call has started
   cancels the loss, restores Armed, and is reported and logged; the run
   carries on. Once a call has started, the will runs to its end. A will with
   no calls is the exception: its loss is terminal at once.
9. **Stops are plans, sent whole.** The software stop, the stop chain's hold and
   `safety.on_shutdown` reach an enforce session as one EnterStop with the
   whole plan for that provider: the provider revokes authority, supersedes
   its will, stores the plan, and runs it itself. If the runtime dies after the
   provider accepted the plan, the provider still has it. A later stop
   appends its calls after the calls left of an earlier one and never removes
   them. The stop chain's hold is an EnterStop with `HOLD_SET`: it disarms the
   will and pauses the stop plan, so nothing is written to any device while
   the physical stop is in force, as the stop chain's contract asks today.
   When the chain releases, the runtime lifts the hold and the paused stop
   calls run first; they only make outputs safe, so the release still does
   not restart the machine. A repeated `stop_id` is a no-op, so a stop whose
   reply was lost can be sent again.
   FAULT hooks, the startup safe state and the device-loss re-assert stay
   ordinary calls, and a provider without authority refuses them.
10. An episode that was not cancelled (a loss, a stop, a hold, or a stop
    whose plan failed validation) puts the whole run into FAULT,
    and a controller-loss latch withholds authority on that provider until an
    operator recovers it. FAULT alone does not: it allows manual calls.
    Without `automation.enabled`, the software-stop latch takes FAULT's place.
11. **Recovery fails closed.** The runtime grants itself authority last: after
    the episode is terminal, the plan is re-installed with SetWill, Resume is
    accepted, and the provider reports Armed. A step that fails leaves the
    provider blocked and observable.
12. Release is terminal and applies only to an enforce session. It ends
    authority, runs any calls left, and the provider exits within a bound.
13. The runtime releases a provider only for a planned end, on a session whose
    framing it still trusts. An exchange that times out with the framing
    intact is not an end: the session goes on, and the provider's own silence
    timer still catches a runtime that has really stopped. Any other end of
    an enforce session is an incident on that provider: no release, and the
    provider runs its will on silence or on EOF. The runtime tracks three
    kinds of health apart: transport integrity (framing and reply ids),
    session liveness (heartbeat replies) and device-executor progress (device
    calls completing). The session ends on damaged framing, on no reply
    within `T_h` to a heartbeat the runtime actually sent (it sends none
    while it is not making progress, and that silence is not counted), or
    when the device executor has failed: `controller_loss.executor_failures`
    requests in a row that reach a device time out, calls and reads alike
    (3 by default), whatever the heartbeats do, so a provider whose reader answers
    heartbeats while a handler is wedged on a hung bus is still caught. These
    thresholds are runtime policy, not protocol, and provisional until stage
    1 measures them. A call that timed out may still run at the provider: the
    runtime records its outcome as unknown, never as not run.
14. An orderly stop of the runtime runs a new key, `safety.on_shutdown`: `safe_state`, the
    default, sends each enforce provider an EnterStop with the ladder and runs
    the ladder as ordinary calls on legacy providers, before the providers are
    released; `leave` sends nothing. It does not follow `safety.on_startup`.
    This changes every project at upgrade: a project that keeps its outputs
    across `systemctl restart` today (with `on_startup: leave`) must also set
    `on_shutdown: leave`. (Today only bread holds its outputs across a
    restart; sparkfun and adafruit stop on exit whatever `on_startup` says.)
    The runtime warns at config load when `on_startup` is `leave` and
    `on_shutdown` is unset, and the release notes say so.
15. A session that has not accepted an enforcing will keeps every protection
    it has today. Only the enforce regime supersedes a provider's own exit
    stops, and only on that session; a replacement process starts in legacy
    again. Device invariants stay in the provider for good.
16. A provider whose policy requires a will but that cannot be armed, a
    replacement that cannot be armed, and an actuating device with no will
    call and no decline are quarantined: readable, refused ordinary
    state-changing calls, with the reason in health. Stops still reach it: a
    stop plan on an enforce session, and on a legacy one the startup safe
    state and the software-stop ladder, which pass quarantine as safe-state
    paths do today. The device-loss re-assert passes quarantine too, on
    either kind of session; on an enforce session it is an ordinary call and
    needs the provider's authority (position 9). The controller-loss latch
    refuses the re-assert (see Restart of one provider) but never a stop: on
    a legacy session whose latch is set, such as a replacement's, the
    software-stop ladder still runs. A device absent at arming is left out
    of the will and quarantined only once it registers, until the runtime
    arms it. A valid will that is replaced by an invalid one stays armed,
    and the rejection is reported. Quarantine clears when the provider or
    device is armed, or when a recovery completes. The installation stays
    observable.
17. `controller_loss.policy` sets what a project requires of each provider:
    `disabled`, `observe`, `preferred` (enforce where supported, else legacy
    with the gap reported) or `required` (an unsupported or unarmable provider
    is quarantined). The first release defaults to `observe`, because
    enforcing changes the software stop, shutdown, restarts and timeouts as
    well; the default moves to `preferred` once the SDKs and providers have
    passed stage 5. A supported provider that rejects an enforcing will is
    reported as `controller_loss: rejected`, not as unsupported.
18. Will and stop calls must be synchronous. A provider may advertise the
    capability only if its state-changing functions are synchronous, or if a
    loss or a stop cancels its asynchronous operations before the first will
    or stop call; each provider documents which.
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

Five requests are added to the `Request` and `Response` oneofs, as
`set_will = 17`, `heartbeat = 18`, `enter_stop = 19`, `resume = 20` and
`release = 21`:

```proto
message SetWillRequest {
  // Chosen by the runtime; never falls on a session.
  uint64 generation = 1;
  // 0: no heartbeat. The will runs only on EOF without a release, and a
  // SIGTERM waits for stdin with no time limit.
  uint32 heartbeat_timeout_ms = 2;
  // Run in order. Delays do not decrease along the list.
  repeated WillCall calls = 3;
  // OBSERVE: silence is timed and reported, nothing else. ENFORCE: the will
  // is armed. LEGACY is not sent: it is where every session starts.
  Regime regime = 4;
}

enum Regime {
  REGIME_UNSPECIFIED = 0;
  REGIME_LEGACY = 1;
  REGIME_OBSERVE = 2;
  REGIME_ENFORCE = 3;
}

message WillCall {
  // Time from the start of the episode to this call. 0 runs it at once.
  uint32 delay_ms = 1;
  // Time after which the call's outcome is reported unknown. The runtime
  // always sets it.
  uint32 budget_ms = 2;
  // `deadline` and `idempotency_key` must be unset.
  CallRequest call = 3;
}

message SetWillResponse {}

message EnterStopRequest {
  // Chosen by the runtime; rises on a session. The same id with the same
  // content is a no-op that returns the first reply.
  uint64 stop_id = 1;
  // The provider's part of the stop, appended in order; delays must be 0.
  repeated WillCall calls = 2;
  // HOLD_SET pauses every write, stop calls included (the stop chain's
  // hold); HOLD_RELEASE lifts it; HOLD_UNCHANGED, every other stop, leaves
  // a hold as it is.
  Hold hold = 3;
}

enum Hold {
  HOLD_UNCHANGED = 0;
  HOLD_SET = 1;
  HOLD_RELEASE = 2;
}

message EnterStopResponse {
  uint64 episode = 1;
  // Rises with every accepted stop and every new episode; Resume names it.
  uint64 stop_revision = 2;
  // Set when the plan failed validation: authority is revoked, nothing is
  // installed, and the will stays armed.
  Status plan_status = 3;
}

message HeartbeatRequest {}

message HeartbeatResponse {
  SessionState state = 1;
  Regime regime = 2;
  uint64 generation = 3;
  // The newest revision of the open episode, or of an observe-regime loss.
  EpisodeReport report = 4;
  // The provider's stop revision when this reply was made.
  uint64 stop_revision = 5;
  // Set while a hold pauses every write.
  bool held = 6;
}

message ResumeRequest {
  // The episode the operator recovered.
  uint64 episode = 1;
  // The generation of the SetWill this recovery sent.
  uint64 generation = 2;
  // The stop revision the recovery saw; any newer stop or loss makes it stale.
  uint64 stop_revision = 3;
}

message ResumeResponse {}

message ReleaseRequest {}

message ReleaseResponse {
  // Set when the release came during an episode.
  EpisodeReport report = 1;
}

enum SessionState {
  SESSION_STATE_UNSPECIFIED = 0;
  SESSION_STATE_LEGACY = 1;
  SESSION_STATE_ARMED = 2;
  SESSION_STATE_LOST = 3;
  SESSION_STATE_EXECUTING = 4;
  SESSION_STATE_STOPPED = 5;
  SESSION_STATE_DONE = 6;
  SESSION_STATE_RELEASED = 7;
}

message EpisodeReport {
  // Counts episodes on this session, from 1.
  uint64 episode = 1;
  uint64 generation = 2;
  enum Cause {
    CAUSE_UNSPECIFIED = 0;
    CAUSE_HEARTBEAT_SILENCE = 1;
    CAUSE_EOF_WITHOUT_RELEASE = 2;
    CAUSE_SIGTERM_WAIT_EXPIRED = 3;
    CAUSE_STOP = 4;
  }
  Cause cause = 3;
  enum Disposition {
    DISPOSITION_UNSPECIFIED = 0;
    DISPOSITION_CANCELLED = 1;  // the loss ended before any call started
    DISPOSITION_EXECUTING = 2;  // calls ran or may still run
    DISPOSITION_TERMINAL = 3;   // every call has a final result and no handler runs
  }
  Disposition disposition = 4;
  // Rises with each change to the report; the newest replaces the others.
  uint64 revision = 5;
  // For people and telemetry; `episode` identifies it.
  google.protobuf.Timestamp started_at = 6;
  repeated CallOutcome outcomes = 7;
}

message CallOutcome {
  // Which list, and the call's position in it.
  enum Source {
    SOURCE_UNSPECIFIED = 0;
    SOURCE_WILL = 1;
    SOURCE_STOP = 2;
  }
  Source source = 1;
  // For SOURCE_STOP, the stop it came in; the index is within that stop.
  uint64 stop_id = 7;
  uint32 index = 2;
  enum Result {
    RESULT_UNSPECIFIED = 0;
    RESULT_PENDING = 1;     // not started
    RESULT_COMPLETED = 2;   // the call returned CODE_OK
    RESULT_FAILED = 3;      // the call returned an error; see status
    RESULT_UNKNOWN = 4;     // it outran its budget, or the provider ended
    RESULT_CANCELLED = 5;   // a heartbeat returned before it started
    RESULT_SUPERSEDED = 6;  // a stop came first
  }
  Result result = 3;
  // True while the call's handler is still running.
  bool running = 4;
  Status status = 5;
  google.protobuf.Timestamp ran_at = 6;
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
clauses do not change that.

- **SetWill.** Each call is validated as in §8.3, without running it. One bad
  call refuses the whole SetWill with the §8.3 code, and any previous will
  stays armed. These are also `CODE_INVALID_ARGUMENT`: a call with `deadline`
  or `idempotency_key` set, delays that decrease along the list, a call to a
  function the provider runs asynchronously, a generation below the last one,
  the last generation with a different will, and a regime below the
  session's. The last generation with the same will is accepted and changes
  nothing, so a SetWill whose reply was lost can be sent again; such a
  repeat does not restart the silence timer. SetWill is refused with
  `CODE_FAILED_PRECONDITION` in Lost, Executing and Released. The first
  accepted SetWill of a generation restarts the silence timer. A provider
  advertises its limits in Hello metadata (calls per plan, encoded size,
  pending calls, cumulative budget) and refuses a will or stop over them.
- **Execution.** Every state-changing call, ordinary or from a will or a stop,
  runs through one execution queue per provider session. Authority is checked
  when a call is dispatched from the queue, not when it arrives. At a loss or
  a stop, ordinary calls still queued are refused with
  `CODE_FAILED_PRECONDITION` ("controller lost" or "stopped"); a call already
  running finishes before the first will or stop call.
- **Authority.** In Lost, Executing, Stopped, Done and Released the provider
  refuses every ordinary call to a function that is not READ. It serves reads,
  Hello, health and the requests here, and runs the will's and the stop's
  calls itself. The only other actuation allowed is a device invariant the
  provider documents.
- **Silence.** With `heartbeat_timeout_ms` above 0, an Armed provider, a
  Stopped one whose will is still armed (its stop's plan failed validation)
  and nothing is pending, or an observe-regime one, is in loss when no HeartbeatRequest has arrived for that
  long, on a monotonic clock, counted from the last heartbeat, the last
  SetWill that began a generation or the last Resume, whichever is latest
  (a repeated SetWill of the same generation does not count). Other requests do
  not count: the poll threads can keep reading while the tick thread is
  stuck. Before it declares loss, the provider reads the complete frames
  already buffered, without waiting for more; a complete HeartbeatRequest
  among them counts, a partial frame does not, and several count as one. In
  the observe regime a loss is an episode with `CAUSE_HEARTBEAT_SILENCE`, no
  outcomes, and `DISPOSITION_CANCELLED` once a heartbeat arrives; the reply to
  that heartbeat carries it once, and nothing else happens.
- **Running.** Calls run in list order, each once its delay has passed since
  the episode began. A call that outruns its budget is reported
  `RESULT_UNKNOWN` with `running` set; the provider cannot abandon a handler
  partway through a bus transfer, so the next call runs when the handler
  returns, and the outcome is updated then. A failed call does not stop the
  calls after it.
- **Heartbeat in Lost.** A HeartbeatRequest that arrives before any will call
  has started ends the episode as `DISPOSITION_CANCELLED` and returns the
  session to Armed; its reply carries that report once. So a heartbeat reply
  shows a loss in which nothing has started only in two cases: an empty will,
  whose loss is terminal at once, and the observe regime, whose loss is
  reported once with no outcomes. After a call has started, the will runs on,
  and every reply carries the newest revision.
- **EnterStop.** Accepted in Armed, Lost, Executing, Stopped and Done; refused
  in Legacy and Released. A `stop_id` already accepted with the same content
  is a no-op that returns the first reply; with different content, or below
  the last one, it is `CODE_INVALID_ARGUMENT`. The provider remembers the
  last `stop_id` for the life of the session, across Resume. A runtime whose
  older stop was refused as below the last one re-sends its content under a
  new id. The plan is validated as a
  will is, in full, and its delays must be 0. On acceptance, atomically:
  authority is revoked and the stop revision rises. If the plan is valid,
  every will call not yet started is `RESULT_SUPERSEDED`, the will is
  disarmed until recovery re-arms it, and the plan's calls are appended
  after the calls left of any earlier stop; a stop never removes one. If the
  plan is not valid, nothing is installed, the will stays armed as the loss
  action, and the reply's `plan_status` says why; the stop revision rises all
  the same. From Armed the session becomes Stopped; in Lost, Executing or
  Done it keeps its state and a running will goes on. A SetWill in that
  Stopped state replaces the armed will and leaves it armed. An empty plan
  is valid: it revokes and disarms and writes nothing. The reply
  names the episode: a new one from Armed, the open one otherwise. The
  stop's calls then run in order, after any will call already running, and
  ahead of every queued ordinary request.
- **Hold.** An EnterStop with `HOLD_SET` (the stop chain) disarms the will
  and pauses every write (either alone would keep the will from running
  during the hold; both are kept as separate guards): while held, the
  provider starts no write to any device, stop calls included, and on EOF
  or silence it runs nothing. Only an EnterStop with `HOLD_RELEASE` lifts
  it; a software stop or shutdown stop sent during a hold has
  `HOLD_UNCHANGED`, so its calls are appended and wait. When the hold
  lifts, the paused stop calls run first, before anything else. A hold never removes a call. While held, protection rests on
  the physical stop and on the board's power-on state: a board whose logic is
  on the switched supply comes back from the stop in its power-on state
  ([safety.md](../safety.md)).
- **Disposition.** An episode is `DISPOSITION_TERMINAL` when every will and
  stop call has a final result and no handler is running. A loss on a session
  whose will has no calls (every device declined) is `DISPOSITION_TERMINAL` at
  once, and the runtime handles it as an episode that ran. A handler that never
  returns keeps the episode open; the operator recovers by restarting the
  provider (position 13).
- **Resume.** Accepted in Done, and in Stopped once its plan is terminal, for
  the episode it names, with the will of the generation it names installed;
  the session returns to Armed. It is refused unless its `stop_revision` is
  the provider's current one: any stop or loss since the recovery read it,
  including a stop that extends the open episode, makes the recovery stale.
  A repeated Resume with the same episode, generation and revision is
  accepted and changes nothing. Otherwise `CODE_FAILED_PRECONDITION`. An accepted Resume restarts
  the silence timer.
- **Release.** Accepted in Armed, Lost, Executing, Stopped and Done, and
  terminal; refused in Legacy, where the session ends as it does today. What
  runs depends on the state: in Armed nothing (the will is not a shutdown
  action); in Lost the pending will calls, at once; in Executing the running
  call finishes and the pending ones run at once; in Stopped the pending stop calls run, unless
  held; in Done nothing. The reply carries the report. The provider then
  refuses every state-changing call, answers Hello, health, reads and
  Heartbeat (state `RELEASED`), answers a repeated Release with the same
  reply, and exits `0` once its handlers have returned, on EOF or after
  `heartbeat_timeout_ms` (2 s if 0), whichever comes first. A runtime that
  gets no reply knows nothing about the release.
- **At most once.** A will runs at most once per episode in one provider
  process. A provider that dies mid-call leaves the effect unknown; nothing
  here promises exactly-once physical effects.

The executable profile §4 keeps its rule for every provider: exit `0` on stdin
EOF. It gains clauses tagged [cap: will], for an enforce session:

- **EOF without a release**, a malformed frame or a broken pipe: an unplanned
  end (`CAUSE_EOF_WITHOUT_RELEASE`). The provider runs the calls left at once,
  ignoring delays (the will's; the stop plan's after a stop whose plan was
  installed; the will's again in a Stopped session whose plan failed
  validation), writes the
  report to stderr, and exits `0`. A restarting runtime starts new providers on
  the same bus, so an old provider still waiting out a delay would fire into
  the new run.
- **SIGTERM** defers to stdin. Under systemd the runtime and its providers
  receive SIGTERM together, on a stop and after a crash, so the provider keeps
  reading: a release then EOF is an orderly end, and EOF without a release is
  handled as above. If neither arrives within `heartbeat_timeout_ms`
  (`CAUSE_SIGTERM_WAIT_EXPIRED`), it runs the calls left at once and exits `0`.
  With a timeout of 0 the wait has no limit: a hung runtime that is stopped is
  killed with its providers at the unit's stop timeout, and one that nobody
  stops stays hung, since the shipped unit sets no `WatchdogSec`. A timeout of
  0 gives up the hang case.
- **SIGKILL, a provider crash, the host.** Nothing runs. That is the device's
  own protection, below this layer.

Legacy and observe sessions keep today's EOF and SIGTERM behaviour.

### Timing

Three timeouts, each owned by one side:

| Timeout | Owner | Bounds |
| --- | --- | --- |
| progress timeout, `T_p` (`controller_loss.progress_timeout_ms`, default `T_h / 3`) | runtime | how long the runtime waits for progress before it stops sending heartbeats |
| heartbeat timeout, `T_h` | provider | how long the provider waits for a heartbeat before it declares loss |
| call budget, `budget_ms` | provider | how long one will or stop call may take before its outcome is reported unknown |

The runtime sends a heartbeat every `T_h / 3` while it is making progress. The
gap between two heartbeats the provider receives is one send interval, plus
the exchange the heartbeat waits behind, plus jitter. One exchange can take up
to `2 T_e`, where `T_e` is the provider's `timeout_ms`: the runtime allows
`T_e` to write the request and `T_e` again to read the reply, and a full pipe,
one of the failures this mechanism is for, is exactly when the write waits.
So the receipt gap is up to `T_h / 3 + 2 T_e + J`: 15 s plus jitter at the
defaults (`T_h` = 15 s, `T_e` = 5 s), which leaves no margin. The default is
provisional, and the runtime warns when `T_h` is at or below
`T_h / 3 + 2 T_e`, that is when `T_h` is no more than `3 T_e`, as it is at the
default.

These are nominal budgets under stated conditions, not upper bounds. The time
that matters is the response, from the fault to the physical action:

`T_response = T_progress + T_delivery + T_loss + T_action`

where `T_progress` is the runtime noticing its own stall (up to `T_p`, or up
to `T_h` more for a tick waiting on a lock), `T_delivery` the last heartbeat
waiting behind an exchange (up to `2 T_e`), `T_loss` the provider's silence
timer (`T_h`), and `T_action` the will's delay plus scheduling and the calls'
own time. At the defaults the first three come to about 30 s for a stalled
tick and about 45 s for one waiting on a lock, before any delay. Stage 1
measures these on real buses and trees before any default is fixed.

### SDKs (anolis-provider-sdk, anolis-provider-sdk-python, anolis-provider-sdk-rust)

The machinery changes the SDKs' structure, not just their request handlers: it
owns a timer, the transport, signals, termination and the order of device
effects. Each SDK gets the same shape:

- a session reducer: a pure state machine over requests, timer expiries and
  handler completions, tested against cases derived from the model;
- a transport reader that keeps reading, and timing silence, while a handler
  runs;
- one serial device executor for every state-changing call;
- adapters for the clock, the transport and the device handlers.

One shared conformance corpus runs against all three SDKs, with real elapsed
time and with a controllable clock. The C++ SDK has no SIGTERM handler today.

### Runtime (anolis)

- **Declaration.** It sits under each provider in the project config:

  <!-- validate: none -->
  ```yaml
  providers:
    - id: board0
      timeout_ms: 5000
      controller_loss:
        policy: preferred            # disabled | observe | preferred | required;
                                     # the first release defaults to observe
        executor_failures: 3         # device requests in a row timed out
        heartbeat_timeout_ms: 15000  # default: 3 x this provider's timeout_ms
        devices:
          heater0: {}                # its safe calls at once (also the default)
          mixer0:
            delay_ms: 60000          # its safe calls after a minute
          pump0:
            calls:                   # a substitute value: run the pump at 30 rpm
              - { function_name: set_speed, args: { rpm: 30 } }
  ```

  A device entry may set one `delay_ms` for its planned calls, list `calls` of
  its own, each with its own `delay_ms` and `budget_ms`, or set `decline:
  true`. Without `calls`, the runtime plans the device's calls from the
  `safety.safe_state` ladder, as it does for `POST /v0/estop`. The runtime
  merges the devices' calls into one list per provider, ordered by delay and,
  within one delay, by hook order or by the order of the declaration. Only
  devices registered at arming are in the list (position 16). The runtime
  always sets `budget_ms` (default: the provider's `timeout_ms`).
- **Admission.** Every state-changing call the runtime makes passes one
  admission decision, taken once the call has its provider's turn, as the
  router's dispatch check already rechecks its gates. The decision reads one snapshot of
  authority: the mode, the software-stop latch, the stop chain, the device-loss
  latch, the controller-loss latch, quarantine, and the shutdown gate. What
  each term refuses depends on the caller: position 16 says which safe-state
  paths pass quarantine and the controller-loss latch. Stop plans and the
  will are policy; the provider's queue is execution.
- **Session scheduler.** One scheduler per provider owns every read and write on
  the session: polls, calls, heartbeats, SetWill, EnterStop, Resume and Release.
  EnterStop goes ahead of every queued exchange, heartbeats included; heartbeats
  go ahead of the rest; an exchange in progress is not interrupted; polling
  cannot starve either. Queued state-changing work whose runtime deadline has
  passed is refused at dispatch. After a reply times out with the framing
  intact, the scheduler keeps the session and discards the late reply by request
  id. #986 built this: until then a timeout marked the session unhealthy for
  good. `executor_failures` in a row end it, over all devices or for one
  device's reads or calls, and a reply to a request that did not time out is
  still a hard error. While a stop, a re-assert or a mode change's hooks send
  their calls, in discovery and until startup has run its safe state, one
  timeout is enough, so that the calls to the other providers do not wait for it
  again. A session whose framing it no longer trusts (a partial write, a partial
  or malformed frame) gets nothing more: the scheduler closes stdin, an
  unplanned end (position 13). There is no second write path. The supervisor's
  own `record_heartbeat` named a different thing, and is `record_seen` since
  #986, which also put a software stop's calls ahead of all others that wait.
- **Feeding.** The scheduler sends HeartbeatRequest every `T_h / 3`, and only
  while the runtime is making progress: its main loop (`Runtime::run`, every
  100 ms in every mode) has turned within `T_p`, and in AUTO its tick loop has
  too. The tick loop turns once per tick period whether or not it runs a
  tick. It calls providers itself, so a tick in a provider call counts as
  progress until that call's exchange has had its time, counted from when the
  exchange starts; waiting for the provider's turn before that counts for at
  most `T_h`.
- **Arming.** SetWill goes to every provider once the runtime's main loop is
  running, after all providers are discovered, in the regime its policy asks
  for. An enforce provider is published for ordinary actuation only once its
  will is accepted; a legacy or observe provider is published as today.
  SetWill goes again after a supervised restart of a provider that carries no
  latch (one that failed while legacy or observe), when a device registers
  or returns, and when the config changes. A device whose functions change
  on rediscovery is quarantined until the will is re-armed for it. It is
  never sent outside
  a recovery step while a stop holds, the software stop is latched, or the
  provider's controller-loss latch is set, a replacement provider included,
  and never after shutdown has begun.
- **The first enforcing SetWill** is a negotiation. Until its reply arrives,
  the runtime blocks ordinary actuation on that provider and assumes neither
  regime: it retries the same generation, which is idempotent, and reads the
  regime from a heartbeat reply, or from an EnterStop the provider accepts,
  which settles it as enforce. A stop during the negotiation is sent as
  EnterStop, and as the legacy ladder if the provider refuses it as
  Legacy.
  A session whose regime cannot be established ends unplanned.
- **On a report.** A loss in the observe regime is an event and nothing more;
  such a provider is not quarantined for having no will (position 3's
  requirement, and position 16's quarantine of a device with no will call,
  apply to enforce sessions). A `DISPOSITION_CANCELLED` report is an event, and
  the run carries on. The first report of any other episode sets the
  provider's controller-loss latch and enters FAULT (or engages the
  software-stop latch without automation), once per episode. Later revisions
  replace the outcomes. The latch refuses FAULT hooks' calls to that provider,
  and their results say so.
- **Stops.** The software stop sends each enforce provider an EnterStop with
  its part of the ladder, and runs the ladder as ordinary calls on legacy and
  observe providers, as today. The stop chain's hold sends each enforce
  provider an EnterStop with `HOLD_SET`, and its release an EnterStop with
  `HOLD_RELEASE`. A provider that cannot be reached when a stop starts cannot
  honour it; that is the device's own protection. An enforcing stop keeps
  the ladder's order within each provider, not across providers: the ladder
  that ran as one sequence over every provider now runs as one plan per
  provider, in parallel. A project whose safe state relies on order across
  providers reviews it before enforcing, and a machine with both legacy and
  enforce providers changes order the same way.
- **Recovery.** For each enforce provider, in this order:
  1. The operator asks to recover (FAULT → MANUAL, or clearing the software
     stop). The provider stays blocked.
  2. The runtime waits for the episode to be `DISPOSITION_TERMINAL`, or for a
     failed session to have ended, for the stop chain not to hold, and for
     the last call of any ladder it is running as ordinary calls. It shows
     the operator the outcomes: terminal is not the same as successful, and
     neither is verified; the operator decides with that in view. It records
     the provider's current stop revision.
  3. It validates the inventory and the plan, sends SetWill with a new
     generation (the same one again when it retries after a lost reply), and
     waits for the reply.
  4. On a session on which the runtime has seen an episode that was not
     cancelled, it sends Resume with the episode, that generation and the
     stop revision, and waits for the reply. A replacement session has no
     such episode, so it gets no Resume: its SetWill armed it. Either way,
     the runtime then waits for a heartbeat reply showing `ARMED` with that
     generation and that stop revision; a reply made before a newer stop
     carries an older revision and does not confirm. Replies arrive in the
     order the provider made them, so a heartbeat reply made before a stop
     can arrive before that stop's own reply: the runtime does not confirm
     while a stop it sent is unacknowledged, and compares against the newest
     revision it has been told. With
     `heartbeat_timeout_ms` 0 the runtime sends one heartbeat for this.
  5. Only then does it clear its controller-loss latch for that provider.

  The provider's will is armed again from step 3 on a new session, and from
  step 4 otherwise, so the stop's protection ends there, not at step 5: a
  runtime crash between those steps runs the re-armed will while the
  runtime's latches are still set. That is intended; the operator has asked
  to recover.

  A step that fails or times out leaves that provider quarantined, with the
  reason. The runtime retries the recovery from step 2 until it completes or
  the operator gives up. A lost reply costs nothing: the retry sends SetWill
  with the same generation and will, and Resume for the same episode, and
  both are idempotent.
  A recovery that completes clears the quarantine. A stop or a non-cancelled
  loss during recovery makes it stale: the confirmation cannot come, and the
  recovery ends at its next step by a refused Resume or a timeout, which
  leaves the provider quarantined. The operator recovers again once the new
  episode is terminal. The software-stop latch clears once every enforce provider
  has completed recovery (step 5) or been quarantined;
  a quarantined provider does not hold the others, and clearing the latch is
  the recovery request, so neither waits on the other.
- **A failed session.** When an enforce provider's session fails, the
  scheduler closes its stdin, and the provider sees EOF without a release and
  runs its calls left at once. A session that fails during shutdown before
  `on_shutdown` reaches it ends the same way, by its will, not by the
  shutdown's plan. The runtime sets the provider's latch at once and treats the
  episode as terminal with outcomes unknown: FAULT, or the software-stop latch
  without automation. Supervised restart is opt-in
  (`restart_policy.enabled`); without it the session stays failed, as today.
- **Restart of one provider.** A planned restart (new: today a provider is
  restarted only after a failure) releases the old provider
  first. A restart after a failure sends no release (position 13): the old
  provider gets EOF and runs its calls left, and the runtime waits for them,
  up to the sum of their budgets, before the SIGKILL. The replacement is a new
  session in the legacy regime; the existing two-phase replacement in
  `restart_provider` is extended to start and discover it, validate its
  inventory, and publish it as legacy with its latch still set. It is armed
  by the recovery, at step 3, not before.
  A provider that dies while it runs a stop plan runs nothing more. Its
  replacement starts as legacy with the latch set, so nothing ordinary but a
  stop's ladder reaches it, and its devices are re-asserted only through the
  device-loss latch, which the controller-loss latch also refuses: the
  replacement's outputs stay as its own startup leaves them until the
  operator recovers, unless a later stop (the software stop or
  `safety.on_shutdown`) drives them safe (position 16). The dead provider's
  unfinished plan is not carried over.
- **Shutdown.** An orderly stop first closes a runtime-wide shutdown gate:
  every ordinary actuation source is refused or drained (the API but the
  software stop, the tree, FAULT hooks, the device-loss re-asserts the host
  runs, the restart worker), and the stop chain's hold still reaches enforce
  providers.
  Then: stop the behaviour tree; send `safety.on_shutdown` (an EnterStop with
  the ladder, or nothing under `leave`); send Release to every enforce
  provider whose shutdown stop was acknowledged, or to which none was due
  under `leave`; stop the providers one by one. A reply whose `plan_status`
  reports an invalid plan counts as acknowledged. A provider whose due
  shutdown stop got no reply at all gets no Release:
  the runtime closes its stdin, an unplanned end, and reports it, rather than
  claim an orderly end it cannot show. The runtime validates the shutdown
  plan against the provider's inventory and advertised limits before it
  sends it; a plan the provider still rejects leaves its outputs as they are,
  which the shutdown reports. A shutdown while the stop chain holds writes
  nothing either: the plan is appended but paused, Release runs nothing,
  and the outputs are left to the physical stop and the boards' power-on
  state. Once the tree has stopped, and until the
  release, the scheduler feeds the heartbeat without the progress gate, since
  `Runtime::run` has already left its loop. Before then the gate follows the
  tick loop alone: stopping the tree joins the tick thread with no time limit,
  so a hung tick hangs the shutdown too, the heartbeat stays silent, and the
  wills run as they would without the stop. Stopping a provider in an episode
  waits for its calls, up to the sum of their budgets, in addition to
  `runtime.shutdown_timeout_ms`, before the SIGKILL. The shipped unit's
  `TimeoutStopSec` must cover the shutdown as a whole, so `install.sh` will set
  it from the config (today the unit sets none); it is a termination budget,
  not a guarantee that every call completes.
- **No support.** A provider whose Hello lacks `supports_will="true"` runs in
  the legacy regime under `preferred`, with a health key
  `controller_loss: unsupported`, and is quarantined under `required`.

The runtime assumes that providers of one generation do not overlap the next:
after a runtime crash, the service's cgroup ends the old providers before a
new runtime starts its own. A runtime run by hand or by another supervisor is
outside this RFC until detach and attach.

### Providers

A provider's own actuation is of two kinds.

- **Device invariants** stay in the provider for good: actuation that keeps
  the device's own state coherent whatever the machine wants, such as braking
  a motor before reconfiguring its driver, or setting a chip up again after it
  lost its configuration. Each provider lists them.
- **Machine fallbacks** stop in the enforce regime only: actuation that stands
  in for a missing controller decision. In a legacy or observe session, which
  is every session under a runtime that never sends an enforcing SetWill, they
  run exactly as today.

| Fallback | Superseded in the enforce regime by | Exists today? |
| --- | --- | --- |
| the exit stops in sparkfun, adafruit and modulino, on EOF and on the other session ends | `safety.on_shutdown` on an orderly stop; the will on a crash or hang | no |
| bread `outputs_on_startup`; the adafruit brake, the sparkfun stop and the modulino safe state when a board first connects | not superseded: they run when the process starts, before any SetWill, so every session is legacy then, and they stay. A board that first connects later is set up the same way: that is a device invariant. | — |
| bread's safe outputs on a device's recovery; the adafruit brake and the sparkfun stop when a lost board answers again | the device-loss latch, which re-runs a device's safe-state calls when a latched device answers again | yes, for a loss the runtime sees; not for one between two polls |
| the re-brake after a chip restart (sparkfun, adafruit) | reboot detection in the runtime, entering FAULT | no |

A provider stops a fallback only in the enforce regime and only once its
replacement exists. The startup fallbacks stay, so the Safe Initialization
Contract in [providers.md](../providers.md#safe-initialization-contract) still
holds.

| Provider | What this changes |
| --- | --- |
| bread | detects a hung tick while polls still run; its firmware lease and watchdog stay |
| sparkfun | the will adds to the SCMD failsafe; its connect and recovery behaviour has to be sorted into invariants and fallbacks |
| adafruit | gains most, since the Motor HAT has no watchdog; its exit brake is also its only stop today, so its lifecycle needs the most care. A read can reconnect a board and replay its stored settings, so its adoption must keep a read in a stopped episode from restoring actuator-affecting configuration |
| ezo | sensors only; uniform session handling and diagnostics |
| modulino | latching relays keep their state without power, so a will is its only stop on a crash |
| sim | the first target, for execution order and episode semantics |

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
- **A stop the provider never received is not honoured.** A provider whose
  session has already failed cannot be sent EnterStop; the physical stop and
  the device's own watchdog are what act then.
- **A device's own watchdog can act first.** On a whole-runtime hang the polls
  stop too, so a poll-fed watchdog (bread's `command_watchdog_ms`, the SCMD's
  `failsafe_ms`) trips after its own timeout. A delay longer than that never
  applies on such a hang.
- **Coverage is structural.** Two functions can drive one output, one function
  can drive several, and a covered function can be called with the wrong
  arguments. Position 3 checks only that each actuating device has a will
  call; the rest is the project's.
- **A will is static.** It is a list fixed when the runtime arms the provider.
  It does not know what an operator did with ordinary calls before the loss: a
  substitute value that turns a device on does so even if an operator had
  turned it off. Only a stop disarms the will.
- **It does not reattach.** A runtime that restarts starts new providers, and
  its startup safe state runs as it does today. Keeping a provider alive
  across a runtime restart is the later detach and attach feature.
- **It cannot report an EOF episode to anyone.** The controller is gone by
  then. The outcomes go to stderr, and the next runtime starts from its own
  startup safe state.
- **A release ends protection by design.** After an accepted release the
  provider runs nothing more and exits; a runtime that crashes between the
  release and its own exit leaves the outputs as the release and
  `on_shutdown` left them. That is the ownership boundary.

## Relation to other work

- **Provider-declared safe state** (`anolis/docs/rfcs/provider-declared-safe-state.md`)
  argues that a request beats a call list, because a provider can sequence,
  read back and retry. A will and a stop plan are call lists for the reason
  that RFC's required revision 3 gives: the safe state belongs to the machine,
  not the device. Once EnterSafeState exists, a will or stop call can ask for
  it instead.
- **Device watchdogs and leases.** A device's own watchdog sits below the will
  and covers the cases the will cannot. Most are fed by any traffic, polls
  included, so they act on a whole-runtime hang but not on a hung tick.
  bread's opt-in `command_watchdog_lease` is refreshed only by actuating
  commands, so it does act on a hung tick. Feeding a lease from the same
  progress the heartbeat follows is separate work.
- **One authority model.** The mode, the software-stop latch, the stop chain,
  the device-loss latch, this RFC's controller-loss latch, quarantine and the
  shutdown gate each decide who may actuate. This RFC puts them behind one
  admission decision instead of adding another bypass, so that they can later
  converge on one model of authority, policy and execution.

## The model

[`tools/controller-loss/`](../../tools/controller-loss/README.md) holds a
bounded TLA+ model of this design: one provider with two outputs on one
device. Ten configurations pass: eight check the invariants, and two smaller
ones check the temporal properties, one without the stop chain and one with
it. Nineteen regressions each drop one rule of this RFC and fail a property,
and ten witnesses show that recovery, negotiation and hold release complete,
and where the documented limits below are reached. Its README lists what it
covers and leaves out; `results.txt` holds the runs. The model is
non-normative and says nothing about any implementation.

| Invariant | Checked by |
| --- | --- |
| 1 (SetWill grants nothing) | `GrantLast`, `NoOrdinaryInEpisode` |
| 2, 3 (loss and stop revoke; no ordinary call after) | `NoOrdinaryInEpisode`, with dispatch-time checking |
| 4 (a started will runs to its end) | `EpisodeEnds`, `ActionsTerminate` (liveness, assuming handlers return) |
| 5 (only Resume restores) | `GrantLast`, `NoSilentResume`, with the stop revision and stale confirmations |
| 6, 11 (at most once) | `AtMostOnce`, with a repeated `stop_id` |
| 7 (no will after an installed stop; stops add) | `NoWillInStop`, `StopHolds`, `InvalidStopKeepsWill` |
| 8 (regime never falls) | `NoOrdinaryInEpisode` via `regime-lowered` |
| 9 (Released exits) | `ReleasedExits` (liveness) |
| 10 (nothing written while held) | `NoWriteWhileHeld` |
| policy `required` | `RequiredMeansArmed`, with a supported and an unsupported provider |
| `on_shutdown: safe_state` leaves every output safe once each provider has settled | `AfterOnShutdownSafe`, except the limits below |
| position 15 (a never-enforced session keeps its exit stop) | `LegacyKeepsExitStop` |
| the first SetWill's reply lost | `negotiation-assumes-legacy` and a witness |
| loss is detected | `LossDetected` (liveness, under fairness) |

Several rules above came from the model: a later stop adds to the calls left;
Resume names the generation and the stop revision, and is skipped on a
replacement session; no SetWill outside recovery while a stop or latch holds;
the point at which a stop's protection ends; and a confirmation does not
count while a stop is unacknowledged. The model also showed that disarming
the will on a hold is redundant with the hold's own no-write rule; both are
kept.

The limits, each shown by a witness: a legacy provider with no exit stop
whose shutdown ladder is cut short keeps whatever it did not reach; a
session that ends or is released while held leaves its outputs to the
physical stop; and a shutdown plan the provider rejects leaves the outputs
as they are. Not checked: more than one provider, a provider that dies on
its own, time, budgets, executor failure counts and `RESULT_UNKNOWN`,
SIGTERM, plan limits and conflicting `stop_id`s, a second software stop, a
rejected enforcing will, inventory changes, lost Release replies, and
liveness with the stop chain together with a stall or an invalid plan (the
two liveness configurations each leave one out).

## Staging

1. **Detection only.** The progress gate, the heartbeat and the session
   scheduler, the silence timer and observe-regime reports, in the C++ SDK and
   the sim provider. Every session is in the observe regime: losses are
   reported and logged, nothing is revoked, and nothing in any provider's
   actuation changes. Its messages' behaviour stays provisional until stage
   2. It measures detection times on real buses and trees.
2. **Enforcing wills, immediate calls.** The execution queue and its dispatch
   check, delay-0 wills, budgets, the provider's authority gate, the runtime's
   admission decision and controller-loss latch, episodes, fail-closed
   recovery, and quarantine; against a stateful sim provider.
3. **Stops and lifecycle.** EnterStop for the software stop, the stop chain and
   `safety.on_shutdown`; the shutdown gate; terminal Release; planned against
   failure restarts; `controller_loss.policy`.
4. **Delayed and staged wills.** Delays, cancellation before the first call,
   and running to the end after it.
5. **Provider adoption.** The Python and Rust SDKs pass the same corpus;
   providers declare `supports_will`, list their invariants, and stop their
   fallbacks in the enforce regime; bioreactor-v1 declares its blocks. Bench
   tests time each device's response on a stalled tick thread with the polls
   still reading, and on a SIGSTOPped runtime, where the device watchdogs may
   act first.

## Tests

A shared corpus, run against every SDK and the runtime, beside the bench tests:

| Area | Case | Expected |
| --- | --- | --- |
| Detection | tick thread stalls, polls continue; main loop stalls; runtime SIGSTOPped | loss declared |
| Detection | healthy runtime idle, or one slow exchange within the budget | no loss |
| Detection | polling saturates the session | heartbeat not starved |
| Detection | a partial frame; several complete heartbeats buffered | the partial frame does not count; the complete ones count as one |
| Authority | ordinary call in Lost, Executing, Stopped, Done or Released | refused |
| Authority | ordinary call queued when a loss or stop is declared | refused at dispatch |
| Authority | heartbeat before the first call; after it | cancelled to Armed; will runs on |
| Authority | FAULT hook or device-loss re-assert to a provider in an episode | refused |
| Authority | device-loss re-assert to a device quarantined on an Armed enforce session | sent; the provider runs it |
| Stops | software stop while the provider is Lost and the runtime does not know | the plan runs; the will's pending calls are superseded |
| Stops | software stop, then a runtime crash before the plan finishes | the provider finishes the plan; the will does not run |
| Stops | stop-chain hold, then a runtime crash, with a substitute "on" in the will | nothing is written; the will does not run |
| Stops | stop-chain hold while a software stop runs; then release | the stop's calls pause, then run first after release |
| Stops | the same `stop_id` sent twice; a different plan under the same id | no-op; refused |
| Stops | a stop plan that fails validation | authority revoked; the will stays armed; the error reported |
| Stops | software stop to a legacy replacement whose controller-loss latch is set | the ladder runs; ordinary calls stay refused |
| Recovery | a stop that extends the episode after the recovery read the revision | Resume refused; a stale confirmation does not confirm |
| Arming | the first SetWill's reply lost | actuation blocked; regime read from a heartbeat; retry completes |
| Health | heartbeats answered, device calls timing out | the executor fails after the threshold; an incident |
| Recovery | a reply lost at any recovery step | the provider stays blocked; a retry completes it |
| Recovery | SetWill with the same generation and will; Resume repeated | accepted, no change |
| Arming | SetWill rejected; a lower regime asked for | previous will kept; refused |
| Arming | new actuating device, or a replacement provider that cannot be armed | quarantined |
| Lifecycle | orderly stop | shutdown gate, `on_shutdown`, release, exit |
| Lifecycle | crash before release; after release | will runs; nothing runs |
| Lifecycle | release reply lost; Release repeated | runtime assumes nothing; the same reply |
| Lifecycle | damaged framing at shutdown | no release; an unplanned end |
| Lifecycle | malformed frame, broken pipe at the provider | an unplanned end |
| Lifecycle | systemd stop and crash under the shipped unit | as specified |
| Compatibility | old runtime, new provider | legacy: today's protection intact |
| Compatibility | new runtime, old provider | legacy under `preferred`; quarantined under `required` |

## Questions for reviewers

Each names the choice this RFC makes, the main alternative, and what each
costs.

1. **Stops as plans.** A stop reaches an enforce provider as one EnterStop with
   its whole plan, which the provider runs. The alternative marks individual
   calls as the stop's and suppresses the will per function, which keeps the
   stop in the runtime but leaves a crash partway through the ladder with part
   of the will still armed. Is a plan per provider the right unit?
2. **Recovery transactions.** Recovery waits for each reply and for a heartbeat
   showing Armed before the runtime grants itself authority. The alternative
   clears the runtime's latch first and lets the provider refuse, which is
   simpler but opens a window in which the two disagree. Is the extra round
   trip worth it?
3. **The first default.** The first release defaults to `observe`, and
   `preferred` follows once the SDKs and providers are validated. The
   alternative ships `preferred` at once, which protects more machines
   sooner but changes the software stop, shutdown and restarts on every
   upgraded machine with a supporting provider.
4. **A failed session is an incident.** When an enforce provider's session
   fails (damaged framing, no heartbeat reply within `T_h`, or a failed
   device executor), its will runs and the run goes to FAULT. A single
   exchange that times out is not a failure. The executor threshold is
   runtime policy and provisional. The alternative restarts a failed
   provider quietly, which avoids a FAULT but drives nothing when the
   provider is truly wedged.
5. **The whole run goes to FAULT.** The alternative faults only the devices
   affected, which keeps the rest of a run going but leaves the runtime to
   judge whether a partial machine is still safe and meaningful.
6. **Asynchronous providers.** A provider with asynchronous state-changing
   functions may advertise the capability only if a loss or a stop cancels
   them. Is that the right line, or should such providers be excluded?

## Open

- **Order across providers in a healthy software stop.** A stop now runs as
  one plan per provider. Coordinating them from the runtime while it is
  alive, with each provider holding its part as a fallback, is deferred
  until a project needs it.
- **Thresholds and timeouts.** The executor failure count, the heartbeat
  timeout and the progress timeout are provisional until stage 1 measures
  them.
- **More than one provider in the model.** A small abstract model of several
  providers (recovery with one quarantined, the software-stop latch, whole-run
  FAULT) is a follow-up, not a condition of acceptance.
- **Reads that are not passive.** Each provider's adoption checklist
  classifies its reads that reconnect or replay configuration.
