"""A hook call on an entry into FAULT passes its function's min_interval_ms, and
its allowed_modes too unless the hook is for leaving IDLE or MANUAL (#1201). The
same calls pass the IDLE gate (#1207). A hook call on a change that leaves AUTO
passes min_interval_ms, and nothing else (#1212).

The provider logs each request before it answers, so its log is the record of
the calls it received.
"""

from __future__ import annotations

import json
import random
import time
from collections.abc import Callable, Iterator
from pathlib import Path
from typing import Any

import psutil
import pytest
import requests

from tests.recording.machine import PROVIDER_ID, Script, config
from tests.support.runtime_fixture import RuntimeFixture

INTERVAL = {"minIntervalMs": 60_000}  # no test outlasts it
IN_MANUAL = {"allowedModes": ["MANUAL"]}
IN_AUTO = {"allowedModes": ["AUTO"]}
BEFORE, AFTER = "before_transition", "after_transition"
ON, OFF = 100.0, 0.0
IDLE_TREE = '<ReadSignal device_handle="rig/heater0" signal_id="temp" value="{t}"/>'
# Turns the pump on, then faults: `broken` fails every time.
FAULTING_TREE = """<Fallback>
  <CallDevice device_handle="rig/pump0" function_name="set_speed" args='json:{"rpm":100.0}'/>
  <CallDevice device_handle="rig/heater0" function_name="broken" args='json:{}'/>
</Fallback>"""
HEATER_OFF = {"device_handle": f"{PROVIDER_ID}/heater0", "function_name": "set_duty", "args": {"duty": 0}}
FAULT_HOOK = {"to": "FAULT", "calls": [HEATER_OFF]}  # AUTO needs one; it drives no pump
# Turns the pump on at every tick.
WRITING_TREE = """<CallDevice device_handle="rig/pump0" function_name="set_speed" args='json:{"rpm":100.0}'/>"""


def pump(rpm: float, from_mode: str = "*", to: str = "FAULT", **more: Any) -> list[dict[str, Any]]:
    set_speed = {"device_handle": f"{PROVIDER_ID}/pump0", "function_name": "set_speed", "args": {"rpm": rpm}}
    return [{"from": from_mode, "to": to, "calls": [set_speed], **more}]


class Machine:
    def __init__(self, fixture: RuntimeFixture, log: Path):
        self.fixture, self.log_file = fixture, log

    def post(self, path: str, body: Any) -> requests.Response:
        return requests.post(f"{self.fixture.base_url}{path}", json=body, timeout=30)

    def by_hand(self, rpm: float) -> requests.Response:
        body = {"provider_id": PROVIDER_ID, "device_id": "pump0", "function_id": 1}
        return self.post("/v0/call", {**body, "args": {"rpm": {"type": "double", "double": rpm}}})

    def enter(self, mode: str) -> list[dict[str, Any]]:
        reply = self.post("/v0/mode", {"mode": mode})
        assert reply.status_code == 200, reply.text
        return list(reply.json()["failed_actions"])

    def make_safe(self, by: str) -> None:
        if by == "change":
            self.enter("FAULT")
        else:
            self.post("/v0/estop", {}).raise_for_status()

    def speeds(self) -> list[float]:
        """What the pump was sent."""
        whole = self.log_file.read_bytes().rpartition(b"\n")[0]
        calls = [json.loads(line).get("call") for line in whole.splitlines()]
        return [
            sent["args"]["rpm"].get("doubleValue", 0.0)
            for sent in calls
            if sent and sent["functionName"] == "set_speed"
        ]

    def log(self) -> str:
        assert self.fixture.capture is not None
        return self.fixture.capture.get_all_output()

    def until_fault(self) -> None:
        """Until the after-hooks of the tree's change to FAULT are done."""
        deadline = time.monotonic() + 15
        while "Mode change event emitted: AUTO -> FAULT" not in self.log():
            assert time.monotonic() < deadline, self.log()[-3000:]
            time.sleep(0.01)


Start = Callable[..., Machine]


