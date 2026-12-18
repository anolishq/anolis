# Controller-loss model

Evidence for [the controller-loss RFC](../../docs/rfcs/controller-loss.md).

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
  have. Resume is accepted in Done, in Stopped once its plan is terminal, and
  as a repeat for the episode it just resumed; it is refused if an episode
  began after the recovery's SetWill. `controller_loss.policy` decides whether
  the runtime sends SetWill at all: `observe` sends SetWill{observe},
  `preferred` and `required` send SetWill{enforce} when the provider supports
  a will, and `required` with an unsupported provider quarantines it. A
  configuration reload may send SetWill{observe} to an enforce session, under
  the same rule as any SetWill outside recovery.
- **EnterStop{plan}.** Atomic on receipt: authority revoked, the will's pending
  calls superseded and the armed will disarmed, the plan stored. The provider
  then runs the plan call by call; a later EnterStop appends its calls after
  the calls left. The software stop sends the ladder (`o1`, `o2` to safe), and
  is admitted during an orderly stop too; the stop-chain hold sends an empty
  plan (an inhibit); `on_shutdown: safe_state` sends the ladder. A runtime
  crash after the plan is accepted leaves the provider to run the rest at once
  on EOF. A legacy session gets the ladder as ordinary calls, one at a time,
  which a crash or a failed session can cut short. A stop reaches the provider
  only over an open session.
- **Work in flight.** Every ordinary source (API, tree, FAULT hooks, workers)
  passes one runtime admission check (latches, quarantine, policy, shutdown
  gate) and then the provider's execution queue. A queued call is checked for
  authority at dispatch. Tree, operator and hook calls are one action here:
  the RFC treats them alike.
- **Episodes.** A loss (silence, EOF) or a stop opens one. A heartbeat before
  any will call started cancels it; otherwise the runtime latches on first
  sight. A will with no calls is terminal at once.
- **Fail-closed recovery, in five steps.** The operator asks; the runtime checks
  the episode is terminal, the chain is not holding and no ladder call is
  left; SetWill reaches the provider and its reply returns; on a session that
  has had an episode the runtime has seen, Resume reaches the provider and its
  reply returns (a replacement session skips this step: its SetWill armed it);
  a heartbeat shows ARMED; only then the latches, and any quarantine, clear.
  A lost, late or refused reply quarantines the provider and releases its hold
  on the software-stop latch; the recovery is then retried from step 2. A stop
  during recovery ends it. A crash, stall or loss can come between any two
  steps.
- **The runtime** stalls (heartbeats stop, the API still takes calls), recovers,
  crashes, or fails the session (closes stdin) and restarts the provider. A
  session fails only when its framing is damaged or the provider stops
  answering, also during an orderly stop. An exchange that times out with the
  framing intact keeps the session and is not an incident: it changes nothing
  the model tracks, so it is not modelled.
- **Orderly shutdown**: the lifecycle gate closes, `on_shutdown` runs, Release
  (at once if the session has failed), stdin closes. The physical stop chain
  can trip or reset at any time.

## Properties

Invariants, checked in every passing configuration:

| Property | What it says | RFC rule it checks |
| --- | --- | --- |
| `NoOrdinaryInEpisode` | From a loss or stop until Resume or a cancel, no ordinary call changes an output. | Invariants 2, 3 and 8: loss and stop revoke authority, checked at dispatch; the regime never falls. |
| `NoWillInStop` | Once a stop, an inhibit included, is accepted, no will call runs until Resume. | Invariant 7: no will call after a stop; an empty plan disarms the will. |
| `StopHolds` | Each output a stop or ladder covers and has already reached stays safe until a recovery re-arms the provider. | Invariant 7 (stops add, never remove); the plan runs on EOF; no SetWill outside recovery while a stop holds; recovery grants authority last. |
| `LegacyKeepsExitStop` | Each legacy or observe session exits through its own exit stop, per session. | Position 15: a session that has not accepted an enforcing will keeps its protections; Release refused in Legacy. |
| `AfterOnShutdownSafe` | Under `on_shutdown: safe_state`, once the shutdown's stop or ladder has reached the session and the provider has settled (released, exited, or Stopped with its plan terminal), every output is safe. The one exception is the documented limit below. | `on_shutdown` as EnterStop with the ladder, then Release. |
| `GrantLast` | Whenever the runtime permits ordinary actuation on an enforce session, and no loss is waiting to be seen, the provider is Armed with its will installed and armed. Quarantine is part of the permit. | Invariants 1 and 5; recovery steps 1 to 5; the shutdown gate. |
| `RequiredMeansArmed` | Under policy `required`, the runtime permits ordinary actuation only on an enforce session. | `controller_loss.policy: required`. |
| `NoSilentResume` | No Resume closes an episode the runtime has not seen. | Resume is refused after an episode the runtime has not seen. |

