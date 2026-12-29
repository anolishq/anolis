"""What POST /v0/mode (#1184) and POST /v0/estop (#1193, #1179) say of the calls
that did not succeed.

The provider logs each request before it answers, so its log is the record of
which calls it received.
"""

from __future__ import annotations

import json
import threading
import time
from collections.abc import Callable, Iterator
from pathlib import Path
from typing import Any

import pytest
import requests

from tests.recording.machine import PROVIDER_ID, Script, config
from tests.support.runtime_fixture import RuntimeFixture

BROKEN = {"status": {"code": "CODE_INTERNAL", "message": "bearing seized"}}
SILENT = {"fault": "silent"}
TIMEOUT_MS = 1500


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

    def stop(self) -> tuple[dict[str, Any], list[str]]:
        """The reply of a software stop, and the calls it sent."""
        status, reply, received = self.post("/v0/estop", {})
        assert (status, reply["latched"], reply["fault_engaged"]) == (200, True, True), reply
        return reply, received

    def break_call(self, hook_call: dict[str, Any], answer: dict[str, Any] = BROKEN) -> None:
        name = f"{hook_call['device_handle'].partition('/')[2]}/{hook_call['function_name']}"
        self.script.content["calls"][name] = answer
        self.script.write()


Start = Callable[..., Machine]


@pytest.fixture
def start(runtime_exe: Path, unique_port: int, tmp_path: Path) -> Iterator[Start]:
    """Starts a machine with these mode_transition_hooks, and leaves IDLE. Its
    safe state is the recording's, or `safe_state`, or none when that is empty."""
    provider = runtime_exe.resolve().parents[1] / "tests" / "recording" / f"scripted_provider{runtime_exe.suffix}"
    assert provider.exists(), f"build the scripted_provider target first: {provider} is missing"
    fixtures: list[RuntimeFixture] = []

    def _start(
        hooks: dict[str, Any],
        safe_state: dict[str, Any] | None = None,
        *,
        broken: dict[str, dict[str, Any]] | None = None,
    ) -> Machine:
        script, log = Script(tmp_path / "script.json"), tmp_path / "requests.jsonl"
        script.content["calls"].update(broken or {})
        script.write()
        settings = config(provider, script.path, log, unique_port, tmp_path / "data")
        settings["automation"]["mode_transition_hooks"] = hooks
        settings["providers"][0]["timeout_ms"] = TIMEOUT_MS
        # A provider that is lost stays away for the rest of the test.
        settings["providers"][0]["restart_policy"]["backoff_ms"] = [600_000] * 3
        if safe_state is not None:
            settings["safety"] = {"safe_state": safe_state} if safe_state else {}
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


def test_a_stop_lists_the_fault_hooks_that_failed(start: Start) -> None:
    unknown = call("absent0", "set_speed", {})
    machine = start(
        {"before_transition": to_fault(PUMP_OFF, unknown, HEATER_OFF), "after_transition": to_fault(PUMP_OFF)},
        {},
    )
    machine.break_call(PUMP_OFF)
    reply, received = machine.stop()
    assert received == ["pump0/set_speed", "heater0/set_duty", "pump0/set_speed"]
    failed = reply["failed_actions"]
    broke = failure(PUMP_OFF, failed[0]["error"], may_have_run=True)
    assert "bearing seized" in broke["error"]
    assert failed == [broke, failure(unknown, failed[1]["error"], cause="config", may_have_run=False), broke]
    # The hooks are no declared safe state, so the rest is as without them.
    assert (reply["software_safe_state"], reply["actions"], reply["safe_state_achieved"]) == ("none", [], False)

    # The runtime is in FAULT, so neither has hooks to run.
    assert (machine.stop()[0]["failed_actions"], machine.enter("FAULT")) == ([], ([], []))


@pytest.mark.parametrize(
    ("hooks", "sent"),
    [
        pytest.param({"before_transition": to_fault(PUMP_OFF, HEATER_OFF)}, ["pump0/set_speed", "heater0/set_duty"]),
        pytest.param({}, []),
    ],
    ids=["work", "none"],
)
def test_a_stop_whose_hooks_work_or_without_any_lists_nothing(
    start: Start, hooks: dict[str, Any], sent: list[str]
) -> None:
    reply, received = start(hooks, {}).stop()
    assert (reply["failed_actions"], reply["safe_state_achieved"], received) == ([], False, sent)


def test_a_stop_says_what_a_provider_that_hangs_may_have_run(start: Start) -> None:
    machine = start({"before_transition": to_fault(PUMP_OFF, HEATER_OFF)}, {})
    machine.break_call(PUMP_OFF, SILENT)
    began = time.monotonic()
    reply, received = machine.stop()
    took = time.monotonic() - began
    assert received == ["pump0/set_speed"], "the provider is given up after one timeout"
    assert [(entry["function"], entry["may_have_run"]) for entry in reply["failed_actions"]] == [
        ("set_speed", True),
        ("set_duty", False),
    ], reply
    assert TIMEOUT_MS / 1000 <= took < 2 * TIMEOUT_MS / 1000, f"the stop took {took:.1f} s"


