---------------------------- MODULE ControllerLoss ----------------------------
(* A bounded model of revision 3 of the controller-loss design in            *)
(* docs/rfcs/controller-loss.md: one provider session at a time, its regime, *)
(* will and stop plan, the runtime's controller-loss latch, software stop,   *)
(* stop-chain hold and fail-closed recovery, crashes, stalls, failed and     *)
(* replaced sessions, and orderly shutdown. Non-normative; README.md says    *)
(* what it leaves out.                                                       *)
EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS
    Out,                \* the outputs: functions of one device on the one provider
    Will,               \* the will: a sequence of [o |-> output, v |-> "Safe" or "On"]
    Ladder,             \* the software stop's and on_shutdown's ladder: outputs, each set "Safe"
    LegacyStopsOnExit,  \* the provider's own exit stop, as sparkfun and adafruit have today
    OnShutdown,         \* safety.on_shutdown: "safe_state" or "leave"
    Policy,             \* controller_loss.policy: "disabled", "observe", "preferred", "required"
    Supported,          \* the provider advertises supports_will
    \* Rules under test. The passing configurations set each to TRUE; a
    \* regression configuration sets one to FALSE.
    ProviderRevokes,    \* the provider refuses ordinary calls from the moment of loss
    DispatchRechecks,   \* authority is checked when a queued call is dispatched, not on receipt
    StopSupersedes,     \* EnterStop with calls supersedes the will (pending calls and the armed will)
    InhibitDisarms,     \* EnterStop with no calls (the stop-chain hold) disarms the will too
    EofRunsPlan,        \* on EOF in Stopped, the plan's calls left run at once
    StopPlansMerge,     \* a later EnterStop keeps the calls left of an earlier one (rev3 text: replaces them)
    NoArmDuringStop,    \* no SetWill outside recovery while a stop, latch or chain hold is active
    GrantAfterConfirm,  \* the runtime clears its latch only after it has seen ARMED
    RegimeOnlyRises,    \* a SetWill that would lower the regime is refused
    ReleaseRefusedInLegacy, \* Release is refused by a legacy or observe session
    ShutdownUsesStop,   \* on_shutdown reaches an enforce session as EnterStop, not as ordinary calls
    ApiClosedAtShutdown,\* the shutdown gate refuses every ordinary source from the start of an orderly stop
    RequiredGates,      \* under policy required, no ordinary actuation unless the runtime saw the session armed
    ResumeNamesEpisode  \* Resume is refused if an episode began after the recovery's SetWill

Values == {"Safe", "On"}
Kinds == {"Ordinary", "Ladder", "Will", "Stop"}
Calls == [o : Out, v : Values, k : Kinds]
Tags == {"Ordinary", "Will", "Stop", "WillInStop"}
PStates == {"Legacy", "Armed", "Lost", "Executing", "Stopped", "Done", "Released", "Exited"}
StopAccepting == {"Armed", "Lost", "Executing", "Done", "Stopped"}

VARIABLES
    \* the runtime
    rt,          \* "Running", "Hung" (heartbeats stall, the API still takes calls), "Gone" (crashed)
    shut,        \* orderly stop: "none", "gate", "stopping", "released", "done"
    latch,       \* the runtime's controller-loss latch on this provider
    estop,       \* the runtime's software-stop latch
    quarantined, \* the provider is blocked after a failed recovery or an unmet policy
    known,       \* the regime the runtime has seen acknowledged: "legacy" or "enforce"
    rec,         \* recovery step: "none", "setwill", "willok", "resume", "confirm"
    chain,       \* the physical stop chain is holding
    held,        \* the runtime has sent the empty EnterStop for this hold
    ladder,      \* the runtime's ladder calls not yet queued, for a legacy session
    \* the provider session; a replacement process starts them afresh
    ps,          \* the session's state
    regime,      \* "legacy", "observe", "enforce": set once and only raised
    willSet,     \* a will is installed
    armedWill,   \* the will runs on the next loss
    pending,     \* will or stop calls not yet run, in order
    started,     \* a will call has started in this episode
    episode,     \* an episode (a loss or a stop) is open and not yet resumed or cancelled
    unseen,      \* the provider declared a loss the runtime has not yet seen
    newEp,       \* an episode began after the current recovery's SetWill
    stdin,       \* "open" or "closed"
    q,           \* the provider's execution queue for ordinary calls (at most one)
    \* the device
    out,         \* each output's value
    \* history, for the properties only
    stopPlan,    \* outputs a stop or a ladder has covered, until a recovery re-arms
    writers,     \* who changed an output while an episode was open
    exitOK,      \* every legacy or observe session so far exited through its exit stop
    shutReached, \* on_shutdown found a live session
    silentResume \* a Resume closed an episode the runtime had not seen

rtVars == <<rt, shut, latch, estop, quarantined, known, rec, chain, held, ladder>>
sessVars == <<ps, regime, willSet, armedWill, pending, started, episode, unseen, newEp, stdin, q>>
ghostVars == <<stopPlan, writers, exitOK, shutReached, silentResume>>
vars == <<rtVars, sessVars, out, ghostVars>>

\* ---- helpers --------------------------------------------------------------
WillCalls == [i \in 1..Len(Will) |-> [o |-> Will[i].o, v |-> Will[i].v, k |-> "Will"]]
PlanCalls(p) == [i \in 1..Len(p) |-> [o |-> p[i], v |-> "Safe", k |-> "Stop"]]
Outs(s) == {s[i].o : i \in DOMAIN s}
PlanOuts(p) == {p[i] : i \in DOMAIN p}
ArmedWillCalls == IF armedWill THEN WillCalls ELSE <<>>
AllSafe(o) == \A x \in Out : o[x] = "Safe"

\* A will call that runs while the session is Stopped is tagged apart.
Tag(k) == CASE k = "Will" /\ ps = "Stopped" -> "WillInStop"
            [] k = "Ladder" -> "Ordinary"
            [] OTHER -> k

Write(c) ==
    /\ out' = [out EXCEPT ![c.o] = c.v]
    /\ writers' = IF episode THEN writers \cup {Tag(c.k)} ELSE writers

\* Run a list of calls at once, as EOF without a release and Release do.
RunList(list) ==
    /\ out' = [o \in Out |->
                 LET mine == SelectSeq(list, LAMBDA c : c.o = o)
                 IN IF mine = <<>> THEN out[o] ELSE mine[Len(mine)].v]
    /\ writers' = IF episode THEN writers \cup {Tag(list[i].k) : i \in DOMAIN list}
                             ELSE writers

