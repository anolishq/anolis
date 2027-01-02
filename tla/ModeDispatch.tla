---------------------------- MODULE ModeDispatch ----------------------------
EXTENDS TLC
(***************************************************************************)
(* A bounded model of how mode transitions, behavior-tree dispatch, hooks  *)
(* and the software-stop latch interleave in the anolis runtime.           *)
(*                                                                         *)
(* It is a model of a design, not of the code, and a passing check says    *)
(* nothing about the C++. See README.md for what is and is not modelled.   *)
(***************************************************************************)
CONSTANTS
    Ops,      \* ordinary callers of set_mode
    HookAt    \* "before" or "after": where the leave-AUTO hook is declared

Modes == {"IDLE", "MANUAL", "AUTO", "FAULT"}
Fault == "f"
Callers == Ops \cup {Fault}

\* The ordinary transition table (mode_manager.cpp is_valid_transition).
Ordinary == {<<"MANUAL", "AUTO">>, <<"AUTO", "MANUAL">>,
             <<"MANUAL", "IDLE">>, <<"IDLE", "MANUAL">>,
             <<"FAULT", "MANUAL">>}

VARIABLES
    mode,        \* committed runtime mode
    output,      \* "safe" or "driven": the actuator the tree commands
    latched,     \* software-stop latch
    laddered,    \* the stop's ladder has run since it engaged
    hookless,    \* a restart left no leave-AUTO hook covering an output
    pc,          \* per caller: "idle", "before", "commit", "after"
    from,        \* per caller: the mode its before-hooks were chosen for
    target,      \* per caller: the requested mode
    prev,        \* per caller: the mode it actually committed from
    tree,        \* "idle", "node", "wait"
    faultLost,   \* history: a FAULT request ended without FAULT committing
    faultSeen,   \* per caller: the mark the recovery guard reads (#774)
    faultSince,  \* history, per caller: a FAULT was requested since this request began
    autoWhileLatched, \* history: AUTO was committed while the stop latch held
    askStale,    \* per asker: its stop mark is stale (#1196, #1200)
    staleActed,  \* history: something asked for before a stop acted after it
    stopFaulted  \* the stop has made its own request for FAULT

vars == <<mode, output, latched, laddered, hookless, pc, from, target, prev,
          tree, faultLost, faultSeen, faultSince, autoWhileLatched,
          askStale, staleActed, stopFaulted>>

\* The ordinary callers are alike, so TLC keeps one state of each pair that
\* differs only by which of them is which (SYMMETRY in the passing
\* configurations; tools/kernel/explore does the same).
Symmetry == Permutations(Ops)

\* Whoever asks takes a stop mark: an ordinary caller as its request begins,
\* the tree as its tick starts (i_actuation_latch.hpp). A FAULT request
\* moves away from actuation and takes none that is judged.
Askers == Ops \cup {"tree"}
markVars == <<askStale, staleActed>>
\* An asker that holds a mark now.
Asking(h) == IF h = "tree" THEN tree # "idle" ELSE pc[h] \in {"before", "commit"}

-----------------------------------------------------------------------------
(* The guards under test. Each is replaced in a regression configuration   *)
(* by the behaviour of a past or suspected bug.                            *)

\* What a mark was taken for no longer acts: a stop has come since, or the one
\* that held then has been cleared (IActuationLatch::is_stale, #1196, #1200).
\* A stop does not engage while the latch holds here, so a mark in use at a
\* clear was taken before the stop (and is stale already) or while it held (and
\* is stale now): one bit per asker, set by both, is is_stale's answer.
IsStale(h) == askStale[h]
\* An actuating call and a move toward actuation are refused when stale.
StaleRefused(h) == IsStale(h)
\* Before #1200: the mark is not judged.
StaleIgnored(h) == FALSE

\* A transition out of AUTO has started and not yet finished its commit.
LeavingAuto ==
    \E c \in Callers : pc[c] \in {"before", "commit"}
                       /\ from[c] = "AUTO" /\ target[c] # "AUTO"

FaultPending == pc[Fault] \in {"before", "commit"}

\* Checked with the provider's turn held, immediately before dispatch.
TreeMayDispatch == mode = "AUTO" /\ ~LeavingAuto /\ ~latched /\ ~StaleRefused("tree")
\* #762: only the latch was re-checked before dispatch.
TreeDispatchLatchOnly == ~latched
\* Without the e-stop re-check before dispatch.
TreeDispatchNoLatch == mode = "AUTO" /\ ~LeavingAuto
\* Re-checks the mode but ignores a transition still in progress.
TreeDispatchModeOnly == mode = "AUTO" /\ ~latched

\* Gates a transition into AUTO re-judges at commit (#239).
AutoGate(c) == target[c] = "AUTO" => (~hookless /\ ~latched)
AutoGateAbsent(c) == TRUE
\* Without the e-stop half of the gate (install_estop_auto_gate).
AutoGateNoLatch(c) == target[c] = "AUTO" => ~hookless

\* A transition out of AUTO, to MANUAL or FAULT, is running its after-hooks.
LeaveAutoAfterRunning == \E c \in Callers : pc[c] = "after" /\ prev[c] = "AUTO"
\* Only an ordinary transition out of AUTO holds the window.
LeaveAutoAfterRunningOrdinaryOnly == \E c \in Ops : pc[c] = "after" /\ prev[c] = "AUTO"

\* #776: IDLE is not entered while an after-hook leaving AUTO has yet to run,
\* since the IDLE gate would refuse its call. Judged at the request and again
\* at the commit: the mode can go MANUAL -> AUTO -> MANUAL in between.
IdleMayStart(t) == t = "IDLE" => ~LeaveAutoAfterRunning
IdleMayCommit(t) == IdleMayStart(t)
\* #776 as found: nothing held IDLE back.
IdleIgnoresAfterHooks(t) == TRUE
\* A fix that missed AUTO -> FAULT.
IdleIgnoresFaultAfterHooks(t) == t = "IDLE" => ~LeaveAutoAfterRunningOrdinaryOnly

\* A transition toward actuation (mode_manager.cpp moves_toward_actuation).
TowardActuation(f, t) == t = "AUTO" \/ (t = "MANUAL" /\ f \in {"FAULT", "IDLE"})

\* A transition toward actuation overtaken by a FAULT request does not commit
\* (#774, #775). The mark is set on every transition in progress (see
\* MarkOnFaultRequest), and judged only for one toward actuation.
RecoveryMayCommit(c) == ~(faultSeen[c] /\ TowardActuation(from[c], target[c]))
\* #774 as found: the FAULT request was a no-op and the recovery committed.
RecoveryIgnoresFault(c) == TRUE
\* Refusing every overtaken transition, leaving AUTO included.
OvertakenRefusesAll(c) == ~faultSeen[c]

\* A hook's call meets the stop latch like any actuating call: it is refused
\* while the latch holds (call_router.cpp latch_holds; makes_safe exempts a
\* hook leaving AUTO from the stale check only).
HookMayCall == ~latched
\* Hooks exempt from the latch, as the model had them.
HookIgnoresLatch == TRUE

\* The IDLE gate refuses a call in IDLE, but not a hook's call on a change to
\* FAULT (CallRequest::sent_in_any_mode, #1207). The hook here leaves AUTO, so
\* it is not one of the leaving hooks that the gate still holds.
IdleGate(c) == c = Fault \/ mode # "IDLE"
\* Before #1207: the gate refuses every hook's call in IDLE.
IdleGateAll(c) == mode # "IDLE"

\* The ladder turns the output off in any mode: with the declared safe state's
\* calls and the calls of every hook that matches `to: FAULT`, which the stop
\* makes itself whatever their `from` (#251, #1195, #1205, #1211).
LadderDrives == TRUE
\* Before #1205, with a safe state that drives no output: the hooks were those of
\* the stop's own change to FAULT, chosen for the mode, and none in FAULT, where
\* that change is a no-op.
LadderDrivesOnEntry == mode = "AUTO"

\* A move toward actuation whose request is stale does not commit (the stale
\* request gate, actuation_gate.cpp).
FreshMayCommit(c) == ~(TowardActuation(from[c], target[c]) /\ StaleRefused(c))

OrdinaryMayCommit(c) == mode = from[c] /\ ~FaultPending /\ AutoGate(c) /\ IdleMayCommit(target[c])
                        /\ RecoveryMayCommit(c) /\ FreshMayCommit(c)
\* #763: an ordinary transition could commit during a pending FAULT. With the
\* code's rules a FAULT request also marks it, which stops it as well, so
\* dropping this guard alone breaks nothing (see README.md).
OrdinaryIgnoresFault(c) == mode = from[c] /\ AutoGate(c) /\ IdleMayCommit(target[c]) /\ RecoveryMayCommit(c)
                           /\ FreshMayCommit(c)

FaultMayCommit(c) == TRUE
\* #528: a concurrent change made the FAULT refuse.
FaultRefusesConcurrent(c) == mode = from[c]

-----------------------------------------------------------------------------
Init ==
    /\ mode \in {"MANUAL", "AUTO"}
    /\ output = "safe"
    /\ latched = FALSE
    /\ laddered = FALSE
    /\ hookless = FALSE
    /\ pc = [c \in Callers |-> "idle"]
    /\ from = [c \in Callers |-> mode]
    /\ target = [c \in Callers |-> mode]
    /\ prev = [c \in Callers |-> mode]
    /\ tree = "idle"
    /\ faultLost = FALSE
    /\ faultSeen = [c \in Callers |-> FALSE]
    /\ faultSince = [c \in Callers |-> FALSE]
    /\ autoWhileLatched = FALSE
    /\ askStale = [h \in Askers |-> FALSE]
    /\ staleActed = FALSE
    /\ stopFaulted = FALSE

Begin(c, t) ==
    /\ pc[c] = "idle"
    /\ pc' = [pc EXCEPT ![c] = "before"]
    /\ from' = [from EXCEPT ![c] = mode]
    /\ target' = [target EXCEPT ![c] = t]
    /\ UNCHANGED <<mode, output, latched, laddered, hookless, prev, tree, faultLost, autoWhileLatched, stopFaulted>>

\* Refused at the request while a FAULT is pending; one already in flight when
\* the FAULT starts is refused at its commit instead. This mirrors the code and
\* no invariant depends on it: hooks on entering AUTO do not actuate here, and
\* the hazard it guards against is theirs.
RequestOrdinary(c) ==
    /\ ~FaultPending
    /\ \E t \in Modes : <<mode, t>> \in Ordinary /\ IdleMayStart(t) /\ Begin(c, t)
    /\ faultSeen' = [faultSeen EXCEPT ![c] = FALSE]
    /\ faultSince' = [faultSince EXCEPT ![c] = FALSE]
    /\ askStale' = [askStale EXCEPT ![c] = FALSE]
    /\ UNCHANGED staleActed

\* Every FAULT request is counted, in any mode, and every transition in
\* progress when it is made is marked by it: the code counts FAULT requests
\* against each transition and judges the count at commit (#774, #775).
RecoveryInFlight(x) == pc[x] \in {"before", "commit"} /\ from[x] = "FAULT"
FaultRequestSince == [x \in Callers |-> faultSince[x] \/ RecoveryInFlight(x)]
MarkOnFaultRequest == [x \in Callers |-> faultSeen[x] \/ pc[x] # "idle"]
\* Only a recovery from FAULT is marked, as the model had it.
MarkOnFaultRequestRecoveriesOnly == [x \in Callers |-> faultSeen[x] \/ RecoveryInFlight(x)]
\* A fix that counts only a FAULT request made in FAULT.
MarkOnFaultRequestNotCounted == faultSeen

\* The stop's own FAULT request is counted like any other (#774, #1222).
StopFaultSeen == MarkOnFaultRequest
\* One that marks nothing: a recovery in flight commits after it.
StopFaultSeenNothing == faultSeen

RequestFault ==
    /\ mode # "FAULT"
    /\ Begin(Fault, "FAULT")
    /\ faultSeen' = MarkOnFaultRequest
    /\ faultSince' = FaultRequestSince
    /\ UNCHANGED markVars

\* set_mode(FAULT) in FAULT is a no-op that returns at once, but still counts.
RequestFaultInFault ==
    /\ mode = "FAULT"
    /\ pc[Fault] = "idle"
    /\ faultSeen' = MarkOnFaultRequest
    /\ faultSince' = FaultRequestSince
    /\ UNCHANGED <<mode, output, latched, laddered, hookless, pc, from, target, prev, tree, faultLost, autoWhileLatched, stopFaulted>>
    /\ UNCHANGED markVars

\* A before-hook is chosen by the snapshot taken at the request. Its call goes
\* through the router too, and meets the IDLE gate if another exit from AUTO
\* has since run and IDLE was entered.
RunBefore(c) ==
    /\ pc[c] = "before"
    /\ pc' = [pc EXCEPT ![c] = "commit"]
    /\ output' = IF HookAt = "before" /\ from[c] = "AUTO" /\ target[c] # "AUTO" /\ IdleGate(c)
                    /\ HookMayCall
                 THEN "safe" ELSE output
    /\ UNCHANGED <<mode, latched, laddered, hookless, from, target, prev, tree, faultLost, autoWhileLatched, faultSeen, faultSince, stopFaulted>>
    /\ UNCHANGED markVars

\* A mark is dead once its asker has committed, been refused or ended: it is
\* reset then, here and in tools/kernel/explore alike.
DropMark(h) == askStale' = [askStale EXCEPT ![h] = FALSE]

CommitOrdinary(c) ==
    /\ pc[c] = "commit"
    /\ IF OrdinaryMayCommit(c)
       THEN /\ mode' = target[c]
            /\ prev' = [prev EXCEPT ![c] = mode]
            /\ pc' = [pc EXCEPT ![c] = "after"]
            /\ autoWhileLatched' = (autoWhileLatched \/ (target[c] = "AUTO" /\ latched))
            /\ faultLost' = (faultLost \/ faultSince[c])
            /\ staleActed' = (staleActed \/ (TowardActuation(from[c], target[c]) /\ IsStale(c)))
       ELSE /\ pc' = [pc EXCEPT ![c] = "idle"]
            /\ UNCHANGED <<mode, prev, autoWhileLatched, faultLost, staleActed>>
    /\ DropMark(c)
    /\ UNCHANGED <<output, latched, laddered, hookless, from, target, tree, faultSeen, faultSince, stopFaulted>>

CommitFault ==
    /\ pc[Fault] = "commit"
    \* The stop committed FAULT while this one ran its before-hooks: it returns at
    \* once, without after-callbacks (mode_manager.cpp, "a concurrent FAULT entry
    \* already committed").
    /\ IF mode = "FAULT"
       THEN /\ pc' = [pc EXCEPT ![Fault] = "idle"]
            /\ UNCHANGED <<mode, prev, faultLost>>
       ELSE IF FaultMayCommit(Fault)
       THEN /\ mode' = "FAULT"
            /\ prev' = [prev EXCEPT ![Fault] = mode]
            /\ pc' = [pc EXCEPT ![Fault] = "after"]
            /\ UNCHANGED faultLost
       ELSE /\ pc' = [pc EXCEPT ![Fault] = "idle"]
            /\ faultLost' = TRUE
            /\ UNCHANGED <<mode, prev>>
    /\ UNCHANGED <<output, latched, laddered, hookless, from, target, tree, autoWhileLatched, faultSeen, faultSince, stopFaulted>>
    /\ UNCHANGED markVars

\* An after-hook is chosen by the mode actually committed from. Its call goes
\* through the router, whose IDLE gate refuses it (#776).
RunAfter(c) ==
    /\ pc[c] = "after"
    /\ pc' = [pc EXCEPT ![c] = "idle"]
    /\ output' = IF HookAt = "after" /\ prev[c] = "AUTO" /\ target[c] # "AUTO" /\ IdleGate(c)
                    /\ HookMayCall
                 THEN "safe" ELSE output
    /\ UNCHANGED <<mode, latched, laddered, hookless, from, target, prev, tree, faultLost, autoWhileLatched, faultSeen, faultSince, stopFaulted>>
    /\ UNCHANGED markVars

\* The tick reads the mode once, then runs its nodes with no further check.
TickStart ==
    /\ tree = "idle"
    /\ mode = "AUTO"
    /\ tree' = "node"
    /\ askStale' = [askStale EXCEPT !["tree"] = FALSE]
    /\ UNCHANGED staleActed
    /\ UNCHANGED <<mode, output, latched, laddered, hookless, pc, from, target, prev, faultLost, autoWhileLatched, faultSeen, faultSince, stopFaulted>>

\* A node has entered the router and now waits for its provider's turn.
NodeWaits ==
    /\ tree = "node"
    /\ tree' = "wait"
    /\ UNCHANGED <<mode, output, latched, laddered, hookless, pc, from, target, prev, faultLost, autoWhileLatched, faultSeen, faultSince, stopFaulted>>
    /\ UNCHANGED markVars

\* The provider's turn is held from the check to the send, and a hook's call
\* takes a turn of its own (#1117), so one step can stand for a call's check and
\* send: a hook's own call is ordered after this one.
\* The tick then has another node to run, or it ends.
Dispatch ==
    /\ tree = "wait"
    /\ output' = IF TreeMayDispatch THEN "driven" ELSE output
    /\ staleActed' = (staleActed \/ (TreeMayDispatch /\ IsStale("tree")))
    /\ tree' \in {"node", "idle"}
    \* A tick that ends drops its mark; one that runs another node keeps it.
    /\ IF tree' = "idle" THEN DropMark("tree") ELSE UNCHANGED askStale
    /\ UNCHANGED <<mode, latched, laddered, hookless, pc, from, target, prev, faultLost, autoWhileLatched, faultSeen, faultSince, stopFaulted>>

\* A restart that leaves AUTO uncovered. The branch that does this during AUTO
\* faults the runtime and is not modelled.
RestartDropsHook ==
    /\ ~hookless
    /\ mode # "AUTO"
    /\ hookless' = TRUE
    /\ UNCHANGED <<mode, output, latched, laddered, pc, from, target, prev, tree, faultLost, autoWhileLatched, faultSeen, faultSince, stopFaulted>>
    /\ UNCHANGED markVars

\* The stop's own set_mode(FAULT), in one step: counted, marking every
\* transition in progress, and committed, or a no-op in FAULT. Its hooks make no
\* calls: the runtime's hook callbacks return at once for a FAULT the stop enters
\* (entering_fault_on_this_thread), since the stop makes those calls itself. So
\* it has no before- or after-phase here. A FAULT of the tree's in flight then finds FAULT
\* committed at its own commit.
StopFault ==
    /\ mode' = "FAULT"
    /\ faultSeen' = StopFaultSeen
    /\ faultSince' = FaultRequestSince
    /\ stopFaulted' = TRUE

\* The stop is counted, so every mark in use from before it is stale. A pressed
\* stop makes its calls first and requests FAULT after them (StopEntersFault);
\* an observed one latches and enters FAULT at once, and makes its calls after
\* (#1197).
EngageStop ==
    /\ ~latched
    /\ latched' = TRUE
    /\ askStale' = [h \in Askers |-> askStale[h] \/ Asking(h)]
    /\ UNCHANGED staleActed
    /\ \/ UNCHANGED <<mode, faultSeen, faultSince, stopFaulted>>
       \/ StopFault
    /\ UNCHANGED <<output, laddered, hookless, pc, from, target, prev, tree, faultLost, autoWhileLatched>>

RunLadder ==
    /\ latched /\ ~laddered
    /\ laddered' = TRUE
    /\ output' = IF LadderDrives THEN "safe" ELSE output
    /\ UNCHANGED <<mode, latched, hookless, pc, from, target, prev, tree, faultLost, autoWhileLatched, faultSeen,
                   faultSince, stopFaulted>>
    /\ UNCHANGED markVars

\* A pressed stop, its calls made, requests FAULT. Until then the mode can still
\* read AUTO, and only the latch keeps the tree's calls out.
StopEntersFault ==
    /\ latched /\ laddered /\ ~stopFaulted
    /\ StopFault
    /\ UNCHANGED <<output, latched, laddered, hookless, pc, from, target, prev, tree, faultLost, autoWhileLatched>>
    /\ UNCHANGED markVars

\* A clear waits for a press's turn, which it keeps until its FAULT entry is done
\* (SafeStateController::clear). An observed stop enters FAULT as it latches here;
\* in the runtime no clear comes first, as the clear guard holds it (README.md).
ClearStop ==
    /\ latched /\ laddered /\ stopFaulted
    /\ latched' = FALSE
    /\ laddered' = FALSE
    /\ stopFaulted' = FALSE
    \* A mark in use now was taken before the stop or while it held: stale.
    /\ askStale' = [h \in Askers |-> askStale[h] \/ Asking(h)]
    /\ UNCHANGED staleActed
    /\ UNCHANGED <<mode, output, hookless, pc, from, target, prev, tree, faultLost, autoWhileLatched, faultSeen, faultSince>>

Next ==
    \/ \E c \in Ops : RequestOrdinary(c) \/ CommitOrdinary(c)
    \/ RequestFault \/ RequestFaultInFault
    \/ CommitFault
    \/ \E c \in Callers : RunBefore(c) \/ RunAfter(c)
    \/ TickStart \/ NodeWaits \/ Dispatch
    \/ RestartDropsHook
    \/ EngageStop \/ RunLadder \/ StopEntersFault \/ ClearStop

-----------------------------------------------------------------------------
TypeOK ==
    /\ mode \in Modes
    /\ output \in {"safe", "driven"}
    /\ tree \in {"idle", "node", "wait"}

\* Nothing is in flight: no tick, no transition, and no stop whose ladder has
\* yet to run. A hook the latch refuses leaves the output to the ladder, so the
\* stop has to finish as well (kernel RFC D5).
Settled == tree = "idle" /\ (\A c \in Callers : pc[c] = "idle") /\ (latched => laddered)
\* Settled without waiting for the stop, as the model had it.
SettledIgnoringStop == tree = "idle" /\ \A c \in Callers : pc[c] = "idle"

\* Once everything has settled outside AUTO, the leave-AUTO hook or the stop's
\* ladder has the last word: no tree command landed after it (#762, #763).
SafeWhenSettledOutsideAuto == (Settled /\ mode # "AUTO") => output = "safe"

\* A FAULT request is never lost: one that reaches its commit is not refused
\* (#528), and one made in FAULT is not overtaken by a recovery (#774).
FaultAlwaysCommits == ~faultLost

\* AUTO is never entered without a hook covering it (#239).
NoAutoWhenHookless == ~(mode = "AUTO" /\ hookless)

\* AUTO is never entered while the stop latch holds.
NoAutoEntryWhileLatched == ~autoWhileLatched

\* After the stop's ladder has run, nothing drives the output until it clears.
SafeWhileStopHolds == (latched /\ laddered) => output = "safe"

\* K3: restoring permission after a stop admits nothing that was asked for
\* before it and still waits: no tree call and no move toward actuation acts
\* on a stale mark (#1196, #1200).
NothingFromBeforeAStopActs == ~staleActed

-----------------------------------------------------------------------------
(* Reachability witnesses: each must be violated, or the model is vacuous. *)
NeverDriven == output # "driven"
NeverFaultFromAuto == ~(mode = "FAULT" /\ prev[Fault] = "AUTO" /\ pc[Fault] = "after")
NeverStopHolds == ~(latched /\ laddered)
NeverHookless == ~hookless
\* The tree's FAULT reaches its commit with FAULT already committed by the stop.
NeverFaultFindsFault == ~(pc[Fault] = "commit" /\ mode = "FAULT")
\* An observed stop has entered FAULT and not yet made its calls (#1197).
NeverFaultBeforeLadder == ~(stopFaulted /\ ~laddered)

=============================================================================
