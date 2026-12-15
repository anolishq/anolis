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
| Crash | stdin EOF (the pipe's write end closes) | the provider's own exit path |
| `systemctl stop` | SIGTERM to every process in the unit's cgroup (systemd's default `KillMode`) | the Python and Rust SDKs end the session in order; the C++ SDK has no SIGTERM handler and dies |
| Hang (tick thread or whole process) | nothing; stdin stays open | nothing: no SDK has a silence timer, and ADPP has no heartbeat |

What each provider then does, as built:

| Provider | On exit | On crash or SIGKILL | While the runtime hangs |
| --- | --- | --- | --- |
| bread | outputs hold (no `on_shutdown`) | outputs hold | the firmware command watchdog, if armed (`command_watchdog_ms`, default 0, off) |
| sparkfun | stops the boards | the SCMD's own failsafe (`failsafe_ms`, default 2000) | the SCMD failsafe |
| adafruit | brakes | motors keep their last throttle | nothing |
| ezo | nothing (sensors only) | nothing | nothing |
| modulino (unreleased) | puts each board in its safe state | outputs hold; a latch relay keeps its contacts without power | nothing |

Nobody decided this. Providers have run as stdio children since the first
runtime commit. The rule that a provider "MUST exit cleanly (code `0`) on stdin
EOF" (`anolis-executable-profile-v1.md` §4) came in with the conformance
harness, and nothing records a reason for it. ADPP has no session id,
keepalive, lease or comm-loss action. Each provider repo wrote its own exit
behaviour.

The gap that matters most is the hung runtime. It is the one case where the
providers, the host and the bus are all still working, so software could act,
and today nothing does.

## Prior art

The sources are EtherCAT and PROFINET I/O, WAGO, Beckhoff, Rockwell (CIP),
CODESYS, and the OPC UA, MQTT and ROS 2 specifications. The points below are
where the fieldbus and industrial I/O sources agree; not every source covers
every point. The primary fieldbus specifications were paywalled, so the
fieldbus points come from vendor manuals.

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
of ADPP calls, with an optional hold time before they run. The provider runs
it when it loses its controller and reports that it did.

Every action in the prior art is a will:

| Action | Will |
| --- | --- |
| Safe | the device's safe calls, no hold |
| Hold for T, then safe | the safe calls, hold T |
| Set a value | a call that sets it |
| Hold forever | not allowed for a device with actuating functions (position 4) |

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
4. A hold always has a time limit, after which the safe calls run.
5. The runtime's tick thread feeds the heartbeat. Silence is wall-clock time,
   and the project sets the timeout above its worst expected call. A missed
   heartbeat is reported.
6. The project sets the heartbeat timeout per provider. The default is three
   times the provider's `timeout_ms`.
7. Each device has one will, the same in every mode.
8. When the heartbeat comes back after a will ran, the provider accepts the
   session again and reports that the will ran. The runtime treats this as it
   treats a detected device reboot: the whole run goes to FAULT, and an
   operator recovers it. A will ran if at least one of its calls ran; a
   return while every device is still in its hold is reported and logged, and
   the run carries on.
9. The runtime's tick and supervision loop runs in every mode, so the heartbeat
   has a feeder even when no behaviour tree runs.
10. Providers stop acting on their own. bread's startup and recovery safe
    outputs go, as do the exit stops in sparkfun and adafruit, their stops when
    a board connects, and the re-brake after a chip restart.
11. A provider that does not support wills still runs. The runtime reports the
    gap.
12. A detected reboot, or a will that ran, puts the whole run into FAULT.
13. This RFC lives in `anolis/docs/rfcs/controller-loss.md`, beside
    provider-declared safe state. Once it is accepted, its protocol clauses
    go into anolis-protocol's `semantics.md` and the executable profile in
    their own PR.
14. After a will has run, until the next SetWill, the provider refuses Call
    with `CODE_FAILED_PRECONDITION` ("will ran; not re-armed") and still
    serves reads.
