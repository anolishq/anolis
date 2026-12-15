# RFC: what a provider does when it loses its controller

**Status:** proposed, open for review; not implemented, and not tracked until
it is accepted. In user-facing docs the mechanism is the *controller-loss
action*; this RFC calls it a *will*, its name on the wire.

The anolis runtime drives hardware through providers: child processes it
starts and talks to over stdin and stdout, in the Anolis Device Provider
Protocol (ADPP, specified in anolishq/anolis-protocol). A provider exposes
devices, their signals and their functions; the runtime reads the signals,
calls the functions, and decides everything else. It runs in one of four
modes, IDLE, MANUAL, AUTO and FAULT, and in AUTO a behaviour tree ticks
([concept.md](../concept.md)). Its safe state is a ladder of calls declared in
`safety.safe_state` ([safety.md](../safety.md),
[configuration-schema.md](../configuration-schema.md)), run at startup and by
the software stop (`POST /v0/estop`).

## The problem

A provider never notices that its controller is gone. What happens to a
device's outputs then depends on how the runtime went away, and on which
provider is involved.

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
| bread | outputs hold (no `on_shutdown`) | outputs hold | the opt-in commands-only lease (`command_watchdog_lease`), if set | also the firmware command watchdog (`command_watchdog_ms`, default 0, off), which polls feed |
| sparkfun | stops the boards | the SCMD's own failsafe (`failsafe_ms`, default 2000) | nothing: polls feed the failsafe | the SCMD failsafe |
| adafruit | brakes | motors keep their last throttle | nothing | nothing |
| ezo | nothing (sensors only) | nothing | nothing | nothing |
| modulino (unreleased) | puts each board in its safe state | outputs hold; a latch relay keeps its contacts without power | nothing | nothing |

Nobody decided this. Providers have run as stdio children since the first
runtime commit. The rule that a provider "MUST exit cleanly (code `0`) on stdin
EOF" (`anolis-executable-profile-v1.md` §4) came in with the conformance
harness, and nothing records a reason for it. ADPP has no session id,
keepalive or comm-loss action, and its one lease is a per-function hint
(`FunctionPolicy.requires_lease`) that the runtime does not implement. Each
provider repo wrote its own exit behaviour.

The gap that matters most is the hung tick thread. The providers, the host and
the bus all still work, the poll threads keep every poll-fed watchdog fed, and
nothing acts.

## Prior art

The sources are EtherCAT and PROFINET I/O, WAGO, Beckhoff, Rockwell (CIP),
CODESYS, and the OPC UA, MQTT and ROS 2 specifications. The points below are
where the fieldbus and industrial I/O sources agree; not every source covers
every point. The fieldbus points come from vendor manuals; the primary
fieldbus specifications are not freely available.

- The action on loss of communication is **declared data, set per output**.
  It is chosen from a small set: hold, zero or off, a set value, or a set
  value for a time T followed by a final value.
- **The default leans safe.** Hold is offered but flagged as dangerous.
  Safety profiles allow only off.
- **The controller sets the timeout** when it connects, and the I/O owner
  enforces it.
- **Idle and lost are separate signals.** A controller that is alive but idle
  is not a lost controller.
- **Nothing is restored on reconnect.** The controller sends its outputs again
  itself.
- **Loss and return are reported** as events.
- MQTT's *last will* is the closest analogue: a client hands the broker a
  message at connect, and the broker publishes it if the client disappears.

## The proposal

The runtime gives each provider a **will**. For each device, the will is a list
of ADPP calls, each with a delay from the loss of the controller. The provider
runs it when it loses its controller and reports that it did.

Every action in the prior art is a will:

| Action | Will |
| --- | --- |
| Safe | the device's safe calls, delay 0 |
| Hold for T, then safe | the safe calls, delay T |
| Set a value | a call that sets it |
| Staged | calls with rising delays, for example stop a pump at once and a stirrer after T |
| Hold forever | not allowed for a device with actuating functions (position 4) |

The prior art sets the action per output; a will sets it per call. Outputs that
one function drives together share their fate: a call cannot stop one and leave
the other running unless the device has a function that addresses one output.

The provider does not understand any of these. It validates the calls as it
would validate any call, stores them, and runs them. A provider still acts
only on calls it was given (`semantics.md` §1.2: providers do not encode
orchestration policy). The content stays with the project, and the machinery
stays generic.

### Positions

