# RFC: observing the emergency stop (stop chain)

Status: increments 1 to 5 are implemented, 1 to 3 in anolis 0.1.53
(#488, #489, #490), 4 in 0.1.55 (#503), and 5 in anolis-workbench 0.22.0
(anolishq/anolis-workbench#641, anolishq/anolis-workbench#644). Increment 6,
renaming `/v0/estop`, waits for the HTTP API's move to `/v1` (#485, #1051).
Tracked as anolishq/anolis#284, part of anolishq/anolis#283. Depends on the
stop categories in [safety.md](../safety.md#stop-categories-what-software-can-and-cannot-be).

The behaviour is specified in
[configuration-schema.md](../configuration-schema.md#safety) under
`safety.stop_chain`, and its HTTP surface in
[http-api.md](../http-api.md#safe-state-software-stop).

## The problem

When a machine's emergency stop removes power from devices, every device behind
the cut goes silent at once while the providers, which run on the controller,
stay up. Unless `safety.stop_chain` lists those devices and its `status` signal
already reads `in_force` when they go silent, the runtime reads that as a fleet
of device faults. It cannot tell an intended stop from a fault that looks the
same: a dead supply, an unplugged backplane, a blown fuse.

The runtime already does the safety-relevant part, whatever the cause. A lost
device is latched, the behaviour tree may not actuate it until an operator
re-enters AUTO, and the active safe-state rung is re-run for it when it
returns. The RFC adds:

- classification: reporting "emergency stop in force" instead of a fault, and
  not churning through fault handling for a stop;
- a reset that covers manual calls: the device-loss latch holds only the
  behaviour tree, so after power returns an operator's manual call reaches the
  actuator with no reset step in between;
- surviving a restart: persisting the software stop's latch, so a redeploy
  keeps it.

## Terms

A stop is described on two separate axes. Mixing them is what made the machine
profile's `estop_topology` values (`power_cut`, `signal`) ambiguous; see
[safety.md](../safety.md#the-machine-profile-already-names-this).

| Axis | Values |
| --- | --- |
| Scope: what loses power | actuator power only (logic, sensors and the bus stay up), or the whole device |
| Means: how | a contactor or relay on a supply rail; a rated safe-torque-off input (STO, IEC 61800-5-2); a device's stop input read by its firmware |

Scope "whole device" is valid, and common on small rigs whose devices cannot
separate logic from actuator power. It costs the controller its view of the
devices.

A stop input read by ordinary firmware is a monitoring and coordination signal,
not a safety path. Unless the device is safety-rated, the safety function is
the contactor or a rated STO. Either way, the runtime **only observes**. It is
never in the safety path, and no stop's effect may depend on it.

## What was decided

Each increment shipped on its own. Without `safety.stop_chain` in the config,
only increments 1 and 2 change behaviour.

1. AUTO is refused, with the reason, while the software stop's latch is
   engaged (#488). FAULT exits only to MANUAL, and MANUAL -> AUTO stays
   refused until the latch is cleared.
2. The latch is persisted under `data_dir`, keyed by the config file's
   directory (#489). The workbench starts every project with the same working
   directory and the same `runtime.name`, so a file keyed by either would let
   one project's latch hold another. A project's variants share their config
   directory, so they share the latch. A corrupt or unreadable file, or one
   that names another config directory, starts the runtime latched. A default
   or relative `data_dir` resolves against the config file's directory (#631).
   Since #1013 a project also starts latched for a stop in the same `data_dir`
   whose directory is gone, cannot be checked or is its own under another name,
   since that may be its own from before a move, and for a file there that is
   not a latch record. Its clear does not remove such a file. Since #910 a
   latch held for an observed stop is written in the background; after a crash
   before the write has finished, only a stop chain that still holds latches the
   next start.
3. `stop_chain.status` names a bool signal any provider publishes, as
   `provider/device/signal` (#490). It reads `in_force`, `clear` or `unknown`,
   and a reading that is stale, missing, not a bool or not `QUALITY_OK` is
   `unknown`, never `clear`. Prefer a contactor's mirror contact as the
   source, since it shows that power was removed and also shows a welded main
   contact, and wire it so that a broken wire reads as stopped. On `in_force`
   or `unknown` the latch engages. While the status is `in_force`, no calls go
   to the devices in `stop_chain.devices`, which may be unpowered. Until #1197
   no device got any, so one on another supply kept running. Now the others get
   the calls of a software stop, and with `unknown` all do, those in `devices`
   last. A `POST /v0/estop` while the status is `in_force` calls those in `devices`
   too, once it has entered FAULT and answered (#1231): the signal can be wrong,
   and a board without power must not hold up the press. For a stop found at startup that starts with the next change of the
   status. One poll without a good reading is enough for these calls, without
   a delay: one failed read, one reading that is not `QUALITY_OK`, or a
   provider that crashes. By then the tree has stopped and the latch holds,
   so nothing controls the outputs any more, and off is the safer state
   (#1197). After startup, an automation machine with
   HTTP enabled also enters FAULT; at startup the mode stays IDLE and AUTO is
   refused while the latch holds. The clear is refused with `409` until the
   status reads `clear`, so `SafeStateController::clear()` returns a reason
   instead of `void`.
4. `stop_chain.devices` takes an optional `expect` per device, `power_loss` or
   `reports_estop` (#503). A device that contradicts it while the stop is in
   force raises "Stop not reaching *device*". The hold is the same either way.
   A `reports_estop` device keeps its controller's power, so it could take a
   call while the stop is in force. For now it gets none, like every device
   in `devices` (#1197).
5. The workbench shows the stop status and the devices in scope, and the
   existing two-step clear is the reset (anolishq/anolis-workbench#641,
   anolishq/anolis-workbench#644).

The latch refuses every function not declared READ, CONFIG included, manual
calls included. Safe-state calls are exempt, and so are the FAULT hook calls that a
stop, pressed or observed, makes itself (#251, #1195, #1197, #1198).

The runtime never:

- drives a stop input or the stop chain. A device's stop input asserted by
  software is an ordinary function in the software-stop ladder
  (`safety.safe_state`), and is not evidence about the stop chain;
- infers a stop from a declaration, or from simultaneous device loss;
- clears a hold because the stop was released. ISO 13850:2015 §4.1.4:
  disengagement "shall not restart the machinery but only permit restarting".

## Decided: rename `/v0/estop` with the move to `/v1` (increment 6)

`POST /v0/estop` and `POST /v0/estop/clear` are a software stop, not an
emergency stop. They become `software-stop` and `software-stop/clear`, in the
OpenAPI file and in the runtime's messages, when the HTTP API moves to `/v1`
(#1051), so that the path changes once, and the workbench moves with them
(#485). Whether `/v0/estop` stays as an alias after the move is open, under the
deprecation policy proposed in anolishq/.github#205.

## Open question

Mode-transition hooks bypass the device-loss latch on purpose: refusing them
would veto the MANUAL -> AUTO transition that re-arms it. Should hooks on other
transitions be refused, or warned about, when they target a latched device?
