"""A software stop does at least what a change to FAULT does, also on a machine
with a safe state of its own (#1198).

The safe state's calls come first, as they always did. A device where a FAULT hook
does something else gets the hook's calls and then the safe state's again.
"""

from __future__ import annotations

import json
import time
from typing import Any

import pytest
import requests

from tests.recording.test_stop_runs_the_fault_hooks import (
    BOTH,
    HEATER,
    PUMP,
    RIG_PUMP,
    SILENT,
    SITES,
    TIMEOUT_S,
    Machine,
    Start,
    call,
    hook,
    start,
)

__all__ = ["start"]  # the fixture

MODE = call("rig2/heater0", "configure", {"gain": 0.0, "mode": "slow"})
RIG_HEATER = {**HEATER, "device_handle": "rig/heater0"}
RIG_MODE = {**MODE, "device_handle": "rig/heater0"}


def sent(machine: Machine, provider: str = "rig2") -> list[Any]:
    """The calls the provider got, with their arguments."""
    whole = (machine.directory / f"{provider}.jsonl").read_bytes().rpartition(b"\n")[0]
    calls = [json.loads(line).get("call") for line in whole.splitlines()]
    return [(entry["deviceId"], entry["functionName"], entry.get("args")) for entry in calls if entry]


def status(machine: Machine) -> dict[str, Any]:
    reply: dict[str, Any] = requests.get(f"{machine.url}/v0/runtime/status", timeout=30).json()
    return reply


def test_an_output_only_a_fault_hook_names_is_turned_off(start: Start) -> None:
    machine = start({"before_transition": hook(HEATER)}, safe_state={"hooks": [RIG_PUMP]})
    for presses in (1, 2):  # the second one in FAULT
        reply = machine.press().done()
        assert machine.received() == ["heater0/set_duty"] * presses
        assert machine.received("rig") == ["pump0/set_speed"] * presses, "nothing to repeat there"
        assert (reply["software_safe_state"], reply["safe_state_achieved"], reply["failed_actions"]) == (
            "hooks",
            True,
            [],
        )
        assert len(reply["actions"]) == 1


@pytest.mark.parametrize("site", SITES)
def test_the_hooks_whole_sequence_and_then_the_safe_state_again(start: Start, site: str) -> None:
    """The hook sets a mode before the output, and the safe state has only the output."""
    machine = start({site: hook(MODE, HEATER)}, safe_state={"hooks": [HEATER, PUMP]})
    reply = machine.press().done()
    assert machine.received() == [*BOTH, "heater0/configure", "heater0/set_duty", "heater0/set_duty"]
    assert [(entry["function"], entry["success"]) for entry in reply["actions"]] == [
        ("set_duty", True),
        ("set_speed", True),
    ], "one entry for each output"
    assert (reply["safe_state_achieved"], reply["failed_actions"]) == (True, [])


def test_the_startup_log_leaves_out_a_call_that_no_stop_makes(start: Start) -> None:
    """`service` is allowed in MANUAL only. Leaving MANUAL, a hook after the change is in FAULT."""
    ways = [call("rig2/heater0", "service", args) for args in ({}, {"level": 1})]
    hooks = {"before_transition": hook(PUMP), "after_transition": hook(ways[1], from_mode="MANUAL", to="*")}
    machine = start(hooks, safe_state={"hooks": [ways[0], PUMP]})
    assert "safety.safe_state call rig2/heater0/service with different arguments" not in machine.log()


def test_two_outputs_that_one_function_drives(start: Start) -> None:
    """`level` stands for an argument that picks the output, and the safe state names only one."""
    one, two = (call("rig2/heater0", "pulse", {"level": level}) for level in (1, 2))
    machine = start({"before_transition": hook(one, two)}, safe_state={"hooks": [one]})
    machine.press().done()
    assert [entry[2]["level"]["int64Value"] for entry in sent(machine)] == ["1", "1", "2", "1"]


def test_the_safe_state_has_the_last_word(start: Start) -> None:
    keeps_turning = call("rig2/pump0", "set_speed", {"rpm": 20})
    machine = start({"before_transition": hook(PUMP)}, safe_state={"hooks": [keeps_turning]})
    line = "a -> FAULT hook and safety.safe_state call rig2/pump0/set_speed with different arguments"
    assert machine.log().count(line) == 1
    reply = machine.press().done()
    assert machine.speeds() == [20.0, 0.0, 20.0]
    assert reply["safe_state_achieved"] is True