\* Provider-side authority for an ordinary call, at dispatch.
Authorised ==
    CASE ps \in {"Legacy", "Armed"} -> TRUE
      [] ps \in {"Lost", "Executing", "Done"} -> ~ProviderRevokes
      [] OTHER -> FALSE

\* The runtime's admission decision for every ordinary source (API, tree,
\* FAULT hooks, workers): the latches, quarantine, policy and shutdown gate.
RtPermits ==
    /\ IF ApiClosedAtShutdown THEN shut = "none" ELSE shut \in {"none", "gate", "stopping"}
    /\ rt \in {"Running", "Hung"}
    /\ ~latch /\ ~estop /\ ~quarantined
    /\ (RequiredGates /\ Policy = "required") => known = "enforce"

IntendEnforce == Supported /\ Policy \in {"preferred", "required"}
HeartbeatsStopped == rt \in {"Hung", "Gone"}
EofSeen == rt = "Gone" \/ stdin = "closed"
Live == shut = "none"

\* A legacy or observe session leaves through its exit stop.
ExitCheck ==
    exitOK' = (exitOK /\ ((regime # "enforce" /\ LegacyStopsOnExit) => AllSafe(out')))

\* EnterStop{plan}, accepted: atomic on receipt. Authority revoked, the will
\* superseded, the plan stored; the provider then runs the plan's calls.
StopEffect(plan) ==
    LET disarm   == IF plan = <<>> THEN InhibitDisarms ELSE StopSupersedes
        oldStop  == SelectSeq(pending, LAMBDA c : c.k = "Stop")
        oldWill  == SelectSeq(pending, LAMBDA c : c.k = "Will")
        new      == PlanCalls(plan)
        ran      == stopPlan \ Outs(oldStop)
        stopPart == IF StopPlansMerge
                      THEN oldStop \o SelectSeq(new, LAMBDA c : c.o \notin Outs(oldStop))
                      ELSE SelectSeq(new, LAMBDA c : c.o \notin ran)
    IN /\ pending' = (IF disarm THEN <<>> ELSE oldWill) \o stopPart
       /\ armedWill' = (armedWill /\ ~disarm)
       /\ ps' = "Stopped"
       /\ episode' = TRUE
       /\ newEp' = TRUE
       /\ unseen' = FALSE
       /\ stopPlan' = stopPlan \cup PlanOuts(plan)

