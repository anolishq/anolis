# RFC: control placement

**Status:** accepted; not implemented, except R1's tick lateness. Tracked under
anolishq/anolis#1090. The placement rule and each of R1 to R8 is **Decided** (a
choice I have made); the one remaining question is **Open**, with what would
settle it. It amends the accepted [derived-signals RFC](derived-signals.md) in
three places (O0's two bullets and one sentence under Rejected), adds two notes
there, and depends on the accepted [controller-loss](controller-loss.md) and
[kernel](kernel.md) RFCs. The rules state placement, not current behaviour:
what they name that does not exist yet is listed under Work. Of
controller-loss, only stage 1's provider side exists: the provisional ADPP
messages, and the observe regime (heartbeat, silence timer, episode report) in
the C++ SDK and the sim provider. The runtime side, the enforce regime, the
kernel's single admission decision, reboot detection, interlocks and derived
signals are not implemented. The runtime reports its tick lateness (R1, #1106).

## The problem

Anolis has no stated rule for which layer owns an action or a piece of
information, so each RFC and each provider has drawn its own line:

- derived-signals O0 puts protection that must hold when the runtime is down
  in "firmware, or failing that its provider", and a calibration offset in the
  device's provider.
- controller-loss keeps protection that must survive a host crash, a power
  loss or a provider crash in the device, since a will runs in the provider,
  on the same host and bus as what it protects.
- Providers actuate on their own today (startup safe outputs, exit stops,
  re-brakes), and controller-loss had to sort those into device invariants and
  machine fallbacks after the fact.
- [concept.md](../concept.md) says the runtime is not real-time, and
  `core/automation/README.md` says the tree is not for hard real-time control
  and must be designed for call latency. Neither says what an action whose
  correctness depends on its timing should do instead.

This RFC states the rule once, so later RFCs and provider reviews cite it
instead of re-deriving it.

## Layers

Three layers execute: the device, the provider and the runtime. Two own what
is executed without executing it: the project owns policy, and analysis owns
engineering knowledge. The layers are logical. Where two of them come to share
a failure domain, such as a provider in the runtime's own process, the rule
stays and its placements are derived again: a will in that provider no longer
survives a runtime crash.

| Layer | Owns | Can promise |
| --- | --- | --- |
| **Independent protection** (outside anolis) | Hardwired interlocks, the emergency stop's power cut, thermal cutoffs. It may span devices. | What its rating says, independent of every layer below. |
| **Device** (its firmware or built-in logic; outside anolis) | Whatever the device implements: regulation to a setpoint, its own protection, its watchdog or lease, any timed or self-terminating command. | What the device documents, within its own failure domain. |
| **Provider** | The device's measurements and capabilities, exposed faithfully, with the transforms and procedures its documented device contract requires and the backend mechanics ADPP allows (staging, caching, retries; `semantics.md` §1.2). Device invariants (controller-loss, Providers). Link upkeep. In the enforce regime, executing its will and stop plans and enforcing authority on its own session. | The device's and the bus's own timing (command waits, staged transactions, its silence timer, the will's delays), and no machine-control timing. It adds its I/O latency to whatever it was asked. |
| **Runtime** | The kernel: admission, modes, hooks, the stop and its latches ([kernel](kernel.md) K1–K8). Its host: the tick, polling, the behaviour tree, derived signals, supervision, the heartbeat. | A nominal tick period, not a deadline: a tick can run late or be missed. Each exchange is bounded nominally by its timeouts; a hung tick is not bounded. |
| **Project** (policy) | Loops, setpoints, schedules, sequences, interlock declarations, safe states, wills, timeouts, parameters, the panel, and which analysis model a machine runs. | What its runtime and devices promise; nothing of its own. |
| **Analysis** (knowledge) | Models fitted to devices, of a measurement (a calibration) or of an actuator (a characterisation), and their provenance and versions. | Offline. |

## The placement rule. Decided

A function executes in the lowest execution layer (device, provider, runtime)
that meets all four conditions:

1. the function falls within what the layer owns (the table above);
2. the layer has the timing the function needs;
3. the layer keeps working through the failures the function must survive;
4. the layer already has the information the function needs.

A function that must survive a failure of the device itself belongs to
independent protection.

Policy stays the project's and knowledge stays analysis's wherever they are
applied. An impeller's speed loop runs in its firmware; the project owns the
speed; analysis owns the feedforward fit, whose coefficients the project
carries as parameters and the runtime sends; the provider translates the
command, and the runtime admits it.

A mechanism is never credited against a failure that disables it. Where the
right layer is a device that does not offer the function, the project states
the gap and its bound. A higher layer may then run a weaker, best-effort
version, stated as such, as R1's tree-timed pulses do, but it is never
credited as the missing capability.

## Rules

### R1. A command never depends on timing finer than its issuing layer can promise. Decided

- The behaviour tree may schedule over seconds to hours.
- An actuation whose correctness depends on its length (a dose, a kick) ends in
  the device when the device offers a timed command. The provider exposes that
  command, and the tree decides when and for how long.
- Where no device offers one, the actuation is best effort. The project states
  the error it can tolerate, and whether anything bounds the actuation's
  longest duration; if nothing does, it says so. A stated tolerance is a
  requirement, not evidence that it is met. The runtime reports
  [tick lateness](../automation.md#tick-lateness), one contributor to that error
  among queueing, the call, the bus and the device's response. The tree-timed pulse nodes (`PeriodicPulseWindow`,
  `RequestedPulseWindow`) are such a case: a late tick can shorten, lengthen
  or miss a window.

### R2. Continued actuation follows controller authority and declared loss behaviour. Decided

This is controller-loss's model, stated as a placement rule. It is not a
dead-man switch: a project may decline a will, delay it, or have it set a
substitute value, and a heartbeat timeout of 0 turns silence detection off.

- The runtime feeds each provider's heartbeat only while it makes progress:
  its main loop in every mode, and in AUTO its tick loop too. Polls that still
  read while the tick has stalled do not count (controller-loss, position 5
  and Runtime). Only an orderly shutdown feeds it without that gate, between
  stopping the tree and the release (controller-loss, Shutdown).
- A provider in the enforce regime that loses its heartbeat or its input
  revokes authority at once and runs its will (controller-loss, Regimes and
  states). A provider in legacy or observe behaves as today.
- Below that, a device's own watchdog or lease covers the cases the will
  cannot: host crash, provider crash, a bus fault. What each covers is
  device-specific, as is what the device does when its own power goes. A
  lease refreshed only by actuating commands also acts on a hung tick; a
  watchdog fed by any traffic does not, since the polls keep feeding it. A
  healthy controller holding an output steady may send
  no actuating command, so such a lease can lapse under it. Feeding a lease
  from the same progress as the heartbeat is separate work.
- Where a device has no watchdog or lease, the project records the gap.

### R3. Protection by scope. Decided

Four kinds, each credited only against the failures it survives:

- **Independent protection** survives every failure of anolis and of the
  device's firmware.
- **Device protection** within one device that must hold in every mode, and
  when the runtime is down, belongs in that device. When the device lacks it,
  the project records the gap. A provider does not emulate it: a provider stops
  with a host crash, a power loss or its own crash. A best-effort mitigation of
  the gap is the project's, as runtime supervision (R8).
- **Supervisory mitigation** is software that reduces risk without surviving
  those failures: a will, a provider's machine fallbacks (its exit stops, its
  outputs on a device's recovery), runtime supervision. A will is an unrated
  controller-loss response (controller-loss, What it does not solve). Machine
  fallbacks run as today in legacy and observe, and are superseded in the
  enforce regime once each one's replacement exists (controller-loss,
  Providers). A provider's device invariants stay.