**The legacy limit.** A legacy provider without an exit stop whose session
ends before the shutdown's ladder is done (a runtime crash or a failed
session) keeps whatever the ladder did not reach. `AfterOnShutdownSafe`
exempts exactly that case (`LegacyLadderCut`); `AfterOnShutdownSafeStrict` has
no exemption, and `witnesses/legacy-shutdown-cut.cfg` shows it failing. An
enforce session whose session fails during the orderly stop is covered: if the
stop plan has reached it, EOF runs the plan's calls left, and the property
waits for the provider to exit or the plan to finish. If the session fails
before `on_shutdown` reaches it, it ends by its will, as any failed session
does, and `on_shutdown` does not apply.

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
chain get no fairness.

The three are checked meaningfully in `MC`, `MC_empty_will`, `MC_all_safe` and
`MC_leave`. In `MC_legacy_no_exit_stop`, `MC_observe` and
`MC_required_unsupported` no session is ever Armed, Lost, Executing, Stopped or
Released, so all three hold vacuously there. `results.txt` records, for
`MC.cfg`, that replacing the fairness on `Silence`, `RunStopCall` or
`CloseStdin` with `TRUE` makes `LossDetected`, `EpisodeEnds` or
`ReleasedExits` fail, respectively.

## Configurations

Each passing configuration sets every rule as the RFC does.

| Configuration | What changes | Distinct states | Depth | Seconds |
| --- | --- | --- | --- | --- |
| `MC.cfg` | a will that makes `o1` safe and keeps `o2` on; `on_shutdown: safe_state`; policy `preferred` | 525,524 | 46 | 142 |
| `MC_empty_will.cfg` | a will that declines both outputs | 255,580 | 39 | 47 |
| `MC_all_safe.cfg` | a will that makes both outputs safe | 509,086 | 46 | 137 |
| `MC_leave.cfg` | `on_shutdown: leave` | 634,970 | 49 | 180 |
| `MC_legacy_no_exit_stop.cfg` | no `supports_will` and no exit stop of its own | 8,528 | 18 | 3 |
| `MC_observe.cfg` | policy `observe` | 13,212 | 19 | 4 |
| `MC_required_unsupported.cfg` | policy `required`, no `supports_will`: quarantined | 2,274 | 18 | 1 |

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
| `later-stop-replaces-plan.cfg` | a later EnterStop appends its calls and never removes one | `StopHolds` |
| `arm-during-estop.cfg` | no SetWill outside recovery while a stop, latch or chain hold is active | `StopHolds` |
| `grant-before-confirm.cfg` | the latches clear only after ARMED is seen | `GrantLast` |
| `regime-lowered.cfg` | a SetWill that would lower the regime is refused | `NoOrdinaryInEpisode` |
| `release-legacy.cfg` | Release is refused outside `enforce` (also sets `on_shutdown: leave`) | `LegacyKeepsExitStop` |
| `on-shutdown-ordinary.cfg` | `on_shutdown` reaches an enforce session as EnterStop | `AfterOnShutdownSafe` |
| `api-open-at-shutdown.cfg` | the shutdown gate refuses every ordinary source | `GrantLast` |
| `required-not-gated.cfg` | policy `required` refuses ordinary actuation until armed (also sets policy `required`) | `RequiredMeansArmed` |
| `resume-any-episode.cfg` | Resume is refused if an episode began after the recovery's SetWill | `NoSilentResume` |

`release-legacy.cfg` sets `on_shutdown: leave` because under `safe_state` the
legacy ladder makes the outputs safe before Release, hiding the rule.
`required-not-gated.cfg` sets policy `required` because the rule is idle under
any other policy. No regression drops more than one rule.

Each file in `witnesses/` claims something never happens, with every rule
set as the RFC does; the check must refute it, which shows the behaviour is
reachable within these bounds:

| Configuration | Claim refuted | What the trace shows |
| --- | --- | --- |
| `replacement-recovers.cfg` | `NeverReplacementRecovered` | a session fails, a replacement starts, recovery sends SetWill, skips Resume, sees ARMED and clears the latch |
| `retry-after-lost-setwill.cfg` | `NeverRetryAfterLostSetWill` | a SetWill reply is lost, the provider is quarantined, a retry completes and clears the quarantine |
| `retry-after-lost-resume.cfg` | `NeverRetryAfterLostResume` | a Resume reply is lost; the retry's Resume repeats the one already accepted, and recovery completes |
| `retry-after-lost-confirm.cfg` | `NeverRetryAfterLostConfirm` | the confirmation times out; a retry completes |
| `recover-after-stop.cfg` | `NeverRecoveredAfterStop` | a software stop ends a recovery in progress; once its plan is terminal, a later recovery with Resume completes |
| `legacy-shutdown-cut.cfg` | `AfterOnShutdownSafeStrict` | the legacy limit: the runtime crashes before the shutdown ladder runs, and a provider without an exit stop keeps `o2` on |