@pytest.fixture
def start(runtime_exe: Path, unique_port: int, tmp_path: Path) -> Iterator[Start]:
    """Starts a machine in MANUAL with these hooks, no declared safe state, and
    `policy` on the pump's set_speed."""
    provider = runtime_exe.resolve().parents[1] / "tests" / "recording" / f"scripted_provider{runtime_exe.suffix}"
    assert provider.exists(), f"build the scripted_provider target first: {provider} is missing"
    fixtures: list[RuntimeFixture] = []

    def _start(hooks: dict[str, Any], policy: dict[str, Any], *, tree: str = IDLE_TREE, failures: int = 3) -> Machine:
        script, log = Script(tmp_path / "script.json"), tmp_path / "requests.jsonl"
        (device,) = [entry for entry in script.content["devices"] if entry["device"]["deviceId"] == "pump0"]
        device["capabilities"]["functions"][0]["policy"].update(policy)
        script.write()
        settings = config(provider, script.path, log, unique_port, tmp_path / "data")
        settings["automation"]["mode_transition_hooks"] = hooks
        settings["automation"]["max_consecutive_call_failures"] = failures
        settings["safety"] = {"on_startup": "leave"}
        # A provider that is lost stays away for the rest of the test.
        settings["providers"][0]["restart_policy"]["backoff_ms"] = [600_000] * 3
        whole = f'<root BTCPP_format="4"><BehaviorTree ID="MainTree">{tree}</BehaviorTree></root>'
        (tmp_path / "tree.xml").write_text(whole, encoding="utf-8")
        settings["automation"]["behavior_tree"] = (tmp_path / "tree.xml").as_posix()
        fixture = RuntimeFixture(runtime_exe, provider, http_port=unique_port, config_dict=settings)
        fixtures.append(fixture)
        assert fixture.start(wait_for_ready=True, provider_id=PROVIDER_ID, min_device_count=3), (
            fixture.capture.get_all_output() if fixture.capture else "no output"
        )
        machine = Machine(fixture, log)
        machine.enter("MANUAL")
        return machine

    yield _start
    for fixture in fixtures:
        fixture.cleanup()


@pytest.mark.parametrize("by", ["change", "stop"])
@pytest.mark.parametrize(
    ("site", "from_mode", "to", "policy", "hook_is_made"),
    [
        *[
            (site, from_mode, to, INTERVAL, True)
            for site in (BEFORE, AFTER)
            for from_mode, to in (("*", "FAULT"), ("MANUAL", "FAULT"), ("AUTO", "*"), ("MANUAL", "*"))
        ],
        (AFTER, "*", "FAULT", IN_MANUAL, True),
        (AFTER, "MANUAL", "FAULT", IN_MANUAL, True),
        (AFTER, "AUTO", "*", IN_MANUAL, True),
        (BEFORE, "AUTO", "*", IN_MANUAL, True),
        # Allowed in the mode it leaves, and refused in FAULT.
        (BEFORE, "MANUAL", "*", IN_MANUAL, True),
        (AFTER, "MANUAL", "*", IN_MANUAL, False),
    ],
)
@pytest.mark.parametrize(("by_hand", "by_hook"), [(ON, OFF), (OFF, ON)], ids=["off", "on"])
def test_what_the_hook_sends_after_a_call_by_hand(
    start: Start,
    by: str,
    site: str,
    from_mode: str,
    to: str,
    policy: dict[str, Any],
    hook_is_made: bool,
    by_hand: float,
    by_hook: float,
) -> None:
    """A change to FAULT and a stop send the same."""
    # AUTO needs a hook for AUTO -> FAULT, which here drives no pump.
    heater = {"device_handle": f"{PROVIDER_ID}/heater0", "function_name": "set_duty", "args": {"duty": 0}}
    other = AFTER if site == BEFORE else BEFORE
    machine = start({site: pump(by_hook, from_mode, to), other: [{"to": "FAULT", "calls": [heater]}]}, policy)
    machine.by_hand(by_hand).raise_for_status()
    if from_mode == "AUTO":
        machine.enter("AUTO")
    assert machine.speeds() == [by_hand]
    machine.make_safe(by)
    assert machine.speeds() == ([by_hand, by_hook] if hook_is_made else [by_hand]), machine.log()[-2000:]


@pytest.mark.parametrize("by", ["change", "stop"])
def test_a_function_that_is_not_allowed_in_the_mode_that_is_left(start: Start, by: str) -> None:
    machine = start({BEFORE: pump(OFF)}, IN_AUTO)
    machine.make_safe(by)
    assert machine.speeds() == [OFF]