- **Presentation**, such as a check in the operator panel, is not credited at
  all.

This amends derived-signals O0, which puts protection in "firmware, or failing
that its provider".

### R4. Interlocks across devices are declared by the project and enforced by the runtime. Decided

- An interlock that spans devices is policy, so the project declares it. No
  single device or provider sees every signal it needs (condition 4), and ADPP
  already makes anolis the sole authority for them (`semantics.md` §1.2).
- The runtime is to enforce it in every mode, MANUAL included, and on a machine
  without automation, and reports its reason as a signal. A check in a tree
  holds only in AUTO.
- A runtime interlock is a software permissive, supervisory mitigation in R3's
  terms. It does not replace a hardware interlock or the emergency stop
  ([safety.md](../safety.md)).

This RFC decides only where interlocks belong, not how they execute. That is a
new kernel feature and gets its own RFC.

### R5. What a layer does on its own is reported upward in-band. Decided

As a signal, a health key or an event, not only a log line, wherever a path to
report it exists. Where none does, as for a controller-loss episode after EOF
(controller-loss, What it does not solve), the layer logs it. This RFC asks
for no journal that outlives the process.

- **Providers:** what they did themselves, such as a restoration, a re-arm, a
  device invariant run, or a controller-loss episode (its report).
- **Devices:** what the device exposes, such as a trip, a reset or a rewritten
  setpoint, reported by its provider.
- **Runtime:** tick lateness, interlock refusals, latches and FAULT causes.