15. Without `automation.enabled`, a report engages the software-stop latch in
    place of FAULT. An operator clears it.
16. EOF and SIGTERM ignore `hold_ms` and run every device's calls at once.
17. A device with actuating functions whose safe state cannot be planned, and
    that declares no calls of its own, fails startup after discovery. Where
    the safe state is declared as `hooks`, a device's calls are its hook
    calls.
18. The clauses are **[L3]**, a capability contract gated on `supports_will`.
19. The wire name is *will* (`SetWill`). User-facing docs call it the
    *controller-loss action*, and the config key is `controller_loss`.

### Protocol (anolis-protocol)

Two requests are added to the `Request` and `Response` oneofs:

```proto
message SetWillRequest {
  // 0: no heartbeat; the will runs only on EOF or SIGTERM.
  uint32 heartbeat_timeout_ms = 1;
  repeated DeviceWill devices = 2;
}

message DeviceWill {
  string device_id = 1;
  // Time from loss of the controller to the calls. 0 runs them at once.
  uint32 hold_ms = 2;
  // Run in order. `deadline` and `idempotency_key` must be unset.
  repeated CallRequest calls = 3;
}

message SetWillResponse {}

message HeartbeatRequest {}

message HeartbeatResponse {
  // After a will ran: set on every response until the next SetWill.
  // After a loss in which no call ran: set on the first response only.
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
  uint32 function_id = 2;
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
  `CODE_INVALID_ARGUMENT`: a `hold_ms` above 0 with no calls, since it holds
  and then does nothing; a call whose `device_id` differs from its
  DeviceWill's; a call with `deadline` or `idempotency_key` set; and a
  device listed twice.
- **Arming.** A successful SetWill replaces the whole will and clears any
  report. A device left out of the will has nothing run for it.
- **Silence.** With `heartbeat_timeout_ms` above 0, the controller is lost when
  no HeartbeatRequest has arrived for that long. Other requests do not count:
  a runtime's poll threads can keep reading while its tick thread is stuck.
  Silence is wall-clock time since the last HeartbeatRequest; time spent
  serving other requests counts. Before it declares loss, the provider reads
  any input already waiting, and a HeartbeatRequest found there counts.
- **Running.** On loss, each device's calls run in order once its `hold_ms` has
  passed. A failed call does not stop the calls after it. Every outcome is
  recorded. A will runs at most once per arming.
- **Return.** If a HeartbeatRequest arrives after the controller was lost, the
  provider answers with the report. A call already started finishes; a device
  still in its hold does not run its calls. If no call has run, the will stays
  armed and the report has no outcomes: it records only the loss. If any call
  ran, the will is disarmed until the next SetWill. Until then, Call is
  refused with `CODE_FAILED_PRECONDITION` ("will ran; not re-armed"), and
  reads are still served.
- **EOF and SIGTERM.** The provider runs every device's calls at once,
  ignoring `hold_ms`, then exits `0`. Over stdio the controller cannot come
  back after EOF. A restarting runtime starts new providers on the same bus,
  so an old provider still holding would fire into the new run. The outcomes
  go to stderr.
- **SIGKILL, a provider crash, the host.** Nothing runs. That is the device's
  own protection, below this layer.

The executable profile §4 becomes: *on stdin EOF, and on SIGTERM, the provider
runs its armed will (if any) and then exits `0`.* A provider without a will
still just exits `0`, so a provider conformant today stays conformant.

### SDKs (anolis-provider-sdk, anolis-provider-sdk-python, anolis-provider-sdk-rust)

The SDKs carry all of the machinery, so a provider gets it by upgrading:

- storing the will;
- the silence timer, which fires while the SDK waits for input as well as
  between requests;
- running the calls through the provider's own call handler;
- EOF and SIGTERM handling (the C++ SDK has no SIGTERM handler today);
- advertising `supports_will`.

Nothing changes in a provider's device code.

### Runtime (anolis)

- **Declaration.** It sits under each provider in the project config:

  <!-- validate: none -->
  ```yaml
  providers:
    - id: bread0
      timeout_ms: 5000
      controller_loss:
        heartbeat_timeout_ms: 15000  # default: 3 x this provider's timeout_ms
        devices:
          dcmt0: { hold_ms: 60000 }  # hold a minute, then its safe calls
          rlht0: {}                  # its safe calls at once (also the default)
  ```

  `heartbeat_timeout_ms` defaults to three times the provider's `timeout_ms`
  (15 s at the default 5 s): a heartbeat can wait behind one exchange in
  flight and then takes its own. A device entry may also list `calls` of its
  own. Without them, the runtime plans the device's calls from the
  `safety.safe_state` ladder, as it does for `POST /v0/estop`. Where the
  ladder declares `hooks`, a device's calls are its hook calls, in hook order;
  the order between devices on different providers is lost, since each
  provider acts alone. A device with actuating functions whose calls cannot be
  planned (no hook calls, or no setpoint or zero rung without hooks), and
  which declares no calls of its own, fails startup after discovery: that is
  the point where its functions are known. So does a hold with no calls to
  follow it. This also refuses a project that loads today, so the release
  notes must say so.
- **Arming.** SetWill is sent after discovery, on every start and restart of
  the provider. It is sent again after a report has been handled.
- **Feeding.** A sender for each provider sends HeartbeatRequest only while
  the supervision loop has made progress recently, at least three times per
  timeout. The tick thread itself never blocks on provider I/O. The runtime
  serializes every exchange with a provider on one session lock, so the
  heartbeat goes ahead of waiting reads and calls; busy polling must not
  starve it. One timeout has to cover the exchange in flight ahead of the
  heartbeat and the heartbeat's own: two exchanges, up to 5 s each at the
  default `timeout_ms`. The project chooses it with that in mind, and the
  runtime reports a timeout it can see is too short.
- **Supervision loop in every mode.** Today the tick thread exists only with
  `automation.enabled` (`core/runtime/runtime.cpp:1009`). It becomes a loop
  that always runs, with the behaviour tree ticking inside it only in AUTO.
- **On a report.** A report with no outcomes means the controller was lost
  and came back before any call ran: the runtime publishes an event and
  carries on. Otherwise it re-arms the will first: until then the provider
  refuses calls, the FAULT hooks' calls included. It then enters FAULT and
  runs the FAULT hooks, and it publishes an event naming the provider and
  listing the outcomes. Without automation it engages the software-stop latch
  in place of FAULT.
- **Shutdown.** Closing stdin is now what runs the wills.
  `runtime.shutdown_timeout_ms` must exceed the time a provider takes to run
  its will, or the SIGKILL cuts it short. The docs must say so.
- **No support.** A provider whose Hello lacks `supports_will="true"`, or
  declares a level below 3, runs as today. The runtime logs it at startup and reports a health key,
  `controller_loss: unsupported`.

### Providers

They delete their own actuation (position 10). The order is set by what
replaces each piece:

| Removed | Replaced by | Remove when |
| --- | --- | --- |
| sparkfun and adafruit exit stops | the will on EOF or SIGTERM | the provider runs on an SDK with wills |
| bread `outputs_on_startup`; the adafruit brake, the sparkfun stop and the modulino safe state when a board first connects | the runtime running `safety.on_startup` on a supervised provider restart as well as at runtime startup | the runtime does that |
| bread's safe outputs on a device's recovery; the adafruit brake when a lost board answers again | the runtime re-asserting a device's safe state when it recovers, not only when it was dropped and registered again | the runtime does that |
| re-brake after a chip restart (sparkfun) | the runtime detecting a reboot and entering FAULT | the provider surfaces reboot evidence and the runtime acts on it |

The middle two rows need runtime work first. Today `safety.on_startup` runs at
runtime startup only: a supervised provider restart runs nothing, and the
runtime re-asserts a safe state only for a device the provider dropped and
listed again (`safety.md`, anolishq/anolis#801). The providers' own startup and
recovery actuation is what covers those cases now. Removing the re-brake before
the runtime can detect a reboot opens the same kind of gap, so it goes last.

### Project (anolis-projects)

bioreactor-v1 declares its `controller_loss` blocks. The impeller holds for a
stated time; the heater and the pumps run their safe calls at once. The runbook
adds the behaviour on a runtime hang to its failure table.

## What it does not solve

- **It is not a safety function.** A will runs in the provider process, on
  the same host and the same bus as everything it protects. A host crash, a
  power loss, a provider crash, a hung provider and a bus fault all stop it.
  Protection that must hold through those stays in the device: its command
  watchdog or lease, or the power cut. This is a Category 2 mechanism
  (`safety.md`, stop categories).
- **It does not reattach.** A runtime that restarts starts new providers, and
  its startup safe state runs as it does today. Keeping a provider alive
  across a runtime restart is the later detach and attach feature.
- **It cannot report an EOF trigger to anyone.** The controller is gone by
  then. The outcomes go to stderr, and the next runtime starts from its own
  startup safe state.

## Relation to other work

- **Provider-declared safe state** (`anolis/docs/rfcs/provider-declared-safe-state.md`)
  argues that a request beats a call list, because a provider can sequence,
  read back and retry. A will is a call list for the reason that RFC's
  required revision 3 gives: the safe state belongs to the machine, not the device.
  Once EnterSafeState exists, a DeviceWill can gain a field asking for it
  instead of calls.
- **Device watchdogs and leases.** A device's own watchdog (bread's
  `command_watchdog_ms`, the SCMD's `failsafe_ms`) times out in the device
  when commands stop arriving. It sits below the will and covers the cases the
  will cannot: a host crash, a power loss, a provider crash. Feeding such a
  lease from the same tick-gated path, so that a hung tick also lets it
  expire, is separate work.

## Staging

1. Protocol messages, conformance clauses and the harness tests; the three SDKs;
   the sim provider. Test the silence timer against a peer that stops
   sending, not with a clock stub alone.
2. Runtime: the supervision loop in every mode, the heartbeat sender, will
   planning and config, report handling, and the docs for shutdown timing. The
   safe state on a supervised provider restart and on a device's recovery.
3. Providers move to the SDK release. The sparkfun and adafruit exit stops go,
   and so does the providers' startup and recovery actuation.
4. bioreactor-v1 declares its blocks. Two bench tests, timing each device's
   will: stall the supervision loop alone while the poll threads keep reading
   (the hung-tick case), and SIGSTOP the whole runtime.
5. After reboot detection: remove the re-brake.

## Questions for reviewers

Each names the choice this RFC makes, the main alternative, and what each
costs.

1. **Liveness over the session itself.** The heartbeat is an ADPP request on
   the one stdio session, which the runtime serializes, so it takes priority
   on the session lock and its timeout covers one exchange in flight. The
   alternative is a channel of its own (a second pipe, or a signal), which
   would not wait behind a slow call but adds a second thing to supervise and
   keep in step with the session. Is the in-band heartbeat sound, and is
   wall-clock silence with a timeout of three exchanges the right bound?
2. **A will is a list of calls.** The project writes it in the calls the
   provider already validates, so the provider holds no policy. The
   alternative is a provider-declared request such as EnterSafeState, which
   lets a provider sequence, read back and retry, but puts a machine's safe
   state in each provider's code. Is the call list the right first form?
3. **The whole run goes to FAULT.** A will that ran on any provider, or a
   detected reboot, faults the whole run and needs an operator. The
   alternative faults only the devices affected, which keeps the rest of a run
   going but leaves the runtime to judge whether a partial machine is still
   safe and meaningful. Which should be the default?
4. **Providers stop acting on their own.** Every stop or brake a provider
   issues today on connect, recovery or exit moves to the runtime, or to the
   will, so one place owns actuation. The alternative keeps those as provider
   defaults that a project can turn off, which protects a project on older
   runtimes but leaves two owners. The protocol side is an opt-in level, L3,
   gated on `supports_will`. Is a level the right way to roll it out?

## Open

None.
