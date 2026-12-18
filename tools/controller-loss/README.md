# Controller-loss model

Evidence for [the controller-loss RFC](../../docs/rfcs/controller-loss.md),
revision 3.

**Status: non-normative.** `ControllerLoss.tla` is a bounded model of a proposed
design, not of any code: nothing in it is implemented. If the model and the RFC
disagree, that is a defect to triage in one of the two. A passing check says
only that, within these bounds, no reachable state breaks the invariants below
and no fair behaviour breaks the temporal properties.

## What it covers

One provider at a time with one device and two functions, `o1` and `o2`
(`MC.tla`). A stop is provider-scoped, so a second device would add nothing the
model tells apart. Around it:

- **Session identity.** A provider session has a regime (`legacy`, `observe`,
  `enforce`), set once and only raised, and a state: Legacy, Armed, Lost,
  Executing, Stopped, Done, Released, Exited. A failed session gets EOF without
  a release, exits, and a replacement process starts with every session-local
  value afresh, the regime included.
- **SetWill and Resume as separate requests.** SetWill is accepted in Legacy
  (raising the regime to `enforce` and arming), Armed, Done and Stopped (where
  the will stays dormant); it never grants authority a state did not already
  have. Resume returns Done or a finished Stopped to Armed.
  `controller_loss.policy` decides whether the runtime sends SetWill at all:
  `observe` sends SetWill{observe}, `preferred` and `required` send
  SetWill{enforce} when the provider supports a will, and `required` with an
  unsupported provider quarantines it. A configuration reload may send
  SetWill{observe} to an enforce session.
- **EnterStop{plan}.** Atomic on receipt: authority revoked, the will's pending
  calls superseded and the armed will disarmed, the plan stored. The provider
  then runs the plan call by call. The software stop sends the ladder (`o1`,
  `o2` to safe); the stop-chain hold sends an empty plan (an inhibit);
  `on_shutdown: safe_state` sends the ladder. A runtime crash after the plan is
  accepted leaves the provider to run the rest at once on EOF. A legacy session
  gets the ladder as ordinary calls, one at a time, which a crash can cut
  short.
- **Work in flight.** Every ordinary source (API, tree, FAULT hooks, workers)
  passes one runtime admission check (latches, quarantine, policy, shutdown
  gate) and then the provider's execution queue. A queued call is checked for
  authority at dispatch. Tree, operator and hook calls are one action here:
  revision 3 treats them alike.
- **Episodes.** A loss (silence, EOF) or a stop opens one. A heartbeat before
  any will call started cancels it; otherwise the runtime latches on first
  sight.
- **Fail-closed recovery, in five steps.** The operator asks; the runtime checks
  the episode is terminal and the chain is not holding; SetWill reaches the
  provider and its reply returns; Resume reaches the provider and its reply
  returns; a heartbeat shows ARMED; only then the latches clear. A lost, late
  or refused reply quarantines the provider. A crash, stall or loss can come
  between any two steps.
- **The runtime** stalls (heartbeats stop, the API still takes calls), recovers,
  crashes, or fails the session (closes stdin) and restarts the provider.
- **Orderly shutdown**: the lifecycle gate closes, `on_shutdown` runs, Release,
  stdin closes. The physical stop chain can trip or reset at any time.

## Properties

Invariants, checked in every configuration:

| Property | What it says | Revision 3 rule it checks |
| --- | --- | --- |
| `NoOrdinaryInEpisode` | From a loss or stop until Resume or a cancel, no ordinary call changes an output. | Authority revoked in Lost, Executing, Done, Stopped; authority checked at dispatch; the regime only rises. |
| `NoWillInStop` | Once a stop, an inhibit included, is accepted, no will call runs until Resume. | The plan replaces the will; an empty plan disarms the will. |
| `StopHolds` | Each output a stop or ladder covers and has already reached stays safe until a recovery re-arms the provider. | EnterStop is atomic; the plan runs on EOF; recovery grants authority last; the shutdown gate. |
| `LegacyKeepsExitStop` | Each legacy or observe session exits through its own exit stop, per session. | Fallbacks follow the regime; Release refused outside `enforce`. |
| `AfterOnShutdownSafe` | Once `on_shutdown: safe_state` has run and the session is released, every output is safe, if `on_shutdown` found a live session. | `on_shutdown` as EnterStop with the ladder, then Release. |
| `GrantLast` | Whenever the runtime permits ordinary actuation on an enforce session, and no loss is waiting to be seen, the provider is Armed with its will installed and armed. Quarantine is part of the permit. | Fail-closed recovery, steps 1 to 5; the shutdown gate. |
| `RequiredMeansArmed` | Under policy `required`, the runtime permits ordinary actuation only on an enforce session. | `controller_loss.policy: required`. |
| `NoSilentResume` | No Resume closes an episode the runtime has not seen. | Resume{episode}; recovery waits for TERMINAL. |

Temporal properties, checked under `FairSpec` in every passing configuration:

| Property | What it says |
| --- | --- |
| `LossDetected` | If heartbeats to an armed provider stop, the provider declares a loss, unless heartbeats resume first. |
| `EpisodeEnds` | A started will, or an accepted stop plan, runs to its end. |
| `ReleasedExits` | A released session exits. |

`FairSpec` assumes only this about the environment: the provider process keeps
being scheduled (weak fairness on `Silence`, `RunWillCall`, `RunStopCall`,
`EofWithoutRelease`, `ReleasedExit`); every will or stop handler returns, since
a call is one atomic step; and a runtime that has sent Release goes on to close
stdin (`CloseStdin`). Runtime crashes, stalls, operator actions and the stop
chain get no fairness. Removing the fairness on `Silence`, `RunStopCall` or
`CloseStdin` makes `LossDetected`, `EpisodeEnds` or `ReleasedExits` fail,
respectively (checked by hand on `MC.cfg`; not recorded in `results.txt`).

## Configurations