The same holds for a change to the meaning of a value another layer owns. A
provider that changes a value it was given reports the change; ADPP has it
refuse an out-of-range value rather than clamp it (`semantics.md` §8.3). A
device's own rewrite, such as firmware clamping a setpoint, is reported where
the device exposes it, so that the next poll shows the value in force rather
than the value asked for. A documented conversion, quantisation or protocol
translation is not a rewrite. A successful call means the request was
accepted, not that its physical effect happened.

### R6. Restoring after a device reboot has one owner per kind of state. Decided

- **Initial safe outputs:** the provider, at process start, and when a device
  first connects later, as a device invariant (controller-loss, Providers).
  These stay for good: they are the
  [Safe Initialization Contract](../providers.md#safe-initialization-contract),
  including its documented opt-out (anolis-provider-bread's
  `provider.outputs_on_startup: leave`, which also turns off its recovery
  outputs below; a project using it records that gap).
- **Safe outputs after start:** the runtime, for a loss it sees. When a
  latched device answers again, the device-loss latch re-runs its safe-state
  calls (kernel K7). Those calls being tried is not proof the outputs were safe
  during the loss or are safe now; K7 keeps automation off the device until an
  operator re-enters AUTO. A reboot between two polls is not a loss the runtime
  sees, and until the runtime detects reboots, the provider's own recovery
  outputs stay. They are a machine fallback (R3), and a provider drops one only
  once its replacement exists (controller-loss, Providers).
- **Configuration:** the provider may restore device-local configuration that
  its documented invariants need, and reports that it did (R5). A restoration
  that can enable, resume or change actuation is classified by that physical
  effect, not by being called configuration; an output enable or an operating
  mode is actuation. Whether a read that replays a setting may do so during a
  stop or an episode is classified per provider (controller-loss, Open: reads
  that are not passive).
- **Actuating setpoints:** never replayed without an operator. A reboot the
  runtime detects enters FAULT (controller-loss, Providers). On a machine
  without automation it engages the software-stop latch instead, as
  controller-loss does for an episode (its position 10). Recovery is the
  ordinary path from FAULT to MANUAL, or clearing the software stop
  ([safety.md](../safety.md)). A device that answers again has not
  necessarily rebooted, and cleared configuration suggests a reboot without
  proving one: a boot counter or generation number is the evidence to prefer,
  and evidence that is ambiguous is handled as such, not as no reboot.

### R7. Fitted models belong to analysis; live corrections run in the runtime. Decided

- **Provider (or device):** a calibration the device performs itself, exposed
  as a capability; transforms its documented contract requires, such as counts
  to volts; procedures the device defines, such as setting a required
  compensation for a calibration and putting the previous one back; and
  workarounds for documented device defects.
- **Analysis:** every model fitted to a device outside it, such as an offset,
  a calibration curve or an actuator characterisation, with its data and its
  versions. A provider holding its own copy would apply a value no record
  shows (condition 4).
- **Project:** which model a running machine uses, and any filtering of a
  reading outside the device, such as removing a glitch, unless it works
  around a documented device defect, which is the provider's.
- **Runtime:** applying the project's chosen model or filter live, never a
  provider. For a person, telemetry, HTTP or the tree to read, it is a derived
  signal, which the first version of derived signals allows; its constants
  are settings in the graph file (derived-signals O4). For a loop, the tree
  computes it for its own use, which O0 allows, until derived signals that
  feed an actuator are accepted. A model the device itself executes, such as
  a feedforward, reaches it as project parameters the runtime sends in a
  call.

This amends derived-signals O0, which puts "a correction to one device's own
reading that every consumer wants, such as a calibration offset or a glitch at
the source" in that device's provider.

### R8. Supervisors and control authority. Decided

- A check goes where its responsibility and the failures it must survive put
  it, not where the device count does. A device's own over-temperature cutoff
  belongs in the device or in independent protection; a device's protocol
  consistency check in its provider; a project's process check, on one signal
  or many, is runtime supervision, with a health key. The heater guard script
  is project supervision run outside the runtime, ending in its e-stop, until
  the RFC for acting on a derived trip lands (derived-signals O6).
- A check that watches the host or the data path is runtime supervision, with
  a health key, and is never credited against a failure of the runtime itself.
  That failure is the heartbeat's (R2) and the device's: when the runtime is
  down, the heater guard's e-stop cannot reach it, and the heater board's
  command watchdog turns the heater off.
- While anolis has control of a machine, nothing but the runtime and its
  providers commands its devices: no script, scheduled job or second tool
  talks to a provider or a device directly. A client acting through the
  runtime's API is the runtime commanding ([providers.md](../providers.md):
  external layers go through runtime APIs). A commissioning tool, a
  conformance test or a firmware tool that has the hardware to itself is
  outside this.
