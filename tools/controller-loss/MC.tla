---------------------------- MODULE MC ----------------------------
(* Values for the checked configurations: one device with two functions,  *)
(* o1 and o2; wills that make o1 safe and keep o2 on, decline everything, *)
(* or make both safe; a ladder that makes both safe; and four stop ids     *)
(* between two recoveries.                                                 *)
EXTENDS ControllerLoss

MCOut == {"o1", "o2"}
MCWill == << [o |-> "o1", v |-> "Safe"], [o |-> "o2", v |-> "On"] >>
MCWillEmpty == << >>
MCWillSafe == << [o |-> "o1", v |-> "Safe"], [o |-> "o2", v |-> "Safe"] >>
MCLadder == << "o1", "o2" >>
MCMaxStop == 4
=============================================================================
