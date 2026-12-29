"""What POST /v0/mode says of the hook calls that did not succeed (#1184).

The provider logs each request before it answers, so its log is the record of
which calls it received.
"""

from __future__ import annotations

import json
from collections.abc import Callable, Iterator
from pathlib import Path
from typing import Any

import pytest
import requests

from tests.recording.machine import PROVIDER_ID, Script, config
from tests.support.runtime_fixture import RuntimeFixture

BROKEN = {"status": {"code": "CODE_INTERNAL", "message": "bearing seized"}}


def call(device: str, function: str, args: dict[str, Any]) -> dict[str, Any]:
    return {"device_handle": f"{PROVIDER_ID}/{device}", "function_name": function, "args": args}


PUMP_OFF = call("pump0", "set_speed", {"rpm": 0.0})
HEATER_OFF = call("heater0", "set_duty", {"duty": 0})


def failure(hook_call: dict[str, Any], error: str, *, cause: str = "run", may_have_run: bool) -> dict[str, Any]:
    return {
        "device_handle": hook_call["device_handle"],
        "function": hook_call["function_name"],
        "success": False,
        "error": error,
        "cause": cause,
        "may_have_run": may_have_run,
    }


class Machine:
    def __init__(self, base_url: str, script: Script, log: Path):
        self.base_url = base_url
        self.script = script
        self.log = log

    def received(self) -> list[str]:
        whole = self.log.read_bytes().rpartition(b"\n")[0]
        calls = [json.loads(line).get("call") for line in whole.splitlines()]
        return [f"{sent['deviceId']}/{sent['functionName']}" for sent in calls if sent]

    def post(self, path: str, body: Any) -> tuple[int, dict[str, Any], list[str]]:
        """The status, the reply, and the calls the provider got from it."""
        before = len(self.received())
        reply = requests.post(f"{self.base_url}{path}", json=body, timeout=30)
        return reply.status_code, reply.json(), self.received()[before:]

    def enter(self, mode: str) -> tuple[list[dict[str, Any]], list[str]]:
        """The failed_actions of a change that must succeed, and the calls it sent."""
        status, reply, received = self.post("/v0/mode", {"mode": mode})
        assert (status, reply.get("mode")) == (200, mode), reply
        assert set(reply) == {"status", "mode", "failed_actions"}, reply
        return reply["failed_actions"], received

    def break_call(self, hook_call: dict[str, Any]) -> None:
        name = f"{hook_call['device_handle'].partition('/')[2]}/{hook_call['function_name']}"
        self.script.content["calls"][name] = BROKEN
        self.script.write()


Start = Callable[[dict[str, Any]], Machine]


@pytest.fixture
def start(runtime_exe: Path, unique_port: int, tmp_path: Path) -> Iterator[Start]:
    """Starts a machine with these mode_transition_hooks, and leaves IDLE."""
    provider = runtime_exe.resolve().parents[1] / "tests" / "recording" / f"scripted_provider{runtime_exe.suffix}"
    assert provider.exists(), f"build the scripted_provider target first: {provider} is missing"
    fixtures: list[RuntimeFixture] = []

    def _start(hooks: dict[str, Any]) -> Machine:
        script, log = Script(tmp_path / "script.json"), tmp_path / "requests.jsonl"
        settings = config(provider, script.path, log, unique_port, tmp_path / "data")
        settings["automation"]["mode_transition_hooks"] = hooks
        fixture = RuntimeFixture(runtime_exe, provider, http_port=unique_port, config_dict=settings)
        fixtures.append(fixture)
        assert fixture.start(wait_for_ready=True, provider_id=PROVIDER_ID, min_device_count=3), (
            fixture.capture.get_all_output() if fixture.capture else "no output"
        )
        machine = Machine(fixture.base_url, script, log)
        status, reply, received = machine.post("/v0/mode", {"mode": "MANUAL"})
        assert (status, received) == (200, []), reply
        return machine

    yield _start
    for fixture in fixtures:
        fixture.cleanup()


def to_fault(*calls: dict[str, Any]) -> list[dict[str, Any]]:
    return [{"to": "FAULT", "calls": list(calls)}]


def test_hooks_that_work_or_none_give_an_empty_list(start: Start) -> None:
    machine = start({"before_transition": to_fault(PUMP_OFF, HEATER_OFF)})
    assert machine.enter("FAULT") == ([], ["pump0/set_speed", "heater0/set_duty"])
    assert machine.enter("FAULT") == ([], []), "no hook runs when the mode is FAULT already"
    assert machine.enter("MANUAL") == ([], []), "this change has no hook"


def test_a_machine_without_hooks_gives_an_empty_list(start: Start) -> None:
    machine = start({})
    assert machine.enter("FAULT") == ([], [])


def test_a_fault_hook_that_fails_is_listed_and_the_mode_still_changes(start: Start) -> None:
    unknown = call("absent0", "set_speed", {})
    machine = start(
        {
            "before_transition": to_fault(PUMP_OFF, unknown, HEATER_OFF),
            "after_transition": [{"to": "FAULT", "fail_on_error": False, "calls": [PUMP_OFF]}],
        }
    )
    machine.break_call(PUMP_OFF)
    failed, received = machine.enter("FAULT")
    assert received == ["pump0/set_speed", "heater0/set_duty", "pump0/set_speed"]
    broke = failure(PUMP_OFF, failed[0]["error"], may_have_run=True)
    assert "bearing seized" in broke["error"]
    assert failed == [broke, failure(unknown, failed[1]["error"], cause="config", may_have_run=False), broke]
    assert failed[1]["error"]


def test_failed_hooks_of_the_other_modes_are_listed(start: Start) -> None:
    machine = start(
        {
            "before_transition": [
                *to_fault(HEATER_OFF),
                {"from": "AUTO", "to": "MANUAL", "fail_on_error": False, "calls": [HEATER_OFF]},
            ],
            "after_transition": [{"from": "AUTO", "to": "MANUAL", "calls": [PUMP_OFF]}],
        }
    )
    assert machine.enter("AUTO")[0] == []
    machine.break_call(HEATER_OFF)
    machine.break_call(PUMP_OFF)
    failed, _ = machine.enter("MANUAL")  # the tree sends calls too
    assert [(entry["function"], entry["cause"], entry["may_have_run"]) for entry in failed] == [
        ("set_duty", "run", True),
        ("set_speed", "run", True),
    ]


def test_a_call_the_estop_latch_holds_is_listed_as_not_made(start: Start) -> None:
    machine = start(
        {
            "before_transition": to_fault(PUMP_OFF),
            "after_transition": to_fault(HEATER_OFF),
        }
    )
    status, reply, _ = machine.post("/v0/estop", {})
    assert (status, reply["fault_engaged"]) == (200, True), reply
    assert machine.enter("MANUAL") == ([], [])

    held = "Not made: the e-stop latch holds actuation (POST /v0/estop/clear releases it)"
    assert machine.enter("FAULT") == (
        [failure(PUMP_OFF, held, may_have_run=False), failure(HEATER_OFF, held, may_have_run=False)],
        [],
    )


def test_a_refused_change_names_the_call_in_its_message(start: Start) -> None:
    machine = start({"before_transition": [{"to": "IDLE", "calls": [PUMP_OFF, HEATER_OFF]}]})
    machine.break_call(PUMP_OFF)
    status, reply, received = machine.post("/v0/mode", {"mode": "IDLE"})
    assert (status, set(reply), received) == (409, {"status"}, ["pump0/set_speed"])
    assert "rig/pump0 set_speed" in reply["status"]["message"], reply
    assert "bearing seized" in reply["status"]["message"], reply
