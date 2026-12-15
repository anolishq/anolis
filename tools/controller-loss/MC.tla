---------------------------- MODULE MC ----------------------------
(* Values for the checked configurations: two devices, and a will that makes *)
(* the first safe and keeps the second running.                               *)
EXTENDS ControllerLoss

MCDev == {"d1", "d2"}
MCWill == << [d |-> "d1", v |-> "Safe"], [d |-> "d2", v |-> "On"] >>
=============================================================================
