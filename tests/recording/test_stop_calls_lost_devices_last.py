"""A stop enters FAULT and answers before it calls the devices that may not answer: those
held as lost (#1221), and those that the emergency stop in force cuts off (#1231)."""

from __future__ import annotations

import time
from typing import Any

import pytest

from tests.recording.test_observed_stop_makes_calls import RIG_HEATER, calls, chain, ended, shows, status
from tests.recording.test_stop_runs_the_fault_hooks import (
    HEATER,
    PUMP,
    RIG_PUMP,
    SILENT,
    Machine,
    Request,
    Start,
    call,
    hook,
    start,
)

__all__ = ["start"]  # the fixture

ACK_S = 1.0
NO_ACK = {"delay_ms": int(ACK_S * 1000), "status": {"code": "CODE_UNAVAILABLE", "message": "no ack"}}
ZERO = {"rig/pump0": RIG_PUMP, "rig/heater0": RIG_HEATER, "rig2/heater0": HEATER}
# What a hook does to them besides, so that it needs calls of its own.
OTHER = {
    "rig/pump0": call("rig/pump0", "set_speed", {"rpm": 1}),
    "rig/heater0": call("rig/heater0", "set_duty", {"duty": 1}),
    "rig2/heater0": call("rig2/heater0", "set_duty", {"duty": 1}),
}

TURN_ON = {
    "provider_id": "rig2",
    "device_id": "pump0",
    "function_id": 1,
    "args": {"rpm": {"type": "double", "double": 100.0}},
}


def lose(machine: Machine, handle: str) -> None:
    provider, _, device = handle.partition("/")
    machine.scripts[provider].fail_reads(device, "UNAVAILABLE", "no answer")
    machine.until("the loss", lambda: handle in status(machine)["device_loss_latched"])


def without_power(start: Start, boards: int, *, is_lost: bool = True, **more: Any) -> Machine:
    """A machine whose first boards answer no read, and each call only after ACK_S."""
    names = list(ZERO)[:boards]
    machine = start(
        {"before_transition": hook(*(OTHER[name] for name in names), PUMP)},
        safe_state={"hooks": [*(ZERO[name] for name in names), PUMP]},
        **more,
    )
    for name in names:
        machine.spoil(name, str(ZERO[name]["function_name"]), NO_ACK)
        if is_lost:
            lose(machine, name)
    return machine


@pytest.mark.parametrize("automation", [True, False])
def test_a_pump_whose_reads_fail_is_turned_off(start: Start, automation: bool) -> None:
    machine = start({}, safe_state={"hooks": [PUMP]}, automation=automation)
    Request(f"{machine.url}/v0/call", TURN_ON).done()
    lose(machine, "rig2/pump0")
    reply = machine.press().done()
    (entry,) = reply["actions"]
    assert (entry["success"], entry["may_have_run"]) == (False, False)
    assert "is unreachable; its return re-asserts the safe state" in entry["error"]
    assert (reply["safe_state_achieved"], reply["called_later"]) == (False, ["rig2/pump0"])
    report = ended(machine)
    assert (report["of"], report["failed_actions"], report["skipped_devices"]) == ("pressed_stop", [], [])
    assert machine.speeds() == [100.0, 0.0]


@pytest.mark.parametrize("boards", [1, 3])
def test_boards_without_power_hold_up_neither_the_press_nor_a_clear(start: Start, boards: int) -> None:
    """Each took the press and the clear three such answers."""
    machine = without_power(start, boards)
    press = machine.press()
    reply = press.done()
    assert press.took < ACK_S / 2
    assert (machine.mode(), machine.received()) == ("FAULT", ["pump0/set_speed"])
    assert (reply["failed_actions"], reply["called_later"]) == ([], list(ZERO)[:boards])
    machine.until("the first call", lambda: machine.received("rig") != [])
    clear = Request(f"{machine.url}/v0/estop/clear", {})
    clear.done()
    assert clear.took < 2 * ACK_S, "it waits for one board at most"
    assert calls(machine)["state"] == ("dropped" if boards > 1 else "done")
    by_then = machine.received("rig")
    time.sleep(1.5 * ACK_S)
    assert (machine.received("rig"), machine.received()) == (by_then, ["pump0/set_speed"])