SAME_PULSE = call("rig2/heater0", "pulse", {"level": 0})
COVERS: dict[str, dict[str, Any]] = {
    "hooks": {"hooks": [PUMP, HEATER, SAME_PULSE]},
    "setpoints": {"setpoints": [PUMP, HEATER, SAME_PULSE]},
    "zero": {"zero_is_safe": True},
}


@pytest.mark.parametrize("kind", COVERS)
def test_a_safe_state_that_covers_the_hooks_sends_what_it_sends_without_them(start: Start, kind: str) -> None:
    """The hooks give the same calls with the devices in another order, by id, twice, and
    with 0 for 0.0. A zero has no order of its own among a device's functions."""
    by_id = {"device_handle": "rig2/pump0", "function_id": 1, "args": {"rpm": 0}}
    heater = [HEATER] if kind == "zero" else [HEATER, SAME_PULSE]
    logs, replies = [], []
    for hooks in ({}, {"before_transition": hook(*heater, PUMP), "after_transition": hook(by_id)}):
        machine = start(hooks, safe_state=COVERS[kind])
        assert "safety.safe_state call" not in machine.log()
        before = {provider: len(sent(machine, provider)) for provider in ("rig", "rig2")}
        replies.append(machine.press().done())
        logs.append({provider: sent(machine, provider)[number:] for provider, number in before.items()})
        machine.clear()
        machine.fixture.cleanup()
    assert logs[0]["rig2"] != [], "control"
    assert logs[0] == logs[1]
    assert replies[0] == replies[1]


def test_the_same_calls_of_a_device_in_another_order_are_not_covered(start: Start) -> None:
    """A board that ignores the output in the wrong mode needs the hook's order."""
    machine = start({"before_transition": hook(MODE, HEATER, PUMP)}, safe_state={"hooks": [PUMP, HEATER, MODE]})
    assert machine.log().count("a -> FAULT hook and safety.safe_state call rig2/heater0 in a different order") == 1
    reply = machine.press().done()
    assert machine.received() == [
        *("pump0/set_speed", "heater0/set_duty", "heater0/configure"),
        *("heater0/configure", "heater0/set_duty"),
        *("heater0/set_duty", "heater0/configure"),
    ]
    assert (reply["safe_state_achieved"], len(reply["actions"]), reply["failed_actions"]) == (True, 3, [])


def test_hooks_for_different_modes_are_compared_one_change_at_a_time(start: Start) -> None:
    """A change to FAULT makes the calls of only one of the two, and each stands in the safe state."""
    hooks = [*hook(MODE, HEATER, from_mode="AUTO"), *hook(MODE, HEATER, from_mode="MANUAL")]
    machine = start({"before_transition": hooks}, safe_state={"hooks": [MODE, PUMP, HEATER]})
    machine.press().done()
    assert machine.received() == ["heater0/configure", "pump0/set_speed", "heater0/set_duty"]


def test_a_hook_call_that_hangs_does_not_cost_the_safe_state_its_own(start: Start) -> None:
    """The provider is given up after it, so the safe state's calls cannot be repeated."""
    machine = start({"before_transition": hook(RIG_MODE, RIG_HEATER)}, safe_state={"hooks": [RIG_HEATER, PUMP]})
    machine.spoil("rig/heater0", "configure", SILENT)
    stop = machine.press()
    machine.until("the call that hangs", lambda: "heater0/configure" in machine.received("rig"))
    assert machine.received() == ["pump0/set_speed"], "the safe state is not held up"
    reply = stop.done()
    assert machine.received("rig") == ["heater0/set_duty", "heater0/configure"]
    assert stop.took < TIMEOUT_S + 1.0
    heater, pump = reply["actions"]
    assert (heater["success"], heater["may_have_run"], heater["error"]) == (
        False,
        True,
        "sent again after the calls of a FAULT hook: Provider not available: rig",
    )
    assert pump["success"] is True
    assert reply["safe_state_achieved"] is False
    assert [(entry["function"], entry["may_have_run"]) for entry in reply["failed_actions"]] == [("configure", True)], (
        "the heater's own call is in `actions`, and only there"
    )


