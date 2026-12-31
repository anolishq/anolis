"""An observed emergency stop makes the calls of a software stop, except to the devices
it cuts off (#1197).

`rig` is the provider the tests spoil, and its heater is behind the stop. `rig2` stays
healthy and has its own supply.
"""

from __future__ import annotations

import signal
import sys
import threading
import time
from typing import Any

import pytest
import requests

from tests.recording.machine import reading
from tests.recording.test_stop_runs_the_fault_hooks import (
    BOTH,
    HEATER,
    IDLE_TREE,
    PUMP,
    RIG_PUMP,
    SILENT,
    TIMEOUT_S,
    Machine,
    Start,
    call,
    hook,
    start,
)

__all__ = ["start"]  # the fixture

RIG_HEATER = {**HEATER, "device_handle": "rig/heater0"}
HOOKS = {"after_transition": hook(RIG_HEATER, HEATER, PUMP)}
SAFE_STATE = {"hooks": [RIG_HEATER, HEATER, PUMP]}
KINDS: dict[str, dict[str, Any]] = {
    "fault-hooks": {"hooks": HOOKS},
    "safe-state": {"hooks": {}, "safe_state": SAFE_STATE},
    "both": {"hooks": HOOKS, "safe_state": SAFE_STATE},
}


def chain(provider: str = "rig2", *devices: str) -> dict[str, Any]:
    return {"status": {"signal": f"{provider}/estop0/open"}, "devices": list(devices or ("rig/heater0",))}


def begin(start: Start, kind: str = "fault-hooks", **more: Any) -> Machine:
    settings = {**KINDS[kind], "stop_chain": chain(), **more}
    machine = start(settings.pop("hooks"), **settings)
    machine.until("a clear chain", lambda: status(machine)["stop_chain"]["state"] == "clear")
    return machine


def status(machine: Machine) -> dict[str, Any]:
    reply: dict[str, Any] = requests.get(f"{machine.url}/v0/runtime/status", timeout=30).json()
    return reply


def calls(machine: Machine) -> dict[str, Any]:
    reported: dict[str, Any] = status(machine)["estop"].get("background_calls", {})
    return reported


def shows(machine: Machine, *, provider: str = "rig2", is_open: bool = False, quality: str = "OK") -> None:
    machine.scripts[provider].read_as("estop0", reading("open", "bool", is_open, quality))


def ended(machine: Machine, state: str = "done") -> dict[str, Any]:
    machine.until(f"the calls' end as {state}", lambda: calls(machine).get("state") == state)
    return calls(machine)


@pytest.mark.parametrize("kind", KINDS)
def test_a_stop_in_force_calls_what_it_does_not_cut_off(start: Start, kind: str) -> None:
    machine = begin(start, kind)
    assert "background_calls" not in status(machine)["estop"], "control: none so far"
    shows(machine, is_open=True)
    report = ended(machine)
    assert (machine.received(), machine.received("rig")) == (BOTH, [])
    assert (report["of"], report["skipped_devices"], report["failed_actions"]) == ("observed_stop", ["rig/heater0"], [])
    assert (machine.mode(), status(machine)["estop"]["latched"]) == ("FAULT", True)


@pytest.mark.parametrize("kind", KINDS)
def test_an_unknown_status_calls_every_device_those_in_the_scope_last(start: Start, kind: str) -> None:
    """In one provider, so that its log has the order."""
    machine = begin(start, kind, stop_chain=chain("rig2", "rig/heater0", "rig2/heater0"))
    shows(machine, quality="UNKNOWN")
    report = ended(machine)
    assert (machine.received(), machine.received("rig")) == (["pump0/set_speed", "heater0/set_duty"], BOTH[:1])
    assert (report["skipped_devices"], report["failed_actions"]) == ([], [])


@pytest.mark.parametrize("kind", ["fault-hooks", "both"])
@pytest.mark.parametrize("carrier", ["rig2", "rig"])
def test_a_stop_while_another_change_to_fault_hangs(start: Start, kind: str, carrier: str) -> None:
    """With `rig` as the carrier nobody presses anything: the provider that hangs carries the
    status too, so it goes stale."""
    hooks = {"after_transition": hook(RIG_PUMP, HEATER, PUMP)}
    machine = begin(start, kind, hooks=hooks, stop_chain=chain(carrier))
    machine.hang()
    change = machine.enter("FAULT")
    machine.until("the call that hangs", lambda: machine.received("rig") != [])
    if carrier == "rig2":
        shows(machine, is_open=True)
    ended(machine)
    change.done()
    assert machine.received()[-2:] == BOTH


