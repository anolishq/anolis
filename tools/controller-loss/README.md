# Controller-loss model

Evidence for [the controller-loss RFC](../../docs/rfcs/controller-loss.md).

**Status: non-normative.** `ControllerLoss.tla` is a bounded model of a proposed
design, not of any code: nothing in it is implemented. If the model and the RFC
disagree, that is a defect to triage in one of the two. A passing check says
only that, within these bounds, no reachable state breaks the properties below.

## What it covers

One provider session with two devices, and a will that makes the first device
safe and keeps the second on (`MC.tla`). Around it:

- the session states Legacy, Armed, Lost, Executing, Done, Released and Exited;
- arming, heartbeat silence, a heartbeat that returns before or after the first
  will call, and Resume after an operator's recovery;
- the tree (AUTO entered and left), an operator and FAULT hooks as callers, the runtime's
  controller-loss latch, the software stop with its `safe_state` calls (it
  enters FAULT, and its latch refuses FAULT hooks), and FAULT for reasons
  outside this provider;
- a runtime that stalls (tick thread stuck, rest alive), recovers, crashes, or
  fails the session, and a restart after a failed session;
- orderly shutdown: stopping the tree, `safety.on_shutdown`, Release, and
  closing stdin, with a never-armed provider's own exit stop.

## Properties

| Property | What it says |
| --- | --- |
| `OnlyWillActsAfterLoss` | From a loss until recovery, only the will and `safe_state` calls change an output. |
| `StopHolds` | An output a `safe_state` call made safe stays safe until a recovery. |
| `LegacyKeepsExitStop` | A provider that never accepted a will keeps its own exit stop. |
| `AfterOnShutdownSafe` | Once `on_shutdown: safe_state` has run, every output stays safe. |
| `ShutdownLeavesSafe` | An orderly shutdown under `on_shutdown: safe_state` ends with every output safe. |

Each rule of the RFC under test is a constant. `MC.cfg` sets each as the RFC
does. Each file in `regressions/` drops one rule, and the check should then
fail. `release-legacy.cfg` also sets `on_shutdown: leave`, the setting under
which the rule matters: under `safe_state` the shutdown's own calls make the
outputs safe first.

| Configuration | Rule dropped | Fails |
| --- | --- | --- |
| `no-cancel.cfg` | a `safe_state` call cancels the will's pending calls for its device | `StopHolds` |
| `no-suppress.cfg` | a `safe_state` call takes its device out of the armed will | `StopHolds` |
| `hooks-marked-safe.cfg` | FAULT hooks do not carry the `safe_state` mark | `OnlyWillActsAfterLoss` |
| `release-legacy.cfg` | Release is refused by a never-armed session | `LegacyKeepsExitStop` |
| `provider-keeps-authority.cfg` | the provider refuses ordinary calls from the moment of loss | `OnlyWillActsAfterLoss` |
| `on-shutdown-unmarked.cfg` | `on_shutdown`'s calls carry the `safe_state` mark | `AfterOnShutdownSafe` (and `ShutdownLeavesSafe` alone) |
| `arm-during-estop.cfg` | no provider is armed while the software stop is latched, a replacement included | `StopHolds` |
| `api-open-at-shutdown.cfg` | the operator's API, clearing the software stop included, closes before `on_shutdown` runs | `StopHolds` |

Three of these rules came from the model, or from probing it in review, not
the RFC's first text:
`no-suppress.cfg` (without it, a software stop followed by a runtime crash makes
the provider run its whole will on EOF, and the will turns the kept-on device
back on), `arm-during-estop.cfg` and `api-open-at-shutdown.cfg`.

`results.txt` also lists, for `MC.cfg`, how often each action fires
(`-coverage 1`). Every action generates states. `Hook` adds no new distinct
states: every step of it that changes an output is also an enabled `Operator`
step with the same result. Nothing checks these counts: unlike `tla/check.py`,
there are no pinned counts and no witnesses, so a reader compares by hand.

## What it does not cover

- Time. Heartbeat silence is an action enabled once heartbeats stop, delays are
  the order of the will's calls, and budgets, timeouts and the SIGTERM wait are
  not modelled. The timing bounds in the RFC are arithmetic, not checked here.
- More than one provider, and order across providers.
- SIGTERM, a lost Release reply, `report_only`, quarantine, coverage, report
  contents and incident numbers, and the session scheduler.
- Partial ladders: the software stop and `on_shutdown` reach every device.
- What an operator did before the loss: the will is static (see the RFC).
- What a FAULT hook or a will call does beyond setting an output to safe or on.
- Liveness: nothing here says that a loss is ever detected or a will ever runs.

## Run it

From the repository root, with Java 11 or later and the `tla2tools.jar` that
`tla/check.py` fetches and checks against `.ci/dependency-pins.yml`:

```sh
java -Djava.io.tmpdir="$TMPDIR" -XX:+UseParallelGC -cp .tla-tools/tla2tools.jar \
  tlc2.TLC -workers 1 -config tools/controller-loss/MC.cfg tools/controller-loss/MC.tla
```

Replace `MC.cfg` with a file in `regressions/` to run a regression.
`results.txt` holds the last run of every configuration. This model is not
part of `just test-tla` or CI; the RFC's acceptance decides whether it moves
into `tla/`.