def test_a_stop_after_another_change_to_fault_lists_nothing(start: Start) -> None:
    machine = start({"before_transition": to_fault(PUMP_OFF)}, {})
    machine.break_call(PUMP_OFF)
    failed, _ = machine.enter("FAULT")
    assert [entry["function"] for entry in failed] == ["set_speed"]
    reply, received = machine.stop()
    assert (reply["failed_actions"], received) == ([], [])


def test_a_stop_during_another_change_to_fault_lists_its_own_calls(start: Start) -> None:
    """The other change waits for a provider that hangs when the stop comes."""
    machine = start({"before_transition": to_fault(PUMP_OFF), "after_transition": to_fault(HEATER_OFF)}, {})
    machine.break_call(PUMP_OFF, SILENT)
    replies: list[dict[str, Any]] = []
    other = threading.Thread(target=lambda: replies.append(machine.post("/v0/mode", {"mode": "FAULT"})[1]))
    other.start()
    deadline = time.monotonic() + 10
    while not machine.received() and time.monotonic() < deadline:
        time.sleep(0.01)
    reply, _ = machine.stop()
    other.join()

    # The provider got one call, the other change's. The stop's own was not sent.
    assert machine.received() == ["pump0/set_speed"]
    before = [entry for entry in replies[0]["failed_actions"] if entry["function"] == "set_speed"]
    own = [entry for entry in reply["failed_actions"] if entry["function"] == "set_speed"]
    assert ([entry["may_have_run"] for entry in before], [entry["may_have_run"] for entry in own]) == ([True], [False])
    # Whichever changed the mode ran the after hook, and has it in its reply.
    after = [entry for entry in (*replies[0]["failed_actions"], *reply["failed_actions"]) if entry not in before + own]
    assert [(entry["function"], entry["may_have_run"]) for entry in after] == [("set_duty", False)]


def test_a_stop_with_a_declared_safe_state_says_which_calls_may_have_run(start: Start) -> None:
    unknown = call("absent0", "set_speed", {})
    machine = start({"before_transition": to_fault(PUMP_OFF, HEATER_OFF)}, {"hooks": [PUMP_OFF, unknown, HEATER_OFF]})
    machine.break_call(PUMP_OFF)
    reply, received = machine.stop()
    assert received == ["pump0/set_speed", "heater0/set_duty"], "the latch holds the FAULT hooks"
    pump, absent, heater = reply["actions"]
    assert pump == failure(PUMP_OFF, pump["error"], may_have_run=True)
    assert absent == failure(unknown, absent["error"], cause="config", may_have_run=False)
    assert heater == {"device_handle": "rig/heater0", "function": "set_duty", "success": True}
    assert (reply["safe_state_achieved"], reply["failed_actions"]) == (False, [])


def test_an_output_the_stop_cannot_drive_did_not_run(start: Start) -> None:
    """No setpoint and no zero for the pump: an entry for which no call was made.
    The heater's call hangs, and its other output is not called after that."""
    setpoints = [HEATER_OFF, call("heater0", "pulse", {"level": 0})]
    machine = start({}, {"setpoints": setpoints})
    machine.break_call(HEATER_OFF, SILENT)
    reply, received = machine.stop()
    assert received == ["heater0/set_duty"]
    said = {entry["function"]: (entry["cause"], entry["may_have_run"]) for entry in reply["actions"]}
    assert said == {
        "set_duty": ("run", True),
        "pulse": ("run", False),
        "service": ("config", False),
        "set_speed": ("config", False),
    }, reply


def test_a_zero_that_failed_may_have_run(start: Start) -> None:
    machine = start({}, {"zero_is_safe": True})
    machine.break_call(PUMP_OFF)
    reply, received = machine.stop()
    assert "pump0/set_speed" in received
    pump = [entry for entry in reply["actions"] if entry["function"] == "set_speed"]
    assert pump == [failure(PUMP_OFF, pump[0]["error"], may_have_run=True)]


def test_a_hook_for_an_output_the_plan_does_not_drive_is_a_call_of_its_own(start: Start) -> None:
    """The setpoint cannot be sent, so nothing is driven and the hooks run."""
    wrong = call("pump0", "set_speed", {"rpm": 9999.0})
    machine = start({"before_transition": to_fault(PUMP_OFF)}, {"setpoints": [wrong]})
    machine.break_call(PUMP_OFF)
    reply, received = machine.stop()
    assert received == ["pump0/set_speed"]
    said = [entry for entry in reply["actions"] if entry["function"] == "set_speed"]
    assert [(entry["cause"], entry["may_have_run"]) for entry in said] == [("config", False)], reply
    assert [(entry["function"], entry["may_have_run"]) for entry in reply["failed_actions"]] == [("set_speed", True)]


def test_the_startup_safe_state_says_which_calls_may_have_run(start: Start) -> None:
    unknown = call("absent0", "set_speed", {})
    machine = start({}, {"hooks": [PUMP_OFF, unknown, HEATER_OFF]}, broken={"pump0/set_speed": BROKEN})
    status = requests.get(f"{machine.base_url}/v0/runtime/status", timeout=30).json()["startup_safe_state"]
    pump, absent = status["failed_actions"]
    assert pump == failure(PUMP_OFF, pump["error"], may_have_run=True)
    assert absent == failure(unknown, absent["error"], cause="config", may_have_run=False)
    assert machine.received() == ["pump0/set_speed", "heater0/set_duty"]
