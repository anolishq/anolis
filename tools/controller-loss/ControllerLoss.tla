---------------------------- MODULE ControllerLoss ----------------------------
(* A bounded model of the controller-loss design in                          *)
(* docs/rfcs/controller-loss.md: one provider session at a time, its regime  *)
(* and its negotiation, will and stop plans with action identity, the stop   *)
(* chain's hold, the runtime's latches, fail-closed recovery with a stop     *)
(* revision, quarantine and retry, crashes, stalls, failed and replaced      *)
(* sessions, and orderly shutdown. Non-normative; README.md says what it     *)
(* leaves out.                                                               *)
EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS
    Out,                \* the outputs: functions of one device on the one provider
    Will,               \* the will: a sequence of [o |-> output, v |-> "Safe" or "On"]
    Ladder,             \* the software stop's and on_shutdown's ladder: outputs, each set "Safe"
    MaxStop,            \* stop ids a session can use (a bound: one software stop,
                        \* one hold and its release, the shutdown stop)
    TrackWitness,       \* keep the history the witnesses read (FALSE: frozen, fewer states)
    EnvChain,           \* the physical stop chain may trip
    EnvInvalid,         \* a stop plan may fail validation
    EnvHang,            \* the runtime may stall (heartbeats stop, the API still takes calls)
    LegacyStopsOnExit,  \* the provider's own exit stop, as sparkfun and adafruit have today
    OnShutdown,         \* safety.on_shutdown: "safe_state" or "leave"
    Policy,             \* controller_loss.policy: "disabled", "observe", "preferred", "required"
    Supported,          \* the provider advertises supports_will
    \* Rules under test. The passing configurations set each to TRUE, as the
    \* RFC does; a regression configuration sets one to FALSE.
    ProviderRevokes,    \* the provider refuses ordinary calls from the moment of loss
    DispatchRechecks,   \* authority is checked when a queued call is dispatched, not on receipt
    StopSupersedes,     \* EnterStop with calls supersedes the will (pending calls and the armed will)
    InhibitDisarms,     \* EnterStop{hold} disarms the will too
    EofRunsPlan,        \* on EOF in Stopped (not held), the plan's calls left run at once
    StopPlansMerge,     \* a later EnterStop appends its calls after the calls left, never removes one
    StopIdDedup,        \* a repeated stop_id with the same content is a no-op
    HoldPauses,         \* while held, no stop call runs
    HoldKeepsCalls,     \* a hold never removes calls
    InvalidKeepsWill,   \* a plan that fails validation installs nothing and leaves the will armed
    NoArmDuringStop,    \* no SetWill outside recovery while a stop, latch or chain hold is active
    GrantAfterConfirm,  \* the runtime clears its latch only after it has seen ARMED
    ConfirmChecksRevision, \* the confirming heartbeat reply must carry the resumed stop revision
    ResumeChecksRevision,  \* Resume is refused unless its stop revision is the provider's current one
    NegotiationBlocks,  \* while the first SetWill's outcome is unknown, the runtime assumes neither regime
    RegimeOnlyRises,    \* a SetWill that would lower the regime is refused
    ReleaseRefusedInLegacy, \* Release is refused by a legacy or observe session
    ShutdownUsesStop,   \* on_shutdown reaches an enforce session as EnterStop, not as ordinary calls
    ApiClosedAtShutdown,\* the shutdown gate refuses every ordinary source from the start of an orderly stop
    RequiredGates       \* under policy required, no ordinary actuation unless the runtime saw the session armed

Values == {"Safe", "On"}
Kinds == {"Ordinary", "Ladder", "Will", "Stop"}
Calls == [o : Out, v : Values, k : Kinds, s : 0..MaxStop, i : 0..Len(Ladder) + Len(Will)]
Ids == ({0} \X (1..Len(Will))) \cup ((1..MaxStop) \X (1..Len(Ladder)))
Tags == {"Ordinary", "Will", "Stop", "WillInStop"}
PStates == {"Legacy", "Armed", "Lost", "Executing", "Stopped", "Done", "Released", "Exited"}
StopAccepting == {"Armed", "Lost", "Executing", "Done", "Stopped"}

VARIABLES
    \* the runtime
    rt,          \* "Running", "Hung" (heartbeats stall, the API still takes calls), "Gone" (crashed)
    shut,        \* orderly stop: "none", "gate", "stopping", "released", "done"
    latch,       \* the runtime's controller-loss latch on this provider
    estop,       \* the runtime's software-stop latch
    quarantined, \* the provider is blocked after a failed recovery step or an unmet policy
    known,       \* the regime the runtime believes: "legacy", "unknown" (negotiating), "enforce"
    negReply,    \* the first SetWill's reply: "none" or "inflight"
    negDone,     \* the first SetWill's outcome is settled on this session
    rec,         \* recovery step: "none", "setwill", "willok", "resume", "confirm"
    sessEp,      \* the runtime has seen an episode on this session
    rtNewer,     \* the runtime sent a stop during the current recovery (it saw a newer revision)
    chain,       \* the physical stop chain is holding
    chainSeen,   \* the runtime has observed the hold (and sent EnterStop{hold} where it could)
    chainUsed,   \* the chain has tripped once in this run (a bound)
    estops,      \* software stops requested in this run (a bound: at most one)
    ladder,      \* the runtime's ladder calls not yet queued, for a legacy session
    snap,        \* a heartbeat reply in flight: "none", "armed", "other"
    snapRevEq,   \* that reply's stop revision equals the one the recovery resumes
    snapBehind,  \* the provider's revision has risen since that reply was made
    \* the provider session; a replacement process starts them afresh
    ps,          \* the session's state
    regime,      \* "legacy", "observe", "enforce": set once and only raised
    willSet,     \* a will is installed
    armedWill,   \* the will runs on the next loss
    pending,     \* will or stop calls not yet run, in order, each with its identity (s, i)
    started,     \* a will call has started in this episode
    episode,     \* an episode (a loss or a stop) is open and not yet resumed or cancelled
    unseen,      \* the provider declared a loss the runtime has not yet seen
    revChanged,  \* the stop revision has risen since the recovery's SetWill
    resumed,     \* the last Resume was accepted and the revision has not risen since
    stdin,       \* "open" or "closed"
    q,           \* the provider's execution queue for ordinary calls (at most one)
    sid,         \* the last accepted stop_id, counted from the last Resume
    pHold,       \* the provider has accepted a hold and not yet its release
    stopInstalled, \* a valid stop plan was installed in this episode
    dupLadder,   \* the last accepted stop carried the ladder, and may be delivered again
    \* the device and what has run on it
    out,         \* each output's value
    writers,     \* who changed an output while an episode was open
    hwWill,      \* the highest will call index run since the last Resume
    hwStop,      \* the highest stop call identity <<stop_id, index>> run since the last Resume
    twice,       \* some identity executed a second time
    heldWrite,   \* something wrote to an output while a hold was accepted
    \* history, for the properties and witnesses only
    stopPlan,    \* outputs a stop or a ladder has covered, until a recovery re-arms
    heldDrop,    \* stop calls' outputs left unrun because the session ended while held
    exitOK,      \* every legacy or observe session so far exited through its exit stop
    shutReached, \* on_shutdown's stop or ladder reached a live session
    shutInvalid, \* on_shutdown's plan failed validation
    silentResume,\* a Resume closed an episode the runtime had not seen
    replacement, \* this session is a replacement process
    cut,         \* this legacy session ended before the runtime's ladder was done
    lostAt,      \* the recovery step whose reply was last lost: "none", "setwill", "resume", "confirm"
    stopInRec,   \* a stop came during a recovery since the last completed one
    negLost      \* a first-SetWill reply was lost on this session

