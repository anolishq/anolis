# Mode dispatch model

**Status: non-normative.** `ModeDispatch.tla` is a bounded model of a design. The
code and `docs/safety.md` are authoritative. If the model and either of them
disagree, that is a defect to triage in one of the three. Promotion conditions and
the 90-day review are tracked in anolishq/anolis#772.

A passing check says nothing about the C++. Describe this as a bounded model of a
design, never as more than that: `check.py` fails on stronger wording in tracked
Markdown.

## What it covers

How these interleave, for two ordinary `set_mode` callers, the tree's FAULT and
the software stop's own request for FAULT:

- `ModeManager`'s request, before-callback, commit and after-callback phases
- the behaviour tree's tick and a node waiting for its provider's turn
- a leave-AUTO hook declared before or after the commit
- the software-stop latch and its ladder, and a restart that leaves AUTO uncovered

Each guard under test is a named operator. A file in `regressions/` replaces one
with the behaviour of a past or suspected bug.

Since kernel step 9 (#1208) its rules are the code's, which are stricter than the
ones it had: a FAULT request marks every transition in progress, and a transition
toward actuation that it overtook does not commit; the stop latch refuses a hook's
call as it refuses any actuating one; and "settled" also waits for the stop's
ladder, since a hook the latch refuses leaves the output to it.

It also has the stop mark (#1196, #1200): the tree takes one as its tick starts, an
ordinary caller as its request begins, and a tree call or a move toward actuation
whose mark is stale (a stop has engaged, or been cleared, since) is refused.
`NothingFromBeforeAStopActs` is K3's last sentence for the tree's calls and the
ordinary moves toward actuation: nothing asked for before a stop acts after its
clear. Like D9's properties in `DeviceLoss.tla`, it holds by how the rule is
written; `regressions/issue-1196-stale-mark-ignored.cfg` shows what dropping the
rule lets through. A stop does not engage while the latch holds here, so one bit
per asker, set by a stop and by a clear while it holds a mark, is `is_stale`'s
answer; a mark is dropped once its asker has committed, been refused or ended. Not
modelled: a second stop while the latch holds, which the code counts too, so it
makes a mark taken while latched stale; a clear's own mark; and an operator's call
and its mark.

The stop's ladder turns the output off in any mode: a declared safe state's calls
do, and the stop makes the calls of every hook that matches `to: FAULT` itself,
whatever their `from` (#1195, #1205, #1211).
`regressions/issue-1195-ladder-hooks-on-entry.cfg` has the ladder of before, which
with a safe state that drives nothing turned it off only from AUTO: a stop that
refuses the hook of a change out of AUTO, the tree's FAULT or an ordinary one,
leaves the output on once that change has committed. A
hook's call on a change to FAULT passes the IDLE gate (#1207). The model's hook
leaves AUTO, and IDLE waits for a FAULT's after-hooks from AUTO, so the gate never
meets one: `unreached/fault-hooks-meet-idle-gate.cfg` drops the rule and passes,
and so does `regressions/issue-776-fault-after-hook.cfg`, a fix for #776 that held
IDLE back only for MANUAL's after-hooks, which now has FAULT's pass the gate.

The stop requests FAULT itself (#1222). A pressed stop does so after its calls, so
the mode can still read AUTO once its ladder has run, and only the latch keeps the
tree's calls out; an observed one enters FAULT as it latches here (#1197). In the
code its worker can make its calls before that entry or while it runs; a variant
with the stop's FAULT anywhere between its latch and its clear passes too, at
16,088,031 and 16,211,187 states. Its `set_mode(FAULT)` is one step here: counted,
marking every transition in progress, then committed, or a no-op in FAULT. Its
hooks make no calls, since the runtime's hook callbacks return at once for a FAULT
the stop enters, whose calls it makes itself; and a clear waits for a press's. The
tree's FAULT, finding FAULT committed at its own commit, returns without its
after-callbacks, as the code does. `regressions/issue-1222-stop-fault-not-counted.cfg`
has a stop request that marks nothing, and a recovery in flight commits after it;
`witnesses/fault-finds-fault.cfg` and `witnesses/fault-before-ladder.cfg` show that
both paths are reached. With an observed stop, the old ladder of
`regressions/issue-1195-ladder-hooks-on-entry.cfg` fails sooner: the stop enters
FAULT, and the ladder, finding FAULT, turns nothing off. Five steps in, that
state breaks `SafeWhenSettledOutsideAuto` and `SafeWhileStopHolds`, and TLC names
the first. `tools/kernel/explore`, searching in another order, first reaches a
state with the tree mid-tick, not settled, which breaks only `SafeWhileStopHolds`.

With these rules it reaches 13,318,879 and 13,505,847 states. The two ordinary
callers are alike, so the passing configurations ask for `SYMMETRY` over them, and
TLC keeps one state of each pair that differs only by which is which; without it,
the hook before the commit gives 26,511,974. These are the
counts `tools/kernel/explore` reaches for its prototype of the kernel's authority
under the same rules and the same symmetry (kernel RFC D5): equal counts are strong
evidence that the two agree, not a proof.

The code paths it stands for are `core/control/mode_manager.cpp`,
`core/control/call_router.cpp` (from the wait for the provider's turn onwards),
`core/control/safe_state.cpp` (the stop's press, hold and clear),
`core/automation/bt_runtime.cpp` (the tick loop) and
`core/runtime/actuation_gate.cpp`.

## What it does not cover

Device loss and the device-loss latch (see [Device loss model](#device-loss-model)),
provider supervision, ADPP, timing, argument validation, and failure counting. A provider is an environment that answers, and
one output on one provider stands for the machine.

Hooks are abstracted hard. A leave-AUTO hook makes the output safe unless the
`IDLE` gate refuses its call (#776), which since #1207 it does only for an ordinary
transition's hook. An after-hook meets that gate if `IDLE`
commits before it runs; a before-hook only after another exit from AUTO has run
its own hooks. A leave-AUTO hook is assumed to cover every exit from AUTO. A
hook on entering AUTO does not actuate, and no refusal of a hook's call other than
the latch's is modelled, `allowed_modes` included. So the refusal of an entry hook once a FAULT
is requested (#775) is covered by unit tests, not here: letting entry hooks
actuate `output`, which stands for the tree's command, makes a transition
refused after its entry hook ran break `SafeWhenSettledOutsideAuto` for reasons
that have nothing to do with FAULT. Modelling it needs a separate output for
hook-driven state and an invariant about FAULT. A stop chain hold that sends
nothing, a plan that drives no output and no hook that covers it, and a latch
restored at startup are not modelled.

A FAULT request made while already in FAULT returns at once, as `set_mode` does.
Every FAULT request, in any mode, still marks the transitions it overlaps, and
stops one toward actuation, such as a recovery from FAULT (#774). A lost FAULT is judged by a history of FAULT requests that the
recovery's guard does not read. The guard's mark covers more than that history:
every transition in progress is marked, while the history counts only FAULT
requests that overlap a recovery. The two #774 regressions show what dropping or
narrowing the guard loses.

Some rules of the code reach no invariant here alone: each file in `unreached/` is
a passing configuration that drops one, and must still pass, so a change that makes
one matter is seen. The pending-FAULT guard at the commit (#763) and a FAULT
request marking every transition, not only recoveries, cover for each other in
what the invariants see: either stops a transition toward actuation from committing
while a FAULT is pending. The mark does more (it stops such a transition after the
FAULT has committed too) and the guard does more (it stops any ordinary commit while
a FAULT is pending), and no invariant sees either difference. So
`regressions/issue-763-ordinary-during-fault.cfg`, which drops the guard, now
passes, and `check.py` lists it with the others; `tools/kernel/explore` finds the
same of `fault_blocks_commit`. `regressions/issue-763-without-the-mark.cfg` drops
both and fails, with the hook before the commit: AUTO commits while a FAULT is
pending, the tree drives, and FAULT commits after the leave-AUTO hook was chosen
for MANUAL. Refusing only a move toward actuation as overtaken, and the latch
refusing a hook's call, refuse more and change no output. The stop's
`set_mode(FAULT)` has no before-callbacks of its own here, so nothing is requested
or committed while they run. An observed stop enters FAULT as it latches here.
`SafeStateController::hold` enters it after releasing its lock and holds no turn for
it, so the controller alone would let a clear land first, and FAULT would then
follow the clear with hooks that make no calls: a variant that allows it fails
`SafeWhenSettledOutsideAuto`, the tree driving after the clear and FAULT committing
over it. In the runtime no clear lands there: the clear guard refuses while the
stop chain is in force or unknown, every `hold()` follows such a status, and only
the main thread changes it. At startup that is before the HTTP server, the one way
to ask for a clear, opens; after that it is the main loop, which is inside `hold()`
until its FAULT entry returns. A restart that faults a machine in AUTO and a transition vetoed by
a callback are not modelled. There is no liveness property: `FaultAlwaysCommits`
only says a FAULT request is not refused at its commit and not overtaken by a
recovery.

## Device loss model

`DeviceLoss.tla` (#794) is a second bounded model, of how one device's loss is
noticed, latched and its safe state re-asserted:

- the state cache's reads deciding reachability edges: the first failure since the
  device was last back, again if the outage worsens to a transport failure (#764),
  a return, and a provider that did not answer, which is not a device loss (#301)
- the delivery of those edges to the device-loss latch, in the order they were
  decided or in any order, as a poll thread and a post-call read can (#403)
- the latch: engaging on a transport loss, stale edges, and a re-arm that releases
  only a device whose newest edge is not a transport loss (#765); without
  automation, a return releases instead (#565)
- the re-assert worker, one at a time, a device already waiting not queued twice
- a restart that drops the device, sending a transport loss if it was not answering
  (#801), and lists it again with what the cache kept of it (#424)
- the tree's call, which the router refuses for a latched device (#285)
- an operator's MANUAL -> AUTO in three steps, with anything between them: the
  request and the commit, each refused while the device's re-assert is due or
  running unless it has been lost at the transport again, and the re-arm after
  the commit, which releases no device whose re-assert is due or running (kernel
  RFC, D9); then leaving AUTO, to enter it again

The code paths it stands for are `core/state/state_cache.cpp` (`poll_device`,
`update_device_state`, `rebuild_poll_configs`), `core/state/device_loss_book.cpp`,
which keeps the latch and the due re-asserts, `state::run_reasserts`, which runs
them, and the AUTO gate and the re-arm in `core/runtime/runtime.cpp`.

Delivery order is a constant. Since #1165 the cache tells the book each read under
its own lock, so the code delivers in the order the edges were decided: the
in-order configurations are the code. The out-of-order ones are the delivery the
runtime had before, with the latch's stale-edge rules, and stay as its record. With
edges delivered in the order they were decided every property holds. Delivered in
any order, `ReassertAfterReturn` fails: a device
that comes back, then reports a loss it answered while an earlier transport loss
is still in flight, gets no re-assert, and a re-arm then releases it (#1164). With
automation on, a re-arm in such a race also breaks `ReassertAfterLastReturn`. The
out-of-order configurations check the other properties, and
`regressions/device-loss-issue-1164.cfg` pins the gap. The latch's stale-edge
rules run only out of order, so `ReassertAfterLastReturn` without automation is
what checks them.

The tree's call is one step, so `NoTreeCallToLatched` pins only that the router's
refusal is in place; the gap between its check and its send is covered by tests,
as in `ModeDispatch.tla`. In the same way `NoAutoWhileReassertDue` and
`NoReleaseWhileReassertDue` hold by how the gate and the re-arm are written; their
regressions find the interleavings, a device coming back between the commit and the
re-arm among them. `LatchedWhileReassertDue` states the rule over the state: with
automation, a device whose re-assert is due or running is latched.
Without automation there is no AUTO to enter, and those steps change nothing.
`regressions/device-loss-d9-*.cfg` are the rules before D9, and fail.

It does not cover: more than one device; the re-assert's own calls, which are
assumed to run; the runtime shutting down, which suppresses loss edges (#350); the
expected-loss log (#483); and the events the cache emits. Reads are bounded by
`MaxReads`, and a restart drops the device at most once.

## Run it

```sh
just test-tla
```

This needs Java 11 or later. `check.py` fetches the `tla2tools.jar` pinned in
`.ci/dependency-pins.yml` into `.tla-tools/`, checks its hash, and fails on any
mismatch.

## Rules

- `CONSTRAINT`, `ACTION_CONSTRAINT` and `CHECK_DEADLOCK` are not allowed.
- `regressions/`, `witnesses/` and `unreached/` are append-only. CI fails if an
  existing file changes. Add a new one instead, and say why in the PR.
- A configuration listed under `UNREACHED` in `check.py` is a passing configuration
  of its time with exactly one substitution, `CONSTANT X <- Y`. `check.py` checks
  that substitution against today's passing configuration, so an invariant added
  since is checked too. Moving an expectation from `MUST_FAIL` to `UNREACHED`
  changes no file, so the PR must say so and why.
- A new invariant needs a regression that makes it fail. The invariant set is pinned
  in `check.py`.
- `check.py` requires the exact content of every passing configuration. Invariant
  and guard text in `ModeDispatch.tla` and `DeviceLoss.tla` is not frozen, so a
  reviewer has to read any change to either file.
- State counts are pinned in `check.py`. If one changes, say why in the PR.
- Every action must be taken at least once. An action that never fires is a dead
  part of the model.
- A counterexample that applies to the code becomes a deterministic component test,
  in the same PR as the fix. See `tests/unit/mode_dispatch_test.cpp`.
- Provider models and other repositories' models are not imported here.
