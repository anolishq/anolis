# Controller-loss model

Evidence for [the controller-loss RFC](../../docs/rfcs/controller-loss.md).

**Status: non-normative.** `ControllerLoss.tla` is a bounded model of a proposed
design, not of any code: nothing in it is implemented. If the model and the RFC
disagree, that is a defect to triage in one of the two. A passing check says
only that, within these bounds, no reachable state breaks the invariants below
and no fair behaviour breaks the temporal properties.

## What it covers

One provider at a time with one device and two functions, `o1` and `o2`
(`MC.tla`). Both start on. A stop is provider-scoped, so a second device would
add nothing the model tells apart. Around it:

- **Session identity.** A provider session has a regime (`legacy`, `observe`,
  `enforce`), set once and only raised, and a state: Legacy, Armed, Lost,
  Executing, Stopped, Done, Released, Exited. A failed session gets EOF without
  a release, exits, and a replacement process starts with every session-local
  value afresh, the regime included.
- **The first SetWill as a negotiation.** SetWill{enforce} reaches the provider
  (Legacy becomes Armed, the regime enforce); its reply may be lost. Until the
  reply, a retry's reply or a heartbeat reply's regime arrives, the runtime
  assumes neither regime and admits no ordinary actuation. A stop meanwhile
  goes as EnterStop, and as the ladder if the provider refuses it as Legacy.
- **SetWill and Resume in recovery.** SetWill is accepted in Legacy (raising
  the regime and arming), Armed, Done and Stopped (where the will stays
  dormant). Resume carries a stop revision and is accepted in Done, in Stopped
  once its plan is terminal and not held, and as a repeat for the episode it
  just resumed, only if the revision is still current. `controller_loss.policy`
  decides whether the runtime sends SetWill at all.
- **EnterStop{stop_id, plan, hold}.** Each call carries an identity: the will's
  index, or the stop's id and the call's index. A valid stop is atomic on
  receipt: authority revoked, the will's pending calls superseded and the will
  disarmed, the plan's calls appended after the calls left. A repeated stop_id
  is a no-op. A plan may fail validation: authority is revoked, nothing is
  installed, and the will stays armed as the loss action. Every accepted stop,
  and every new episode, raises the stop revision. The software stop sends the
  ladder (`o1`, `o2` to safe) and is admitted during an orderly stop too;
  `on_shutdown: safe_state` sends the ladder; a legacy session gets the ladder
  as ordinary calls, one at a time, which a crash or a failed session can cut
  short.
- **The stop chain**, as three variables: the physical chain (`chain`), what
  the runtime has observed (`chainSeen`), and the hold the provider has
  accepted (`pHold`). EnterStop{hold} disarms the will and pauses the plan:
  while held nothing writes to an output, and on EOF or release nothing runs.
  When the runtime sees the chain release it sends EnterStop{hold:false}, and
  the paused calls run first.
- **Work in flight.** Every ordinary source (API, tree, FAULT hooks, workers)
  passes one runtime admission check (latches, quarantine, negotiation,
  policy, shutdown gate) and then the provider's execution queue. A queued
  call is checked for authority at dispatch.
- **Episodes.** A loss (silence, EOF) or a stop opens one. A heartbeat before
  any will call started cancels it; otherwise the runtime latches on first
  sight. A will with no calls is terminal at once.
- **Fail-closed recovery.** The operator asks; the runtime checks the episode
  is terminal, the chain is not holding and no ladder call is left, and reads
  the stop revision; SetWill and its reply; on a session that has had an
  episode the runtime has seen, Resume{revision} and its reply (a replacement
  skips this: its SetWill armed it); then a heartbeat reply, made by the
  provider at one step and received at a later one, must show ARMED with the
  same revision and no stop sent since. Only then the latches and any
  quarantine clear. A lost, late or refused reply quarantines the provider and
  releases its hold on the software-stop latch; the recovery is retried. A
  stop during recovery makes it fail at its next step.
- **The runtime** stalls (heartbeats stop, the API still takes calls),
  crashes, or fails the session (damaged framing, no heartbeat reply within
  T_h, or a failed device executor), also during an orderly stop, and restarts
  the provider. An exchange that times out with the framing intact changes
  nothing the model tracks and is not modelled.
- **Orderly shutdown**: the lifecycle gate closes, `on_shutdown` runs, Release
  (at once if the session has failed), stdin closes.

## Properties

Invariants:

| Property | What it says | RFC rule it checks |
| --- | --- | --- |
| `NoOrdinaryInEpisode` | From a loss or stop until Resume or a cancel, no ordinary call changes an output. | Loss and stop revoke authority, checked at dispatch; the regime never falls. |
| `NoWillInStop` | Once a valid stop, a hold included, is installed, no will call runs until Resume. | No will call after a stop. |
| `StopHolds` | Each output a stop or ladder covers and has already reached stays safe until a recovery re-arms the provider. Exceptions: calls still pending, and calls a session left unrun because it ended while held. | Stops append and never remove; the plan runs on EOF; a hold never removes calls; no SetWill outside recovery while a stop holds. |
| `AtMostOnce` | Each accepted action identity runs at most once in a provider process. | Call identity `(stop_id, index)`; a repeated stop_id is a no-op. |
| `NoWriteWhileHeld` | While a hold is accepted, nothing writes to any output. | A hold pauses the plan; nothing runs on EOF or release while held. |
| `InvalidStopKeepsWill` | After a stop whose plan failed validation, the will stays armed. | Validation is complete before installation. |
| `LegacyKeepsExitStop` | Each legacy or observe session exits through its own exit stop. | A session that has not accepted an enforcing will keeps its protections; Release refused in Legacy. |
| `AfterOnShutdownSafe` | Under `on_shutdown: safe_state`, once the shutdown's stop or ladder has reached the session and the provider has settled (released, exited, or Stopped with nothing pending), every output is safe, except in the documented limits below. | `on_shutdown` as EnterStop with the ladder, then Release. |
| `GrantLast` | Whenever the runtime permits ordinary actuation on an enforce session, and no loss is waiting to be seen, the provider is Armed with its will installed and armed. | Recovery grants authority last; the confirmation carries the revision; the shutdown gate. |
| `RequiredMeansArmed` | Under policy `required`, the runtime permits ordinary actuation only on an enforce session. | `controller_loss.policy: required`. |
| `NoSilentResume` | No Resume closes an episode the runtime has not seen. | Resume carries the current stop revision. |

**Documented limits** (`AfterOnShutdownSafe` exempts exactly these; the
witnesses show each):

- a legacy provider without an exit stop whose session ends before the
  shutdown ladder is done keeps whatever the ladder did not reach;
- a session released or ended while the chain holds leaves its stop calls to
  the physical stop and the board's power-on state;
- a shutdown plan that fails validation installs nothing, and Release runs
  nothing.

Temporal properties, under `FairSpec`:

| Property | What it says |
| --- | --- |
| `LossDetected` | If heartbeats to an armed provider stop, the provider declares a loss, unless heartbeats resume first. |
| `EpisodeEnds` | A started will, or an accepted stop plan not held, runs to its end. |
| `ActionsTerminate` | Every accepted, non-superseded will or stop call gets a terminal result (it runs, or the process ends) unless a hold pauses it; every accepted ordinary call is dispatched or refused. |
| `ReleasedExits` | A released session exits. |

`FairSpec` assumes only this about the environment: the provider process keeps
being scheduled (weak fairness on `Silence`, `RunWillCall`, `RunStopCall`,
`Dispatch`, `EofWithoutRelease`, `ReleasedExit`); every handler returns, since
a call is one atomic step; and a runtime that has sent Release goes on to close
stdin (`CloseStdin`). Runtime crashes, stalls, operator actions and the stop
chain get no fairness, and a chain may hold for ever.

`ActionsTerminate` is checked in the form "pending empties unless held". Calls
leave pending in order (run, superseded, or dropped when the process ends), so
that implies that every identity in it leaves unless held. The per-identity
form ran too slowly at this size.

Removing the fairness on `Silence`, `RunStopCall`, `Dispatch` or `CloseStdin`
makes `LossDetected`, `EpisodeEnds`, `ActionsTerminate` or `ReleasedExits`
fail, respectively (`results.txt`, on `MC_live.cfg`).

## Configurations

Every configuration sets every rule as the RFC does, unless it is a
regression. The passing configurations check the invariants with the full
environment. Checking the temporal properties over that whole space took 18.5
minutes, past this model's ten-minute bound, so two liveness configurations
split the environment: `MC_live.cfg` without the stop chain, and
`MC_live_chain.cfg` with every stop plan valid and no runtime stall (with
stalls it took 10 minutes 42 seconds). So liveness with the stop chain
together with a stall or an invalid plan is not checked. The switches are
the constants
`EnvChain`, `EnvInvalid` and `EnvHang`; `TrackWitness` keeps the history only
the witnesses read.