FreshSession ==
    /\ ps' = "Legacy" /\ regime' = "legacy" /\ willSet' = FALSE /\ armedWill' = FALSE
    /\ pending' = <<>> /\ started' = FALSE /\ episode' = FALSE /\ unseen' = FALSE
    /\ newEp' = FALSE /\ stdin' = "open" /\ q' = <<>>

Init ==
    /\ rt = "Running" /\ shut = "none" /\ latch = FALSE /\ estop = FALSE
    /\ quarantined = (Policy = "required" /\ ~Supported)
    /\ known = "legacy" /\ rec = "none" /\ chain = FALSE /\ held = FALSE /\ ladder = <<>>
    /\ ps = "Legacy" /\ regime = "legacy" /\ willSet = FALSE /\ armedWill = FALSE
    /\ pending = <<>> /\ started = FALSE /\ episode = FALSE /\ unseen = FALSE
    /\ newEp = FALSE /\ stdin = "open" /\ q = <<>>
    /\ out \in [Out -> Values]
    /\ stopPlan = {} /\ writers = {} /\ exitOK = TRUE /\ shutReached = FALSE
    /\ silentResume = FALSE

\* ---- arming outside recovery -----------------------------------------------
\* SetWill{enforce} to a fresh session: Legacy -> Armed, the regime raised.
InitialArm ==
    /\ Live /\ rt = "Running" /\ rec = "none" /\ ps = "Legacy" /\ stdin = "open"
    /\ IntendEnforce /\ known = "legacy"
    /\ NoArmDuringStop => (~latch /\ ~estop /\ ~chain)
    /\ ps' = "Armed" /\ regime' = "enforce" /\ willSet' = TRUE /\ armedWill' = TRUE
    /\ known' = "enforce"
    /\ UNCHANGED <<rt, shut, latch, estop, quarantined, rec, chain, held, ladder,
                   pending, started, episode, unseen, newEp, stdin, q, out, ghostVars>>

\* SetWill{observe} under policy observe: silence reports only.
ObserveArm ==
    /\ Live /\ rt = "Running" /\ ps = "Legacy" /\ regime = "legacy" /\ stdin = "open"
    /\ Supported /\ Policy = "observe"
    /\ regime' = "observe"
    /\ UNCHANGED <<rtVars, ps, willSet, armedWill, pending, started, episode, unseen,
                   newEp, stdin, q, out, ghostVars>>

\* A configuration reload sends SetWill{observe} to an enforce session.
ReloadObserve ==
    /\ Live /\ rt = "Running" /\ stdin = "open" /\ regime = "enforce"
    /\ ps \notin {"Released", "Exited"}
    /\ IF RegimeOnlyRises
         THEN UNCHANGED sessVars    \* refused
         ELSE /\ regime' = "observe" /\ ps' = "Legacy" /\ armedWill' = FALSE
              /\ pending' = <<>>
              /\ UNCHANGED <<willSet, started, episode, unseen, newEp, stdin, q>>
    /\ UNCHANGED <<rtVars, out, ghostVars>>

\* ---- ordinary actuation through the provider's execution queue -------------
Accept(o, v) ==
    /\ RtPermits /\ q = <<>> /\ ps # "Exited" /\ stdin = "open"
    /\ DispatchRechecks \/ Authorised
    /\ q' = <<[o |-> o, v |-> v, k |-> "Ordinary"]>>
    /\ UNCHANGED <<rtVars, ps, regime, willSet, armedWill, pending, started, episode,
                   unseen, newEp, stdin, out, ghostVars>>

