# RFC: a kernel for the runtime

**Status:** accepted. Tracked under anolishq/anolis#1009, in the steps below;
steps 0 to 5 are done. Measured at anolis `5649cba`, before any. Each item is
**Decided** (a choice I have made), **Proposed** (with its evidence; the steps
test it) or **Open** (with what would settle it). The sizes and loops of `core/`,
the files that name protobuf types, the tests that pass without protobuf and the
state counts come from [tools/kernel](../../tools/kernel/README.md), and the
allocations from `tests/benchmark`. The other figures were counted by hand.

## The problem

The runtime's logic is well tested, and its structure has not kept up.

| Measured at `5649cba` | |
| --- | --- |
| `core/` | 87 files, 23,789 lines |
| Folders in one include loop | 9 of 13, holding 21,585 lines (91%) |
| Includes that close the loop | 9 |
| Files naming generated protobuf types | 21 |
| Checks that can refuse a call inside the router | 8, seven of them run twice, in two different orders |
| Flags that say who is calling | 5, in 6 reachable combinations |
| Places where permission depends on which thread is running | 2 |
| Memory allocations for one call, with 1 device / 64 devices | 190 / 631 |

This has already cost correctness. #762 and #1004 are the same defect in two
places: a call was checked, waited, and was sent after its permission had gone.
Each fix added a check after one more lock. The accepted
[controller-loss RFC](controller-loss.md)
would add three more conditions to the same code.

The separation is closer than these numbers suggest. With a short plain
header in place of the generated protobuf one, the registry, state cache, call
router, safe state, stop chain, latches and mode manager compile unedited, and
403 of their unit tests pass. Protobuf is used there only as a data type.

## What the kernel is

> The anolis kernel decides whether a command may reach a device, sends it, and
> knows what each device last said. Every exchange with a provider takes that
> provider's turn, and permission is judged once the turn has come, immediately
> before the command is sent. A stop withdraws permission before it commands
> anything, and only a deliberate act restores it. The kernel starts no thread,
> opens no file, parses no format and knows no transport.

It guarantees, on any host that drives it as D6 requires:

