"""A stop enters FAULT and answers before it calls the devices that may not answer: those
held as lost (#1221), and those that the emergency stop in force cuts off (#1231)."""

from __future__ import annotations

import copy
import time
from typing import Any

import pytest

import tests.recording.machine as recorded
from tests.recording.machine import reading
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
NO_ACK = {"status": {"code": "CODE_UNAVAILABLE", "message": "no ack"}}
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


def takes(machine: Machine, handle: str, function: str, seconds: float) -> None:
    """From now on that call is answered only after so long."""
    provider, _, device = handle.partition("/")
    script = machine.scripts[provider]
    script.content.setdefault("waits", {})[f"{device}/{function}"] = int(seconds * 1000)
    script.write()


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
        takes(machine, name, str(ZERO[name]["function_name"]), ACK_S)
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
    """Before, each cost the press and the clear as many such answers as it had calls due."""
    machine = without_power(start, boards)
    press = machine.press()
    reply = press.done()
    assert press.took < ACK_S / 2
    assert (machine.mode(), machine.received()) == ("FAULT", ["pump0/set_speed"])
    later = list(ZERO)[:boards]
    assert ([entry["device_handle"] for entry in reply["failed_actions"]], reply["called_later"]) == (later, later)
    assert all(
        entry["error"].startswith("not called yet: ") and not entry["may_have_run"] for entry in reply["failed_actions"]
    )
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
    made = [entry for entry in report["failed_actions"] if not entry["error"].startswith("not called")]
    assert [entry["device_handle"] for entry in made] == list(ZERO)
    assert all("no ack" in entry["error"] for entry in made)
    hooks = [entry for entry in report["failed_actions"] if entry not in made]
    assert all(entry["may_have_run"] for entry in hooks), "the safe state's call to the same function went out"
    assert [(entry["device_handle"], entry["error"]) for entry in hooks] == [
        (name, "not called: the call before was not answered") for name in ZERO
    ]


def test_boards_that_hang_keep_the_session_of_the_devices_beside_them(start: Start) -> None:
    """Three timeouts in a row end it otherwise, and here are four."""
    machine = start({}, safe_state={"hooks": [RIG_PUMP, RIG_HEATER]})
    for name in ("rig/pump0", "rig/heater0"):
        lose(machine, name)
        machine.spoil(name, str(ZERO[name]["function_name"]), SILENT)
    for _ in range(2):
        machine.press().done()
        assert len(ended(machine)["failed_actions"]) == 2
    assert machine.log().count("not counted towards the end of the session") == 4
    assert "ending the session" not in machine.log()


def test_a_reply_does_not_pass_over_a_device_that_only_a_hook_names(start: Start) -> None:
    """Nothing else in it would say that the pump may still run."""
    machine = start({"before_transition": hook(PUMP)}, safe_state={"hooks": [RIG_HEATER]})
    lose(machine, "rig2/pump0")
    machine.spoil("rig2/pump0", "set_speed", NO_ACK)
    reply = machine.press().done()
    assert (reply["safe_state_achieved"], reply["called_later"]) == (True, ["rig2/pump0"])
    (entry,) = reply["failed_actions"]
    assert (entry["device_handle"], entry["function"], entry["success"]) == ("rig2/pump0", "set_speed", False)
    assert (entry["may_have_run"], entry["cause"]) == (False, "run")
    assert entry["error"].startswith("not called yet: rig2/pump0 is unreachable. Its calls follow after this reply")
    (failed,) = ended(machine)["failed_actions"]
    assert "no ack" in failed["error"]


def test_pressing_again_and_again_turns_every_device_off(start: Start) -> None:
    """Every 0.3 s. The second of the heater's two calls of 0.4 s turns it off."""
    slow = call("rig/heater0", "configure", {"gain": 1.0, "mode": "slow"})
    machine = start({"before_transition": hook(slow, RIG_HEATER, PUMP)})
    for name, functions in {"rig/heater0": ("configure", "set_duty"), "rig2/pump0": ()}.items():
        lose(machine, name)
        for function in functions:
            takes(machine, name, function, 0.4)
    began = time.monotonic()
    presses = []
    for _ in range(10):
        presses.append(machine.press())
        time.sleep(0.3)
        if machine.received():
            break
    assert time.monotonic() - began < 2, "one of them waited for the last press"
    assert machine.received()[0] == "pump0/set_speed"
    assert machine.received("rig")[:2] == ["heater0/configure", "heater0/set_duty"]
    for press in presses:
        press.done()