Dispatch ==
    /\ q # <<>> /\ ps # "Exited"
    /\ LET c == Head(q) IN
         IF ~DispatchRechecks \/ Authorised
           THEN /\ Write(c)
                /\ stopPlan' = IF c.k = "Ladder" THEN stopPlan \cup {c.o} ELSE stopPlan
           ELSE UNCHANGED <<out, writers, stopPlan>>
    /\ q' = <<>>
    /\ UNCHANGED <<rtVars, ps, regime, willSet, armedWill, pending, started, episode,
                   unseen, newEp, stdin, exitOK, shutReached, silentResume>>

\* The runtime's ladder as ordinary calls, one at a time, for a legacy session.
LadderStep ==
    /\ ladder # <<>> /\ q = <<>> /\ rt = "Running" /\ ps # "Exited" /\ stdin = "open"
    /\ q' = <<[o |-> Head(ladder), v |-> "Safe", k |-> "Ladder"]>>
    /\ ladder' = Tail(ladder)
    /\ UNCHANGED <<rt, shut, latch, estop, quarantined, known, rec, chain, held,
                   ps, regime, willSet, armedWill, pending, started, episode,
                   unseen, newEp, stdin, out, ghostVars>>

\* ---- stops -----------------------------------------------------------------
\* POST /v0/estop: EnterStop with the ladder, or the ladder as ordinary calls
\* for a legacy session.
Estop ==
    /\ Live /\ rt \in {"Running", "Hung"} /\ ~estop
    /\ estop' = TRUE
    /\ IF ps \in StopAccepting
         THEN /\ StopEffect(Ladder) /\ latch' = TRUE
              /\ UNCHANGED ladder
         ELSE /\ ladder' = IF ps = "Legacy" THEN Ladder ELSE ladder
              /\ UNCHANGED <<latch, ps, armedWill, pending, episode, newEp, unseen, stopPlan>>
    /\ UNCHANGED <<rt, shut, quarantined, known, rec, chain, held, regime, willSet,
                   started, stdin, q, out, writers, exitOK, shutReached, silentResume>>

ChainTrip ==
    /\ ~chain /\ ps # "Exited"
    /\ chain' = TRUE
    /\ UNCHANGED <<rt, shut, latch, estop, quarantined, known, rec, held, ladder,
                   sessVars, out, ghostVars>>

ChainReset ==
    /\ chain
    /\ chain' = FALSE /\ held' = FALSE
    /\ UNCHANGED <<rt, shut, latch, estop, quarantined, known, rec, ladder,
                   sessVars, out, ghostVars>>

\* The runtime sees the hold and sends EnterStop with no calls: an inhibit.
ObserveChain ==
    /\ chain /\ ~held /\ rt = "Running" /\ ps \in StopAccepting /\ stdin = "open"
    /\ StopEffect(<<>>)
    /\ latch' = TRUE /\ held' = TRUE
    /\ UNCHANGED <<rt, shut, estop, quarantined, known, rec, chain, ladder,
                   regime, willSet, started, stdin, q, out, writers, exitOK,
                   shutReached, silentResume>>

\* ---- fail-closed recovery: runtime authority granted last ------------------
RecoverReady ==
    /\ ~chain /\ ladder = <<>> /\ q = <<>> /\ ~unseen /\ stdin = "open"
    /\ \/ ps \in {"Done", "Legacy", "Armed"}
       \/ ps = "Stopped" /\ pending = <<>>