| Configuration | What changes | Checks | Distinct states | Depth | Seconds |
| --- | --- | --- | --- | --- | --- |
| `MC.cfg` | a will that makes `o1` safe and keeps `o2` on; `on_shutdown: safe_state`; policy `preferred` | invariants | 1,313,171 | 46 | 58 |
| `MC_empty_will.cfg` | a will that declines both outputs | invariants | 608,677 | 47 | 26 |
| `MC_all_safe.cfg` | a will that makes both outputs safe | invariants | 1,135,746 | 46 | 51 |
| `MC_leave.cfg` | `on_shutdown: leave` | invariants | 1,062,102 | 46 | 46 |
| `MC_legacy_no_exit_stop.cfg` | no `supports_will` and no exit stop of its own | invariants | 6,285 | 20 | 1 |
| `MC_observe.cfg` | policy `observe`, the first release's default | invariants | 17,730 | 21 | 2 |
| `MC_required_supported.cfg` | policy `required`, supported: gated until armed | invariants | 1,312,681 | 46 | 60 |
| `MC_required_unsupported.cfg` | policy `required`, no `supports_will`: quarantined | invariants | 3,360 | 18 | 1 |
| `MC_live.cfg` | as `MC.cfg`, without the stop chain | invariants and temporal properties | 156,568 | 40 | 129 |
| `MC_live_chain.cfg` | as `MC.cfg`, every plan valid, no runtime stall | invariants and temporal properties | 162,201 | 32 | 125 |

Each file in `regressions/` sets one rule to `FALSE`, and the check fails on
the invariant named. TLC reports the first violation breadth-first finds; each
configuration's comment gives the trace in a sentence.

| Configuration | Rule dropped | Fails |
| --- | --- | --- |
| `provider-keeps-authority.cfg` | the provider refuses ordinary calls from the moment of loss | `NoOrdinaryInEpisode` |
| `dispatch-no-recheck.cfg` | authority is checked at dispatch, not on receipt | `NoOrdinaryInEpisode` |
| `stop-no-supersede.cfg` | EnterStop with calls supersedes the will | `NoWillInStop` |
| `eof-drops-plan.cfg` | on EOF in Stopped the plan's calls left run at once | `StopHolds` |
| `later-stop-replaces-plan.cfg` | a later EnterStop appends and never removes | `StopHolds` |
| `duplicate-stop-appends.cfg` | a repeated stop_id is a no-op | `AtMostOnce` |
| `hold-runs-calls.cfg` | a hold pauses the stop calls | `NoWriteWhileHeld` |
| `hold-drops-calls.cfg` | a hold never removes calls | `StopHolds` |
| `invalid-plan-disarms.cfg` | an invalid plan installs nothing and leaves the will armed | `InvalidStopKeepsWill` |
| `arm-during-estop.cfg` | no SetWill outside recovery while a stop, latch or chain hold is active | `StopHolds` |
| `grant-before-confirm.cfg` | the latches clear only after ARMED is seen | `GrantLast` |
| `stale-confirm.cfg` | the confirming reply must carry the resumed stop revision | `GrantLast` |
| `resume-stale-revision.cfg` | Resume is refused unless its stop revision is current | `NoSilentResume` |
| `negotiation-assumes-legacy.cfg` | until the first SetWill's outcome is known, the runtime assumes neither regime | `AfterOnShutdownSafe` |
| `regime-lowered.cfg` | a SetWill that would lower the regime is refused | `NoOrdinaryInEpisode` |
| `release-legacy.cfg` | Release is refused outside `enforce` (also sets `on_shutdown: leave`) | `LegacyKeepsExitStop` |
| `on-shutdown-ordinary.cfg` | `on_shutdown` reaches an enforce session as EnterStop | `AfterOnShutdownSafe` |
| `api-open-at-shutdown.cfg` | the shutdown gate refuses every ordinary source | `StopHolds` |
| `required-not-gated.cfg` | policy `required` refuses ordinary actuation until armed (also sets policy `required`) | `RequiredMeansArmed` |

`release-legacy.cfg` sets `on_shutdown: leave` because under `safe_state` the
legacy ladder makes the outputs safe before Release. `required-not-gated.cfg`
sets policy `required` because the rule is idle under any other policy. No
regression drops more than one rule.