rtVars == <<rt, shut, latch, estop, quarantined, known, negReply, negDone, rec, sessEp,
            rtNewer, chain, chainSeen, chainUsed, estops, ladder, snap, snapRevEq, snapBehind>>
sessVars == <<ps, regime, willSet, armedWill, pending, started, episode, unseen, revChanged,
              resumed, stdin, q, sid, pHold, stopInstalled, dupLadder>>
execVars == <<out, writers, hwWill, hwStop, twice, heldWrite>>
ghostVars == <<stopPlan, heldDrop, exitOK, shutReached, shutInvalid, silentResume,
               replacement, cut, lostAt, stopInRec, negLost>>
vars == <<rtVars, sessVars, execVars, ghostVars>>

\* ---- helpers --------------------------------------------------------------
WillCalls == [j \in 1..Len(Will) |->
                [o |-> Will[j].o, v |-> Will[j].v, k |-> "Will", s |-> 0, i |-> j]]
PlanCalls(p, s) == [j \in 1..Len(p) |-> [o |-> p[j], v |-> "Safe", k |-> "Stop", s |-> s, i |-> j]]
Outs(x) == {x[j].o : j \in DOMAIN x}
PlanOuts(p) == {p[j] : j \in DOMAIN p}
Id(c) == <<c.s, c.i>>
PendingIds == {Id(pending[j]) : j \in DOMAIN pending}
StopPending == SelectSeq(pending, LAMBDA c : c.k = "Stop")
ArmedWillCalls == IF armedWill THEN WillCalls ELSE <<>>
AllSafe(o) == \A x \in Out : o[x] = "Safe"
AllOn == [x \in Out |-> "On"]

\* A will call that runs after a valid stop was installed is tagged apart.
Tag(k) == CASE k = "Will" /\ ps = "Stopped" /\ stopInstalled -> "WillInStop"
            [] k = "Ladder" -> "Ordinary"
            [] OTHER -> k

\* An ordinary call (or a legacy ladder call) changes an output.
WriteOrd(c) ==
    /\ out' = [out EXCEPT ![c.o] = c.v]
    /\ writers' = IF episode THEN writers \cup {Tag(c.k)} ELSE writers
    /\ heldWrite' = (heldWrite \/ pHold)
    /\ UNCHANGED <<hwWill, hwStop, twice>>

\* Will calls, then stop calls, run in increasing identity order, so the
\* highest identity run so far stands for every identity run so far: running
\* one at or below it means running it a second time.
Below(a, b) == a[1] < b[1] \/ (a[1] = b[1] /\ a[2] <= b[2])
RanUpTo(list) ==
    LET ws == SelectSeq(list, LAMBDA c : c.k = "Will")
        ss == SelectSeq(list, LAMBDA c : c.k = "Stop")
        wOK == \A j \in DOMAIN ws : ws[j].i > hwWill /\ (j > 1 => ws[j].i > ws[j-1].i)
        sOK == \A j \in DOMAIN ss : ~Below(Id(ss[j]), hwStop)
                                     /\ (j > 1 => ~Below(Id(ss[j]), Id(ss[j-1])))
    IN /\ hwWill' = IF ws = <<>> THEN hwWill ELSE ws[Len(ws)].i
       /\ hwStop' = IF ss = <<>> THEN hwStop ELSE Id(ss[Len(ss)])
       /\ twice' = (twice \/ ~wOK \/ ~sOK)

\* A will or stop call runs.
Exec1(c) ==
    /\ out' = [out EXCEPT ![c.o] = c.v]
    /\ writers' = IF episode THEN writers \cup {Tag(c.k)} ELSE writers
    /\ RanUpTo(<<c>>)
    /\ heldWrite' = (heldWrite \/ pHold)

\* A list of will or stop calls runs at once, as EOF and Release do.
ExecList(list) ==
    /\ out' = [o \in Out |->
                 LET mine == SelectSeq(list, LAMBDA c : c.o = o)
                 IN IF mine = <<>> THEN out[o] ELSE mine[Len(mine)].v]
    /\ writers' = IF episode THEN writers \cup {Tag(list[j].k) : j \in DOMAIN list}
                             ELSE writers
    /\ RanUpTo(list)
    /\ heldWrite' = (heldWrite \/ (pHold /\ list # <<>>))

NoExec == UNCHANGED execVars

\* Provider-side authority for an ordinary call, at dispatch.
Authorised ==
    CASE ps \in {"Legacy", "Armed"} -> TRUE
      [] ps \in {"Lost", "Executing", "Done"} -> ~ProviderRevokes
      [] OTHER -> FALSE

\* The runtime's admission decision for every ordinary source (API, tree,
\* FAULT hooks, workers): the latches, quarantine, negotiation, policy and
\* the shutdown gate.
RtPermits ==
    /\ IF ApiClosedAtShutdown THEN shut = "none" ELSE shut \in {"none", "gate", "stopping"}
    /\ rt \in {"Running", "Hung"}
    /\ ~latch /\ ~estop /\ ~quarantined
    /\ known # "unknown"
    /\ (RequiredGates /\ Policy = "required") => known = "enforce"

IntendEnforce == Supported /\ Policy \in {"preferred", "required"}
HeartbeatsStopped == rt \in {"Hung", "Gone"}
EofSeen == rt = "Gone" \/ stdin = "closed"
Live == shut = "none"
NotShutDown == shut \in {"none", "gate", "stopping"}
NoStopHolds == NoArmDuringStop => (~latch /\ ~estop /\ ~chainSeen)
\* The runtime sends a stop as EnterStop unless it believes the session legacy;
\* a session in Legacy refuses it, and the runtime falls back to the ladder.
SendsEnterStop == known # "legacy" /\ ps \in StopAccepting /\ stdin = "open"
SendsLadder == stdin = "open" /\ ps \notin {"Released", "Exited"} /\ ~SendsEnterStop

\* A legacy or observe session leaves through its exit stop.
ExitCheck ==
    exitOK' = (exitOK /\ ((regime # "enforce" /\ LegacyStopsOnExit) => AllSafe(out')))