\* Steps 1-3: the operator asks, the runtime checks, SetWill reaches the
\* provider. SetWill installs a will without granting authority: in Done or
\* Stopped the will stays dormant; a fresh Legacy session is armed.
AskRecover ==
    /\ Live /\ rt = "Running" /\ rec = "none" /\ ~quarantined /\ (latch \/ estop)
    /\ IntendEnforce /\ RecoverReady
    /\ willSet' = TRUE
    /\ IF ps = "Legacy"
         THEN /\ ps' = "Armed" /\ regime' = "enforce" /\ armedWill' = TRUE
              /\ stopPlan' = {}
         ELSE /\ armedWill' = (armedWill \/ ps = "Armed")
              /\ UNCHANGED <<ps, regime, stopPlan>>
    /\ newEp' = FALSE
    /\ rec' = "setwill"
    /\ UNCHANGED <<rt, shut, latch, estop, quarantined, known, chain, held, ladder,
                   pending, started, episode, unseen, stdin, q, out, writers, exitOK,
                   shutReached, silentResume>>

RecvSetWillReply ==
    /\ Live /\ rt = "Running" /\ rec = "setwill"
    /\ rec' = "willok"
    /\ IF GrantAfterConfirm THEN UNCHANGED <<latch, estop>>
                            ELSE latch' = FALSE /\ estop' = FALSE
    /\ UNCHANGED <<rt, shut, quarantined, known, chain, held, ladder, sessVars, out, ghostVars>>

\* Step 4: Resume{episode}. A refusal quarantines the provider.
SendResume ==
    /\ Live /\ rt = "Running" /\ rec = "willok"
    /\ LET ok == /\ \/ ps \in {"Done", "Armed"}
                    \/ ps = "Stopped" /\ pending = <<>>
                 /\ ResumeNamesEpisode => ~newEp
       IN IF ok
            THEN /\ ps' = "Armed" /\ armedWill' = willSet /\ episode' = FALSE
                 /\ started' = FALSE /\ pending' = <<>> /\ stopPlan' = {}
                 /\ silentResume' = (silentResume \/ unseen)
                 /\ rec' = "resume"
                 /\ UNCHANGED quarantined
            ELSE /\ rec' = "none" /\ quarantined' = TRUE
                 /\ UNCHANGED <<ps, armedWill, episode, started, pending, stopPlan, silentResume>>
    /\ UNCHANGED <<rt, shut, latch, estop, known, chain, held, ladder, regime, willSet,
                   unseen, newEp, stdin, q, out, writers, exitOK, shutReached>>

RecvResumeReply ==
    /\ Live /\ rt = "Running" /\ rec = "resume"
    /\ rec' = "confirm"
    /\ UNCHANGED <<rt, shut, latch, estop, quarantined, known, chain, held, ladder,
                   sessVars, out, ghostVars>>

\* Step 5: a heartbeat reply shows ARMED; only then the latches clear.
ConfirmArmed ==
    /\ Live /\ rt = "Running" /\ rec = "confirm" /\ ps = "Armed"
    /\ latch' = FALSE /\ estop' = FALSE /\ rec' = "none" /\ known' = "enforce"
    /\ UNCHANGED <<rt, shut, quarantined, chain, held, ladder, sessVars, out, ghostVars>>

\* A reply lost, late or refused: the provider stays blocked.
RecoveryTimeout ==
    /\ Live /\ rt = "Running" /\ rec \in {"setwill", "resume", "confirm"}
    /\ rec' = "none" /\ quarantined' = TRUE
    /\ UNCHANGED <<rt, shut, latch, estop, known, chain, held, ladder, sessVars, out, ghostVars>>

\* Recovery of a session the runtime does not arm: the latches clear as today.
LegacyRecover ==
    /\ Live /\ rt = "Running" /\ rec = "none" /\ ~quarantined /\ (latch \/ estop)
    /\ ~IntendEnforce /\ ladder = <<>> /\ q = <<>> /\ ps # "Exited"
    /\ latch' = FALSE /\ estop' = FALSE /\ stopPlan' = {}
    /\ UNCHANGED <<rt, shut, quarantined, known, rec, chain, held, ladder, sessVars,
                   out, writers, exitOK, shutReached, silentResume>>

\* ---- the runtime stalls, crashes, fails the session, restarts it ----------
Hang ==
    /\ Live /\ rt = "Running"
    /\ rt' = "Hung"
    /\ UNCHANGED <<shut, latch, estop, quarantined, known, rec, chain, held, ladder,
                   sessVars, out, ghostVars>>