`redundant/inhibit-no-disarm.cfg` drops `InhibitDisarms` (a hold disarms the
will) and is expected to pass: while held nothing runs, and the
EnterStop{hold:false} that ends the hold is itself a stop and disarms the will.
The rule is redundant in the model; the RFC can keep it as a second guard.

Each file in `witnesses/` claims something never happens; TLC must refute it,
which shows the behaviour is reachable within these bounds.

| Configuration | Claim refuted | What the trace shows |
| --- | --- | --- |
| `replacement-recovers.cfg` | `NeverReplacementRecovered` | a session fails, a replacement starts, recovery sends SetWill, skips Resume, sees ARMED and clears the latch |
| `retry-after-lost-setwill.cfg` | `NeverRetryAfterLostSetWill` | a SetWill reply is lost, the provider is quarantined, a retry completes and clears the quarantine |
| `retry-after-lost-resume.cfg` | `NeverRetryAfterLostResume` | a Resume reply is lost; the retry's Resume repeats the one already accepted, and recovery completes |
| `retry-after-lost-confirm.cfg` | `NeverRetryAfterLostConfirm` | the confirmation times out; a retry completes |
| `recover-after-stop.cfg` | `NeverRecoveredAfterStop` | a software stop comes during a recovery, which then fails; once the plan is terminal, a later recovery with Resume completes |
| `negotiation-after-lost-reply.cfg` | `NeverNegotiatedAfterLoss` | the first SetWill's reply is lost and a heartbeat reply tells the runtime the regime is enforce |
| `hold-release-with-paused-calls.cfg` | `NeverReleaseWithPausedCalls` | a software stop's calls are pending when the chain holds; the chain releases and the runtime lifts the hold with them still paused (`EpisodeEnds` and `ActionsTerminate` then say they run) |
| `legacy-shutdown-cut.cfg` | `AfterOnShutdownSafeStrict` | the legacy limit: the runtime crashes before the shutdown ladder runs, and a provider without an exit stop keeps `o2` on |
| `shutdown-while-held.cfg` | `AfterOnShutdownSafeButHeld` | the chain holds through shutdown; Release runs nothing and the outputs stay on |
| `shutdown-plan-invalid.cfg` | `AfterOnShutdownSafeButInvalid` | the shutdown plan fails validation: authority is revoked, nothing runs, the outputs stay on |

## Rules adopted from the model

1. **A later stop appends, never removes**, and a hold never removes calls
   (`later-stop-replaces-plan.cfg`, `hold-drops-calls.cfg`).
2. **Resume and the confirmation carry the stop revision.** A Resume or a
   heartbeat reply from before a newer stop or loss does not count
   (`resume-stale-revision.cfg`, `stale-confirm.cfg`); a replacement session
   gets no Resume (`replacement-recovers.cfg`).
3. **No SetWill outside recovery while a stop or latch holds**, a replacement
   and a configuration reload included (`arm-during-estop.cfg`).
4. **A stop's protection ends when recovery re-arms the provider**, at Resume,
   or at SetWill on a new session, not at the last step. A runtime crash in
   between runs the re-armed will while the latches are still set; `StopHolds`
   ends at re-arming for this reason.
5. **SetWill from Legacy arms the will at once**; in Done and Stopped it
   installs a dormant will.
6. **A will with no calls is terminal at once**, so every silence latches the
   runtime.
7. **An observe-regime loss is an event and nothing more.** The model leaves it
   out.
8. **Recovery waits for the last call of a ladder run as ordinary calls.**
9. **Until the first SetWill's outcome is known, the runtime assumes neither
   regime** (`negotiation-assumes-legacy.cfg`, `negotiation-after-lost-reply.cfg`).

## Actions that add no distinct states

`results.txt` lists, for each passing and liveness configuration, how often
each action fires (`-coverage 1`, final report). Actions with 0 distinct new
states:

- `Terminated` (all): the stutter step that lets an exited run end.
- `DupStop` (all with an enforce session): enabled, but a repeated stop_id is a
  no-op. It adds states only in `duplicate-stop-appends.cfg`.
- `DropSnapshot` (all with an enforce session): dropping a heartbeat reply
  that confirms nothing returns to the state before it was made.
- `ReloadObserve` (all with an enforce session): enabled, but
  `RegimeOnlyRises` makes the provider refuse it.