def test_without_automation_the_safe_state_is_sent(start: Start) -> None:
    machine = begin(start, "safe-state", automation=False)
    shows(machine, is_open=True)
    ended(machine)
    assert (machine.received(), machine.received("rig")) == (BOTH, [])


def test_each_device_gets_its_calls_once_until_the_clear(start: Start) -> None:
    """However the status changes: nothing else can change an output while the latch holds."""
    machine = begin(start)
    for in_force, known, rig in ((True, True, 0), (False, False, 1), (True, True, 1), (False, False, 1)):
        shows(machine, is_open=in_force, quality="OK" if known else "UNKNOWN")
        state = "in_force" if in_force else "unknown"
        machine.until(state, lambda state=state: status(machine)["stop_chain"]["state"] == state)  # type: ignore[misc]
        machine.until("the calls", lambda rig=rig: len(machine.received("rig")) == rig)  # type: ignore[misc]
        ended(machine)
        assert machine.received() == BOTH
    shows(machine)
    machine.until("a clear chain", lambda: status(machine)["stop_chain"]["state"] == "clear")
    shows(machine, is_open=True)
    machine.until("in_force", lambda: status(machine)["stop_chain"]["state"] == "in_force")
    time.sleep(0.3)
    assert machine.received() == BOTH, "the latch held throughout"

    shows(machine)
    machine.until("a clear chain", lambda: status(machine)["stop_chain"]["state"] == "clear")
    machine.clear()
    machine.enter("MANUAL").done()
    shows(machine, is_open=True)
    machine.until("the calls of the next stop", lambda: machine.received() == BOTH * 2)


def test_a_stop_found_at_startup_makes_calls_once_its_status_changes(start: Start) -> None:
    """Until then `safety.on_startup` has decided, here `leave`."""
    machine = start(HOOKS, stop_chain=chain(), mode="IDLE", estop=reading("open", "bool", True))
    assert (machine.mode(), status(machine)["estop"]["latched"]) == ("FAULT", True)
    time.sleep(0.5)
    assert (machine.received(), calls(machine)) == ([], {})
    shows(machine, quality="UNKNOWN")
    ended(machine)
    assert (machine.received(), machine.received("rig")) == (BOTH, BOTH[:1])


def test_a_press_takes_over_and_makes_every_call(start: Start) -> None:
    hooks = {"after_transition": hook(RIG_PUMP, HEATER, PUMP)}
    machine = begin(start, hooks=hooks)
    machine.hang()
    shows(machine, is_open=True)
    machine.until("the call that hangs", lambda: machine.received("rig") != [])
    reply = machine.press().done()
    assert machine.received() == BOTH, "only the press's, as one sequence"
    assert [entry["device_handle"] for entry in reply["failed_actions"]] == ["rig/pump0"]
    assert calls(machine)["state"] == "taken_over"


def test_a_stop_during_a_press_leaves_the_calls_to_it(start: Start) -> None:
    machine = begin(start, hooks={"after_transition": hook(RIG_PUMP, HEATER, PUMP)})
    machine.hang()
    press = machine.press()
    machine.until("the call that hangs", lambda: machine.received("rig") != [])
    shows(machine, is_open=True)
    machine.until("FAULT", lambda: machine.mode() == "FAULT")
    assert press.is_alive(), "control"
    press.done()
    time.sleep(0.3)
    assert machine.received() == BOTH
    assert "background_calls" not in status(machine)["estop"]


def test_calls_that_fail_are_in_the_status(start: Start) -> None:
    broken = {"status": {"code": "CODE_INTERNAL", "message": "bearing seized"}}
    for kind in ("fault-hooks", "safe-state"):
        machine = begin(start, kind)
        machine.spoil("rig2/heater0", "set_duty", broken)
        shows(machine, is_open=True)
        (failed,) = ended(machine)["failed_actions"]
        assert (failed["device_handle"], failed["function"], failed["success"]) == ("rig2/heater0", "set_duty", False)
        assert (failed["cause"], failed["may_have_run"]) == ("run", True)
        assert "bearing seized" in failed["error"]
        machine.fixture.cleanup()
        machine.scripts["rig2"].content["calls"].pop("heater0/set_duty")
        shows(machine)
        machine.scripts["rig2"].write()
        for latch in (machine.directory / "data" / "estop").glob("*.json"):
            latch.unlink()