Unhang ==
    /\ Live /\ rt = "Hung"
    /\ rt' = "Running"
    /\ UNCHANGED <<shut, latch, estop, quarantined, known, rec, chain, held, ladder,
                   sessVars, out, ghostVars>>

Crash ==
    /\ rt \in {"Running", "Hung"} /\ shut \in {"none", "gate", "stopping"}
    /\ rt' = "Gone"
    /\ UNCHANGED <<shut, latch, estop, quarantined, known, rec, chain, held, ladder,
                   sessVars, out, ghostVars>>

\* Framing no longer trusted: no Release, stdin closes (EOF without release).
SessionFails ==
    /\ Live /\ rt = "Running" /\ stdin = "open" /\ ps \notin {"Released", "Exited"}
    /\ stdin' = "closed" /\ latch' = TRUE /\ rec' = "none"
    /\ UNCHANGED <<rt, shut, estop, quarantined, known, chain, held, ladder,
                   ps, regime, willSet, armedWill, pending, started, episode, unseen,
                   newEp, q, out, ghostVars>>

\* A replacement process: every session-local value starts afresh.
RestartProvider ==
    /\ Live /\ rt = "Running" /\ ps = "Exited"
    /\ FreshSession
    /\ known' = "legacy"
    /\ UNCHANGED <<rt, shut, latch, estop, quarantined, rec, chain, held, ladder,
                   out, ghostVars>>

\* ---- the provider ----------------------------------------------------------
Silence ==
    /\ ps = "Armed" /\ HeartbeatsStopped /\ stdin = "open"
    /\ ps' = IF ArmedWillCalls = <<>> THEN "Done" ELSE "Lost"
    /\ pending' = ArmedWillCalls
    /\ started' = FALSE /\ episode' = TRUE /\ unseen' = TRUE /\ newEp' = TRUE
    /\ UNCHANGED <<rtVars, regime, willSet, armedWill, stdin, q, out, ghostVars>>

RunWillCall ==
    /\ ps \in {"Lost", "Executing"} /\ pending # <<>>
    /\ Write(Head(pending))
    /\ pending' = Tail(pending)
    /\ started' = TRUE
    /\ ps' = IF Len(pending) = 1 THEN "Done" ELSE "Executing"
    /\ UNCHANGED <<rtVars, regime, willSet, armedWill, episode, unseen, newEp, stdin, q,
                   stopPlan, exitOK, shutReached, silentResume>>

RunStopCall ==
    /\ ps = "Stopped" /\ pending # <<>>
    /\ Write(Head(pending))
    /\ pending' = Tail(pending)
    /\ UNCHANGED <<rtVars, ps, regime, willSet, armedWill, started, episode, unseen,
                   newEp, stdin, q, stopPlan, exitOK, shutReached, silentResume>>

\* A heartbeat reply reaches the runtime after a declared loss. Before any
\* call started, the heartbeat ends the episode as CANCELLED; otherwise the
\* runtime sees the episode for the first time and latches.
Heartbeat ==
    /\ rt = "Running" /\ stdin = "open" /\ shut \in {"none", "gate", "stopping"}
    /\ unseen /\ ps \in {"Lost", "Executing", "Done"}
    /\ unseen' = FALSE
    /\ IF ps = "Lost" /\ ~started
         THEN /\ ps' = "Armed" /\ pending' = <<>> /\ episode' = FALSE /\ newEp' = FALSE
              /\ UNCHANGED <<latch, rec>>
         ELSE /\ latch' = TRUE /\ rec' = "none"
              /\ UNCHANGED <<ps, pending, episode, newEp>>
    /\ UNCHANGED <<rt, shut, estop, quarantined, known, chain, held, ladder,
                   regime, willSet, armedWill, started, stdin, q, out, ghostVars>>