Each passing configuration sets every rule as revision 3 does, with the one
exception in [Findings](#findings) (`StopPlansMerge`).

| Configuration | What changes | Distinct states | Depth |
| --- | --- | --- | --- |
| `MC.cfg` | a will that makes `o1` safe and keeps `o2` on; `on_shutdown: safe_state`; policy `preferred` | 64,648 | 37 |
| `MC_empty_will.cfg` | a will that declines both outputs | 37,236 | 35 |
| `MC_all_safe.cfg` | a will that makes both outputs safe | 64,098 | 37 |
| `MC_leave.cfg` | `on_shutdown: leave` | 72,896 | 37 |
| `MC_legacy_no_exit_stop.cfg` | no `supports_will` and no exit stop of its own | 3,308 | 15 |
| `MC_observe.cfg` | policy `observe` | 4,376 | 16 |
| `MC_required_unsupported.cfg` | policy `required`, no `supports_will`: quarantined | 1,108 | 15 |

Each rule under test is a constant. Each file in `regressions/` sets one to
`FALSE`, and the check then fails on the invariant named. TLC reports the
first violation breadth-first finds, so a regression can fail on a property
other than the one the rule was written for; the table says which, and the
configuration's comment gives the trace in a sentence.

| Configuration | Rule dropped | Fails |
| --- | --- | --- |
| `provider-keeps-authority.cfg` | the provider refuses ordinary calls from the moment of loss | `NoOrdinaryInEpisode` |
| `dispatch-no-recheck.cfg` | authority is checked at dispatch, not on receipt | `NoOrdinaryInEpisode` |
| `stop-no-supersede.cfg` | EnterStop with calls supersedes the will | `NoWillInStop` |
| `inhibit-no-disarm.cfg` | an empty EnterStop disarms the will | `NoWillInStop` |
| `eof-drops-plan.cfg` | on EOF in Stopped the plan's calls left run at once | `StopHolds` |
| `later-stop-replaces-plan.cfg` | a later EnterStop keeps the calls left of an earlier one (revision 3's text instead replaces them) | `StopHolds` |
| `arm-during-estop.cfg` | no SetWill outside recovery while a stop, latch or chain hold is active | `StopHolds` |
| `grant-before-confirm.cfg` | the latches clear only after ARMED is seen | `GrantLast` |
| `regime-lowered.cfg` | a SetWill that would lower the regime is refused | `StopHolds` |
| `release-legacy.cfg` | Release is refused outside `enforce` (also sets `on_shutdown: leave`) | `LegacyKeepsExitStop` |
| `on-shutdown-ordinary.cfg` | `on_shutdown` reaches an enforce session as EnterStop | `StopHolds` |
| `api-open-at-shutdown.cfg` | the shutdown gate refuses every ordinary source | `GrantLast` (without it, `StopHolds`) |
| `required-not-gated.cfg` | policy `required` refuses ordinary actuation until armed (also sets policy `required`) | `RequiredMeansArmed` |
| `resume-any-episode.cfg` | Resume is refused if an episode began after the recovery's SetWill | `NoSilentResume` |

`release-legacy.cfg` sets `on_shutdown: leave` because under `safe_state` the
legacy ladder makes the outputs safe before Release, hiding the rule.
`required-not-gated.cfg` sets policy `required` because the rule is idle under
any other policy. No regression drops more than one rule.

## Findings

What the model found in revision 3's rules, as written in the design notes:

1. **An inhibit cancels a running stop plan.** Revision 3 says a later
   EnterStop replaces the plan of an earlier one, and that the stop-chain hold
   sends an empty EnterStop to every provider, Stopped ones included. Together,
   a hold that arrives while the software stop's plan is still running replaces
   the calls left with nothing. `later-stop-replaces-plan.cfg`: arm; software
   stop (plan `o1`, `o2` both pending, `o2` on); the chain trips; the runtime
   sends the empty EnterStop; the plan is gone, `o2` stays on while the
   software stop is latched, and stays on when the chain resets. The same
   applies to a hold during `on_shutdown`'s plan. The passing configurations
   use `StopPlansMerge`: a later plan's calls run after the calls left of the
   earlier one. Not sending the inhibit to a provider already Stopped would
   also do.
2. **Resume{episode} has nothing to name on a replacement session, and the
   refusal is unstated.** Episodes are counted per session, so after a failed
   session the replacement has no episode, and revision 3 does not say that
   Resume is refused when a newer episode has begun. `resume-any-episode.cfg`:
   the session fails and is replaced; recovery sends SetWill, which arms the
   fresh session at once; the runtime stalls; silence; the will runs; the
   runtime recovers and sends Resume, which closes an episode it never saw,
   and the next heartbeat would clear the latch. The model refuses Resume if
   any episode began after the recovery's SetWill.
3. **No SetWill outside recovery while a stop or latch is active.** Revision 3
   implies it through the recovery steps but never states it.
   `arm-during-estop.cfg`: software stop; the session fails and is replaced;
   the replacement is armed outside recovery; the runtime crashes; EOF runs the
   will and turns `o2` back on under the software stop.
4. **The will governs before runtime authority returns.** Resume, and SetWill
   on a fresh session, arm the will before step 5 clears the latches. A runtime
   crash in that window runs the will while the software-stop latch is still
   set. This follows from granting authority last and looks intended, but
   revision 3 should say so: `StopHolds` therefore ends when recovery re-arms
   the provider, not when the latch clears.
5. **"SetWill never grants authority" holds only from Done and Stopped.** From
   Legacy, SetWill goes to Armed; Legacy already had authority, so none is
   granted, but the will is armed at once (finding 4).
6. **An empty will cannot be CANCELLED.** With no calls, a loss is TERMINAL at
   once, so every silence latches the runtime and needs an operator. Revision 3
   defines CANCELLED as a heartbeat before any call started, which an empty
   will satisfies vacuously. The model takes TERMINAL (fail-closed); the RFC
   should pick one.
7. **What the runtime does with an `observe` loss report is unstated.** The
   model records nothing for it.

## Actions that add no distinct states

`results.txt` lists, for each passing configuration, how often each action
fires (`-coverage 1`). Actions with 0 distinct new states:

- `Terminated` (all): the stutter step that lets an exited run end.
- `ReloadObserve` (`MC`, `MC_empty_will`, `MC_all_safe`, `MC_leave`): enabled,
  but `RegimeOnlyRises` makes the provider refuse it, so it changes nothing.
  It adds states only in `regime-lowered.cfg`.
- `LegacyRecover` (the four enforce configurations and
  `MC_required_unsupported`): with a supported provider under `preferred`
  recovery always takes the SetWill path; under `required` with an unsupported
  provider the quarantine blocks recovery.
- `ObserveArm` (all but `MC_observe`): only policy `observe` sends it.
- `RunWillCall` (`MC_empty_will`): the will has no calls.
- In the three configurations without an enforce session
  (`MC_legacy_no_exit_stop`, `MC_observe`, `MC_required_unsupported`), every
  action that needs one: `InitialArm`, `Silence`, `Heartbeat`,
  `ObserveChain`, `RunWillCall`, `RunStopCall`, `ReleasedExit`, the recovery
  steps, and `ReloadObserve`. `Unhang` and `ChainReset` fire but return to a
  state already seen: neither a stall nor the chain changes anything a legacy
  session acts on. `Silence` stays idle under `observe` because an observe
  loss report is not modelled (finding 7).
- `Accept` (`MC_required_unsupported`): the provider is quarantined from the
  start, so nothing is admitted.

Nothing checks these counts: unlike `tla/check.py`, there are no pinned counts
and no witnesses, so a reader compares by hand.

## What it does not cover

- **Two providers.** Not shipped. Every session variable would become a
  function of the provider, sharing one runtime; with about 65,000 distinct
  states for one provider, the product is estimated (not measured) to be
  orders of magnitude past the ten-minute bound. So order across providers, the
  global software-stop latch clearing once every provider has resumed or been
  quarantined, and a quarantined provider not holding the others are
  unchecked.
- Time. Silence is an action enabled once heartbeats stop; budgets, timeouts,
  `RESULT_UNKNOWN`, the SIGTERM wait and the timing figures are not modelled.
- A will or stop handler that never returns, and asynchronous operations a stop
  must cancel: each call is one atomic step.
- Silence while Stopped: the plan already runs in order, so running the rest
  at once adds no outcome the model distinguishes.
- Transport detail: a request is processed when it is sent; only replies are
  separate and can be lost (as a timeout). The initial SetWill's reply is not
  lost. A lost Release reply, a repeated Release, partial frames and the
  session scheduler are not modelled beyond `SessionFails`.
- SetWill generations and their idempotence, and Resume's idempotence beyond
  Resume in Armed.
- Provider-internal device invariants allowed while authority is revoked, the
  startup safe state, the device-loss re-assert, FAULT mode and its hooks as a
  separate caller, policy `disabled`, and report contents.
- What an operator did before the loss: the will is static.
- Recovery of a legacy session, and the enforce recovery check, wait until the
  runtime's ladder has no call left to send or in the queue. Revision 3's step
  2 names only TERMINAL and the stop chain; the model adds this so that a
  ladder call cannot land after recovery has begun.

## Run it

From the repository root, with Java 11 or later and the `tla2tools.jar` that
`tla/check.py` fetches and checks against `.ci/dependency-pins.yml`:

```sh
java -Djava.io.tmpdir="$TMPDIR" -XX:+UseParallelGC -cp .tla-tools/tla2tools.jar \
  tlc2.TLC -workers 1 -config tools/controller-loss/MC.cfg tools/controller-loss/MC.tla
```

Replace `MC.cfg` with another `MC_*.cfg` or a file in `regressions/`. Every
configuration finishes in under 20 seconds with one worker. `results.txt`
holds the last run of every configuration. This model is not part of
`just test-tla` or CI; the RFC's acceptance decides whether it moves into
`tla/`.