## Rules adopted from the model

The RFC took these rules from the model; each has a regression or a witness
here:

1. **A later stop appends, never removes.** If a later EnterStop replaced the
   calls left of an earlier one, a stop-chain hold arriving while the software
   stop's plan runs would replace that plan with nothing, and `o2` would stay
   on under the latched software stop (`later-stop-replaces-plan.cfg`).
2. **Resume names its episode, and a replacement session gets none.** A
   replacement has no episode, so recovery goes from SetWill to the
   confirmation (`replacement-recovers.cfg`); Resume is refused if an episode
   began after the recovery's SetWill (`resume-any-episode.cfg`).
3. **No SetWill outside recovery while a stop or latch holds**, a replacement
   and a configuration reload included (`arm-during-estop.cfg`).
4. **A stop's protection ends when recovery re-arms the provider**, at Resume,
   or at SetWill on a new session, not at step 5. A runtime crash in between
   runs the re-armed will while the latches are still set. `StopHolds` ends at
   re-arming for this reason.
5. **SetWill from Legacy arms the will at once**; in Done and Stopped it
   installs a dormant will.
6. **A will with no calls is terminal at once**, so every silence latches the
   runtime.
7. **An observe-regime loss is an event and nothing more.** The model leaves it
   out.
8. **Recovery waits for the last call of a ladder run as ordinary calls.**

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
  provider recovery is never attempted.
- `ObserveArm` (all but `MC_observe`): only policy `observe` sends it.
- `RunWillCall` (`MC_empty_will`): the will has no calls.
- In the three configurations without an enforce session
  (`MC_legacy_no_exit_stop`, `MC_observe`, `MC_required_unsupported`), every
  action that needs one: `InitialArm`, `Silence`, `Heartbeat`,
  `ObserveChain`, `RunWillCall`, `RunStopCall`, `ReleasedExit`, the recovery
  steps, and `ReloadObserve`. `Unhang` and `ChainReset` fire but return to a
  state already seen: neither a stall nor the chain changes anything a legacy
  session acts on. `Silence` stays idle under `observe` because an observe
  loss is not modelled (rule 7 above).
- `Accept` (`MC_required_unsupported`): the provider is quarantined from the
  start, so nothing is admitted.

Nothing checks these counts: unlike `tla/check.py`, there are no pinned counts,
so a reader compares by hand.

## What it does not cover

- **Two providers.** Not shipped. Every session variable would become a
  function of the provider, sharing one runtime; with about half a million
  distinct states for one provider, the product is estimated (not measured)
  to be far past the ten-minute bound. So order across providers, the
  software-stop latch clearing once every provider has resumed or been
  quarantined, and a quarantined provider not holding the others are
  unchecked; with one provider, quarantine releases the software-stop latch at
  once.
- Time. Silence is an action enabled once heartbeats stop; budgets, timeouts,
  `RESULT_UNKNOWN`, the SIGTERM wait and the timing figures are not modelled.
- A will or stop handler that never returns, asynchronous operations a stop
  must cancel, and a provider process that dies on its own: each call is one
  atomic step, and only the runtime crashes.
- Silence while Stopped: the plan already runs in order, so running the rest
  at once adds no outcome the model distinguishes.
- Transport detail: a request is processed when it is sent; only replies are
  separate and can be lost (as a timeout). The initial SetWill's reply is not
  lost. A lost Release reply, a repeated Release, and an exchange that times
  out with the framing intact are not modelled.
- SetWill generations and their idempotence beyond a repeated SetWill in Armed,
  Done or Stopped.
- Provider-internal device invariants allowed while authority is revoked, the
  startup safe state, the device-loss re-assert, FAULT mode and its hooks as a
  separate caller, policy `disabled`, and report contents.
- What an operator did before the loss: the will is static.

## Run it

From the repository root, with Java 11 or later and the `tla2tools.jar` that
`tla/check.py` fetches and checks against `.ci/dependency-pins.yml`:

```sh
java -Djava.io.tmpdir="$TMPDIR" -XX:+UseParallelGC -cp .tla-tools/tla2tools.jar \
  tlc2.TLC -workers 1 -config tools/controller-loss/MC.cfg tools/controller-loss/MC.tla
```

Replace `MC.cfg` with another `MC_*.cfg`, or a file in `regressions/` or
`witnesses/`. The largest configuration, `MC_leave.cfg`, takes about three minutes with one worker; the rest take less. `results.txt` holds the last run of every
configuration. This model is not part of `just test-tla` or CI; the RFC's
acceptance decides whether it moves into `tla/`.