\* EOF without a release: the runtime crashed or closed stdin.
EofWithoutRelease ==
    /\ EofSeen /\ ps \notin {"Released", "Exited"}
    /\ CASE ps = "Legacy" ->
              /\ out' = IF LegacyStopsOnExit THEN [o \in Out |-> "Safe"] ELSE out
              /\ UNCHANGED writers
         [] ps = "Armed" -> RunList(ArmedWillCalls)
         [] ps \in {"Lost", "Executing"} -> RunList(pending)
         [] ps = "Done" -> UNCHANGED <<out, writers>>
         [] ps = "Stopped" ->
              RunList((IF EofRunsPlan THEN pending
                       ELSE SelectSeq(pending, LAMBDA c : c.k = "Will")) \o ArmedWillCalls)
    /\ ps' = "Exited" /\ pending' = <<>> /\ q' = <<>>
    /\ ExitCheck
    /\ UNCHANGED <<rtVars, regime, willSet, armedWill, started, episode, unseen, newEp,
                   stdin, stopPlan, shutReached, silentResume>>

\* A released session exits when stdin closes or the runtime is gone.
ReleasedExit ==
    /\ ps = "Released" /\ EofSeen
    /\ ps' = "Exited" /\ q' = <<>>
    /\ UNCHANGED <<rtVars, regime, willSet, armedWill, pending, started, episode, unseen,
                   newEp, stdin, out, stopPlan, writers, shutReached, silentResume>>
    /\ ExitCheck

\* ---- orderly shutdown ------------------------------------------------------
\* The lifecycle gate closes and the tree stops.
BeginShutdown ==
    /\ shut = "none" /\ rt = "Running"
    /\ shut' = "gate" /\ rec' = "none"
    /\ UNCHANGED <<rt, latch, estop, quarantined, known, chain, held, ladder,
                   sessVars, out, ghostVars>>

OnShutdownStep ==
    /\ shut = "gate" /\ rt = "Running"
    /\ shut' = "stopping"
    /\ shutReached' = (ps \notin {"Released", "Exited"})
    /\ IF OnShutdown = "safe_state" /\ ShutdownUsesStop /\ ps \in StopAccepting /\ stdin = "open"
         THEN /\ StopEffect(Ladder)
              /\ UNCHANGED ladder
         ELSE /\ ladder' = IF OnShutdown = "safe_state" /\ ps \in StopAccepting \cup {"Legacy"}
                             THEN Ladder ELSE ladder
              /\ UNCHANGED <<ps, armedWill, pending, episode, newEp, unseen, stopPlan>>
    /\ UNCHANGED <<rt, latch, estop, quarantined, known, rec, chain, held,
                   regime, willSet, started, stdin, q, out, writers, exitOK, silentResume>>

Release ==
    /\ shut = "stopping" /\ rt = "Running" /\ ladder = <<>> /\ q = <<>>
    /\ shut' = "released"
    /\ IF stdin = "open" /\ (ps \in StopAccepting \/ (~ReleaseRefusedInLegacy /\ ps = "Legacy"))
         THEN /\ RunList(pending)
              /\ ps' = "Released" /\ pending' = <<>>
         ELSE UNCHANGED <<out, writers, ps, pending>>
    /\ UNCHANGED <<rt, latch, estop, quarantined, known, rec, chain, held, ladder,
                   regime, willSet, armedWill, started, episode, unseen, newEp, stdin, q,
                   stopPlan, exitOK, shutReached, silentResume>>

CloseStdin ==
    /\ shut = "released"
    /\ shut' = "done" /\ stdin' = "closed"
    /\ UNCHANGED <<rt, latch, estop, quarantined, known, rec, chain, held, ladder,
                   ps, regime, willSet, armedWill, pending, started, episode, unseen,
                   newEp, q, out, ghostVars>>

\* The provider has exited; a replacement may follow, or nothing more happens.
Terminated ==
    /\ ps = "Exited"
    /\ UNCHANGED vars

Next ==
    \/ Terminated
    \/ InitialArm \/ ObserveArm \/ ReloadObserve
    \/ (\E o \in Out, v \in Values : Accept(o, v)) \/ Dispatch \/ LadderStep
    \/ Estop \/ ChainTrip \/ ChainReset \/ ObserveChain
    \/ AskRecover \/ RecvSetWillReply \/ SendResume \/ RecvResumeReply \/ ConfirmArmed
    \/ RecoveryTimeout \/ LegacyRecover
    \/ Hang \/ Unhang \/ Crash \/ SessionFails \/ RestartProvider
    \/ Silence \/ RunWillCall \/ RunStopCall \/ Heartbeat \/ EofWithoutRelease \/ ReleasedExit
    \/ BeginShutdown \/ OnShutdownStep \/ Release \/ CloseStdin