def test_each_board_without_power_gets_one_call(start: Start) -> None:
    machine = without_power(start, 3)
    machine.press().done()
    report = ended(machine)
    assert machine.received("rig") == ["pump0/set_speed", "heater0/set_duty"]
    assert machine.received() == ["pump0/set_speed", "heater0/set_duty"]
    made = [entry for entry in report["failed_actions"] if entry["may_have_run"]]
    assert [entry["device_handle"] for entry in made] == list(ZERO)
    assert all("no ack" in entry["error"] for entry in made)
    hooks = [entry for entry in report["failed_actions"] if not entry["may_have_run"]]
    assert [(entry["device_handle"], entry["error"]) for entry in hooks] == [
        (name, "not called: the call before was not answered") for name in ZERO
    ]


def test_a_board_that_hangs_keeps_the_session_of_the_devices_beside_it(start: Start) -> None:
    machine = start({"before_transition": hook(OTHER["rig/pump0"])}, safe_state={"hooks": [RIG_PUMP]})
    lose(machine, "rig/pump0")
    machine.spoil("rig/pump0", "set_speed", SILENT)
    machine.press().done()
    assert ended(machine)["failed_actions"] != []
    assert "1 of 3 in a row that end the session" in machine.log()
    assert "ending the session" not in machine.log()


def in_force(machine: Machine) -> None:
    machine.until("a clear chain", lambda: status(machine)["stop_chain"]["state"] == "clear")
    shows(machine, is_open=True)
    machine.until("the stop", lambda: status(machine)["stop_chain"]["state"] == "in_force")
    ended(machine)


@pytest.mark.parametrize("is_lost", [True, False])
def test_a_press_in_force_does_not_wait_for_the_boards_that_are_cut_off(start: Start, is_lost: bool) -> None:
    """Right after the emergency stop they are not held as lost yet."""
    listed = list(ZERO)[:2]
    machine = without_power(start, 2, is_lost=is_lost, stop_chain=chain("rig2", *listed))
    in_force(machine)
    assert machine.received("rig") == [], "an observed stop sends them nothing"
    press = machine.press()
    reply = press.done()
    assert press.took < ACK_S / 2
    assert (reply["safe_state_achieved"], reply["called_later"]) == (False, listed)
    machine.until("the calls' end", lambda: calls(machine)["state"] == "done")
    assert machine.received("rig") == ["pump0/set_speed", "heater0/set_duty"]


def test_a_press_in_force_turns_off_a_listed_device_that_has_power(start: Start) -> None:
    machine = start({}, safe_state={"hooks": [PUMP]}, stop_chain=chain("rig", "rig2/pump0"))
    Request(f"{machine.url}/v0/call", TURN_ON).done()
    machine.until("a clear chain", lambda: status(machine)["stop_chain"]["state"] == "clear")
    shows(machine, provider="rig", is_open=True)
    machine.until("the stop", lambda: status(machine)["stop_chain"]["state"] == "in_force")
    assert (ended(machine)["skipped_devices"], machine.speeds()) == (["rig2/pump0"], [100.0])
    reply = machine.press().done()
    assert (reply["safe_state_achieved"], reply["called_later"]) == (False, ["rig2/pump0"])
    assert "the emergency stop in force may have cut the power of rig2/pump0" in reply["actions"][0]["error"]
    machine.until("the calls of the press", lambda: calls(machine)["of"] == "pressed_stop")
    assert ended(machine)["failed_actions"] == []
    assert machine.speeds() == [100.0, 0.0]