These are the positions this RFC takes. Each is open to review; the main
alternatives to the larger ones are under Questions for reviewers.

1. The will goes over the existing stdio session. Detaching and reattaching
   (providers as long-lived services, fencing, a reconcile step) is a later,
   separate feature.
2. A project declares the will per device in its own block. The block defaults
   to that device's safe-state calls.
3. A device the project says nothing about gets its safe-state calls, run at
   once.
4. Every delay is finite, and a device with actuating functions has at least
   one call: no will holds forever.
5. The heartbeat follows the runtime's own progress: its main loop, and in
   AUTO its tick loop. Silence is measured on a monotonic clock, and the
   project sets the timeout above two exchanges: one in flight and the
   heartbeat's own. A missed heartbeat is reported.
6. The project sets the heartbeat timeout per provider. The default is three
   times the provider's `timeout_ms`.
7. Each device has one will, the same in every mode.
8. When the heartbeat comes back after a will ran, the provider accepts the
   session again and reports that the will ran. The whole run goes to FAULT,
   and an operator recovers it. A will ran if at least one of its calls ran;
   a return before any call ran is reported and logged, and the run carries
   on.
9. The heartbeat is fed in every mode. The runtime's main loop already runs in
   every mode; the tick thread runs only with automation, as today.
10. Providers stop acting on their own. bread's startup and recovery safe
    outputs go; so do the exit stops in sparkfun, adafruit and modulino, their
    stops when a board connects, the sparkfun and adafruit stops when a lost
    board answers again, and the re-brake after a chip restart. This
    reverses the Safe Initialization Contract in
    [providers.md](../providers.md#safe-initialization-contract).
11. A provider that does not support wills still runs. The runtime reports the
    gap.
12. A will that ran puts the whole run into FAULT.
13. This RFC lives in `anolis/docs/rfcs/controller-loss.md`, beside
    provider-declared safe state. Once it is accepted, its protocol clauses
    go into anolis-protocol's `semantics.md` and the executable profile in
    their own PR.
14. After a will has run, until the next SetWill, the provider refuses Call
    with `CODE_FAILED_PRECONDITION` ("will ran; not re-armed") and still
    serves reads.
15. Without `automation.enabled`, a report engages the software-stop latch in
    place of FAULT. An operator clears it.
16. An orderly end runs no will. Before it stops a provider, or the whole
    runtime, the runtime sends ReleaseRequest; EOF after a release ends the
    session as today. EOF with no release (the runtime crashed) runs the
    calls left, at once, ignoring delays. SIGTERM defers to stdin: the
    provider waits for a release or EOF, and if neither comes within the
    heartbeat timeout it runs the calls left at once. With no heartbeat
    (timeout 0) it waits with no limit.
17. Each actuating function of a device must be covered by a call in its will,
    planned or declared; otherwise startup fails after discovery. Where the
    safe state is declared as `hooks`, a device's calls are its hook calls.
    This applies only to providers that support wills.
18. The clauses are **[L3]**, a capability contract gated on `supports_will`.
19. The wire name is *will* (`SetWill`). User-facing docs call it the
    *controller-loss action*, and the config key is `controller_loss`.
20. An orderly stop of the whole runtime runs `safety.on_shutdown`, a new key
    that mirrors `safety.on_startup`: `safe_state` runs the safe-state ladder
    before the providers are released; `leave` runs nothing. Its default
    follows `safety.on_startup`, so a project that set `on_startup: leave` to
    keep a process running across a restart keeps it across the stop too. A
    provider restart mid-run runs neither the shutdown safe state nor a
    will.

### Protocol (anolis-protocol)

Three requests are added to the `Request` and `Response` oneofs:

```proto
message SetWillRequest {
  // 0: no heartbeat. The will runs only on EOF without a release, and
  // SIGTERM waits for stdin with no time limit.
  uint32 heartbeat_timeout_ms = 1;
  repeated DeviceWill devices = 2;
}

message DeviceWill {
  string device_id = 1;
  // Run in order. Delays do not decrease along the list.
  repeated WillCall calls = 2;
}

message WillCall {
  // Time from the loss of the controller to this call. 0 runs it at once.
  uint32 delay_ms = 1;
  // `deadline` and `idempotency_key` must be unset.
  CallRequest call = 2;
}

message SetWillResponse {}

message HeartbeatRequest {}

message HeartbeatResponse {
  // After a will ran: the same report on every response until the next
  // SetWill. After a loss in which no call ran: on the first response only.
  WillReport report = 1;
}

message ReleaseRequest {}

message ReleaseResponse {
  // Set when the release came during a loss: every call that ran.
  WillReport report = 1;
}

message WillReport {
  enum Trigger {
    TRIGGER_UNSPECIFIED = 0;
    TRIGGER_HEARTBEAT_SILENCE = 1;
  }
  Trigger trigger = 1;
  google.protobuf.Timestamp lost_at = 2;
  repeated WillCallOutcome outcomes = 3;
}

message WillCallOutcome {
  string device_id = 1;
  // The call's position in its DeviceWill.
  uint32 index = 2;
  Status status = 3;
  google.protobuf.Timestamp ran_at = 4;
}
```

The wire change is a MINOR release: new messages, and new oneof fields with
new numbers. The clauses below form a capability contract, as deadlines do
(`semantics.md` §8.4). A provider advertises it with the Hello metadata key
`supports_will` (`"true"` or `"false"`; absent means `"false"`). A provider at
L3 that advertises `"true"` takes on these clauses, all tagged **[L3]**. Below
L3 the key carries no obligation, as `supports_deadlines` carries none below
L2, so the runtime sends a will only to a provider that declares
`conformance_level` 3 or higher and advertises `supports_will="true"`.

- **SetWill validation.** Each call is validated as in §8.3 when SetWill
  arrives, without running it. One bad call refuses the whole SetWill with the
  §8.3 code, and any previous will stays armed. These are
  `CODE_INVALID_ARGUMENT`: a call whose `device_id` differs from its
  DeviceWill's; a call with `deadline` or `idempotency_key` set; delays that
  decrease along a device's list; and a device listed twice.
- **Arming.** A successful SetWill replaces the whole will and clears any
  report. A device left out of the will has nothing run for it.
- **Silence.** With `heartbeat_timeout_ms` above 0, the controller is lost when
  no HeartbeatRequest has arrived for that long, on a monotonic clock. Other
  requests do not count: a runtime's poll threads can keep reading while its
  tick thread is stuck. Time spent serving other requests counts. Before it
  declares loss, the provider reads any input already waiting, and a
  HeartbeatRequest found there counts.
- **Running.** On loss, each device's calls run in order, each once its delay
  has passed. A failed call does not stop the calls after it. Every outcome is
  recorded. A will runs at most once per arming. Between will calls the
  provider keeps serving requests.
- **Return.** If a HeartbeatRequest arrives after the controller was lost, the
  provider answers with the report. A call already started finishes; no
  further call runs. If no call has run, the will stays armed and the report
  has no outcomes: it records only the loss. If any call ran, the will is
  disarmed until the next SetWill. Until then, Call is refused with
  `CODE_FAILED_PRECONDITION` ("will ran; not re-armed"), and reads are still
  served.
- **Release.** ReleaseRequest disarms the will. It tells the provider that
  the end of the session that follows is orderly. Outside a loss it is
  answered at once. During a loss the provider first runs the calls left, at
  once, and the reply carries the report, so the reply can take as long as
  those calls. The provider must not fail if the reply cannot be written.
- **EOF.** After a release, the provider exits `0`, as today. Without one,
  the controller crashed: the provider runs the calls left, at once and
  ignoring delays, then exits `0`. A call that already ran does not run
  again. A restarting runtime starts new providers on the same bus, so an old
  provider still waiting out a delay would fire into the new run. The
  outcomes go to stderr.
- **SIGTERM.** SIGTERM does not end the session by itself; it defers to
  stdin. Under systemd the runtime and its providers receive SIGTERM
  together, on a stop and after a crash, so the provider keeps reading: a
  release then EOF is an orderly end, and EOF without a release is a crash,
  as above. If neither arrives within `heartbeat_timeout_ms` (the runtime is
  hung), or the will is already running, the provider runs the calls left at
  once and exits `0`; those outcomes go to stderr. A SIGTERM sent to one
  provider alone, outside systemd, is handled the same way: it exits once
  the timeout has passed, and the runtime sees a provider crash and restarts
  it. With `heartbeat_timeout_ms` 0 the wait has no limit, so under systemd a
  hung runtime and its providers are killed together at the unit's stop
  timeout and no will runs: a timeout of 0 gives up the hang case.
- **SIGKILL, a provider crash, the host.** Nothing runs. That is the device's
  own protection, below this layer.

The executable profile §4 keeps its rule for every provider: exit `0` on stdin
EOF. It gains two clauses tagged [L3], for a provider that advertises
`supports_will="true"`: *on stdin EOF without a prior release, it runs the
calls left of its armed will before it exits*; and *on SIGTERM, it acts as
the SIGTERM clause of `semantics.md` says.*

### SDKs (anolis-provider-sdk, anolis-provider-sdk-python, anolis-provider-sdk-rust)

The SDKs carry the machinery:

- storing the will;
- the silence timer, which fires while the SDK waits for input as well as
  between requests;
- running the calls through the provider's own call handler;
- Release, and EOF with and without it;
- SIGTERM that defers to stdin (the C++ SDK has no SIGTERM handler today);
- advertising `supports_will`.

A provider opts in by declaring `conformance_level` 3, in its manifest and in
Hello, once it runs on such an SDK. Its device code changes only where it
deletes its own actuation (Providers, below).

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
  ```

  `heartbeat_timeout_ms` defaults to three times the provider's `timeout_ms`
  (15 s at the default 5 s): a heartbeat can wait behind one exchange in
  flight and then takes its own. A device entry may set one `delay_ms` for its
  planned calls, or list `calls` of its own, each with its own `delay_ms`.
  Without `calls`, the runtime plans the device's calls from the
  `safety.safe_state` ladder, as it does for `POST /v0/estop`. Where the
  ladder declares `hooks`, a device's calls are its hook calls, in hook order;
  the order between devices on different providers is lost, since each
  provider acts alone. Each actuating function of the device must be covered
  by a planned or declared call (the ladder plans per function); an uncovered
  one fails startup after discovery, when the functions are known, and so
  does an empty `calls` list on an actuating device. This applies to providers
  that support wills, and it refuses some projects that load today, so the
  release notes must say so.
- **Arming.** SetWill goes to every provider once the runtime's main loop
  is running, after all providers are discovered, so that no provider is
  armed while the runtime is still starting the others. It goes again to a
  provider after a supervised restart, and after a report has been handled.
  While a report is pending, nothing else re-arms that provider.
- **Feeding.** A sender for each provider sends HeartbeatRequest at least
  three times per timeout, and only while the runtime is making progress: its
  main loop (`Runtime::run`, every 100 ms in every mode) has turned recently,
  and in AUTO its tick loop has turned recently. The tick loop turns once per
  tick period whether or not it runs a tick, as it does after a run ends or
  while AUTO is being left. It calls providers itself, so a tick that is in
  a provider call counts as progress until that call's `timeout_ms` has
  passed, counted from when the exchange starts. Waiting for the call router
  or the session lock before that, for example behind a software stop's
  ladder, counts as being in the call for at most the heartbeat timeout, so a
  tick stuck on a lock still lets the heartbeat lapse. With the provider's
  own silence timer on top, such a tick is declared lost up to about twice
  the heartbeat timeout after it stuck (30 s at the default).
  The runtime serializes every exchange with a provider on one session lock
  (a `std::timed_mutex`, which has no priority), so the heartbeat needs a
  mechanism of its own to go ahead of waiting reads and calls; busy polling
  must not starve it. One timeout has to cover the exchange in flight ahead
  of the heartbeat and the heartbeat's own: two exchanges, up to 5 s each at
  the default `timeout_ms`. The project chooses it with that in mind, and the
  runtime reports a timeout it can see is too short. The existing
  `ProviderSupervisor::record_heartbeat` names a different thing, the
  provider's liveness as the runtime sees it; one of the two is renamed in
  the implementation. The sender, not the main loop, sends SetWill and
  ReleaseRequest, so the main loop never blocks on provider I/O.
- **On a report.** A report with no outcomes means the controller was lost
  and came back before any call ran: the runtime publishes an event and
  carries on. Otherwise the runtime first begins the transition out of AUTO,
  whose call router already refuses the run's calls, so that no call from the
  tree reaches the provider. It then re-arms the will, since until then the
  provider refuses calls, the FAULT hooks' calls included. Then it enters
  FAULT, runs the FAULT hooks, and publishes an event naming the provider and
  listing the outcomes. In MANUAL it holds operator calls to that provider
  until FAULT is entered. Without automation it engages the software-stop
  latch in place of FAULT. A report repeated on later heartbeats is the same
  report, identified by `lost_at`, and is handled once.
- **Shutdown.** An orderly stop runs in this order: stop the behaviour tree;
  run `safety.on_shutdown` (position 20); send ReleaseRequest to every
  provider; then stop the heartbeat and the providers one by one. Once the
  tree has stopped, and until the release, the sender feeds the heartbeat
  without the progress gate, since `Runtime::run` has already left its loop.
  Before the tree has stopped the gate applies to the tick loop alone, since
  the main loop no longer turns: stopping the tree joins the tick thread with
  no time limit, so a hung tick hangs the shutdown too, the heartbeat stays
  silent, and the wills run as they would without the stop. The shutdown never
  resumes the heartbeat to a provider whose sender has been silent for its
  timeout, since that provider may be in a loss; it sends that provider its
  release at the release step, with the others. Under `leave` the safe state
  is skipped. This replaces the providers' own exit stops, and it is the only
  stop an orderly end makes: the adafruit Motor HAT, for one, has no watchdog
  of its own. A provider in a loss, once one of its will's calls has run,
  refuses the safe state's calls (position 14), and its release runs the calls
  left instead; the shutdown reports both. Under systemd the providers'
  SIGTERM wait runs from the signal, so the sequence up to the release should
  fit inside the heartbeat timeout. If it does not, a provider runs its calls
  left and exits before its release arrives. Under `safe_state` a default will
  is that same safe state, while a project's own calls run at once instead;
  under `leave` it drives the outputs after all.
- **Restart of one provider.** The runtime sends ReleaseRequest before it
  stops the provider and reads the reply with a timeout of its own,
  `runtime.shutdown_timeout_ms`, even on a session it has already marked
  unhealthy. A provider restarted after an exchange timed out therefore runs
  no will, and the restart behaves as it does today. If the provider was in a
  loss, the release runs its calls left and the reply is a report, handled as
  above. If no reply arrives, and the runtime's heartbeats to that provider
  had not been sent or not been answered within its timeout, the runtime
  handles it as a report whose outcomes are unknown; the stop that follows
  can cut the calls left short.
- **No support.** A provider whose Hello lacks `supports_will="true"`, or
  declares a level below 3, runs as today. The runtime logs it at startup and
  reports a health key, `controller_loss: unsupported`.

### Providers

They delete their own actuation (position 10). The order is set by what
replaces each piece:

| Removed | Replaced by | Remove when |
| --- | --- | --- |
| the exit stops in sparkfun, adafruit and modulino | `safety.on_shutdown` on an orderly stop of the runtime; the will on a runtime crash or hang | the provider runs on an SDK with wills |
| bread `outputs_on_startup`; the adafruit brake, the sparkfun stop and the modulino safe state when a board first connects | the runtime running `safety.on_startup` on a supervised provider restart as well as at runtime startup | the runtime does that |
| bread's safe outputs on a device's recovery; the adafruit brake and the sparkfun stop when a lost board answers again | the device-loss latch, which already re-runs a device's safe-state calls when a latched device answers again | the runtime sees every loss, including one that starts and ends between two polls |
| the re-brake after a chip restart (sparkfun, adafruit) | the runtime detecting a reboot and entering FAULT | the provider surfaces reboot evidence and the runtime acts on it; the runtime has no reboot detection today |

Today `safety.on_startup` runs at runtime startup only: a supervised provider
restart runs nothing ([safety.md](../safety.md)). The providers' own startup
actuation is what covers that case now, and their recovery actuation covers a
loss the runtime never sees. Each piece goes only once its replacement exists;
the re-brake goes last.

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

- **It is not a safety function.** A will runs in the provider process, on
  the same host and the same bus as everything it protects. A host crash, a
  power loss, a provider crash, a hung provider and a bus fault all stop it.
  Protection that must hold through those stays in the device: its command
  watchdog or lease, or the power cut. This is a Category 2 mechanism
  (`safety.md`, stop categories).
- **A device's own watchdog can act first.** On a whole-runtime hang the
  polls stop too, so a poll-fed watchdog (bread's `command_watchdog_ms`, the
  SCMD's `failsafe_ms`) trips after its own timeout. A delay longer than that
  never applies on such a hang.
- **It does not reattach.** A runtime that restarts starts new providers, and
  its startup safe state runs as it does today. Keeping a provider alive
  across a runtime restart is the later detach and attach feature.
- **It cannot report a crash trigger to anyone.** The controller is gone by
  then. The outcomes go to stderr, and the next runtime starts from its own
  startup safe state.
- **`leave` holds across an orderly stop and restart only.** With
  `safety.on_startup` and `safety.on_shutdown` both `leave`, an orderly
  restart drives nothing. A runtime crash or hang runs the will, which drives
  the outputs safe.

## Relation to other work

- **Provider-declared safe state** (`anolis/docs/rfcs/provider-declared-safe-state.md`)
  argues that a request beats a call list, because a provider can sequence,
  read back and retry. A will is a call list for the reason that RFC's
  required revision 3 gives: the safe state belongs to the machine, not the
  device. Once EnterSafeState exists, a DeviceWill can gain a field asking for
  it instead of calls.
- **Device watchdogs and leases.** A device's own watchdog sits below the will
  and covers the cases the will cannot: a host crash, a power loss, a provider
  crash. Most are fed by any traffic, polls included, so they act on a
  whole-runtime hang but not on a hung tick. bread's opt-in
  `command_watchdog_lease` is refreshed only by actuating commands, so it
  does act on a hung tick. Feeding a lease from the same progress the
  heartbeat follows is separate work.

## Staging

1. Protocol messages, conformance clauses and the harness tests; the three
   SDKs; the sim provider. Test the silence timer against a peer that stops
   sending, not with a clock stub alone.
2. Runtime: the heartbeat sender and its progress gate, Release,
   `safety.on_shutdown`, will planning and config, report handling. The safe
   state on a supervised provider restart.
3. Providers move to the SDK release and declare level 3. Their exit stops and
   startup actuation go, and `providers.md` drops the Safe Initialization
   Contract.
4. bioreactor-v1 declares its blocks. Two bench tests, timing each device's
   will: stall the tick thread alone while the poll threads keep reading (the
   hung-tick case), and SIGSTOP the whole runtime, where the device watchdogs
   may act first.
5. When the runtime sees every loss: remove the recovery actuation. After
   reboot detection: remove the re-brake.

## Questions for reviewers

Each names the choice this RFC makes, the main alternative, and what each
costs.

1. **Liveness over the session itself.** The heartbeat is an ADPP request on
   the one stdio session, which the runtime serializes, so it needs priority
   on the session lock and its timeout covers one exchange in flight. The
   alternative is a channel of its own (a second pipe, or a signal), which
   would not wait behind a slow call but adds a second thing to supervise and
   keep in step with the session. Is the in-band heartbeat sound, and is a
   timeout of three exchanges the right bound?
2. **A will is a list of calls.** The project writes it in the calls the
   provider already validates, so the provider holds no policy. The
   alternative is a provider-declared request such as EnterSafeState, which
   lets a provider sequence, read back and retry, but puts a machine's safe
   state in each provider's code. Is the call list the right first form?
3. **Per call, not per output.** A delay attaches to a call, and outputs that
   one function drives share it. The alternative declares the action per
   output, as fieldbus I/O does, which needs functions that address one
   output. Is per call enough?
4. **The whole run goes to FAULT.** A will that ran on any provider faults the
   whole run and needs an operator. The alternative faults only the devices
   affected, which keeps the rest of a run going but leaves the runtime to
   judge whether a partial machine is still safe and meaningful. Which should
   be the default?
5. **Providers stop acting on their own.** Every stop or brake a provider
   issues today on connect, recovery or exit moves to the runtime or to the
   will, so one place owns actuation. The alternative keeps those as provider
   defaults that a project can turn off, which protects a project on older
   runtimes but leaves two owners. Which?
6. **Rollout as a level.** The protocol side is an opt-in level, L3, gated on
   `supports_will`, and a provider opts in by declaring it. The alternative is
   a capability flag alone, with no level, which is simpler; the harness
   gates on levels today and would have to gate on the flag instead. Is a
   level right?

## Open

- **A refused SetWill.** All-or-nothing validation leaves the provider
  unarmed. What the runtime does then (report and run on, or refuse AUTO) is
  not settled.
- **A plan that fails on a supervised restart.** Startup can refuse a will it
  cannot plan, but a provider restarted mid-run cannot. The same choice
  applies.
- **A device registered after discovery.** The runtime lists devices only at
  startup and at a provider restart, so a device that registers later has no
  entry in the will until the provider is armed again.