Spec == Init /\ [][Next]_vars

\* Environmental assumptions for the liveness properties, and nothing more:
\* the provider process keeps being scheduled (silence detection, will and
\* stop calls, exit on EOF or after Release); every will or stop handler
\* returns (a call is one atomic step here); and a runtime that has sent
\* Release goes on to close stdin. Runtime crashes, stalls, operator actions
\* and the stop chain get no fairness: they may happen or not.
FairSpec ==
    /\ Spec
    /\ WF_vars(Silence) /\ WF_vars(RunWillCall) /\ WF_vars(RunStopCall)
    /\ WF_vars(EofWithoutRelease) /\ WF_vars(ReleasedExit) /\ WF_vars(CloseStdin)

\* ---- safety properties -----------------------------------------------------
TypeOK ==
    /\ rt \in {"Running", "Hung", "Gone"}
    /\ shut \in {"none", "gate", "stopping", "released", "done"}
    /\ rec \in {"none", "setwill", "willok", "resume", "confirm"}
    /\ known \in {"legacy", "enforce"}
    /\ ps \in PStates
    /\ regime \in {"legacy", "observe", "enforce"}
    /\ stdin \in {"open", "closed"}
    /\ \A i \in DOMAIN pending : pending[i] \in Calls
    /\ \A i \in DOMAIN q : q[i] \in Calls
    /\ Len(q) <= 1
    /\ out \in [Out -> Values]
    /\ stopPlan \subseteq Out
    /\ writers \subseteq Tags

\* From a loss or stop until Resume or a cancelled episode, no ordinary call
\* (API, tree, hook, worker, legacy ladder) changes an output.
NoOrdinaryInEpisode == "Ordinary" \notin writers

\* Once a stop (an inhibit included) is accepted, no will call runs until Resume.
NoWillInStop == "WillInStop" \notin writers

\* Every output a stop covers and has already reached stays safe until a
\* recovery re-arms the provider; the calls still pending are the exception.
StopHolds ==
    \A o \in stopPlan :
        (o \notin Outs(SelectSeq(pending, LAMBDA c : c.k = "Stop"))) => out[o] = "Safe"

\* Each legacy or observe session leaves through its own exit stop.
LegacyKeepsExitStop == exitOK

\* Once on_shutdown: safe_state has run and the session is released, every
\* output is safe, if on_shutdown found a live session.
AfterOnShutdownSafe ==
    (shut \in {"released", "done"} /\ OnShutdown = "safe_state" /\ shutReached)
        => AllSafe(out)

\* Whenever the runtime permits ordinary actuation on an enforce session, and
\* the provider has declared no loss the runtime has yet to see, the provider
\* is Armed with its will installed and armed.
GrantLast ==
    (RtPermits /\ regime = "enforce" /\ ~unseen) => (ps = "Armed" /\ willSet /\ armedWill)

\* Under policy required, the runtime permits ordinary actuation only on an
\* enforce session.
RequiredMeansArmed ==
    (Policy = "required" /\ RtPermits) => regime = "enforce"

\* No Resume closes an episode the runtime has not seen.
NoSilentResume == ~silentResume

\* ---- liveness properties (checked under FairSpec) --------------------------
\* Heartbeats that stay stopped to an armed provider lead to a declared loss.
LossDetected ==
    (ps = "Armed" /\ HeartbeatsStopped) ~> (ps # "Armed" \/ ~HeartbeatsStopped)

\* A started will, or an accepted stop plan, runs to its end.
Unresolved == ps \in {"Lost", "Executing"} \/ (ps = "Stopped" /\ pending # <<>>)
EpisodeEnds == Unresolved ~> ~Unresolved

\* A released session exits.
ReleasedExits == ps = "Released" ~> ps = "Exited"
=============================================================================