@pytest.mark.parametrize("site", [BEFORE, AFTER])
@pytest.mark.parametrize("policy", [INTERVAL, IN_MANUAL], ids=["interval", "allowed-modes"])
def test_a_hook_for_every_change(start: Start, site: str, policy: dict[str, Any]) -> None:
    """Without a `from` or a `to`. IDLE refuses it before IDLE -> MANUAL, which it
    may not veto here. The before-hook with allowed-modes is a control: it is made
    in MANUAL, where the function is allowed anyway."""
    machine = start({site: pump(OFF, to="*", fail_on_error=False)}, policy)
    machine.by_hand(ON)  # refused when the hook has just run
    before = machine.speeds()
    assert machine.enter("FAULT") == []
    assert machine.speeds() == [*before, OFF]


@pytest.mark.parametrize("site", [BEFORE, AFTER])
def test_the_trees_own_fault_right_after_it_turned_the_pump_on(start: Start, site: str) -> None:
    machine = start({site: pump(OFF)}, INTERVAL, tree=FAULTING_TREE.replace("Fallback", "Sequence"))
    machine.enter("AUTO")
    machine.until_fault()
    assert machine.speeds() == [ON, OFF]


def test_a_clients_and_a_trees_call_right_after_the_hook_are_refused(start: Start) -> None:
    machine = start({BEFORE: pump(OFF)}, INTERVAL, tree=FAULTING_TREE)
    assert machine.enter("FAULT") == []
    refused = machine.by_hand(ON)
    assert refused.status_code == 409, refused.text
    assert "set_speed may be called once every 60000 ms" in refused.text
    machine.enter("MANUAL")
    machine.enter("AUTO")
    machine.until_fault()
    # The node's own line: the client's refusal is logged as well.
    assert "[CallDeviceNode] Call failed: set_speed may be called once every 60000 ms" in machine.log()
    assert set(machine.speeds()) == {OFF}


@pytest.mark.parametrize("by", ["change", "stop"])
@pytest.mark.parametrize(
    ("site", "from_mode", "to", "hook_is_made"),
    [
        (BEFORE, "*", "FAULT", True),
        (BEFORE, "IDLE", "FAULT", True),
        (BEFORE, "*", "*", True),
        (BEFORE, "IDLE", "*", False),
        (AFTER, "*", "FAULT", True),
        (AFTER, "IDLE", "FAULT", True),
        (AFTER, "*", "*", True),
        (AFTER, "IDLE", "*", True),  # made in FAULT
    ],
)
@pytest.mark.parametrize(("by_hand", "by_hook"), [(ON, OFF), (OFF, ON)], ids=["off", "on"])
def test_what_the_hook_sends_from_idle(
    start: Start, by: str, site: str, from_mode: str, to: str, hook_is_made: bool, by_hand: float, by_hook: float
) -> None:
    """A change to FAULT and a stop send the same."""
    # IDLE refuses the hooks for every change before IDLE -> MANUAL, at the start.
    machine = start({site: pump(by_hook, from_mode, to, fail_on_error=False)}, {})
    machine.by_hand(by_hand).raise_for_status()
    machine.enter("IDLE")
    before = machine.speeds()
    machine.make_safe(by)
    assert machine.speeds()[len(before) :] == ([by_hook] if hook_is_made else []), machine.log()[-2000:]


def test_idle_still_refuses_every_other_call(start: Start) -> None:
    """The same hook, before a change that is not to FAULT, and a client."""
    machine = start({BEFORE: pump(OFF, to="*", fail_on_error=False)}, {})
    machine.enter("IDLE")
    before = machine.speeds()
    refused = machine.by_hand(ON)
    assert (refused.status_code, "blocked in IDLE mode" in refused.text) == (409, True), refused.text
    (failed,) = machine.enter("MANUAL")
    assert (failed["error"], failed["may_have_run"]) == ("Control operations blocked in IDLE mode", False)
    assert machine.speeds() == before


def test_a_change_from_idle_while_the_provider_is_gone(start: Start) -> None:
    """FAULT is entered at once, and the reply names the call."""
    machine = start({BEFORE: pump(OFF)}, {})
    machine.enter("IDLE")
    assert machine.fixture.process_info is not None
    (provider,) = psutil.Process(machine.fixture.process_info.process.pid).children()
    provider.kill()
    deadline = time.monotonic() + 15
    while "crashed" not in machine.log():
        assert time.monotonic() < deadline, machine.log()[-3000:]
        time.sleep(0.01)
    began = time.monotonic()
    (failed,) = machine.enter("FAULT")
    assert time.monotonic() - began < 1.0
    assert "not available" in failed["error"] and failed["may_have_run"] is False, failed