def test_presses_that_overlap_turn_a_lost_device_off(start: Start) -> None:
    """The healthy pump takes longer than the time between two presses, so one always waits."""
    machine = start({}, safe_state={"hooks": [RIG_PUMP, PUMP]})
    lose(machine, "rig/pump0")
    takes(machine, "rig2/pump0", "set_speed", 0.4)
    presses = []
    for _ in range(8):
        presses.append(machine.press())
        time.sleep(0.2)
    assert any(press.is_alive() for press in presses), "control: they overlap"
    assert machine.received("rig")[:1] == ["pump0/set_speed"], "it waited for the last press"
    for press in presses:
        press.done()
    assert len(machine.received()) == 8


def test_a_second_press_does_not_wait_for_other_clients(start: Start) -> None:
    """Their calls wait for the provider of the board that is being called."""
    machine = start({}, safe_state={"hooks": [RIG_PUMP, PUMP]})
    lose(machine, "rig/pump0")
    takes(machine, "rig/heater0", "read_id", 0.5)
    read = {"provider_id": "rig", "device_id": "heater0", "function_id": 3, "args": {}}
    clients = [Request(f"{machine.url}/v0/call", read) for _ in range(6)]
    machine.until("the first client's call", lambda: machine.received("rig") != [])
    machine.press().done()
    second = machine.press()
    second.done()
    assert second.took < 2, "two of them at most, and not all six"
    assert any(client.is_alive() for client in clients), "control: they still wait"


def test_a_hooks_value_does_not_stay_after_a_second_press_and_a_clear(start: Start) -> None:
    """The second press comes during the hook's call, and the clear before the pump's next turn."""
    runs = call("rig2/pump0", "set_speed", {"rpm": 50.0})
    machine = start({"before_transition": hook(runs)}, safe_state={"hooks": [PUMP]})
    lose(machine, "rig2/pump0")
    takes(machine, "rig2/pump0", "set_speed", 0.5)
    first = machine.press()
    machine.until("the hook's call", lambda: 50.0 in machine.speeds())
    second = machine.press()
    machine.until("the second press", lambda: machine.log().count("E-stop engaged") == 2)
    Request(f"{machine.url}/v0/estop/clear", {}).done()
    first.done()
    second.done()
    time.sleep(1)
    assert machine.speeds() == [0.0, 50.0, 0.0]
    assert status(machine)["estop"]["latched"] is False
    assert all(entry["may_have_run"] for entry in calls(machine)["failed_actions"])


def test_a_device_left_to_its_reassert_is_named(start: Start) -> None:
    """The outcome of the re-assert is in the log only."""
    machine = start({}, safe_state={"hooks": [RIG_PUMP, PUMP]})
    lose(machine, "rig/pump0")
    lose(machine, "rig2/pump0")
    machine.spoil("rig/pump0", "set_speed", NO_ACK)
    takes(machine, "rig/pump0", "set_speed", ACK_S)
    machine.spoil("rig2/pump0", "set_speed", {"status": {"code": "CODE_INTERNAL", "message": "jammed"}})
    machine.press().done()
    machine.scripts["rig2"].restore_reads("pump0")
    report = ended(machine)
    assert report["left_to_reassert"] == ["rig2/pump0"]
    assert [entry["device_handle"] for entry in report["failed_actions"]] == ["rig/pump0"]
    assert "safe-state re-issue failed for rig2/pump0/set_speed" in machine.log()


def test_boards_beside_the_stops_signal_do_not_make_it_stale(start: Start, monkeypatch: pytest.MonkeyPatch) -> None:
    """Their calls take longer together than the second after which the signal is stale. It would
    read `unknown` then, and the devices that the stop cuts off would get calls."""
    boards = [f"b{i}" for i in range(4)]
    script = copy.deepcopy(recorded.SCRIPT)
    for board in boards:
        device = copy.deepcopy(next(one for one in script["devices"] if one["device"]["deviceId"] == "pump0"))
        device["device"]["deviceId"] = board
        script["devices"].append(device)
        script["reads"][board] = {"deviceId": board, "values": [reading("speed", "double", 0.0)]}
    monkeypatch.setattr(recorded, "SCRIPT", script)
    zeros = [call(f"rig2/{board}", "set_speed", {"rpm": 0.0}) for board in boards]
    machine = start({}, safe_state={"hooks": [*zeros, RIG_HEATER]}, stop_chain=chain("rig2", "rig/heater0"))
    for board in boards:
        lose(machine, f"rig2/{board}")
        machine.spoil(f"rig2/{board}", "set_speed", NO_ACK)
        takes(machine, f"rig2/{board}", "set_speed", 0.4)
    in_force(machine)
    assert machine.received() == [f"{board}/set_speed" for board in boards]
    assert "Emergency stop unknown" not in machine.log()
    assert machine.received("rig") == []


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