- `LegacyRecover` (all but `MC_legacy_no_exit_stop` and `MC_observe`): with
  a supported provider under `preferred` or `required` recovery takes the
  SetWill path; under `required` with an unsupported provider recovery is never
  attempted.
- `ObserveArm` (all but `MC_observe`): only policy `observe` sends it.
- `RunWillCall` (`MC_empty_will`): the will has no calls.
- In the three configurations without an enforce session
  (`MC_legacy_no_exit_stop`, `MC_observe`, `MC_required_unsupported`), every
  action that needs one: the negotiation, `Silence`, `Heartbeat`, the
  recovery steps and snapshots, `RunWillCall`, `RunStopCall`, `ReleasedExit`,
  `DupStop`, `ReloadObserve`. `Unhang` and `ObserveChainRelease` fire but
  return to a state already seen: neither a stall nor the chain changes
  anything a legacy session acts on. `Silence` stays idle under `observe`
  because an observe loss is not modelled.
- `Accept` (`MC_required_unsupported`): the provider is quarantined from the
  start, so nothing is admitted.
- `ChainTrip`, `ChainReset`, `ObserveChain`, `ObserveChainRelease`
  (`MC_live`): the chain is switched off there.
- `Hang`, `Unhang`, `Heartbeat` (`MC_live_chain`): stalls are switched off,
  so heartbeats stop only when the runtime is gone, and then no heartbeat
  reply arrives.

Nothing checks these counts: unlike `tla/check.py`, there are no pinned counts,
so a reader compares by hand.

## Bounds and what it does not cover

Divergences from the RFC's text, kept on purpose: the model's `Release` does
not wait for a shutdown stop's acknowledgement (the RFC releases when one was
acknowledged or none was due, which is every case the model reaches); a
second software stop is not modelled; and a non-cancelled loss during
recovery ends the recovery at once, with no refused Resume and no
quarantine (the RFC ends it at its next step, with quarantine), and keeps
the software-stop latch, which differs only with more than one provider.

- **Bounds.** One software stop and one chain trip (before shutdown) per run;
  at most four stop ids between two recoveries (`MaxStop`), which these bounds
  never exceed; stop ids and the run history restart at each Resume, which is
  sound because ids are compared only within an epoch; a repeated delivery is
  modelled only for the latest stop. Ordinary calls only turn outputs on, and
  both outputs start on: turning one off cannot break a property here.
- **Two providers.** Not built; a follow-up. Every session variable would
  become a function of the provider, sharing one runtime, and one provider is
  already over a million states. Cross-provider order, the software-stop latch
  clearing once every provider has resumed or been quarantined, and a
  quarantined provider not holding the others are unchecked; with one
  provider, quarantine releases the software-stop latch at once.
- Time. Silence is an action enabled once heartbeats stop; budgets, deadlines
  (rejecting queued work past its deadline), `RESULT_UNKNOWN`, the SIGTERM
  wait, the executor failure count and the timing figures are not modelled.
- A handler that never returns, asynchronous operations a stop must cancel,
  and a provider process that dies on its own: each call is one atomic step,
  and only the runtime crashes.
- Silence while Stopped, except after an invalid plan: a valid plan already
  runs in order, so running the rest at once adds no outcome the model
  distinguishes.
- Transport detail: a request is processed when it is sent; replies of the
  first SetWill and of recovery steps can be lost, and a heartbeat reply can
  arrive late. A lost Release reply, a repeated Release, a lower or conflicting
  stop_id, and plan limits are not modelled.
- A supported provider that rejects an enforcing will (`controller_loss:
  rejected`), SetWill generations beyond the revision, inventory changes,
  provider-internal device invariants, the startup safe state, the device-loss
  re-assert, FAULT mode and its hooks as a separate caller, policy `disabled`,
  outcomes and report contents.
- What an operator did before the loss: the will is static.

## Run it

From the repository root, with Java 11 or later and the `tla2tools.jar` that
`tla/check.py` fetches and checks against `.ci/dependency-pins.yml`:

```sh
java -Djava.io.tmpdir="$TMPDIR" -XX:+UseParallelGC -cp .tla-tools/tla2tools.jar \
  tlc2.TLC -workers 1 -config tools/controller-loss/MC.cfg tools/controller-loss/MC.tla
```

Replace `MC.cfg` with another configuration. Each configuration takes under two and a half minutes with one worker. `results.txt` holds
the last run of every configuration. This model is not part of `just test-tla`
or CI; the RFC's acceptance decides whether it moves into `tla/`.