def start_in_auto(start: Start, hooks: dict[str, Any], policy: dict[str, Any]) -> Machine:
    """With a tree that writes the pump at every tick. What the interval refuses of
    that does not end AUTO."""
    group = {BEFORE: [FAULT_HOOK], AFTER: []}
    machine = start(
        {site: [*group[site], *hooks.get(site, [])] for site in group}, policy, tree=WRITING_TREE, failures=1_000_000
    )
    machine.enter("AUTO")
    deadline = time.monotonic() + 15
    while ON not in machine.speeds():
        assert time.monotonic() < deadline, machine.log()[-3000:]
        time.sleep(0.01)
    return machine


@pytest.mark.parametrize("site", [BEFORE, AFTER])
@pytest.mark.parametrize("to", ["MANUAL", "*"])
@pytest.mark.parametrize("rpm", [OFF, 50.0])
def test_a_hook_that_leaves_auto_right_after_the_tree_wrote(start: Start, site: str, to: str, rpm: float) -> None:
    """With the default fail_on_error, so a before-hook's refusal would keep AUTO."""
    machine = start_in_auto(start, {site: pump(rpm, "AUTO", to)}, INTERVAL)
    reply = machine.post("/v0/mode", {"mode": "MANUAL"})
    assert (reply.status_code, reply.json().get("failed_actions")) == (200, []), reply.text
    assert machine.speeds() == [ON, rpm]


@pytest.mark.parametrize("site", [BEFORE, AFTER])
def test_a_clients_call_right_after_a_hook_that_leaves_auto_is_refused(start: Start, site: str) -> None:
    """The tree writes nothing, so only the hook's call can have started the interval."""
    group = {BEFORE: [FAULT_HOOK], AFTER: []}
    group[site] = [*group[site], *pump(OFF, "AUTO", "MANUAL")]
    machine = start(group, INTERVAL)
    machine.enter("AUTO")
    assert machine.enter("MANUAL") == []
    refused = machine.by_hand(ON)
    assert (refused.status_code, "once every 60000 ms" in refused.text) == (409, True), refused.text
    assert machine.speeds() == [OFF]


@pytest.mark.parametrize("site", [BEFORE, AFTER])
@pytest.mark.parametrize("interval_ms", [0, 45])
def test_the_hook_that_leaves_auto_has_the_last_word(start: Start, site: str, interval_ms: int) -> None:
    """The tree writes every 50 ms, so a hook often comes within 45 ms of it."""
    machine = start_in_auto(start, {site: pump(OFF, "AUTO", "MANUAL")}, {"minIntervalMs": interval_ms})
    when = random.Random(4)
    for number in range(40):
        time.sleep(0.05 + when.random() * 0.1)
        assert machine.enter("MANUAL") == [], f"round {number}"
        after = machine.speeds()
        assert after[-1] == OFF, f"round {number}"
        time.sleep(0.06)
        assert machine.speeds() == after, f"round {number}"
        machine.enter("AUTO")


def test_allowed_modes_still_judges_a_hook_that_leaves_auto(start: Start) -> None:
    machine = start_in_auto(start, {AFTER: pump(OFF, "AUTO", "MANUAL")}, IN_AUTO)
    (failed,) = machine.enter("MANUAL")
    assert "allowed only in AUTO" in failed["error"], failed
    assert OFF not in machine.speeds()


def test_a_hook_into_idle_and_one_on_the_recovery_are_still_refused(start: Start) -> None:
    """Neither change leaves AUTO, and each can be asked for again."""
    hooks = [*pump(OFF, "MANUAL", "IDLE"), *pump(OFF, "FAULT", "MANUAL")]
    machine = start({BEFORE: hooks}, INTERVAL)
    machine.by_hand(ON).raise_for_status()
    into_idle = machine.post("/v0/mode", {"mode": "IDLE"})
    machine.enter("FAULT")
    recovery = machine.post("/v0/mode", {"mode": "MANUAL"})
    for refused in (into_idle, recovery):
        assert (refused.status_code, "once every 60000 ms" in refused.text) == (409, True), refused.text
    assert machine.speeds() == [ON]