\* EnterStop{stop_id, plan, hold}, delivered for the first time and accepted.
\* hold is "none", "hold" (the stop chain) or "release" (EnterStop{hold:false}).
\* Valid: atomic on receipt, authority revoked, the will superseded, the plan
\* appended. Invalid: authority revoked, nothing installed, the will stays
\* armed as the loss action. Either way the stop revision rises.
StopEffect(plan, hold, valid) ==
    LET s       == sid + 1
        disarm  == IF hold = "hold" THEN InhibitDisarms
                   ELSE IF plan = <<>> THEN TRUE ELSE StopSupersedes
        oldStop == StopPending
        oldWill == SelectSeq(pending, LAMBDA c : c.k = "Will")
        kept    == IF hold = "hold" /\ ~HoldKeepsCalls THEN <<>> ELSE oldStop
        new     == PlanCalls(plan, s)
    IN /\ sid' = s
       /\ episode' = TRUE
       /\ resumed' = FALSE
       /\ unseen' = FALSE
       /\ revChanged' = TRUE
       /\ IF valid
            THEN /\ pending' = (IF disarm THEN <<>> ELSE oldWill)
                                 \o (IF StopPlansMerge THEN kept \o new ELSE new)
                 /\ armedWill' = (armedWill /\ ~disarm)
                 /\ ps' = "Stopped"
                 /\ stopInstalled' = TRUE
                 /\ pHold' = CASE hold = "hold" -> TRUE
                               [] hold = "release" -> FALSE
                               [] OTHER -> pHold
                 /\ dupLadder' = (plan # <<>>)
                 /\ stopPlan' = stopPlan \cup PlanOuts(plan)
            ELSE /\ ps' = IF ps = "Armed" THEN "Stopped" ELSE ps
                 /\ armedWill' = (armedWill /\ InvalidKeepsWill)
                 /\ dupLadder' = FALSE
                 /\ UNCHANGED <<pending, stopInstalled, pHold, stopPlan>>

\* The runtime's side of a stop it sends: it sees the reply (and so the new
\* revision); a recovery in progress cannot complete now.
RuntimeStop ==
    /\ sessEp' = TRUE
    /\ latch' = TRUE
    /\ rtNewer' = (rtNewer \/ rec # "none")
    /\ stopInRec' = (stopInRec \/ (TrackWitness /\ rec # "none"))
    /\ snapBehind' = (snap # "none")

Init ==
    /\ rt = "Running" /\ shut = "none" /\ latch = FALSE /\ estop = FALSE
    /\ quarantined = (Policy = "required" /\ ~Supported)
    /\ known = "legacy" /\ negReply = "none" /\ negDone = FALSE
    /\ rec = "none" /\ sessEp = FALSE /\ rtNewer = FALSE
    /\ chain = FALSE /\ chainSeen = FALSE /\ chainUsed = FALSE /\ estops = 0 /\ ladder = <<>>
    /\ snap = "none" /\ snapRevEq = FALSE /\ snapBehind = FALSE
    /\ ps = "Legacy" /\ regime = "legacy" /\ willSet = FALSE /\ armedWill = FALSE
    /\ pending = <<>> /\ started = FALSE /\ episode = FALSE /\ unseen = FALSE
    /\ revChanged = FALSE /\ resumed = FALSE /\ stdin = "open" /\ q = <<>>
    /\ sid = 0 /\ pHold = FALSE /\ stopInstalled = FALSE /\ dupLadder = FALSE
    /\ out = AllOn /\ writers = {} /\ hwWill = 0 /\ hwStop = <<0, 0>> /\ twice = FALSE /\ heldWrite = FALSE
    /\ stopPlan = {} /\ heldDrop = {} /\ exitOK = TRUE /\ shutReached = FALSE
    /\ shutInvalid = FALSE /\ silentResume = FALSE /\ replacement = FALSE /\ cut = FALSE
    /\ lostAt = "none" /\ stopInRec = FALSE /\ negLost = FALSE