- Every command the runtime sends passes the kernel's admission (kernel K2).
- A provider commands a device with the calls it was given; its startup safe
  outputs (R6); the device invariants it lists; its link upkeep, such as
  re-arming a device watchdog; its machine fallbacks, until
  the enforce regime has their replacement (R3, R6); and in the enforce
  regime, its will and stop plans.

## Guarantees: kinds now, numbers later

What a layer promises is one of three kinds: architectural (holds by design,
such as K2), conditional (holds under stated conditions), or best effort. A
measurement is evidence about what the system did under its conditions, not a
fourth kind of guarantee. The measurements this RFC needs:

- per-function call latency, split where practical into tick scheduling,
  admission and queue wait, transport, provider and bus I/O, the device's
  response and the read after the call;
- tick lateness;
- the pulse-end error a project actually sees.

Each is reported with typical, tail and largest values, sample counts and the
conditions, normal and faulted. Device timing is the device's to document. The
runtime reports tick lateness; the other two are not measured on a device today:
`tests/benchmark/controller_benchmark.cpp` reports p50, p99 and the largest
value for the controller's own work per call, without I/O, and controller-loss
stage 1 (#987) is to measure detection times.

## Amendments

- **derived-signals O0**, the bullets on protection and on a correction to one
  device's reading: replaced by a pointer to R3 and R7. Its sentence "The
  layer is not a safety function" stays.
- **derived-signals, "Computing in a device's own provider or firmware is not
  rejected. O0 says what belongs there."**: it names what R7 rejects, applying
  a fitted model or a filter in a provider other than a workaround for a
  documented device defect, and points to this RFC.
- **derived-signals, the "Thermocouple bias" row of O0's table and "O0's
  boundary rule stands beside this"** under O6: a note that R7 has since
  placed a fitted offset, and R3 for the boundary rule.
- **`core/automation/README.md`**, the summary line "BT is NOT for hard
  real-time control": gains a pointer to R1.
- **[automation.md](../automation.md)**, the pulse window nodes: a pointer to
  R1 for the error a project states.
- **[safety.md](../safety.md)**, "software controls do not replace interlocks":
  a pointer to R3, and a note that R4's interlocks are not implemented.
- **[providers.md](../providers.md), [safety.md](../safety.md) and
  [concept.md](../concept.md)** each point to this RFC for what goes where.
  The RFC is the rule's home; there is no separate page.
- **[docs/index.md](../index.md)** lists this RFC with its status.
- **controller-loss's status line ("not implemented"), its docs/index.md entry
  ("Nothing implemented") and its "What runs today" cell for a hung tick ("no
  SDK has a silence timer")**: stage 1's provider side has shipped in the C++
  SDK and the sim provider.

## Work this implies

To be filed as sub-issues of #1090:

- **anolis:**
  - a tick lateness metric (R1; done, #1106);
  - an RFC for enforcing interlocks (R4), covering a check when a call is
    admitted, a permissive that goes false while an output runs, and a trip;
    stale and unknown inputs; concurrent calls and ordering across providers;
    wills and stop plans; and a machine without automation;
  - reboot detection (R6): controller-loss decides that it enters FAULT, but
    no stage of it owns the work; R6 adds the software-stop latch for a
    machine without automation, and the handling of ambiguous evidence;
  - feeding a device lease from the heartbeat's progress (R2);
  - SDK conventions for reporting a provider's own actions (R5) and for
    surfacing reboot evidence (R6).
- **anolishq.github.io:** the concepts page says the runtime is mechanism and
  the project is policy.
- **anolis-projects:** declare cross-device interlocks once R4 is implemented;
  state the pulse error a project tolerates and its longest-duration bound
  until its device offers a timed command (R1); record each actuating device's
  protection gaps (R2, R3).

Sorting each provider's own actuation into device invariants and machine
fallbacks is already #991.

Device features a project would like (a timed command, a boot counter, a trip
flag in state) are requests to that device's maintainers, stated as the need
and the evidence. Nothing in anolis waits on them.

## Open

- **Control-path execution budgets.** Whether operations on the control path
  need explicit budgets, how operations are classified (a periodic actuator
  call differs from a multi-second calibration procedure), and what happens
  when a budget is exceeded. Moving long work off the tick raises its own
  questions of ordering, cancellation, admission and late actuation. Settled by
  project timing requirements, the latency measurements above under normal and
  faulted conditions, and an assessment of what budgets would do to
  scheduling and authority.