def test_the_main_loop_goes_on_while_a_call_hangs(start: Start) -> None:
    """It sees another provider die, well within the timeout of the call."""
    machine = begin(start, hooks={"after_transition": hook(RIG_PUMP, HEATER, PUMP)})
    machine.hang()
    shows(machine, is_open=True)
    machine.until("the call that hangs", lambda: machine.received("rig") != [])
    began = time.monotonic()
    assert machine.mode() == "FAULT"
    machine.process("rig2").kill()
    machine.until("the loss", lambda: "rig2" in machine.log() and "crashed" in machine.log())
    assert time.monotonic() - began < TIMEOUT_S / 2
    assert calls(machine)["state"] == "running", "control: the call still hangs"


def test_a_clear_waits_for_the_calls(start: Start) -> None:
    machine = begin(start, hooks={"after_transition": hook(RIG_PUMP, HEATER, PUMP)})
    machine.hang()
    shows(machine, is_open=True)
    machine.until("the call that hangs", lambda: machine.received("rig") != [])
    shows(machine)
    machine.until("a clear chain", lambda: status(machine)["stop_chain"]["state"] == "clear")
    assert calls(machine)["state"] == "running", "control"
    machine.clear()
    assert machine.received() == BOTH, "a call went out after the clear"
    assert status(machine)["estop"]["latched"] is False


@pytest.mark.skipif(sys.platform == "win32", reason="sends SIGTERM")
def test_a_shutdown_waits_for_the_devices_that_have_power(start: Start) -> None:
    """There are many, so that they are not done by chance before the providers end."""
    machine = begin(start, hooks={"after_transition": hook(RIG_PUMP, *[HEATER, PUMP] * 100)})
    machine.hang()
    shows(machine, is_open=True)
    machine.until("the call that hangs", lambda: machine.received("rig") != [])
    assert machine.fixture.process_info is not None
    process = machine.fixture.process_info.process
    process.send_signal(signal.SIGTERM)
    machine.until("the signal", lambda: "Signal received, stopping" in machine.log())
    assert machine.received() == [], "control: seen while the call hangs"
    assert process.wait(timeout=20) == 0
    assert machine.received() == BOTH * 100


@pytest.mark.skipif(sys.platform == "win32", reason="sends SIGTERM")
def test_health_questions_do_not_keep_the_calls_or_the_shutdown_from_ending(start: Start) -> None:
    """They ask the provider that hangs too, from threads of their own (#454)."""
    machine = begin(start, hooks={"after_transition": hook(RIG_PUMP, HEATER, PUMP)})
    machine.process("rig").suspend()
    health = f"{machine.url}/v0/providers/health"
    answers: list[Any] = []
    asking = [
        threading.Thread(target=lambda: answers.append(requests.get(health, timeout=30).json())) for _ in range(4)
    ]
    for question in asking:
        question.start()
    shows(machine, is_open=True)
    machine.until("FAULT", lambda: machine.mode() == "FAULT")
    assert machine.fixture.process_info is not None
    process = machine.fixture.process_info.process
    process.send_signal(signal.SIGTERM)
    assert process.wait(timeout=20) == 0
    for question in asking:
        question.join()
    for answer in answers:
        assert {one["provider_id"]: one["reported"] is not None for one in answer["providers"]}["rig"] is False
    assert len(answers) == len(asking)
    assert machine.received() == BOTH


def test_a_hook_that_only_reads_does_not_hold_up_the_main_loop(start: Start) -> None:
    """It ran on the main loop, as the latch lets it pass."""
    reads = call("rig/heater0", "read_id", {})
    machine = begin(start, hooks={"before_transition": hook(reads), "after_transition": hook(PUMP)}, tree=IDLE_TREE)
    machine.spoil("rig/heater0", "read_id", SILENT)
    began = time.monotonic()
    shows(machine, is_open=True)
    machine.until("FAULT", lambda: machine.mode() == "FAULT")
    assert time.monotonic() - began < TIMEOUT_S
    ended(machine)
    assert (machine.received(), machine.received("rig")) == (["pump0/set_speed"], [])