def test_a_worse_value_of_a_hook_stays_when_the_next_call_hangs(start: Start) -> None:
    """A known limit: the safe state is sent again only after the whole sequence, as a
    mode of its own in between could make the device refuse the rest."""
    worse = call("rig/heater0", "set_duty", {"duty": 1})
    machine = start({"before_transition": hook(worse, RIG_MODE)}, safe_state={"hooks": [RIG_HEATER]})
    assert "safety.safe_state call rig/heater0/set_duty with different arguments" in machine.log()
    machine.spoil("rig/heater0", "configure", SILENT)
    reply = machine.press().done()
    assert [(entry[1], (entry[2].get("duty") or {}).get("uint64Value")) for entry in sent(machine, "rig")] == [
        ("set_duty", "0"),
        ("set_duty", "1"),
        ("configure", None),
    ]
    assert reply["safe_state_achieved"] is False
    (action,) = reply["actions"]
    assert (action["function"], action["success"], action["may_have_run"]) == ("set_duty", False, True)
    assert action["error"].startswith("sent again after the calls of a FAULT hook: ")
    assert [entry["function"] for entry in reply["failed_actions"]] == ["configure"]


def test_the_safe_state_is_not_repeated_when_no_hook_call_was_sent(start: Start) -> None:
    nameless = call("rig2/pump0", "no_such_function", {})
    machine = start({"before_transition": hook(nameless)}, safe_state={"hooks": [PUMP]})
    reply = machine.press().done()
    assert machine.received() == ["pump0/set_speed"]
    assert reply["safe_state_achieved"] is True
    assert [(entry["function"], entry["may_have_run"]) for entry in reply["failed_actions"]] == [
        ("no_such_function", False)
    ]


def test_a_hook_call_that_only_reads_is_left_out(start: Start) -> None:
    """It changes no output, and one that hangs would hold the stop up. As part of a
    sequence that does something else it is made."""
    reads, elsewhere = call("rig2/heater0", "read_id", {}), call("rig/heater0", "read_id", {})
    machine = start({"before_transition": hook(reads, HEATER, elsewhere)}, safe_state={"hooks": [HEATER]})
    for presses in (1, 2):  # the second one in FAULT
        machine.press().done()
        assert machine.received() == ["heater0/set_duty"] * presses
        assert machine.received("rig") == []


def test_a_hook_call_that_only_reads_stays_in_a_sequence(start: Start) -> None:
    reads = call("rig2/heater0", "read_id", {})
    machine = start({"before_transition": hook(MODE, reads, HEATER)}, safe_state={"hooks": [HEATER]})
    machine.press().done()
    assert machine.received() == [
        f"heater0/{function}" for function in ("set_duty", "configure", "read_id", "set_duty", "set_duty")
    ]


def test_a_device_held_as_lost_gets_the_safe_state_after_the_hook(start: Start) -> None:
    """Its reads fail and its calls work, as with a broken sensor, so it never returns. The
    calls come after FAULT and the reply (#1221)."""
    runs = call("rig2/pump0", "set_speed", {"rpm": 1})
    machine = start({"before_transition": hook(runs)}, safe_state={"hooks": [PUMP]})
    machine.scripts["rig2"].fail_reads("pump0", "UNAVAILABLE", "no answer")
    machine.until("the loss", lambda: "rig2/pump0" in status(machine)["device_loss_latched"])
    reply = machine.press().done()
    assert [(entry["function"], entry["success"]) for entry in reply["actions"]] == [("set_speed", False)]
    assert (reply["safe_state_achieved"], reply["called_later"]) == (False, ["rig2/pump0"])
    machine.until("the calls", lambda: status(machine)["estop"]["background_calls"]["state"] == "done")
    assert machine.speeds() == [0.0, 1.0, 0.0]
    assert status(machine)["estop"]["background_calls"]["failed_actions"] == []


@pytest.mark.parametrize("site", SITES)
def test_another_change_to_fault_is_still_held(start: Start, site: str) -> None:
    """The latch refuses its hooks, and the stop makes those the safe state leaves out."""
    machine = start({site: hook(RIG_PUMP, HEATER, PUMP)}, safe_state={"hooks": [PUMP]})
    machine.hang()
    change = machine.enter("FAULT")
    machine.until("the call that hangs", lambda: machine.received("rig") != [])
    time.sleep(0.1)
    reply = machine.press().done()
    held = [entry["device_handle"] for entry in change.done()["failed_actions"] if not entry["may_have_run"]]
    assert held == ["rig2/heater0", "rig2/pump0"]
    assert machine.received() == ["pump0/set_speed", "heater0/set_duty"]
    assert reply["safe_state_achieved"] is True