| | |
| --- | --- |
| K1 | The kernel starts an exchange with a provider only when it holds that provider's turn, and a provider has one turn, whichever session is serving it. |
| K2 | A command is sent only if, after its last wait, its caller still has permission and the provider's inventory is the one it was checked against. |
| K3 | Once permission is withdrawn, no command that needed it is admitted. One already admitted is not recalled; the stop's own commands to that provider follow it. Permission is not restored while the stop's commands are still going out. Restoring it after a stop admits nothing that was asked for before and still waits: such a command, change toward actuation or clear does not act, and what makes outputs safe does (#1196). |
| K4 | While the stop latch holds, only these are sent: the calls of a stop, pressed or observed, or of the startup safe state, re-asserts, reads, and the FAULT hook calls that stop makes itself. Only a clear releases the latch. It survives a restart if it could be saved; if not, that is logged. |
| K5 | A FAULT request ends in FAULT, and no transition toward actuation overtakes it. |
| K6 | AUTO is entered only unlatched, and only when the inventory has a declared way out (AUTO is then *covered*). If an inventory without one is published during AUTO, the kernel requests FAULT. |
| K7 | A device that its provider reports lost is not driven by automation until it answers, its safe-state calls have been tried again and an operator re-enters AUTO. As [safety.md](../safety.md) says, losing the provider itself is not a device loss, but a device that a restarted provider no longer lists is (#801). |
| K8 | Missing, stale or not-OK never reads as clear. A reading delivered again does not become younger. A command that was sent is never reported as not sent. |

Except for the wait in K7, which is new (D9), these are today's intended
behaviour. K2, K3 and K4 needed the fix for #1004. The code does not yet keep
the rest: K1 needs step 6, K2 also needs step 7 for the inventory, K7 needs step
8, and K8 needs step 13 (#793, #796).

It does not know about processes, pipes, protobuf, JSON, YAML, HTTP, files,
signals, behaviour trees, parameters, telemetry, runs or restart policy.

## Decisions

### D1. The kernel includes modes, hooks and the stop. Decided

The strongest objection is that these are policy, and a kernel should hold only
the turn-taking, admission and observations. I keep them because each one either
withdraws permission or acts after it has been withdrawn. Outside, the stop
would need a privileged call that any client could make.

### D2. What a host supplies. Proposed

```cpp
class ProviderSession {          // called only by the thread that holds the turn
  virtual bool available() const noexcept = 0;
  virtual Result<std::vector<Sample>> read(const DeviceId&, std::span<const std::string> signals, TimePoint deadline) = 0;
  virtual Result<Values> call(const DeviceId&, const FunctionSpec&, const Values& args, TimePoint deadline) = 0;
  virtual Result<ProviderReport> health(TimePoint deadline) = 0;
};
class StopStore {                // the stop survives a restart
  virtual StoredStop load() noexcept = 0;             // unreadable means held
  virtual Status save(const StopRecord&) noexcept = 0;
  virtual Status erase() noexcept = 0;
};
class EventSink {                // must not block or call back
  virtual void publish(const Event&) noexcept = 0;    // every read, not only changes
};
```

The host keeps only the changes for its event stream and telemetry, as now.

It also supplies one log function and a flag that says the host is shutting
down, and it drives the kernel as D6 describes.

Four methods replace the fifteen of `IProviderHandle`. Starting a provider and
discovering its devices happen before the kernel is given the session. Each
result carries its own error, so the shared "last error" that caused #950 goes.

Controller-loss needs a session that can also carry its will, heartbeat, stop,
resume and release messages. That is a second, optional interface, defined by
its stages (#986 to #989); a session without it behaves as today.

There is no clock interface. The kernel uses the steady clock, and its decision
functions take the time as an argument, which is what a test needs.

A hardware provider on a desktop host stays a separate process. The same
interface admits a provider in the runtime's own process, which the
[derived-signals RFC](derived-signals.md) needs (its P6, #840).

**Storage.** The kernel says what must survive a restart and how much it
matters, never where it is kept. There are three kinds:

- **Safety state**, the stop latch, through `StopStore`. Its `load` tells "no
  stop recorded" from "the store is not there", and the kernel treats the
  second as held, as it treats an unreadable record.
- **Records**, the run journal, which the host keeps.
- **Streams**, every reading, which the kernel hands to `EventSink`; the host
  decides what to keep, forward or drop.

Where each lives is the host's choice: an SD card, an SSD, another machine, or a
microcontroller's flash for the latch with everything else sent away. A
configured location that is missing is reported and never replaced silently by
another one.

### D3. One value type. Proposed

`events::TypedValue` already has the right six alternatives and becomes the one
`Value`. A parameter is a `Value` restricted to four of them. Protobuf is
converted once, beside `ProviderHandle`. `Unspecified` quality stays distinct
from `Unknown`, because the stop chain depends on it (#526).

A protobuf value can declare one type and hold another. The held value wins,
because that is what the router and the stop chain already use, so no decision
changes. JSON and events use the declared type today and would change for a
provider that breaks the provider protocol (ADPP) this way.

### D4. One authority, one decision. Proposed

All that can withdraw permission is one plain value: the mode, transitions in
progress, the stop latch, lost devices and whether AUTO is covered. One pure
function judges a command against it. It runs when a command arrives, for a
prompt refusal, and again when its turn has come, which decides.

Controller-loss adds three terms to the same value with #988: its own latch,
quarantine and the shutdown gate. From then on, publishing a provider does not
by itself let ordinary calls through to it.

Who is asking is also one value. Today's five flags encode six callers:
operator, tree, hook, hook on an entry to FAULT, such a hook admitted by the
stop, and safe state. I split the last into two, because controller-loss treats
them differently: the stop always gets through, while the others, the startup
safe state and a re-assert, pass quarantine but need the provider to have
authority. Until #988 the two are judged alike. A caller outside the kernel can
only be an operator or the tree; today a comment asks HTTP not to claim the
others.

A mode transition is a value passed to the hooks it runs. That replaces the
thread id compared in `safe_state.cpp` and the `thread_local` in
`mode_manager.cpp`.

The minimum interval between calls is not part of the pure function, because
passing it has to be recorded in the same step. It stays a separate check, after
the arguments are validated, as today.

**Refusal order.** Callers see which refusal comes first, as a message, as 409
against 400 or 404, and in whether a tree counts a failed call. On arrival the
order stays as it is: the mode is judged before the function is looked up, and
the rest after it. After a wait, today's order differs: the stop latch comes
first. The one function keeps the arrival order, so when several things change
during a wait, the caller can be given a different one of the true reasons. For
a tree call that means "automation has stopped" wins over the latch, and it is
not counted as a failure, which is what #762 intended. This is a named change
(D10).

### D5. The shipped authority is explored, every time. Proposed

The bounded TLA+ model in `tla/` says nothing about the C++. A small C++
prototype of D4, explored over the model's actions, showed two things:

- Under the model's rules it reached 1,113,765 and 1,187,868 states, the counts
  TLC reached for the model's two configurations, and every invariant held.
- The shipped code follows stricter rules than the model (#775). Under those it
  reached 2,246,082 and 2,299,170 states. The invariants hold if the one about a
  settled machine (no transition or tree call in progress) also waits for the
  stop to finish, which the model did not ask until step 9 gave it the code's
  rules (#1208).

Of nine rules I removed one at a time, seven broke an invariant and two did not.
Since step 9 the model has the code's rules, the stop mark (#1196) and a ladder
that turns the output off in any mode (#1195), and the
prototype and TLC both reach, with the stop's own request for FAULT (#1222) and
symmetry over the two ordinary callers, 13,318,879 and 13,505,847 states; of
thirteen rules removed one at a time, ten break an invariant.
The prototype covers calls of the tree and of the hook on leaving AUTO, one
provider, modes and the stop. It does not cover device loss, the stop chain or
the gap between the check and the send.

So the order is: bring the model up to the code's rules, then explore the
shipped authority in CI and compare it with TLC over the state they share.
Equal counts are strong evidence that the two agree, not a proof. Device loss
and a second provider are added as that code lands. The gap between check and
send is covered by tests, not by this.

### D6. Four locks, and the host brings the threads. Proposed

| Lock | Held for | Taken |
| --- | --- | --- |
| Stop, a turn too | the calls of one stop, from its save to its FAULT entry, in the order the stops came. A hold never waits for it: the calls of an observed stop take it later, on a thread of their own, and leave the rest to a press that comes meanwhile (#1197). That thread also calls the devices that a stop has set aside because they may not answer, after FAULT and one turn for each (#1221) | first |
| Latch | reading or changing the latch, its time, the count of stops and who has the stop turn; for a clear or a hold also queueing its erase or save (#910) | for a moment, before or inside the stop turn, and never while waiting for it. Never across an exchange or a mode transition, nor across a write to disk once the thread for the saves runs |
| Turn, one per provider id | one exchange, or a publish or withdraw | second |
| State | reading or changing the kernel's own state | last, and never across an exchange |

No thread waits for a turn, or saves the latch, while it holds the state lock.
No thread starts a stop, a mode transition or a re-assert while it holds a turn
(#427). A clear asks the stop chain as it arrives, then waits for earlier saves
and until no stop has calls left to make, and asks again. It is refused if a stop
came in between, and answers once its erase has finished (#910). That wait is
what keeps a clear from restoring permission halfway through a stop (K3). Devices that
were set aside and not begun are not waited for: while a clear waits none begins, and
the clear drops them as it releases the latch, under the same lock (#1221). Once a
hook's call may have reached a device, all of the plan's calls for it follow before that
turn ends, whoever waits and whatever is answered. A call
and the read that follows it are two turns, because controller-loss has to put a
stop between them.

The kernel starts no thread. The host runs five things:

- polling, one pass at a time per provider; today the state cache owns these
  threads;
- the stop-chain check, at least every 100 ms and apart from polling, so a stuck
  read cannot hide a stop;
- re-asserts that are due, apart from both, in place of today's worker thread.
  On the polling thread they could make the stop chain's own signal go stale,
  and that latches a false stop. At shutdown the host runs those still queued
  while the providers are up, as now; from #989, the shutdown gate decides which
  still go out;
- the latch's saves and erases, in order and apart from the stop-chain check, so
  a slow disk cannot hide a stop (#910). At shutdown the host finishes them;
- the calls of an observed stop, apart from the stop-chain check, so a provider
  that does not answer cannot hide the next change (#1197), and those to the devices
  that any stop has set aside (#1221). At shutdown the host drops those
  set aside and not yet begun, and finishes those of an observed stop to devices
  that it does not cut off, as far as their providers still run.

A host with one thread cannot keep them apart. For it, a polling pass can be run
one exchange at a time, with the stop-chain check between them. That adds up to
the longest single exchange, twice `timeout_ms`, to the time a stop takes to be
seen, and the host has to state the figure. During a stop the latch already
holds, so a hold found then waits until the stop has ended instead of waiting
for its own lock.

I rejected a thread per provider that owns all its exchanges. It would remove
more code, but it replaces concurrency that works just before controller-loss
builds on it, and #986 needed only the turn, to which it added priorities. I also
rejected a kernel of pure events and effects, which would turn the stop sequence
and the hooks into hand-written state machines.

### D7. The machine is an immutable snapshot. Proposed

Devices, the worked-out stop plan and the reasons AUTO would be refused are
computed when a provider's inventory is published, and shared until the next.
Publishing and withdrawing take the provider's turn. A call that waited through
one is refused as unavailable, because what it was checked against has gone; a
call waiting for another provider is not affected. Today such a call keeps the
old session and fails there.

Two cases need more than a refusal:

- **Calls that make outputs safe.** A call of a stop, a re-assert or a hook on an
  entry to FAULT is worked out from the inventory in force when its turn comes.
  If the provider was replaced meanwhile, it goes to the new one. A provider
  published after the stop has finished with it is not driven; the latch holds
  it, as today. Such a call is still judged when its turn comes, so once
  controller-loss is in, its latch refuses a hook or a re-assert to a
  replacement. A stop that an enforcing session has accepted as a plan belongs
  to that provider, and is not carried over to its replacement.
- **An inventory that leaves AUTO uncovered.** Publishing commits it, releases
  the turn and then requests FAULT, whose hooks need turns. From the commit, the
  tree is refused with "automation has stopped", so it cannot drive the new
  inventory in between and is not charged a failed call. That refusal needs the
  one admission of step 10; until then today's gap stays.

Today the called device's entry is copied for each call, the plan is recomputed
for each stop and status request, and the read after a call copies the polling
setup of every device, which is why a call costs more on a larger machine.

### D8. Ages count on a clock that does not step. Proposed

The first time a reading arrives, the age it already has is taken once from the
wall clock. From then on it is counted on the steady clock. A reading that
arrives again with the same stamp keeps its first arrival, so a provider that
repeats a cached value cannot make it look fresh after a clock step (#796), and
a reading stamped ahead goes stale on time (#793). Wall time is kept for
display. ADPP does not change.

The stamp and its first arrival are kept through failed reads, which clear the
values, and are dropped only when the provider is published again. A reading
without a stamp is always new, as today. What remains errs towards stale: a new
reading with the same stamp as the last one takes its age, and a first arrival
just after the clock stepped forward can look old once. One case errs the other
way: a first arrival just after a backward step takes too small an age, once.

### D9. AUTO waits for a returning device. Decided

When a lost device answers again, its safe state is re-asserted. Today an
operator can re-enter AUTO while those calls are still going out, and the tree's
calls then mix with them.

AUTO is refused, naming every such device, until their calls have finished. This
is judged when AUTO is requested and again when it commits, and the commit
releases only the devices that had come back and finished by then.

- A device lost again at the transport stops holding AUTO back: it stays
  latched, so the tree cannot drive it, and its re-assert still runs. A loss the
  device answered does not latch it and does not end its re-assert; it holds
  AUTO back until the re-assert finishes, and the re-arm then releases it.
- If a call fails, AUTO is not held back for good. The failure is logged, as
  now, and the operator may re-enter.
- A device that returns while AUTO is running does not end AUTO. The tree is
  refused on it until the operator leaves AUTO and enters it again.

### D10. Behaviour changes are named. Decided

A step that moves code says so and changes nothing a config, a client or a
provider can see. A step that changes behaviour says what changes, in its PR and
the changelog. The ones I know of:

| Change | Step |
| --- | --- |
| JSON and events show the held value when a provider's types disagree | 4 |
| A call reply with `operation_id` set, accepted and still running, is a failure that says the call was sent; it read as done (#1059) | 5 |
| Another call can come between a call and the read that follows it; polls already can | 6 |
| A call that waited through a provider's replacement is refused as unavailable, with its own message | 7 |
| A safe-state call that waited through a replacement drives the new provider; today it fails | 7 |
| AUTO is refused until a returning device's safe-state calls have finished, whether or not they succeeded | 8 |
| When several things change during a wait, which true reason a caller is given | 10 |
| The tree is refused from the moment an uncovered inventory is published | 10 |
| Status no longer waits while a stop's commands go out | 10 |
| Ages no longer follow clock steps or repeated deliveries, except as D8 says | 13 |

Step 7 found no change to when `device_availability` comes up across a
restart, which this table listed: the first poll after the new session is
published already reported a device available before the restart's checks
ended, and still does.

Issues #784, #739 and #748, which this table and steps 10 and 11 listed for
after steps 10 and 11, are done: #1209, #1211 and #1216 did them. So is #1077,
which step 11 waited for: #1083 and #1084 did it.

The time an exchange may take does not change: `ProviderHandle` still allows
`timeout_ms` for the write and again for the read, until a PR of its own changes
it openly. #986 left it as it is.

## Getting there

Every step is at least one PR that leaves `main` working. No long-lived branch.

| Step | Change | Evidence that behaviour held | Issues |
| --- | --- | --- | --- |
| 0 | Permission checked after the last wait | a failing test first | #1004 |
| 1 | Safety net: tests for the refusal orders; a scripted run that records `/v0` responses and each device's ADPP requests, without ids and times; ThreadSanitizer blocks merges, once its known flakes are fixed (#752); the benchmark kept in the repo | they pass on today's code, and the recording repeats | #766, #98 |
| 2 | Delete functions with no caller outside the tests, listed in the PR | all suites | |
| 3 | Move policy types out of `runtime/config.hpp`, push the shutdown flag in, remove the nine includes; CI refuses a new loop | moves only | |
| 4 | One value type, then native device and status types, as two PRs; protobuf only at the provider | recordings identical | gives #524 and #500 one place |
| 5 | `ProviderSession`; `ProviderHandle` keeps its own lock until step 6 | provider tests ported; recordings identical | |
| 6 | One turn per provider in place of the router's lock and the session's | #1004's test, contention tests, ThreadSanitizer, the longest gap between reads of a device | enables #986, then #987; #840 |
| 7 | Machine snapshot; publish and withdraw | its plan equals today's for every safe-state test; calls waiting across a replacement | enables #844 |
| 8 | One loss record per device, and re-asserts run by the host in place of the worker thread, after a model of both | the model; compared with today's classes over random sequences, across threads; a failing test first for AUTO requested, and committed, during a re-assert | #794 first |
| 9 | Authority and transitions as values, behind today's `ModeManager`; the model takes the code's rules; exploration in CI | D5; mode tests unchanged | #772 |
| 10 | One admission; the stop, hooks and latches use it | dispatch and stop tests; recordings | enables #988 |
| 11 | `StopStore`; a store that is not there is held | latch tests unchanged, with #1077's | |
| 12 | Polling threads move to the host; `EventSink` is given every read | suites; the longest gap between reads of a device; the event stream unchanged | #840 |
| 13 | Steady ages | tests that step the clock, repeat deliveries and fail reads between them | #793, #796 |
| 14 | `anolis_kernel` as its own library | built alone in CI, without vcpkg | |
| 15 | A second host in the tests, with a provider in process | it runs a stop, a loss and a recovery | |
| 16 | The kernel and that host on an ESP32 | it runs; size and heap recorded | |

Step 10 carries the most risk, and step 6 the next.

**Controller-loss.** Its protocol, SDK and simulator work does not touch this
and can start now. #986 starts after step 6 and #987 follows it; their
measurements are needed for #988, which starts after step 10. Since #986 an
exchange ends for K1 when its reply comes or its time is up: after a timeout with
the framing intact, a provider may still be working on a call when the next one
is sent, and its late reply is discarded.

**Derived signals.** #840 needs one turn per provider (step 6) and each read
handed over as it returns (step 12, which can come earlier if #840 is ready).

**Other RFCs.** I know of no accepted decision that has to change. Three pieces
of wording do: controller-loss where it names the call router's lock and the
re-assert worker (the second changed with step 8), and derived-signals P6 where it
names `IProviderHandle`.
[architecture.md](../architecture.md) says providers are isolated processes, and has to say
"hardware providers on a desktop host".

**Releases. Decided.** The fixes that do not touch this code ship first, as
0.19.0. 1.0.0 is the release with the extracted kernel, stage 3 of
controller-loss (#989) and the HTTP API frozen as `/v1`. Steps 1 to 15 are what
1.0.0 needs from this RFC; step 16 is not a condition for it. The steps that
change `core/` start after 0.19.0, or on files its work does not touch.

## Keeping it

- The library builds alone in CI, with only its own headers.
- CI fails if it refers to threads being started, files, sockets, processes,
  the wall clock outside one function, protobuf or JSON.
- Code outside includes only its public headers.
- The second host runs on every PR, under ThreadSanitizer as well.
- The authority is explored on every PR that touches it.

## How I will know it worked

The baseline is the code with #1004 fixed, measured again on an idle machine.

| Claim | Evidence, before and after |
| --- | --- |
| Separate | Folders in a loop: 9, then 0. The kernel builds alone. |
| Smaller | Lines in the kernel, and in `core/` as a whole, since code moved to the host is not code removed. The files that form the kernel are about 6,600 lines today; about 3,500 is an estimate. |
| Same behaviour | All suites, and the recordings from step 1 |
| More robust | Past defects (#762, #763, #775, #1004) put back into both versions: which checks catch them? |
| Cheaper | Allocations per call do not grow with the number of devices; latency with polls and calls competing |
| Portable | The same source runs on Linux, Windows, a test host and an ESP32 |
| Checked | Exploration of the shipped authority agrees with the model |

For a paper this also needs related work (reference monitors and checks that go
stale before use, runtime assurance architectures such as Simplex, and
explicit-state checking of real implementations), and it has to say plainly that
it is one system, by one author, measured mostly against one simulator.

## Open

| | Question | What settles it |
| --- | --- | --- |
| O1 | Can one state lock hold up admission while events go out? | Admission latency at the 99.9th percentile with 32 event clients and every read published |
| O2 | Does it fit an ESP32? Nothing has been compiled for one. `std::format`, heap use and timed locks are the risks. | A compile of the parts that already build without protobuf, as early as step 3; then step 16 |
| O3 | Does the kernel refuse AUTO when the host stops running the stop-chain check? | A decision before step 15. It is new behaviour, and it protects a second host. |
| O4 | What does linking a provider into one firmware image mean for licensing? The plan so far has been that separate processes keep the AGPL from reaching providers. | A decision before such an image is distributed. It does not affect steps 1 to 15. |
| O5 | Is a controller on a microcontroller a supported product, or only a test of the boundary? | A decision after step 16. I assume only a test. |
