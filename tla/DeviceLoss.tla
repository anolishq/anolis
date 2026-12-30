----------------------------- MODULE DeviceLoss -----------------------------
(***************************************************************************)
(* A bounded model of how a device's loss is noticed, latched and its safe *)
(* state re-asserted in the anolis runtime (#794): the state cache's reads *)
(* deciding reachability edges, their delivery to the device-loss latch,   *)
(* the re-assert worker, a provider restart that drops and re-adds the     *)
(* device, and an operator's MANUAL -> AUTO: its request, its commit and   *)
(* the re-arm after it.                                                    *)
(*                                                                         *)
(* It is a model of a design, not of the code, and a passing check says    *)
(* nothing about the C++. See README.md for what is and is not modelled.   *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS
    Delivery,  \* "inorder": edges reach the latch in the order they were
               \* decided; "any": in any order, as two threads can (#403)
    Release,   \* "auto": a re-arm releases (automation on); "return": a
               \* return releases (no automation, #565)
    MaxReads   \* bound on reads, so the model is finite

Outcomes == {"ok", "transport", "internal", "noreply"}
NoRecord == [rep |-> FALSE, t |-> FALSE, valid |-> FALSE]
Edge(s, r, t) == [s |-> s, r |-> r, t |-> t]
Never == Edge(0, TRUE, FALSE)  \* before any edge: the device is reachable

VARIABLES
    reads,         \* reads decided so far
    present,       \* the device is in the provider's published inventory
    dropsLeft,     \* restarts that may still drop it
    avail,         \* the cache: the device answered its last read
    lossRep,       \* the cache: a loss edge was sent since the last return
    lossT,         \* the cache: that outage included a transport failure
    departed,      \* the cache: what it kept of a device dropped while lost (#424)
    seq,           \* the number of the newest edge decided
    pending,       \* edges decided and not yet delivered
    lastDecided,   \* the newest edge decided
    latched,       \* the device-loss latch holds the device
    applied,       \* the newest edge the latch applied
    queued,        \* the worker has a re-assert waiting for the device
    running,       \* the worker is running one
    darkT,         \* history: a read failed at the transport since the last good one
    owed,          \* history: the device came back from a transport loss and no
                   \* re-assert has started since
    droppedDark,   \* history: a restart dropped the device while it was not answering
    treeToLatched, \* history: the tree sent a call to the device while latched
    phase,         \* the operator's MANUAL -> AUTO: "manual", "requested",
                   \* "committed" (AUTO written, the re-arm not yet run) or "auto"
    autoWhileDue,  \* history: AUTO was committed while the device's re-assert was
                   \* due or running, and it had not been lost at the transport again
    releasedWhileDue  \* history: a re-arm released the device while its
                      \* re-assert was due or running

vars == <<reads, present, dropsLeft, avail, lossRep, lossT, departed, seq,
          pending, lastDecided, latched, applied, queued, running, darkT, owed,
          droppedDark, treeToLatched, phase, autoWhileDue, releasedWhileDue>>

\* The variables an action outside MANUAL -> AUTO leaves alone.
autoVars == <<phase, autoWhileDue, releasedWhileDue>>

-----------------------------------------------------------------------------
(* The guards under test. Each is replaced in a regression configuration   *)
(* by the behaviour of a past or suspected bug.                            *)

\* Whether a failed read sends a loss edge (state_cache.cpp, poll_device): the
\* first failure since the device was last back, and again if the outage
\* worsens to a transport failure (#764).
SendsLoss(t) == ~lossRep \/ (t /\ ~lossT)
\* #764: one edge per outage, whatever its status.
SendsLossOncePerOutage(t) == ~lossRep

\* Whether a restart that drops a device not answering sends it a transport
\* loss (#801).
DropSendsLoss == ~avail /\ ~(lossRep /\ lossT)
\* #801: a dropped device is never latched.
DropSendsNothing == FALSE

\* What the cache keeps of a device a restart drops while lost (#424).
KeepOnDrop(rep, t) == [rep |-> rep, t |-> t, valid |-> rep]
\* #424: nothing is kept, so the device returns with no return edge.
KeepNothing(rep, t) == NoRecord

\* What the cache keeps of a device dropped with #801's loss: that loss, so its
\* return sends a return edge (state_cache.cpp:216-226).
KeptAfterDropLoss == KeepOnDrop(TRUE, TRUE)
\* The #801 loss sent and then forgotten: the cache keeps what it had before.
KeptAsBeforeDropLoss == KeepOnDrop(lossRep, lossT)

\* The latch engages on a transport loss only.
LatchesOn(e) == e.t
\* A latch that never engages.
LatchesOnNothing(e) == FALSE

\* An edge older than the newest applied is stale (#403).
IsStale(e) == e.s <= applied.s
\* #403: every edge is applied as it arrives.
NeverStale(e) == FALSE

\* A re-arm releases a device whose newest applied edge is not a transport
\* loss (#765).
RearmReleases == ~(~applied.r /\ applied.t)
\* #765: a re-arm releases every latched device.
RearmReleasesAll == TRUE

\* A stale transport loss fails closed: it latches, and asks for the re-assert
\* the return it lost the race to did not ask for (DeviceLossLatch, removed by
\* #1165: in order no edge is stale).
StaleTransportLossLatches == TRUE
\* A stale transport loss dropped like any other stale edge.
StaleTransportLossDropped == FALSE

\* Without automation a return releases the device (#565).
ReturnReleases == Release = "return"
\* A return that leaves the device latched.
ReturnKeepsLatch == FALSE

\* A device whose re-assert is due or running holds AUTO back (D9), unless it
\* has been lost at the transport again: it stays latched then, so the tree
\* cannot drive it.
ReassertDue == queued \/ running
TransportLostAgain == latched /\ ~applied.r /\ applied.t
AutoMayEnter == ~(ReassertDue /\ ~TransportLostAgain)
\* Before D9: AUTO is entered whatever is due.
AutoEntersRegardless == TRUE

\* The re-arm releases no device whose re-assert is due or running (D9).
ReleaseWaitsForReassert == ~ReassertDue
\* Before D9: the re-arm releases it anyway.
ReleaseIgnoresReassert == TRUE

\* The router refuses the tree's call to a latched device (#285).
TreeMayDispatch == ~latched
\* Without that refusal.
TreeDispatchUnchecked == TRUE

-----------------------------------------------------------------------------

TypeOK ==
    /\ reads \in 0..MaxReads
    /\ present \in BOOLEAN /\ dropsLeft \in 0..1
    /\ avail \in BOOLEAN /\ lossRep \in BOOLEAN /\ lossT \in BOOLEAN
    /\ departed \in [rep : BOOLEAN, t : BOOLEAN, valid : BOOLEAN]
    /\ seq \in Nat
    /\ latched \in BOOLEAN /\ queued \in BOOLEAN /\ running \in BOOLEAN
    /\ darkT \in BOOLEAN /\ owed \in BOOLEAN /\ droppedDark \in BOOLEAN
    /\ treeToLatched \in BOOLEAN
    /\ phase \in {"manual", "requested", "committed", "auto"}
    /\ autoWhileDue \in BOOLEAN /\ releasedWhileDue \in BOOLEAN

Init ==
    /\ reads = 0 /\ present = TRUE /\ dropsLeft = 1
    /\ avail = TRUE /\ lossRep = FALSE /\ lossT = FALSE /\ departed = NoRecord
    /\ seq = 0 /\ pending = {} /\ lastDecided = Never
    /\ latched = FALSE /\ applied = Never
    /\ queued = FALSE /\ running = FALSE
    /\ darkT = FALSE /\ owed = FALSE /\ droppedDark = FALSE /\ treeToLatched = FALSE
    /\ phase = "manual" /\ autoWhileDue = FALSE /\ releasedWhileDue = FALSE

\* Decide an edge: numbered under the cache's lock, delivered later.
Decide(r, t) ==
    /\ seq' = seq + 1
    /\ pending' = pending \cup {Edge(seq + 1, r, t)}
    /\ lastDecided' = Edge(seq + 1, r, t)

NoEdge == UNCHANGED <<seq, pending, lastDecided>>

\* One read of the device, by the poll loop or a post-call read.
Read(o) ==
    /\ present /\ reads < MaxReads
    /\ reads' = reads + 1
    /\ IF o = "ok"
       THEN /\ avail' = TRUE
            /\ IF lossRep THEN Decide(TRUE, FALSE) ELSE NoEdge
            /\ lossRep' = FALSE /\ lossT' = FALSE
            /\ owed' = (owed \/ darkT) /\ darkT' = FALSE
            /\ droppedDark' = FALSE
       ELSE IF o = "noreply"
       \* The provider did not answer: provider loss, not device loss (#301).
       THEN /\ avail' = FALSE
            /\ NoEdge /\ UNCHANGED <<lossRep, lossT, owed, darkT, droppedDark>>
       ELSE LET t == o = "transport" IN
            /\ avail' = FALSE
            /\ IF SendsLoss(t)
               THEN Decide(FALSE, t) /\ lossRep' = TRUE /\ lossT' = t
               ELSE NoEdge /\ UNCHANGED <<lossRep, lossT>>
            /\ darkT' = (darkT \/ t)
            /\ UNCHANGED <<owed, droppedDark>>
    /\ UNCHANGED <<present, dropsLeft, departed, latched, applied, queued,
                   running, treeToLatched>>
    /\ UNCHANGED autoVars

\* A restart that no longer lists the device (#801, #424).
Drop ==
    /\ present /\ dropsLeft > 0
    /\ present' = FALSE /\ dropsLeft' = dropsLeft - 1
    /\ IF DropSendsLoss
       THEN /\ Decide(FALSE, TRUE)
            /\ departed' = KeptAfterDropLoss
       ELSE /\ NoEdge
            /\ departed' = KeepOnDrop(lossRep, lossT)
    /\ droppedDark' = ~avail
    \* The loss #801 sends is a transport loss: its return is owed a re-assert.
    /\ darkT' = (darkT \/ DropSendsLoss)
    /\ UNCHANGED <<reads, avail, lossRep, lossT, latched, applied, queued,
                   running, owed, treeToLatched>>
    /\ UNCHANGED autoVars

\* A later restart that lists it again.
ReAdd ==
    /\ ~present
    /\ present' = TRUE
    /\ IF departed.valid
       THEN avail' = FALSE /\ lossRep' = departed.rep /\ lossT' = departed.t
       ELSE avail' = TRUE /\ lossRep' = FALSE /\ lossT' = FALSE
    /\ departed' = NoRecord
    /\ UNCHANGED <<reads, dropsLeft, seq, pending, lastDecided, latched, applied,
                   queued, running, darkT, owed, droppedDark, treeToLatched>>
    /\ UNCHANGED autoVars

\* The latch applies one edge (DeviceLossLatch::apply_reachability_edge until
\* #1165, DeviceLossBook since).
\* `ask` says whether it asks for a re-assert; the worker queues it once.
Applies(e) ==
    IF IsStale(e)
    THEN IF e.r \/ ~e.t \/ ~StaleTransportLossLatches
         THEN UNCHANGED <<latched, applied, queued>>
         \* A stale transport loss fails closed, and asks for the re-assert
         \* the return it lost the race to did not ask for.
         ELSE LET ask == ~latched /\ applied.r IN
              /\ latched' = IF ask /\ ReturnReleases THEN FALSE ELSE TRUE
              /\ queued' = (queued \/ ask)
              /\ UNCHANGED applied
    ELSE /\ applied' = e
         /\ IF e.r
            THEN /\ queued' = (queued \/ latched)
                 /\ latched' = IF ReturnReleases THEN FALSE ELSE latched
            ELSE /\ latched' = (latched \/ LatchesOn(e))
                 /\ UNCHANGED queued

\* Deliver a decided edge to the latch, outside the cache's lock.
Deliver ==
    \E e \in pending :
        /\ Delivery = "any" \/ \A f \in pending : e.s <= f.s
        /\ pending' = pending \ {e}
        /\ Applies(e)
        /\ UNCHANGED <<reads, present, dropsLeft, avail, lossRep, lossT, departed,
                       seq, lastDecided, running, darkT, owed, droppedDark,
                       treeToLatched>>
        /\ UNCHANGED autoVars

\* The re-asserts (ReissueWorker until #1165, state::run_reasserts since): one at a
\* time, in order.
StartReassert ==
    /\ queued /\ ~running
    /\ queued' = FALSE /\ running' = TRUE /\ owed' = FALSE
    /\ UNCHANGED <<reads, present, dropsLeft, avail, lossRep, lossT, departed, seq,
                   pending, lastDecided, latched, applied, darkT, droppedDark,
                   treeToLatched>>
    /\ UNCHANGED autoVars

FinishReassert ==
    /\ running
    /\ running' = FALSE
    /\ UNCHANGED <<reads, present, dropsLeft, avail, lossRep, lossT, departed, seq,
                   pending, lastDecided, latched, applied, queued, darkT, owed,
                   droppedDark, treeToLatched>>
    /\ UNCHANGED autoVars

\* An operator's MANUAL -> AUTO, in three steps with anything between them:
\* the request, judged by the gate; the commit, judged again under the mode
\* lock, where AUTO is written; and the re-arm, which runs after the commit
\* outside that lock. Without automation there is no AUTO to enter, and none
\* of these changes anything.
NothingButAuto == UNCHANGED <<reads, present, dropsLeft, avail, lossRep, lossT,
                              departed, seq, pending, lastDecided, applied, queued,
                              running, darkT, owed, droppedDark, treeToLatched>>

RequestAuto ==
    /\ IF Release = "auto" /\ phase = "manual" /\ AutoMayEnter
       THEN phase' = "requested" ELSE UNCHANGED phase
    /\ UNCHANGED <<latched, autoWhileDue, releasedWhileDue>>
    /\ NothingButAuto

CommitAuto ==
    /\ Release = "auto" => phase = "requested"
    /\ IF Release = "auto"
       THEN IF AutoMayEnter
            THEN /\ phase' = "committed"
                 /\ autoWhileDue' = (autoWhileDue \/ (ReassertDue /\ ~TransportLostAgain))
            ELSE phase' = "manual" /\ UNCHANGED autoWhileDue
       ELSE UNCHANGED <<phase, autoWhileDue>>
    /\ UNCHANGED <<latched, releasedWhileDue>>
    /\ NothingButAuto

ReleaseAuto ==
    /\ Release = "auto" => phase = "committed"
    /\ IF Release = "auto"
       THEN LET release == latched /\ RearmReleases /\ ReleaseWaitsForReassert IN
            /\ phase' = "auto"
            /\ latched' = (latched /\ ~release)
            /\ releasedWhileDue' = (releasedWhileDue \/ (release /\ ReassertDue))
       ELSE UNCHANGED <<phase, latched, releasedWhileDue>>
    /\ UNCHANGED autoWhileDue
    /\ NothingButAuto

\* The operator leaves AUTO, to enter it again later.
LeaveAuto ==
    /\ Release = "auto" => phase = "auto"
    /\ IF Release = "auto" THEN phase' = "manual" ELSE UNCHANGED phase
    /\ UNCHANGED <<latched, autoWhileDue, releasedWhileDue>>
    /\ NothingButAuto

\* The tree sends a call to the device, if the router lets it.
TreeCall ==
    /\ TreeMayDispatch
    /\ treeToLatched' = (treeToLatched \/ latched)
    /\ UNCHANGED <<reads, present, dropsLeft, avail, lossRep, lossT, departed, seq,
                   pending, lastDecided, latched, applied, queued, running, darkT,
                   owed, droppedDark>>
    /\ UNCHANGED autoVars

Next ==
    \/ \E o \in Outcomes : Read(o)
    \/ Drop \/ ReAdd \/ Deliver
    \/ StartReassert \/ FinishReassert
    \/ RequestAuto \/ CommitAuto \/ ReleaseAuto \/ LeaveAuto \/ TreeCall

Spec == Init /\ [][Next]_vars

-----------------------------------------------------------------------------
(* Properties, from #794. "At rest" is every decided edge delivered.       *)

AtRest == pending = {}

\* 1. If the newest edge decided is a transport loss, the device is latched
\*    once every edge has been delivered, in any order. A re-arm in between
\*    does not release it (#765).
LatchedAfterTransportLoss ==
    (AtRest /\ ~lastDecided.r /\ lastDecided.t) => latched

\* At rest the latch has applied the newest edge decided, so it agrees with
\* the cache about the device (#403).
LatchAgreesAtRest == AtRest => applied = lastDecided

\* 2. A device that came back from a transport loss has its safe state
\*    re-asserted at least once after it came back, unless it has failed at the
\*    transport again since: it is latched then, and its next return asks for
\*    the re-assert.
ReassertAfterReturn == (AtRest /\ ~queued /\ ~running /\ ~darkT) => ~owed

\* The same for a device whose newest edge is a return, which holds in any
\* delivery order without automation (with it, a re-arm in #1164's race breaks
\* it): the return, the newest edge, asks for the re-assert if the
\* device is latched when it arrives, and a transport loss that arrives after
\* it fails closed and asks for it then.
ReassertAfterLastReturn == (AtRest /\ ~queued /\ ~running /\ lastDecided.r) => ~owed

\* Without automation, a device whose newest edge is a return is released.
ReturnedReleasedWithoutAutomation == (Release = "return" /\ AtRest /\ lastDecided.r) => ~latched

\* 3. No tree call reaches a latched device. The tree's call is one step
\*    here, so this pins only that the router's refusal is in place; the gap
\*    between its check and its send is covered by tests, as in ModeDispatch.
NoTreeCallToLatched == ~treeToLatched

\* 5. A device a restart drops while it is not answering is latched (#801).
DroppedDarkLatched == (AtRest /\ droppedDark) => latched

\* D9. AUTO is not committed while a device that came back has its re-assert
\*    due or running, unless it has been lost at the transport again...
NoAutoWhileReassertDue == ~autoWhileDue
\*    ...and the re-arm after the commit releases no device whose re-assert is
\*    due or running: one that came back between the commit and the re-arm
\*    stays latched until the operator enters AUTO again.
NoReleaseWhileReassertDue == ~releasedWhileDue
\*    Both hold by how the gate and the re-arm are written; stated over the
\*    state instead: with automation, a device whose re-assert is due or
\*    running is latched, so the tree cannot drive it before the re-assert.
LatchedWhileReassertDue == (Release = "auto" /\ ReassertDue) => latched

\* Reachability witnesses: each must fail, or the model is vacuous.
NeverLatched == ~latched
NeverReasserted == ~running
NeverDropped == present
NeverInAuto == phase # "auto"
=============================================================================