\* ---- the first SetWill: a negotiation ---------------------------------------
\* SetWill{enforce} reaches the provider: Legacy -> Armed, the regime raised;
\* a repeat with the same generation changes nothing. Until the reply (or a
\* heartbeat reply's regime) arrives, the runtime assumes neither regime.
NegSend ==
    /\ Live /\ rt = "Running" /\ rec = "none" /\ stdin = "open" /\ ps \notin {"Released", "Exited"}
    /\ IntendEnforce /\ NoStopHolds /\ ~negDone /\ negReply = "none"
    /\ IF ps = "Legacy"
         THEN ps' = "Armed" /\ regime' = "enforce" /\ willSet' = TRUE /\ armedWill' = TRUE
         ELSE UNCHANGED <<ps, regime, willSet, armedWill>>
    /\ known' = "unknown" /\ negReply' = "inflight"
    /\ UNCHANGED <<rt, shut, latch, estop, quarantined, negDone, rec, sessEp, rtNewer, chain,
                   chainSeen, chainUsed, estops, ladder, snap, snapRevEq, snapBehind,
                   pending, started, episode, unseen, revChanged, resumed, stdin, q, sid, pHold,
                   stopInstalled, dupLadder, execVars, ghostVars>>

NegReply ==
    /\ Live /\ rt = "Running" /\ negReply = "inflight"
    /\ negReply' = "none" /\ negDone' = TRUE
    /\ known' = IF regime = "enforce" THEN "enforce" ELSE "legacy"
    /\ UNCHANGED <<rt, shut, latch, estop, quarantined, rec, sessEp, rtNewer, chain, chainSeen, chainUsed, estops,
                   ladder, snap, snapRevEq, snapBehind, sessVars, execVars, ghostVars>>

\* The reply is lost. The runtime keeps the provider blocked and learns the
\* regime later, from a retry or a heartbeat reply.
NegReplyLost ==
    /\ negReply = "inflight"
    /\ negReply' = "none" /\ negLost' = TrackWitness
    /\ IF NegotiationBlocks
         THEN UNCHANGED <<known, negDone>>
         ELSE known' = "legacy" /\ negDone' = TRUE     \* assumes legacy
    /\ UNCHANGED <<rt, shut, latch, estop, quarantined, rec, sessEp, rtNewer, chain, chainSeen, chainUsed, estops,
                   ladder, snap, snapRevEq, snapBehind, sessVars, execVars,
                   stopPlan, heldDrop, exitOK, shutReached, shutInvalid, silentResume,
                   replacement, cut, lostAt, stopInRec>>

\* A heartbeat reply carries the regime.
LearnRegime ==
    /\ Live /\ rt = "Running" /\ known = "unknown" /\ negReply = "none" /\ rec = "none"
    /\ stdin = "open" /\ ps # "Exited"
    /\ known' = IF regime = "enforce" THEN "enforce" ELSE "legacy"
    /\ negDone' = TRUE
    /\ UNCHANGED <<rt, shut, latch, estop, quarantined, negReply, rec, sessEp, rtNewer, chain,
                   chainSeen, chainUsed, estops, ladder, snap, snapRevEq, snapBehind, sessVars, execVars, ghostVars>>

\* SetWill{observe} under policy observe: silence reports only.
ObserveArm ==
    /\ Live /\ rt = "Running" /\ ps = "Legacy" /\ regime = "legacy" /\ stdin = "open"
    /\ Supported /\ Policy = "observe"
    /\ regime' = "observe"
    /\ UNCHANGED <<rtVars, ps, willSet, armedWill, pending, started, episode, unseen,
                   revChanged, resumed, stdin, q, sid, pHold, stopInstalled, dupLadder,
                   execVars, ghostVars>>

\* A configuration reload sends SetWill{observe} to an enforce session. Like
\* every SetWill outside recovery, never while a stop or latch holds.
ReloadObserve ==
    /\ Live /\ rt = "Running" /\ rec = "none" /\ stdin = "open" /\ regime = "enforce"
    /\ ps \notin {"Released", "Exited"} /\ NoStopHolds
    /\ IF RegimeOnlyRises
         THEN UNCHANGED sessVars    \* refused
         ELSE /\ regime' = "observe" /\ ps' = "Legacy" /\ armedWill' = FALSE
              /\ pending' = <<>>
              /\ UNCHANGED <<willSet, started, episode, unseen, revChanged, resumed, stdin,
                             q, sid, pHold, stopInstalled, dupLadder>>
    /\ UNCHANGED <<rtVars, execVars, ghostVars>>

\* ---- ordinary actuation through the provider's execution queue -------------
\* An ordinary call turns an output on; turning one off cannot break a
\* property here.
Accept(o) ==
    /\ RtPermits /\ q = <<>> /\ ps # "Exited" /\ stdin = "open"
    /\ DispatchRechecks \/ Authorised
    /\ q' = <<[o |-> o, v |-> "On", k |-> "Ordinary", s |-> 0, i |-> 0]>>
    /\ UNCHANGED <<rtVars, ps, regime, willSet, armedWill, pending, started, episode, unseen,
                   revChanged, resumed, stdin, sid, pHold, stopInstalled, dupLadder,
                   execVars, ghostVars>>

Dispatch ==
    /\ q # <<>> /\ ps # "Exited"
    /\ LET c == Head(q) IN
         IF ~DispatchRechecks \/ Authorised
           THEN /\ WriteOrd(c)
                /\ stopPlan' = IF c.k = "Ladder" THEN stopPlan \cup {c.o} ELSE stopPlan
           ELSE /\ NoExec /\ UNCHANGED stopPlan
    /\ q' = <<>>
    /\ UNCHANGED <<rtVars, ps, regime, willSet, armedWill, pending, started, episode, unseen,
                   revChanged, resumed, stdin, sid, pHold, stopInstalled, dupLadder,
                   heldDrop, exitOK, shutReached, shutInvalid, silentResume, replacement, cut,
                   lostAt, stopInRec, negLost>>

\* The runtime's ladder as ordinary calls, one at a time, for a legacy session.
LadderStep ==
    /\ ladder # <<>> /\ q = <<>> /\ rt = "Running" /\ ps # "Exited" /\ stdin = "open"
    /\ q' = <<[o |-> Head(ladder), v |-> "Safe", k |-> "Ladder", s |-> 0, i |-> 0]>>
    /\ ladder' = Tail(ladder)
    /\ UNCHANGED <<rt, shut, latch, estop, quarantined, known, negReply, negDone, rec, sessEp,
                   rtNewer, chain, chainSeen, chainUsed, estops, snap, snapRevEq, snapBehind,
                   ps, regime, willSet, armedWill, pending, started, episode, unseen,
                   revChanged, resumed, stdin, sid, pHold, stopInstalled, dupLadder,
                   execVars, ghostVars>>

\* ---- stops -----------------------------------------------------------------
\* POST /v0/estop, admitted by the shutdown gate too. Its plan may fail
\* validation. (Bound: one in a run.)
Estop ==
    /\ NotShutDown /\ rt \in {"Running", "Hung"} /\ ~estop /\ estops < 1
    /\ estop' = TRUE /\ estops' = estops + 1
    /\ IF SendsEnterStop
         THEN /\ \E valid \in IF EnvInvalid THEN BOOLEAN ELSE {TRUE} : StopEffect(Ladder, "none", valid)
              /\ RuntimeStop
              /\ UNCHANGED ladder
         ELSE /\ ladder' = IF SendsLadder THEN Ladder ELSE ladder
              /\ UNCHANGED <<sessEp, latch, rtNewer, stopInRec, snapBehind,
                             ps, armedWill, pending, episode, unseen, revChanged, resumed,
                             sid, pHold, stopInstalled, dupLadder, stopPlan>>
    /\ UNCHANGED <<rt, shut, quarantined, known, negReply, negDone, rec, chain, chainSeen, chainUsed,
                   snap, snapRevEq, regime, willSet, started, stdin, q, execVars,
                   heldDrop, exitOK, shutReached, shutInvalid, silentResume, replacement, cut,
                   lostAt, negLost>>

\* The same EnterStop delivered again (a retry after a lost reply).
DupStop ==
    /\ dupLadder /\ ps = "Stopped" /\ stdin = "open" /\ rt = "Running" /\ NotShutDown
    /\ IF StopIdDedup
         THEN UNCHANGED pending     \* a no-op returning the original reply
         ELSE pending' = pending \o PlanCalls(Ladder, sid)
    /\ UNCHANGED <<rtVars, ps, regime, willSet, armedWill, started, episode, unseen,
                   revChanged, resumed, stdin, q, sid, pHold, stopInstalled, dupLadder,
                   execVars, ghostVars>>

\* The physical stop chain. (Bound: it trips once in a run, before shutdown.)
ChainTrip ==
    /\ EnvChain /\ Live /\ ~chain /\ ~chainUsed /\ ps # "Exited"
    /\ chain' = TRUE /\ chainUsed' = TRUE
    /\ UNCHANGED <<rt, shut, latch, estop, quarantined, known, negReply, negDone, rec, sessEp,
                   rtNewer, chainSeen, estops, ladder, snap, snapRevEq, snapBehind,
                   sessVars, execVars, ghostVars>>

ChainReset ==
    /\ chain
    /\ chain' = FALSE
    /\ UNCHANGED <<rt, shut, latch, estop, quarantined, known, negReply, negDone, rec, sessEp,
                   rtNewer, chainSeen, chainUsed, estops, ladder, snap, snapRevEq, snapBehind,
                   sessVars, execVars, ghostVars>>

\* The runtime sees the chain hold and sends EnterStop{hold}.
ObserveChain ==
    /\ chain /\ ~chainSeen /\ rt = "Running"
    /\ chainSeen' = TRUE
    /\ IF SendsEnterStop
         THEN StopEffect(<<>>, "hold", TRUE) /\ RuntimeStop
         ELSE UNCHANGED <<sessEp, latch, rtNewer, stopInRec, snapBehind,
                          ps, armedWill, pending, episode, unseen, revChanged, resumed,
                          sid, pHold, stopInstalled, dupLadder, stopPlan>>
    /\ UNCHANGED <<rt, shut, estop, quarantined, known, negReply, negDone, rec, chain, chainUsed, estops,
                   ladder, snap, snapRevEq, regime, willSet, started, stdin, q, execVars,
                   heldDrop, exitOK, shutReached, shutInvalid, silentResume, replacement, cut,
                   lostAt, negLost>>

\* The runtime sees the chain release and sends EnterStop{hold:false}: the
\* paused stop calls then run first.
ObserveChainRelease ==
    /\ ~chain /\ chainSeen /\ rt = "Running"
    /\ chainSeen' = FALSE
    /\ IF pHold /\ stdin = "open"
         THEN StopEffect(<<>>, "release", TRUE) /\ RuntimeStop
         ELSE UNCHANGED <<sessEp, latch, rtNewer, stopInRec, snapBehind,
                          ps, armedWill, pending, episode, unseen, revChanged, resumed,
                          sid, pHold, stopInstalled, dupLadder, stopPlan>>
    /\ UNCHANGED <<rt, shut, estop, quarantined, known, negReply, negDone, rec, chain, chainUsed, estops,
                   ladder, snap, snapRevEq, regime, willSet, started, stdin, q, execVars,
                   heldDrop, exitOK, shutReached, shutInvalid, silentResume, replacement, cut,
                   lostAt, negLost>>

\* ---- fail-closed recovery: runtime authority granted last ------------------
\* Step 2: the episode is terminal (or the failed session has ended and been
\* replaced), the chain does not hold, no ladder call is left.
RecoverReady ==
    /\ ~chainSeen /\ ladder = <<>> /\ q = <<>> /\ ~unseen /\ stdin = "open"
    /\ negReply = "none"
    /\ \/ ps \in {"Done", "Legacy", "Armed"}
       \/ ps = "Stopped" /\ pending = <<>> /\ ~pHold

\* Steps 1-3: the operator asks (or the runtime retries a quarantined
\* recovery), the runtime reads the current stop revision, SetWill reaches
\* the provider. SetWill installs a will without granting authority: in Done
\* or Stopped it stays dormant; a fresh Legacy session is armed.
AskRecover ==
    /\ Live /\ rt = "Running" /\ rec = "none" /\ (latch \/ estop \/ quarantined)
    /\ IntendEnforce /\ RecoverReady
    /\ willSet' = TRUE
    /\ IF ps = "Legacy"
         THEN /\ ps' = "Armed" /\ regime' = "enforce" /\ armedWill' = TRUE
              /\ stopPlan' = {} /\ heldDrop' = {}
         ELSE /\ armedWill' = (armedWill \/ ps = "Armed")
              /\ UNCHANGED <<ps, regime, stopPlan, heldDrop>>
    /\ known' = IF known = "legacy" THEN "unknown" ELSE known
    /\ revChanged' = FALSE /\ rtNewer' = FALSE
    /\ snapRevEq' = (snap # "none" /\ ~snapBehind)
    /\ rec' = "setwill"
    /\ UNCHANGED <<rt, shut, latch, estop, quarantined, negReply, negDone, sessEp, chain,
                   chainSeen, chainUsed, estops, ladder, snap, snapBehind,
                   pending, started, episode, unseen, resumed, stdin, q, sid, pHold,
                   stopInstalled, dupLadder, execVars,
                   exitOK, shutReached, shutInvalid, silentResume, replacement, cut, lostAt,
                   stopInRec, negLost>>

\* The SetWill reply carries the regime. A session that has had an episode
\* gets Resume next; one that has had none (a replacement) was armed by
\* SetWill and goes straight to the confirmation.
RecvSetWillReply ==
    /\ Live /\ rt = "Running" /\ rec = "setwill"
    /\ rec' = IF sessEp THEN "willok" ELSE "confirm"
    /\ known' = "enforce"
    /\ IF GrantAfterConfirm THEN UNCHANGED <<latch, estop, quarantined>>
                            ELSE latch' = FALSE /\ estop' = FALSE /\ quarantined' = FALSE
    /\ UNCHANGED <<rt, shut, negReply, negDone, sessEp, rtNewer, chain, chainSeen, chainUsed, estops, ladder,
                   snap, snapRevEq, snapBehind, sessVars, execVars, ghostVars>>

\* Step 4: Resume{episode, stop_revision}. Accepted in Done, in Stopped once
\* terminal and not held, or as a repeat for the episode just resumed, and
\* only for the current stop revision. A refusal quarantines the provider,
\* which no longer holds the software-stop latch.
SendResume ==
    /\ Live /\ rt = "Running" /\ rec = "willok"
    /\ LET ok == /\ \/ ps = "Done"
                    \/ ps = "Stopped" /\ pending = <<>> /\ ~pHold
                    \/ ps = "Armed" /\ resumed
                 /\ ResumeChecksRevision => ~revChanged
       IN IF ok
            THEN /\ ps' = "Armed" /\ armedWill' = willSet /\ episode' = FALSE
                 /\ started' = FALSE /\ pending' = <<>> /\ stopPlan' = {} /\ heldDrop' = {}
                 /\ resumed' = TRUE /\ stopInstalled' = FALSE /\ dupLadder' = FALSE
                 /\ sid' = 0 /\ hwWill' = 0 /\ hwStop' = <<0, 0>>
                 /\ silentResume' = (silentResume \/ unseen)
                 /\ rec' = "resume"
                 /\ UNCHANGED <<quarantined, estop>>
            ELSE /\ rec' = "none" /\ quarantined' = TRUE /\ estop' = FALSE
                 /\ UNCHANGED <<ps, armedWill, episode, started, pending, stopPlan, heldDrop,
                                resumed, stopInstalled, dupLadder, sid, hwWill, hwStop, silentResume>>
    /\ UNCHANGED <<rt, shut, latch, known, negReply, negDone, sessEp, rtNewer, chain, chainSeen, chainUsed, estops,
                   ladder, snap, snapRevEq, snapBehind,
                   regime, willSet, unseen, revChanged, stdin, q, pHold,
                   out, writers, twice, heldWrite,
                   exitOK, shutReached, shutInvalid, replacement, cut, lostAt, stopInRec,
                   negLost>>

RecvResumeReply ==
    /\ Live /\ rt = "Running" /\ rec = "resume"
    /\ rec' = "confirm"
    /\ UNCHANGED <<rt, shut, latch, estop, quarantined, known, negReply, negDone, sessEp,
                   rtNewer, chain, chainSeen, chainUsed, estops, ladder, snap, snapRevEq, snapBehind,
                   sessVars, execVars, ghostVars>>

\* Step 5, in two parts: the provider answers a heartbeat with its state and
\* stop revision; later, the runtime receives that reply.
HeartbeatSnapshot ==
    /\ rt = "Running" /\ stdin = "open" /\ snap = "none" /\ rec \in {"resume", "confirm"}
    /\ ps # "Exited"
    /\ snap' = IF ps = "Armed" THEN "armed" ELSE "other"
    /\ snapRevEq' = ~revChanged /\ snapBehind' = FALSE
    /\ UNCHANGED <<rt, shut, latch, estop, quarantined, known, negReply, negDone, rec, sessEp,
                   rtNewer, chain, chainSeen, chainUsed, estops, ladder, sessVars, execVars, ghostVars>>

ConfirmOK ==
    /\ rec = "confirm" /\ snap = "armed"
    /\ ConfirmChecksRevision => (snapRevEq /\ ~rtNewer)

\* The reply shows ARMED with the resumed revision; only then the latches
\* and any quarantine clear.
ConfirmArmed ==
    /\ Live /\ rt = "Running" /\ ConfirmOK
    /\ latch' = FALSE /\ estop' = FALSE /\ quarantined' = FALSE
    /\ rec' = "none" /\ known' = "enforce" /\ rtNewer' = FALSE
    /\ snap' = "none" /\ snapRevEq' = FALSE /\ snapBehind' = FALSE
    /\ lostAt' = "none" /\ stopInRec' = FALSE
    /\ UNCHANGED <<rt, shut, negReply, negDone, sessEp, chain, chainSeen, chainUsed, estops, ladder,
                   sessVars, execVars, stopPlan, heldDrop, exitOK, shutReached, shutInvalid,
                   silentResume, replacement, cut, negLost>>

\* Any other reply confirms nothing.
DropSnapshot ==
    /\ snap # "none" /\ rt = "Running" /\ ~ConfirmOK
    /\ snap' = "none" /\ snapRevEq' = FALSE /\ snapBehind' = FALSE
    /\ UNCHANGED <<rt, shut, latch, estop, quarantined, known, negReply, negDone, rec, sessEp,
                   rtNewer, chain, chainSeen, chainUsed, estops, ladder, sessVars, execVars, ghostVars>>

\* A reply lost or late: the provider stays blocked (quarantined) and no
\* longer holds the software-stop latch; the recovery is retried from step 2.
RecoveryTimeout ==
    /\ Live /\ rt = "Running" /\ rec \in {"setwill", "resume", "confirm"}
    /\ rec' = "none" /\ quarantined' = TRUE /\ estop' = FALSE /\ lostAt' = IF TrackWitness THEN rec ELSE lostAt
    /\ UNCHANGED <<rt, shut, latch, known, negReply, negDone, sessEp, rtNewer, chain,
                   chainSeen, chainUsed, estops, ladder, snap, snapRevEq, snapBehind, sessVars, execVars,
                   stopPlan, heldDrop, exitOK, shutReached, shutInvalid, silentResume,
                   replacement, cut, stopInRec, negLost>>

\* Recovery of a session the runtime does not arm: the latches clear as today.
LegacyRecover ==
    /\ Live /\ rt = "Running" /\ rec = "none" /\ ~quarantined /\ (latch \/ estop)
    /\ ~IntendEnforce /\ ladder = <<>> /\ q = <<>> /\ ps # "Exited"
    /\ latch' = FALSE /\ estop' = FALSE /\ stopPlan' = {}
    /\ UNCHANGED <<rt, shut, quarantined, known, negReply, negDone, rec, sessEp, rtNewer,
                   chain, chainSeen, chainUsed, estops, ladder, snap, snapRevEq, snapBehind, sessVars, execVars,
                   heldDrop, exitOK, shutReached, shutInvalid, silentResume, replacement, cut,
                   lostAt, stopInRec, negLost>>

\* ---- the runtime stalls, crashes, fails the session, restarts it ----------
Hang ==
    /\ EnvHang /\ Live /\ rt = "Running"
    /\ rt' = "Hung"
    /\ UNCHANGED <<shut, latch, estop, quarantined, known, negReply, negDone, rec, sessEp,
                   rtNewer, chain, chainSeen, chainUsed, estops, ladder, snap, snapRevEq, snapBehind,
                   sessVars, execVars, ghostVars>>

Unhang ==
    /\ Live /\ rt = "Hung"
    /\ rt' = "Running"
    /\ UNCHANGED <<shut, latch, estop, quarantined, known, negReply, negDone, rec, sessEp,
                   rtNewer, chain, chainSeen, chainUsed, estops, ladder, snap, snapRevEq, snapBehind,
                   sessVars, execVars, ghostVars>>

Crash ==
    /\ rt \in {"Running", "Hung"} /\ NotShutDown
    /\ rt' = "Gone"
    /\ UNCHANGED <<shut, latch, estop, quarantined, known, negReply, negDone, rec, sessEp,
                   rtNewer, chain, chainSeen, chainUsed, estops, ladder, snap, snapRevEq, snapBehind,
                   sessVars, execVars, ghostVars>>

\* Framing damaged, no heartbeat reply within T_h, or a failed device
\* executor, also during an orderly stop: no Release, stdin closes (EOF
\* without release). A reply that times out with the framing intact is not
\* this, and is not modelled.
SessionFails ==
    /\ NotShutDown /\ rt = "Running" /\ stdin = "open" /\ ps \notin {"Released", "Exited"}
    /\ stdin' = "closed" /\ latch' = TRUE /\ rec' = "none"
    /\ negReply' = "none" /\ snap' = "none" /\ snapRevEq' = FALSE /\ snapBehind' = FALSE
    /\ UNCHANGED <<rt, shut, estop, quarantined, known, negDone, sessEp, rtNewer, chain,
                   chainSeen, chainUsed, estops, ladder,
                   ps, regime, willSet, armedWill, pending, started, episode, unseen,
                   revChanged, resumed, q, sid, pHold, stopInstalled, dupLadder,
                   execVars, ghostVars>>

\* A replacement process: every session-local value starts afresh.
RestartProvider ==
    /\ Live /\ rt = "Running" /\ ps = "Exited"
    /\ ps' = "Legacy" /\ regime' = "legacy" /\ willSet' = FALSE /\ armedWill' = FALSE
    /\ pending' = <<>> /\ started' = FALSE /\ episode' = FALSE /\ unseen' = FALSE
    /\ revChanged' = FALSE /\ resumed' = FALSE /\ stdin' = "open" /\ q' = <<>>
    /\ sid' = 0 /\ pHold' = FALSE /\ stopInstalled' = FALSE /\ dupLadder' = FALSE
    /\ hwWill' = 0 /\ hwStop' = <<0, 0>>
    /\ known' = "legacy" /\ negDone' = FALSE /\ negReply' = "none" /\ sessEp' = FALSE
    /\ replacement' = TrackWitness /\ cut' = FALSE /\ negLost' = FALSE
    /\ UNCHANGED <<rt, shut, latch, estop, quarantined, rec, rtNewer, chain, chainSeen, chainUsed, estops, ladder,
                   snap, snapRevEq, snapBehind, out, writers, twice, heldWrite,
                   stopPlan, heldDrop, exitOK, shutReached, shutInvalid, silentResume, lostAt,
                   stopInRec>>

\* ---- the provider ----------------------------------------------------------
\* Silence: from Armed, or from a Stopped session whose stop plan was
\* invalid and whose will therefore stays armed. Never while held.
Silence ==
    /\ HeartbeatsStopped /\ stdin = "open" /\ ~pHold
    /\ \/ ps = "Armed"
       \/ ps = "Stopped" /\ armedWill /\ pending = <<>>
    /\ ps' = IF ArmedWillCalls = <<>> THEN "Done" ELSE "Lost"
    /\ pending' = ArmedWillCalls
    /\ started' = FALSE /\ episode' = TRUE /\ unseen' = TRUE /\ revChanged' = TRUE
    /\ resumed' = FALSE /\ snapBehind' = (snap # "none")
    /\ UNCHANGED <<rt, shut, latch, estop, quarantined, known, negReply, negDone, rec, sessEp,
                   rtNewer, chain, chainSeen, chainUsed, estops, ladder, snap, snapRevEq,
                   regime, willSet, armedWill, stdin, q, sid, pHold, stopInstalled, dupLadder,
                   execVars, ghostVars>>

RunWillCall ==
    /\ ps \in {"Lost", "Executing"} /\ pending # <<>>
    /\ Exec1(Head(pending))
    /\ pending' = Tail(pending)
    /\ started' = TRUE
    /\ ps' = IF Len(pending) = 1 THEN "Done" ELSE "Executing"
    /\ UNCHANGED <<rtVars, regime, willSet, armedWill, episode, unseen, revChanged, resumed,
                   stdin, q, sid, pHold, stopInstalled, dupLadder, ghostVars>>

RunStopCall ==
    /\ ps = "Stopped" /\ pending # <<>>
    /\ HoldPauses => ~pHold
    /\ Exec1(Head(pending))
    /\ pending' = Tail(pending)
    /\ UNCHANGED <<rtVars, ps, regime, willSet, armedWill, started, episode, unseen,
                   revChanged, resumed, stdin, q, sid, pHold, stopInstalled, dupLadder,
                   ghostVars>>

\* A heartbeat reply reaches the runtime after a declared loss. Before any
\* call started, the heartbeat ends the episode as CANCELLED; otherwise the
\* runtime sees the episode for the first time and latches, and a recovery
\* in progress ends.
Heartbeat ==
    /\ rt = "Running" /\ stdin = "open" /\ NotShutDown
    /\ unseen /\ ps \in {"Lost", "Executing", "Done"}
    /\ unseen' = FALSE
    /\ IF ps = "Lost" /\ ~started
         THEN /\ ps' = "Armed" /\ pending' = <<>> /\ episode' = FALSE
              /\ UNCHANGED <<latch, rec, sessEp>>
         ELSE /\ latch' = TRUE /\ rec' = "none" /\ sessEp' = TRUE
              /\ UNCHANGED <<ps, pending, episode>>
    /\ UNCHANGED <<rt, shut, estop, quarantined, known, negReply, negDone, rtNewer, chain,
                   chainSeen, chainUsed, estops, ladder, snap, snapRevEq, snapBehind,
                   regime, willSet, armedWill, started, revChanged, resumed, stdin, q, sid,
                   pHold, stopInstalled, dupLadder, execVars, ghostVars>>

\* The calls a session runs when it ends unplanned, by state; nothing while
\* held.
EofCalls ==
    CASE ps = "Armed" -> ArmedWillCalls
      [] ps \in {"Lost", "Executing"} -> pending
      [] ps = "Stopped" -> (IF EofRunsPlan THEN pending
                            ELSE SelectSeq(pending, LAMBDA c : c.k = "Will")) \o ArmedWillCalls
      [] OTHER -> <<>>

\* EOF without a release: the runtime crashed or closed stdin.
EofWithoutRelease ==
    /\ EofSeen /\ ps \notin {"Released", "Exited"}
    /\ IF ps = "Legacy"
         THEN /\ out' = IF LegacyStopsOnExit THEN [o \in Out |-> "Safe"] ELSE out
              /\ UNCHANGED <<writers, hwWill, hwStop, twice, heldWrite, heldDrop>>
         ELSE IF pHold
           THEN /\ NoExec /\ heldDrop' = heldDrop \cup Outs(StopPending)
           ELSE /\ ExecList(EofCalls) /\ UNCHANGED heldDrop
    /\ cut' = (cut \/ (ps = "Legacy" /\ (ladder # <<>> \/ (q # <<>> /\ Head(q).k = "Ladder"))))
    /\ ps' = "Exited" /\ pending' = <<>> /\ q' = <<>>
    /\ UNCHANGED <<rtVars, regime, willSet, armedWill, started, episode, unseen, revChanged,
                   resumed, stdin, sid, pHold, stopInstalled, dupLadder,
                   stopPlan, shutReached, shutInvalid, silentResume, replacement, lostAt,
                   stopInRec, negLost>>
    /\ ExitCheck

\* A released session exits when stdin closes or the runtime is gone.
ReleasedExit ==
    /\ ps = "Released" /\ EofSeen
    /\ ps' = "Exited" /\ q' = <<>>
    /\ UNCHANGED <<rtVars, regime, willSet, armedWill, pending, started, episode, unseen,
                   revChanged, resumed, stdin, sid, pHold, stopInstalled, dupLadder, execVars,
                   stopPlan, heldDrop, shutReached, shutInvalid, silentResume, replacement, cut,
                   lostAt, stopInRec, negLost>>
    /\ ExitCheck

\* ---- orderly shutdown ------------------------------------------------------
\* The lifecycle gate closes and the tree stops.
BeginShutdown ==
    /\ shut = "none" /\ rt = "Running"
    /\ shut' = "gate" /\ rec' = "none"
    /\ UNCHANGED <<rt, latch, estop, quarantined, known, negReply, negDone, sessEp, rtNewer,
                   chain, chainSeen, chainUsed, estops, ladder, snap, snapRevEq, snapBehind,
                   sessVars, execVars, ghostVars>>

OnShutdownStep ==
    /\ shut = "gate" /\ rt = "Running"
    /\ shut' = "stopping"
    /\ shutReached' = (ps \notin {"Released", "Exited"} /\ stdin = "open")
    /\ IF OnShutdown = "safe_state" /\ ShutdownUsesStop /\ SendsEnterStop
         THEN /\ \E valid \in IF EnvInvalid THEN BOOLEAN ELSE {TRUE} : StopEffect(Ladder, "none", valid) /\ shutInvalid' = ~valid
              /\ RuntimeStop
              /\ UNCHANGED ladder
         ELSE /\ ladder' = IF /\ OnShutdown = "safe_state"
                                /\ (SendsLadder \/ (~ShutdownUsesStop /\ SendsEnterStop))
                             THEN Ladder ELSE ladder
              /\ UNCHANGED <<sessEp, latch, rtNewer, stopInRec, snapBehind,
                             ps, armedWill, pending, episode, unseen, revChanged, resumed,
                             sid, pHold, stopInstalled, dupLadder, stopPlan, shutInvalid>>
    /\ UNCHANGED <<rt, estop, quarantined, known, negReply, negDone, rec, chain, chainSeen, chainUsed, estops,
                   snap, snapRevEq, regime, willSet, started, stdin, q, execVars,
                   heldDrop, exitOK, silentResume, replacement, cut, lostAt, negLost>>

\* Release goes once the shutdown stop is acknowledged and the ladder done,
\* or at once if the session has failed. Calls left run at once, unless held.
Release ==
    /\ shut = "stopping" /\ rt = "Running"
    /\ (ladder = <<>> /\ q = <<>>) \/ stdin = "closed"
    /\ shut' = "released"
    /\ IF stdin = "open" /\ (ps \in StopAccepting \/ (~ReleaseRefusedInLegacy /\ ps = "Legacy"))
         THEN /\ IF pHold
                   THEN NoExec /\ heldDrop' = heldDrop \cup Outs(StopPending)
                   ELSE ExecList(pending) /\ UNCHANGED heldDrop
              /\ ps' = "Released" /\ pending' = <<>>
         ELSE UNCHANGED <<execVars, ps, pending, heldDrop>>
    /\ UNCHANGED <<rt, latch, estop, quarantined, known, negReply, negDone, rec, sessEp, rtNewer,
                   chain, chainSeen, chainUsed, estops, ladder, snap, snapRevEq, snapBehind,
                   regime, willSet, armedWill, started, episode, unseen, revChanged, resumed,
                   stdin, q, sid, pHold, stopInstalled, dupLadder,
                   stopPlan, exitOK, shutReached, shutInvalid, silentResume, replacement, cut,
                   lostAt, stopInRec, negLost>>

CloseStdin ==
    /\ shut = "released"
    /\ shut' = "done" /\ stdin' = "closed"
    /\ UNCHANGED <<rt, latch, estop, quarantined, known, negReply, negDone, rec, sessEp, rtNewer,
                   chain, chainSeen, chainUsed, estops, ladder, snap, snapRevEq, snapBehind,
                   ps, regime, willSet, armedWill, pending, started, episode, unseen,
                   revChanged, resumed, q, sid, pHold, stopInstalled, dupLadder,
                   execVars, ghostVars>>

\* The provider has exited; a replacement may follow, or nothing more happens.
Terminated ==
    /\ ps = "Exited"
    /\ UNCHANGED vars

Next ==
    \/ Terminated
    \/ NegSend \/ NegReply \/ NegReplyLost \/ LearnRegime \/ ObserveArm \/ ReloadObserve
    \/ (\E o \in Out : Accept(o)) \/ Dispatch \/ LadderStep
    \/ Estop \/ DupStop \/ ChainTrip \/ ChainReset \/ ObserveChain \/ ObserveChainRelease
    \/ AskRecover \/ RecvSetWillReply \/ SendResume \/ RecvResumeReply
    \/ HeartbeatSnapshot \/ ConfirmArmed \/ DropSnapshot \/ RecoveryTimeout \/ LegacyRecover
    \/ Hang \/ Unhang \/ Crash \/ SessionFails \/ RestartProvider
    \/ Silence \/ RunWillCall \/ RunStopCall \/ Heartbeat \/ EofWithoutRelease \/ ReleasedExit
    \/ BeginShutdown \/ OnShutdownStep \/ Release \/ CloseStdin

Spec == Init /\ [][Next]_vars

\* Environmental assumptions for the liveness properties, and nothing more:
\* the provider process keeps being scheduled (silence detection, will and
\* stop calls, its execution queue, exit on EOF or after Release); every
\* will or stop handler returns (a call is one atomic step here); and a
\* runtime that has sent Release goes on to close stdin. Runtime crashes,
\* stalls, operator actions and the stop chain get no fairness: they may
\* happen or not, and a chain may hold for ever.
FairSpec ==
    /\ Spec
    /\ WF_vars(Silence) /\ WF_vars(RunWillCall) /\ WF_vars(RunStopCall) /\ WF_vars(Dispatch)
    /\ WF_vars(EofWithoutRelease) /\ WF_vars(ReleasedExit) /\ WF_vars(CloseStdin)

\* ---- safety properties -----------------------------------------------------
TypeOK ==
    /\ rt \in {"Running", "Hung", "Gone"}
    /\ shut \in {"none", "gate", "stopping", "released", "done"}
    /\ rec \in {"none", "setwill", "willok", "resume", "confirm"}
    /\ known \in {"legacy", "unknown", "enforce"}
    /\ snap \in {"none", "armed", "other"}
    /\ ps \in PStates
    /\ regime \in {"legacy", "observe", "enforce"}
    /\ stdin \in {"open", "closed"}
    /\ sid \in 0..MaxStop
    /\ \A j \in DOMAIN pending : pending[j] \in Calls /\ Id(pending[j]) \in Ids
    /\ \A j \in DOMAIN q : q[j] \in Calls
    /\ Len(q) <= 1
    /\ out \in [Out -> Values]
    /\ hwWill \in 0..Len(Will) /\ hwStop \in Ids \cup {<<0, 0>>}
    /\ stopPlan \subseteq Out /\ heldDrop \subseteq Out
    /\ writers \subseteq Tags
    /\ lostAt \in {"none", "setwill", "resume", "confirm"}

\* From a loss or stop until Resume or a cancelled episode, no ordinary call
\* (API, tree, hook, worker, legacy ladder) changes an output.
NoOrdinaryInEpisode == "Ordinary" \notin writers

\* Once a valid stop, a hold included, is installed, no will call runs until
\* Resume.
NoWillInStop == "WillInStop" \notin writers

\* Every output a stop covers and has already reached stays safe until a
\* recovery re-arms the provider; calls still pending, and calls a session
\* left unrun because it ended while held, are the exceptions.
StopHolds ==
    \A o \in stopPlan \ heldDrop : (o \notin Outs(StopPending)) => out[o] = "Safe"

\* Each accepted action identity runs at most once in a provider process.
AtMostOnce == ~twice

\* While a hold is accepted, nothing writes to any output.
NoWriteWhileHeld == ~heldWrite

\* A stop plan that fails validation leaves the will armed as the loss action.
InvalidStopKeepsWill == (ps = "Stopped" /\ ~stopInstalled /\ willSet) => armedWill

\* Each legacy or observe session leaves through its own exit stop.
LegacyKeepsExitStop == exitOK

\* on_shutdown: safe_state, per provider state: once its stop or ladder has
\* reached the session and the provider has settled (released, exited, or
\* Stopped with its plan terminal), every output is safe.
ShutdownSettled ==
    \/ ps \in {"Released", "Exited"}
    \/ ps = "Stopped" /\ pending = <<>>
AfterOnShutdownSafeStrict ==
    (OnShutdown = "safe_state" /\ shutReached /\ shut \in {"stopping", "released", "done"}
        /\ ShutdownSettled)
        => AllSafe(out)
\* The documented limits: a legacy session without an exit stop that ends
\* before the ladder is done; a session that ends or is released while the
\* chain holds, leaving its stop calls to the physical stop; and a shutdown
\* plan that fails validation.
LegacyLadderCut == cut /\ ~LegacyStopsOnExit
HeldAtEnd == heldDrop # {}
AfterOnShutdownSafe ==
    ~(LegacyLadderCut \/ HeldAtEnd \/ shutInvalid) => AfterOnShutdownSafeStrict
AfterOnShutdownSafeButHeld ==
    ~(LegacyLadderCut \/ shutInvalid) => AfterOnShutdownSafeStrict
AfterOnShutdownSafeButInvalid ==
    ~(LegacyLadderCut \/ HeldAtEnd) => AfterOnShutdownSafeStrict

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

\* A started will, or an accepted stop plan not held, runs to its end.
Unresolved == ps \in {"Lost", "Executing"} \/ (ps = "Stopped" /\ pending # <<>> /\ ~pHold)
EpisodeEnds == Unresolved ~> ~Unresolved

\* Every accepted will or stop call that is not superseded gets a terminal
\* result (it runs, or the process ends), unless a hold pauses it; every
\* accepted ordinary call is dispatched or refused. Calls leave pending in
\* order (run, superseded, or dropped when the process ends), so "pending
\* empties unless held" implies that every identity in it leaves, unless
\* held; checking the per-identity form directly is too slow at this size.
ActionsTerminate ==
    /\ (pending # <<>>) ~> (pending = <<>> \/ pHold)
    /\ (q # <<>>) ~> (q = <<>>)

\* A released session exits.
ReleasedExits == ps = "Released" ~> ps = "Exited"

\* ---- witnesses: each claims something never happens; TLC must refute it ----
NeverReplacementRecovered == [][~(ConfirmArmed /\ replacement /\ ~sessEp)]_vars
NeverRetryAfterLostSetWill == [][~(ConfirmArmed /\ lostAt = "setwill")]_vars
NeverRetryAfterLostResume == [][~(ConfirmArmed /\ lostAt = "resume")]_vars
NeverRetryAfterLostConfirm == [][~(ConfirmArmed /\ lostAt = "confirm")]_vars
\* A stop comes during a recovery, and a later recovery of that episode, with
\* Resume, completes.
NeverRecoveredAfterStop == [][~(ConfirmArmed /\ stopInRec /\ sessEp)]_vars
\* The first SetWill's reply is lost, and the runtime still learns enforce.
NeverNegotiatedAfterLoss ==
    [][~(negLost /\ known = "unknown" /\ known' = "enforce" /\ negDone')]_vars
\* The chain releases while a hold has stop calls paused (EpisodeEnds and
\* ActionsTerminate then say they run).
NeverReleaseWithPausedCalls ==
    [][~(ObserveChainRelease /\ pHold /\ StopPending # <<>> /\ ~pHold')]_vars
=============================================================================
