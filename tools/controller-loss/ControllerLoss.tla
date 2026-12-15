---------------------------- MODULE ControllerLoss ----------------------------
(* A bounded model of the controller-loss design in                          *)
(* docs/rfcs/controller-loss.md: one provider session, its will, the         *)
(* runtime's controller-loss latch and software stop, and the ways the       *)
(* runtime can go away. Non-normative; see README.md for what it leaves out. *)
EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS
    Dev,                \* devices on the one provider
    Will,               \* the will: a sequence of [d |-> device, v |-> "Safe" or "On"]
    LegacyStopsOnExit,  \* the provider's own exit stop, as sparkfun and adafruit have today
    OnShutdownSafe,     \* safety.on_shutdown is safe_state (TRUE) or leave (FALSE)
    \* Guards under test. The passing configuration sets each to the RFC's rule;
    \* a regression configuration flips one.
    SafeCancelsPending, \* a safe_state call cancels the will's pending calls for its device
    SafeSuppressesWill, \* a safe_state call takes its device out of the armed will until re-armed
    HooksMarkedSafe,    \* FAULT hooks carry the safe_state mark
    ProviderRevokes,    \* the provider refuses ordinary calls from the moment of loss
    OnShutdownMarked,   \* on_shutdown's calls carry the safe_state mark
    NoArmDuringEstop,   \* no SetWill while the software stop is latched
    ApiClosedAtShutdown,\* operator calls end before on_shutdown runs
    ReleaseLegacy       \* Release is accepted by a session that never accepted a will

Values == {"Safe", "On"}
Writers == {"Tree", "Operator", "Hook", "Will", "Safe"}
ProviderStates == {"Legacy", "Armed", "Lost", "Executing", "Done", "Released", "Exited"}

VARIABLES
    rt,          \* runtime: "Running", "Hung" (tick thread stuck, rest alive), "Gone" (crashed)
    mode,        \* "MANUAL", "AUTO", "FAULT"
    latch,       \* the runtime's controller-loss latch on this provider
    estop,       \* the runtime's software-stop latch
    ps,          \* the provider session's state
    pending,     \* the will's calls not yet run
    started,     \* a will call has started in this incident
    failed,      \* the runtime has marked the session failed
    shut,        \* orderly shutdown step: "none", "tree", "onshutdown", "released", "done"
    out,         \* each device's output
    stopped,     \* a safe_state call has made this device safe, and no recovery since
    lossWriters, \* who changed an output while the session was in Lost, Executing, Done or Released
    everArmed,   \* the session has accepted a will
    suppressed   \* devices a safe_state call has taken out of the will until it is re-armed

vars == <<rt, mode, latch, estop, ps, pending, started, failed, shut, out,
          stopped, lossWriters, everArmed, suppressed>>

LossStates == {"Lost", "Executing", "Done", "Released"}
Authorised == ps \in {"Legacy", "Armed"} \/ (~ProviderRevokes /\ ps \in {"Lost", "Executing", "Done"})

\* An ordinary call reaches the device only if the provider still grants authority.
Write(d, v, who) ==
    /\ out' = [out EXCEPT ![d] = v]
    /\ lossWriters' = IF ps \in LossStates THEN lossWriters \cup {who} ELSE lossWriters

Cancel(s, d) == SelectSeq(s, LAMBDA c : c.d # d)

\* Run a list of will calls at once, as EOF without a release and Release do.
RunList(list) ==
    /\ out' = [d \in Dev |->
                 LET mine == SelectSeq(list, LAMBDA c : c.d = d)
                 IN IF Len(mine) = 0 THEN out[d] ELSE mine[Len(mine)].v]
    /\ lossWriters' = IF Len(list) > 0 THEN lossWriters \cup {"Will"} ELSE lossWriters
    /\ pending' = <<>>

\* The will as armed now: without the devices a safe_state call took out.
ArmedWill == SelectSeq(Will, LAMBDA c : c.d \notin suppressed)

\* The calls left: the whole will if no loss was declared yet, else what is pending.
CallsLeft == IF ps = "Armed" THEN ArmedWill ELSE pending
RunAll == RunList(CallsLeft)

Init ==
    /\ rt = "Running"
    /\ mode \in {"MANUAL", "AUTO"}
    /\ latch = FALSE
    /\ estop = FALSE
    /\ ps = "Legacy"
    /\ pending = <<>>
    /\ started = FALSE
    /\ failed = FALSE
    /\ shut = "none"
    /\ out \in [Dev -> Values]
    /\ stopped = [d \in Dev |-> FALSE]
    /\ lossWriters = {}
    /\ everArmed = FALSE
    /\ suppressed = {}

Live == shut = "none"

\* ---- the runtime arms the provider -------------------------------------------
Arm ==
    /\ Live /\ rt = "Running" /\ ~failed /\ (~estop \/ ~NoArmDuringEstop) /\ ps = "Legacy"
    /\ ps' = "Armed" /\ everArmed' = TRUE /\ suppressed' = {}
    /\ UNCHANGED <<rt, mode, latch, estop, pending, started, failed, shut, out,
                   stopped, lossWriters>>

\* ---- ordinary actuation ----------------------------------------------------
Tree(d, v) ==
    /\ Live /\ rt = "Running" /\ mode = "AUTO" /\ ~latch /\ ~estop /\ ~failed
    /\ IF Authorised THEN Write(d, v, "Tree") ELSE UNCHANGED <<out, lossWriters>>
    /\ UNCHANGED <<rt, mode, latch, estop, ps, pending, started, failed, shut,
                   stopped, everArmed, suppressed>>

Operator(d, v) ==
    /\ \/ shut = "none"
       \/ ~ApiClosedAtShutdown /\ shut \in {"tree", "onshutdown"}
    /\ rt \in {"Running", "Hung"} /\ mode \in {"MANUAL", "FAULT"}
    /\ ~latch /\ ~estop /\ ~failed
    /\ IF Authorised THEN Write(d, v, "Operator") ELSE UNCHANGED <<out, lossWriters>>
    /\ UNCHANGED <<rt, mode, latch, estop, ps, pending, started, failed, shut,
                   stopped, everArmed, suppressed>>

\* A FAULT hook drives anything a project declares; "On" stands for that.
Hook(d, v) ==
    /\ Live /\ rt = "Running" /\ mode = "FAULT" /\ ~failed
    /\ IF HooksMarkedSafe
         THEN /\ ps \notin {"Released", "Exited"} /\ ~estop
              /\ Write(d, v, "Hook")
         ELSE IF ~latch /\ ~estop /\ Authorised THEN Write(d, v, "Hook")
                                      ELSE UNCHANGED <<out, lossWriters>>
    /\ UNCHANGED <<rt, mode, latch, estop, ps, pending, started, failed, shut,
                   stopped, everArmed, suppressed>>

\* FAULT for a reason outside this provider: an operator's request, the stop
\* chain, another provider. Its hooks then run against this provider too.
RequestFault ==
    /\ Live /\ rt = "Running" /\ mode # "FAULT"
    /\ mode' = "FAULT"
    /\ UNCHANGED <<rt, latch, estop, ps, pending, started, failed, shut, out,
                   stopped, lossWriters, everArmed, suppressed>>

\* The operator enters AUTO, which no latch may hold.
EnterAuto ==
    /\ Live /\ rt = "Running" /\ mode = "MANUAL" /\ ~latch /\ ~estop /\ ~failed
    /\ mode' = "AUTO"
    /\ UNCHANGED <<rt, latch, estop, ps, pending, started, failed, shut, out,
                   stopped, lossWriters, everArmed, suppressed>>

\* The operator leaves a FAULT that no latch holds.
LeaveFault ==
    /\ Live /\ rt = "Running" /\ mode = "FAULT" /\ ~latch /\ ~estop
    /\ mode' = "MANUAL"
    /\ UNCHANGED <<rt, latch, estop, ps, pending, started, failed, shut, out,
                   stopped, lossWriters, everArmed, suppressed>>

\* ---- the software stop: safe_state calls to every device ---------------------
SafeCalls ==
    IF ps \in {"Released", "Exited"} THEN UNCHANGED <<out, lossWriters, pending, stopped, suppressed>>
    ELSE /\ out' = [d \in Dev |-> "Safe"]
         /\ lossWriters' = IF ps \in LossStates THEN lossWriters \cup {"Safe"} ELSE lossWriters
         /\ pending' = IF SafeCancelsPending THEN <<>> ELSE pending
         /\ suppressed' = IF SafeSuppressesWill THEN Dev ELSE suppressed
         /\ stopped' = [d \in Dev |-> TRUE]

Estop ==
    /\ Live /\ rt \in {"Running", "Hung"} /\ ~failed
    /\ estop' = TRUE
    /\ mode' = "FAULT"
    /\ SafeCalls
    \* A safe_state call during a loss counts as a call that ran: the report
    \* must not read as "the controller came back".
    /\ ps' = IF ps \in {"Lost", "Executing"} /\ SafeCancelsPending THEN "Done" ELSE ps
    /\ started' = IF ps \in {"Lost", "Executing"} THEN TRUE ELSE started
    /\ UNCHANGED <<rt, latch, failed, shut, everArmed>>

\* The operator clears the software stop; this is a recovery, and the runtime
\* sends SetWill again, which restores the devices the stop took out.
ClearEstop ==
    /\ \/ shut = "none"
       \/ ~ApiClosedAtShutdown /\ shut \in {"tree", "onshutdown"}
    /\ rt = "Running" /\ estop /\ ~latch
    /\ estop' = FALSE
    /\ stopped' = [d \in Dev |-> FALSE]
    /\ suppressed' = IF ps = "Armed" THEN {} ELSE suppressed
    /\ UNCHANGED <<rt, mode, latch, ps, pending, started, failed, shut, out,
                   lossWriters, everArmed>>

\* ---- the runtime stalls, recovers, fails the session, or crashes ------------
Hang ==
    /\ Live /\ rt = "Running"
    /\ rt' = "Hung"
    /\ UNCHANGED <<mode, latch, estop, ps, pending, started, failed, shut, out,
                   stopped, lossWriters, everArmed, suppressed>>

Unhang ==
    /\ Live /\ rt = "Hung"
    /\ rt' = "Running"
    /\ UNCHANGED <<mode, latch, estop, ps, pending, started, failed, shut, out,
                   stopped, lossWriters, everArmed, suppressed>>

SessionFails ==
    /\ Live /\ rt = "Running" /\ ~failed /\ ps = "Armed"
    /\ failed' = TRUE
    /\ latch' = TRUE
    /\ mode' = "FAULT"
    /\ UNCHANGED <<rt, estop, ps, pending, started, shut, out, stopped,
                   lossWriters, everArmed, suppressed>>

Crash ==
    /\ rt \in {"Running", "Hung"} /\ shut \in {"none", "tree", "onshutdown"}
    /\ rt' = "Gone"
    /\ UNCHANGED <<mode, latch, estop, ps, pending, started, failed, shut, out,
                   stopped, lossWriters, everArmed, suppressed>>

\* ---- the provider ------------------------------------------------------------
HeartbeatsStopped == rt \in {"Hung", "Gone"} \/ failed

Silence ==
    /\ ps = "Armed" /\ HeartbeatsStopped /\ shut \in {"none", "tree"}
    /\ ps' = IF Len(ArmedWill) = 0 THEN "Done" ELSE "Lost"
    /\ pending' = ArmedWill
    /\ started' = FALSE
    /\ UNCHANGED <<rt, mode, latch, estop, failed, shut, out, stopped,
                   lossWriters, everArmed, suppressed>>

RunCall ==
    /\ ps \in {"Lost", "Executing"} /\ Len(pending) > 0
    /\ Write(Head(pending).d, Head(pending).v, "Will")
    /\ pending' = Tail(pending)
    /\ started' = TRUE
    /\ ps' = IF Len(pending) = 1 THEN "Done" ELSE "Executing"
    /\ UNCHANGED <<rt, mode, latch, estop, failed, shut, stopped, everArmed, suppressed>>

LostWithNothingLeft ==
    /\ ps = "Lost" /\ Len(pending) = 0
    /\ ps' = "Done"
    /\ UNCHANGED <<rt, mode, latch, estop, pending, started, failed, shut, out,
                   stopped, lossWriters, everArmed, suppressed>>

\* A heartbeat reaches the provider and its reply reaches the runtime.
Heartbeat ==
    /\ rt = "Running" /\ ~failed /\ shut \in {"none", "tree", "onshutdown"}
    /\ ps \in {"Lost", "Executing", "Done"}
    /\ IF ps = "Lost" /\ ~started
         THEN /\ ps' = "Armed" /\ pending' = <<>>
              /\ UNCHANGED <<latch, mode>>
         ELSE /\ latch' = TRUE /\ mode' = "FAULT"
              /\ UNCHANGED <<ps, pending>>
    /\ UNCHANGED <<rt, estop, started, failed, shut, out, stopped, lossWriters,
                   everArmed, suppressed>>

\* The operator recovers once the report is complete; the runtime sends Resume.
Recover ==
    /\ Live /\ rt = "Running" /\ latch /\ ~failed /\ ps = "Done"
    /\ latch' = FALSE /\ mode' = "MANUAL" /\ ps' = "Armed" /\ started' = FALSE
    /\ stopped' = IF estop THEN stopped ELSE [d \in Dev |-> FALSE]
    /\ UNCHANGED <<rt, estop, pending, failed, shut, out, lossWriters, everArmed, suppressed>>

\* A failed session's report counts as complete at once: nothing more arrives.
RecoverFailed ==
    /\ Live /\ rt = "Running" /\ latch /\ failed
    /\ latch' = FALSE /\ mode' = "MANUAL"
    /\ stopped' = IF estop THEN stopped ELSE [d \in Dev |-> FALSE]
    /\ UNCHANGED <<rt, estop, ps, pending, started, failed, shut, out, lossWriters,
                   everArmed, suppressed>>

\* A failed session is restarted: the old provider gets EOF and runs what is
\* left, the runtime waits for it, and the replacement is armed with the latch
\* still set.
RestartAfterFailure ==
    /\ Live /\ rt = "Running" /\ failed
    /\ IF ps \in {"Armed", "Lost", "Executing"} THEN RunAll
                                              ELSE UNCHANGED <<out, lossWriters, pending>>
    \* The replacement is a new process with a new session: nothing suppressed.
    \* It is armed at once unless the software stop is latched.
    /\ ps' = IF estop /\ NoArmDuringEstop THEN "Legacy" ELSE "Armed"
    /\ suppressed' = {}
    /\ started' = FALSE /\ failed' = FALSE
    /\ UNCHANGED <<rt, mode, latch, estop, shut, stopped, everArmed>>

\* The runtime crashed: EOF without a release.
EofWithoutRelease ==
    /\ rt = "Gone" /\ ps \notin {"Released", "Exited"}
    /\ IF ps = "Legacy"
         THEN /\ out' = IF LegacyStopsOnExit THEN [d \in Dev |-> "Safe"] ELSE out
              /\ UNCHANGED <<pending, lossWriters>>
         ELSE RunAll
    /\ ps' = "Exited"
    /\ UNCHANGED <<rt, mode, latch, estop, started, failed, shut, stopped, everArmed, suppressed>>

\* ---- orderly shutdown --------------------------------------------------------
StopTree ==
    /\ shut = "none" /\ rt = "Running"     \* joins the tick thread: never while Hung
    /\ shut' = "tree"
    /\ UNCHANGED <<rt, mode, latch, estop, ps, pending, started, failed, out,
                   stopped, lossWriters, everArmed, suppressed>>

OnShutdown ==
    /\ shut = "tree" /\ rt = "Running"
    /\ shut' = "onshutdown"
    /\ IF OnShutdownSafe /\ ~failed /\ (OnShutdownMarked \/ ps \in {"Legacy", "Armed"})
         THEN SafeCalls
         ELSE UNCHANGED <<out, lossWriters, pending, stopped, suppressed>>
    /\ UNCHANGED <<rt, mode, latch, estop, ps, started, failed, everArmed>>

Release ==
    /\ shut = "onshutdown" /\ rt = "Running"
    /\ shut' = "released"
    /\ IF ps \in {"Armed", "Lost", "Executing", "Done"} \/ (ReleaseLegacy /\ ps = "Legacy")
         THEN /\ RunList(pending)
              /\ ps' = "Released"
         ELSE UNCHANGED <<out, lossWriters, pending, ps>>
    /\ UNCHANGED <<rt, mode, latch, estop, started, failed, stopped, everArmed, suppressed>>

\* stdin closes; a released provider exits, a Legacy one runs its own exit path.
CloseStdin ==
    /\ shut = "released"
    /\ shut' = "done"
    /\ IF ps = "Legacy"
         THEN out' = IF LegacyStopsOnExit THEN [d \in Dev |-> "Safe"] ELSE out
         ELSE UNCHANGED out
    /\ ps' = IF ps \in {"Released", "Legacy"} THEN "Exited" ELSE ps
    /\ UNCHANGED <<rt, mode, latch, estop, pending, started, failed, stopped,
                   lossWriters, everArmed, suppressed>>

\* The provider has exited and nothing more happens.
Terminated ==
    /\ ps = "Exited"
    /\ UNCHANGED vars

Next ==
    \/ Terminated
    \/ RequestFault \/ LeaveFault \/ EnterAuto
    \/ Arm \/ Estop \/ ClearEstop \/ Hang \/ Unhang \/ SessionFails \/ Crash
    \/ Silence \/ RunCall \/ LostWithNothingLeft \/ Heartbeat \/ Recover
    \/ RecoverFailed \/ RestartAfterFailure \/ EofWithoutRelease
    \/ StopTree \/ OnShutdown \/ Release \/ CloseStdin
    \/ \E d \in Dev, v \in Values : Tree(d, v) \/ Operator(d, v) \/ Hook(d, v)

Spec == Init /\ [][Next]_vars

\* ---- properties --------------------------------------------------------------
TypeOK ==
    /\ rt \in {"Running", "Hung", "Gone"}
    /\ mode \in {"MANUAL", "AUTO", "FAULT"}
    /\ ps \in ProviderStates
    /\ out \in [Dev -> Values]
    /\ lossWriters \subseteq Writers

\* From a loss until recovery, only the will and the operator's or the
\* shutdown's safe_state calls change an output.
OnlyWillActsAfterLoss == lossWriters \subseteq {"Will", "Safe"}

\* An output a safe_state call made safe stays safe until a recovery.
StopHolds == \A d \in Dev : stopped[d] => out[d] = "Safe"

\* A provider that never accepted a will keeps its own exit stop.
LegacyKeepsExitStop ==
    (ps = "Exited" /\ ~everArmed /\ LegacyStopsOnExit) => \A d \in Dev : out[d] = "Safe"

\* Once on_shutdown: safe_state has run, every output stays safe, unless the
\* session had failed.
AfterOnShutdownSafe ==
    (shut \in {"onshutdown", "released", "done"} /\ OnShutdownSafe /\ ~failed)
        => \A d \in Dev : out[d] = "Safe"

\* An orderly shutdown under on_shutdown: safe_state ends with every output
\* safe, unless the session had failed.
ShutdownLeavesSafe ==
    (shut = "done" /\ OnShutdownSafe /\ ~failed)
        => \A d \in Dev : out[d] = "Safe"
=============================================================================
