"""A software stop whose own plan drives no output makes the FAULT hook calls
itself, whatever else is changing the mode (#1195).

Two providers: `rig`, which the tests spoil, and `rig2`, which stays healthy.
Each logs every request before it answers, so its log is the record of the calls
it received.
"""

from __future__ import annotations

import copy
import json
import os
import random
import signal
import sys
import threading
import time
from collections.abc import Callable, Iterator
from pathlib import Path
from typing import Any

import psutil
import pytest
import requests

from tests.recording.machine import Script, config, reading
from tests.support.runtime_fixture import RuntimeFixture

BROKEN = {"status": {"code": "CODE_INTERNAL", "message": "bearing seized"}}
SILENT = {"fault": "silent"}
TIMEOUT_S = 1.5
TREE = """<root BTCPP_format="4"><BehaviorTree ID="MainTree">
  <CallDevice device_handle="rig/pump0" function_name="set_speed" args='json:{"rpm":100.0}'/>
</BehaviorTree></root>"""

IDLE_TREE = """<root BTCPP_format="4"><BehaviorTree ID="MainTree">
  <ReadSignal device_handle="rig2/heater0" signal_id="temp" value="{t}"/>
</BehaviorTree></root>"""


def call(handle: str, function: str, args: dict[str, Any]) -> dict[str, Any]:
    return {"device_handle": handle, "function_name": function, "args": args}


RIG_PUMP = call("rig/pump0", "set_speed", {"rpm": 0.0})
HEATER = call("rig2/heater0", "set_duty", {"duty": 0})
PUMP = call("rig2/pump0", "set_speed", {"rpm": 0.0})
PUMP_ON = call("rig2/pump0", "set_speed", {"rpm": 100.0})
BOTH = ["heater0/set_duty", "pump0/set_speed"]  # what rig2 gets from HEATER and PUMP
SITES = ("before_transition", "after_transition")


def hook(*calls: dict[str, Any], from_mode: str = "*", to: str = "FAULT") -> list[dict[str, Any]]:
    return [{"from": from_mode, "to": to, "calls": list(calls)}]


class Request(threading.Thread):
    """A POST in the background."""

    def __init__(self, url: str, body: Any):
        super().__init__(daemon=True)
        self.url, self.body = url, body
        self.status, self.took = 0, 0.0
        self.reply: Any = None
        self.start()

    def run(self) -> None:
        began = time.monotonic()
        reply = requests.post(self.url, json=self.body, timeout=30)
        self.took = time.monotonic() - began
        self.status, self.reply = reply.status_code, reply.json()

    def done(self) -> Any:
        self.join(30)
        assert self.status == 200, (self.url, self.status, self.reply)
        return self.reply


class Machine:
    def __init__(self, fixture: RuntimeFixture, directory: Path, scripts: dict[str, Script]):
        self.fixture = fixture
        self.url = fixture.base_url
        self.directory = directory
        self.scripts = scripts

    def received(self, provider: str = "rig2") -> list[str]:
        whole = (self.directory / f"{provider}.jsonl").read_bytes().rpartition(b"\n")[0]
        calls = [json.loads(line).get("call") for line in whole.splitlines()]
        return [f"{sent['deviceId']}/{sent['functionName']}" for sent in calls if sent]

    def speeds(self) -> list[float]:
        """What rig2's pump was sent."""
        whole = (self.directory / "rig2.jsonl").read_bytes().rpartition(b"\n")[0]
        calls = [json.loads(line).get("call") for line in whole.splitlines()]
        return [
            sent["args"]["rpm"].get("doubleValue", 0.0)
            for sent in calls
            if sent and sent["functionName"] == "set_speed"
        ]

    def spoil(self, handle: str, function: str, answer: dict[str, Any]) -> None:
        provider, _, device = handle.partition("/")
        self.scripts[provider].content["calls"][f"{device}/{function}"] = answer
        self.scripts[provider].write()

    def hang(self) -> None:
        self.spoil("rig/pump0", "set_speed", SILENT)

    def enter(self, mode: str) -> Request:
        return Request(f"{self.url}/v0/mode", {"mode": mode})

    def mode(self) -> str:
        return str(requests.get(f"{self.url}/v0/mode", timeout=30).json()["mode"])

    def press(self) -> Request:
        return Request(f"{self.url}/v0/estop", {})

    def clear(self) -> None:
        requests.post(f"{self.url}/v0/estop/clear", timeout=30).raise_for_status()

    def log(self) -> str:
        assert self.fixture.capture is not None
        return self.fixture.capture.get_all_output()

    def until(self, what: str, condition: Callable[[], bool]) -> None:
        deadline = time.monotonic() + 15
        while not condition():
            assert time.monotonic() < deadline, f"{what} did not happen\n{self.log()[-3000:]}"
            time.sleep(0.005)

    def process(self, provider: str) -> psutil.Process:
        marker = str(self.directory / f"{provider}.jsonl")
        assert self.fixture.process_info is not None
        children = psutil.Process(self.fixture.process_info.process.pid).children(recursive=True)
        return next(child for child in children if marker in child.cmdline())


Start = Callable[..., Machine]


@pytest.fixture
def start(runtime_exe: Path, unique_port: int, tmp_path: Path) -> Iterator[Start]:
    """Starts a machine with these mode_transition_hooks, in `mode`, and without a
    declared safe state unless `safe_state` gives one."""
    provider = runtime_exe.resolve().parents[1] / "tests" / "recording" / f"scripted_provider{runtime_exe.suffix}"
    assert provider.exists(), f"build the scripted_provider target first: {provider} is missing"
    fixtures: list[RuntimeFixture] = []

    def _start(
        hooks: dict[str, Any],
        *,
        safe_state: dict[str, Any] | None = None,
        tree: str | None = None,
        restart_after_ms: int = 600_000,
        mode: str = "MANUAL",
        stop_chain: dict[str, Any] | None = None,
        automation: bool = True,
        estop: dict[str, Any] | None = None,
        timeout_s: float = TIMEOUT_S,
    ) -> Machine:
        scripts = {name: Script(tmp_path / f"{name}.json") for name in ("rig", "rig2")}
        if estop is not None:
            scripts["rig2"].read_as("estop0", estop)
        settings = config(provider, scripts["rig"].path, tmp_path / "rig.jsonl", unique_port, tmp_path / "data")
        first = settings["providers"][0]
        first["timeout_ms"] = int(timeout_s * 1000)
        first["restart_policy"]["backoff_ms"] = [restart_after_ms] * 3
        second = copy.deepcopy(first)
        second["id"] = "rig2"
        second["args"] = ["--script", scripts["rig2"].path.as_posix(), "--log", (tmp_path / "rig2.jsonl").as_posix()]
        settings["providers"].append(second)
        if automation:
            settings["automation"]["mode_transition_hooks"] = hooks
        else:
            settings["automation"] = {"enabled": False}
        settings["safety"] = {"on_startup": "leave"}
        if safe_state is not None:
            settings["safety"]["safe_state"] = safe_state
        if stop_chain is not None:
            settings["safety"]["stop_chain"] = stop_chain
        if tree is not None:
            (tmp_path / "tree.xml").write_text(tree, encoding="utf-8")
            settings["automation"]["behavior_tree"] = (tmp_path / "tree.xml").as_posix()
        fixture = RuntimeFixture(runtime_exe, provider, http_port=unique_port, config_dict=settings)
        fixtures.append(fixture)
        assert fixture.start(wait_for_ready=True, provider_id="rig2", min_device_count=3), (
            fixture.capture.get_all_output() if fixture.capture else "no output"
        )
        machine = Machine(fixture, tmp_path, scripts)
        if automation and mode != "IDLE":
            machine.enter(mode).done()
        return machine

    yield _start
    for fixture in fixtures:
        fixture.cleanup()


@pytest.mark.parametrize("site", SITES)
def test_a_stop_while_a_clients_change_to_fault_hangs(start: Start, site: str) -> None:
    machine = start({site: hook(RIG_PUMP, HEATER, PUMP)})
    machine.hang()
    change = machine.enter("FAULT")
    machine.until("the call that hangs", lambda: machine.received("rig") != [])
    stop = machine.press()
    reply = stop.done()
    assert machine.received() == BOTH
    # The provider is given up after the call it did not answer, so the healthy
    # one waits no longer than for the change alone.
    assert stop.took < TIMEOUT_S + 1.0, reply
    assert [(entry["device_handle"], entry["may_have_run"]) for entry in reply["failed_actions"]] == [
        ("rig/pump0", False)
    ], reply
    assert (reply["software_safe_state"], reply["safe_state_achieved"], reply["actions"]) == ("none", False, [])
    assert "This stop makes only the calls of the FAULT hooks" in reply["warning"], reply
    held = [entry["device_handle"] for entry in change.done()["failed_actions"] if not entry["may_have_run"]]
    assert held == ["rig2/heater0", "rig2/pump0"], "the latch let the other change's calls through"
    assert machine.received() == BOTH
    assert machine.mode() == "FAULT"
    assert machine.log().count("[ModeManager] Mode changed: MANUAL -> FAULT") == 1


@pytest.mark.parametrize("site", SITES)
def test_a_stop_while_the_trees_own_fault_hangs(start: Start, site: str) -> None:
    machine = start({site: hook(RIG_PUMP, HEATER, PUMP, from_mode="AUTO")}, tree=TREE)
    machine.enter("AUTO").done()
    machine.until("a call of the tree", lambda: machine.received("rig") != [])
    machine.spoil("rig/pump0", "set_speed", BROKEN)
    machine.until("the third failure", lambda: machine.log().count("[CallRouter] Call failed") >= 2)
    machine.hang()
    machine.until("the fault", lambda: "times in a row" in machine.log())
    time.sleep(0.3)
    reply = machine.press().done()
    assert machine.received()[-2:] == BOTH, reply
    assert machine.mode() == "FAULT"

    # Again, in FAULT, whatever the hook's `from`.
    before = len(machine.received())
    machine.press().done()
    assert machine.received()[before:] == BOTH


@pytest.mark.parametrize("site", SITES)
def test_no_output_is_left_out_whenever_the_stop_comes(start: Start, site: str) -> None:
    """Healthy providers: the change takes a few ms, and the stop comes 0 to 12 ms after it."""
    machine = start({site: hook(*[RIG_PUMP] * 8, HEATER, PUMP)})
    when = random.Random(4)
    for number in range(120):
        before = len(machine.received())
        change = machine.enter("FAULT")
        time.sleep(when.random() * 0.012)
        stop = machine.press()
        change.done()
        assert stop.done()["failed_actions"] == []
        # What is sent last is the stop's whole sequence.
        assert machine.received()[before:][-2:] == BOTH, f"round {number}"
        machine.clear()
        machine.enter("MANUAL").done()


@pytest.mark.parametrize("to", ["FAULT", "*"])
def test_a_stop_after_a_recovery_from_a_fault_that_still_hangs(start: Start, to: str) -> None:
    """The hooks are `from: AUTO`, and the stop is pressed in MANUAL."""
    machine = start({"after_transition": hook(RIG_PUMP, HEATER, PUMP, from_mode="AUTO", to=to)}, tree=IDLE_TREE)
    machine.enter("AUTO").done()
    machine.hang()
    change = machine.enter("FAULT")
    machine.until("the call that hangs", lambda: machine.received("rig") != [])
    machine.enter("MANUAL").done()
    assert machine.mode() == "MANUAL"
    machine.press().done()
    change.done()
    assert machine.received() == BOTH
    machine.press().done()
    assert machine.received() == BOTH * 2, "a second press, after the stop's own change to FAULT"


def test_a_stop_makes_the_hook_for_leaving_manual_that_it_cut_short(start: Start) -> None:
    """`from: MANUAL` without a `to`, and the mode reads FAULT when the stop comes."""
    machine = start({"after_transition": hook(RIG_PUMP, HEATER, PUMP, from_mode="MANUAL", to="*")})
    machine.hang()
    change = machine.enter("FAULT")
    machine.until("the call that hangs", lambda: machine.received("rig") != [])
    assert machine.mode() == "FAULT"
    machine.press().done()
    change.done()
    assert machine.received() == BOTH


@pytest.mark.parametrize(
    ("site", "left", "pressed_in"),
    [
        ("after_transition", "IDLE", "MANUAL"),
        ("after_transition", "IDLE", "AUTO"),
        ("before_transition", "MANUAL", "AUTO"),
    ],
)
def test_a_stop_does_not_switch_on_what_leaving_another_mode_does(
    start: Start, site: str, left: str, pressed_in: str
) -> None:
    hooks: dict[str, Any] = {"before_transition": hook(PUMP), "after_transition": []}
    hooks[site] = [*hooks[site], *hook(PUMP_ON, from_mode=left, to="*")]
    machine = start(hooks, tree=IDLE_TREE)
    if pressed_in == "AUTO":
        machine.enter("AUTO").done()
    before = len(machine.speeds())
    machine.press().done()
    assert machine.speeds()[before:] == [0.0]


def test_a_stop_does_not_switch_on_again_what_was_turned_off_in_fault(start: Start) -> None:
    """The change to FAULT came from MANUAL, and has made its calls."""
    machine = start({"after_transition": hook(PUMP_ON, from_mode="MANUAL", to="*")})
    machine.enter("FAULT").done()
    pump = {"provider_id": "rig2", "device_id": "pump0", "function_id": 1}
    off = {**pump, "args": {"rpm": {"type": "double", "double": 0.0}}}
    requests.post(f"{machine.url}/v0/call", json=off, timeout=30).raise_for_status()
    machine.press().done()
    assert machine.speeds() == [100.0, 0.0]


def test_a_stop_does_not_switch_on_again_while_later_hooks_hang(start: Start) -> None:
    """As above, but the hooks after the change to FAULT still run."""
    hooks = {
        "before_transition": hook(PUMP_ON, from_mode="MANUAL", to="*"),
        "after_transition": hook(RIG_PUMP),
    }
    machine = start(hooks)
    machine.hang()
    change = machine.enter("FAULT")
    machine.until("the call that hangs", lambda: machine.received("rig") != [])
    before = machine.speeds()
    machine.press().done()
    change.done()
    assert before == [100.0], "control: made before the change"
    assert machine.speeds() == before


def test_the_startup_log_names_two_hooks_that_contradict_each_other(start: Start) -> None:
    hooks = [*hook(PUMP, HEATER, from_mode="AUTO"), *hook(PUMP_ON, HEATER, from_mode="MANUAL")]
    line = "two -> FAULT hooks with a different 'from' call rig2/"
    machine = start({"before_transition": hooks})
    assert machine.log().count(line) == 1
    assert f"{line}pump0/set_speed (from: AUTO, then from: MANUAL)" in machine.log()
    machine.press().done()
    assert machine.speeds() == [0.0, 100.0], "the last one decides"


def test_a_stop_in_idle_does_not_make_a_call_that_a_change_to_fault_is_refused(start: Start) -> None:
    """`service` is allowed in MANUAL only, and the IDLE gate holds the hook before the change."""
    service = call("rig2/heater0", "service", {})
    hooks = {
        "before_transition": hook(PUMP_ON, from_mode="IDLE", to="*"),
        "after_transition": hook(service, HEATER, from_mode="IDLE", to="*"),
    }
    machine = start(hooks, mode="IDLE")
    reply = machine.press().done()
    assert machine.received() == ["heater0/set_duty"]
    assert [(entry["function"], entry["may_have_run"], entry["error"]) for entry in reply["failed_actions"]] == [
        ("service", False, "not called: allowed only in MANUAL, and this hook runs in FAULT")
    ], reply


@pytest.mark.skipif(sys.platform == "win32", reason="holds the latch's save with a named pipe")
@pytest.mark.parametrize(
    ("from_mode", "to", "changes"),  # the first change is before the stop
    [
        ("AUTO", "FAULT", ["AUTO", "MANUAL"]),
        ("MANUAL", "*", ["AUTO", "MANUAL"]),
        ("MANUAL", "*", ["AUTO", "MANUAL", "FAULT"]),
        ("MANUAL", "*", ["MANUAL", "IDLE"]),
    ],
)
def test_the_mode_changes_while_the_stop_saves_its_latch(
    start: Start, from_mode: str, to: str, changes: list[str]
) -> None:
    # The first hook is for AUTO, which the runtime refuses without one.
    hooks = {"before_transition": hook(RIG_PUMP), "after_transition": hook(HEATER, PUMP, from_mode=from_mode, to=to)}
    machine = start(hooks, tree=IDLE_TREE)
    machine.press().done()
    (latch,) = (machine.directory / "data" / "estop").glob("*.json")
    machine.clear()
    machine.enter("MANUAL").done()
    machine.enter(changes[0]).done()
    before = len(machine.received())
    pipe = latch.with_name(latch.name + ".tmp")
    os.mkfifo(pipe)
    stop = machine.press()
    machine.until("the latch", lambda: machine.log().count("E-stop engaged") == 2)
    for mode in changes[1:]:
        machine.enter(mode).done()
    assert machine.received()[before:] == [], "control: the latch holds the hooks"
    assert stop.is_alive(), "control: the stop still waits for its save"
    with pipe.open("rb") as reader:
        reader.read()
    stop.done()
    assert machine.received()[before:] == BOTH


@pytest.mark.skipif(sys.platform == "win32", reason="holds the latch's save with a named pipe")
def test_a_stop_whose_save_is_slow_while_the_other_change_commits(start: Start) -> None:
    machine = start({"before_transition": hook(RIG_PUMP, HEATER, PUMP)})
    machine.press().done()
    (latch,) = (machine.directory / "data" / "estop").glob("*.json")
    machine.clear()
    machine.enter("MANUAL").done()
    before = len(machine.received())

    pipe = latch.with_name(latch.name + ".tmp")
    os.mkfifo(pipe)
    rig = machine.process("rig")
    rig.suspend()
    change = machine.enter("FAULT")
    time.sleep(0.2)
    stop = machine.press()
    machine.until("the latch", lambda: machine.log().count("E-stop engaged") == 2)
    rig.resume()
    change.done()
    assert machine.mode() == "FAULT"
    assert machine.received()[before:] == [], "control: the latch holds the other change's calls"
    assert stop.is_alive(), "control: the stop still waits for its save"
    with pipe.open("rb") as reader:
        reader.read()
    stop.done()
    assert machine.received()[before:] == BOTH


@pytest.mark.parametrize("site", SITES)
def test_a_provider_that_hangs_costs_a_press_one_timeout(start: Start, site: str) -> None:
    """Whatever the number of calls to it, and with no other change under way."""
    machine = start({site: hook(RIG_PUMP, {**HEATER, "device_handle": "rig/heater0"}, RIG_PUMP, PUMP)})
    machine.hang()
    machine.spoil("rig/heater0", "set_duty", SILENT)
    stop = machine.press()
    reply = stop.done()
    assert [entry["device_handle"] for entry in reply["failed_actions"]] == ["rig/pump0", "rig/heater0", "rig/pump0"]
    assert TIMEOUT_S <= stop.took < 2 * TIMEOUT_S, reply
    assert machine.received() == ["pump0/set_speed"]


def test_an_output_turned_on_by_hand_in_fault_is_turned_off(start: Start) -> None:
    machine = start({"before_transition": hook(PUMP)})
    machine.enter("FAULT").done()
    turn_on = {"provider_id": "rig2", "device_id": "pump0", "function_id": 1}
    on = {**turn_on, "args": {"rpm": {"type": "double", "double": 100.0}}}
    requests.post(f"{machine.url}/v0/call", json=on, timeout=30).raise_for_status()
    before = len(machine.received())
    machine.press().done()
    assert machine.received()[before:] == ["pump0/set_speed"]


@pytest.mark.parametrize("site", SITES)
def test_a_stop_in_idle_makes_the_calls(start: Start, site: str) -> None:
    machine = start({site: hook(HEATER, PUMP)})
    machine.enter("IDLE").done()
    reply = machine.press().done()
    assert (machine.received(), reply["failed_actions"], machine.mode()) == (BOTH, [], "FAULT")


def test_its_calls_pass_allowed_modes_and_min_interval(start: Start) -> None:
    """As its ladder's do. `service` is allowed in MANUAL only, `pulse` once in 10 minutes."""
    calls = [call("rig2/heater0", "service", {}), call("rig2/heater0", "pulse", {"level": 0})]
    machine = start({"before_transition": hook(*calls)})
    for _ in range(2):
        assert machine.press().done()["failed_actions"] == []
    assert machine.received() == ["heater0/service", "heater0/pulse"] * 2


def test_two_presses_at_once_each_make_the_whole_sequence(start: Start) -> None:
    machine = start({"before_transition": hook(HEATER, PUMP), "after_transition": hook(PUMP)})
    presses = [machine.press(), machine.press()]
    for stop in presses:
        assert stop.done()["failed_actions"] == []
    assert machine.received() == [*BOTH, "pump0/set_speed"] * 2


def test_a_press_that_waited_makes_the_hooks_for_the_mode_by_then(start: Start) -> None:
    """The first press makes the one for leaving MANUAL. By the second, FAULT was entered from IDLE."""
    hooks = [
        *hook(RIG_PUMP, PUMP),
        *hook(PUMP_ON, from_mode="MANUAL", to="*"),
        *hook(HEATER, from_mode="IDLE", to="*"),
    ]
    machine = start({"after_transition": hooks})
    before = len(machine.speeds())
    machine.hang()
    presses = [machine.press()]
    machine.until("the call that hangs", lambda: machine.received("rig") != [])
    presses.append(machine.press())
    machine.until("the second press", lambda: machine.log().count("E-stop engaged") == 2)
    machine.enter("IDLE").done()
    assert all(press.is_alive() for press in presses), "control: a press had ended"
    for press in presses:
        press.done()
    assert machine.speeds()[before:] == [0.0, 100.0, 0.0]


@pytest.mark.parametrize("to", ["FAULT", "*"])
def test_a_clear_and_another_press_while_a_stop_waits_for_its_provider(start: Start, to: str) -> None:
    """What was asked for before a stop is not sent after the clear (#1196). A stop's
    own calls all are, also one that switches something on."""
    machine = start({"after_transition": hook(HEATER, PUMP_ON, from_mode="AUTO", to=to)})
    rig2 = machine.process("rig2")
    rig2.suspend()
    first = machine.press()
    machine.until("the latch", lambda: "E-stop engaged" in machine.log())
    clear = Request(f"{machine.url}/v0/estop/clear", {})
    time.sleep(0.1)
    second = machine.press()
    time.sleep(0.2)
    assert first.is_alive() and clear.is_alive() and second.is_alive(), "control: all three wait"
    rig2.resume()
    assert [stop.done()["failed_actions"] for stop in (first, second)] == [[], []]
    clear.join(30)
    # It releases the first stop, or comes after the second and is refused.
    assert clear.status in (200, 409), clear.reply
    assert machine.received() == BOTH * 2
    assert machine.speeds() == [100.0, 100.0]
    status = requests.get(f"{machine.url}/v0/runtime/status", timeout=30).json()
    assert (status["mode"], status["estop"]["latched"]) == ("FAULT", True)


@pytest.mark.parametrize("safe_state", [None, {"hooks": [RIG_PUMP, PUMP]}], ids=["fault-hooks-only", "safe-state"])
def test_the_tree_is_not_charged_for_calls_that_a_stop_refuses(start: Start, safe_state: dict[str, Any] | None) -> None:
    """Its calls go to the healthy provider, and the stop waits for the other."""
    tree = TREE.replace("rig/pump0", "rig2/pump0")
    machine = start({"before_transition": hook(RIG_PUMP, PUMP)}, tree=tree, safe_state=safe_state)
    machine.enter("AUTO").done()
    machine.until("a call of the tree", lambda: machine.received() != [])
    machine.hang()
    stop = machine.press()
    machine.until("refusals", lambda: machine.log().count("Call failed: Actuation latched") >= 5)
    assert stop.is_alive() and machine.mode() == "AUTO"
    stop.done()
    assert machine.speeds()[-1] == 0.0
    assert machine.mode() == "FAULT"
    assert "times in a row" not in machine.log()
    status = requests.get(f"{machine.url}/v0/automation/status", timeout=30).json()
    assert "engine_fault" not in json.dumps(status), status


def test_the_status_answers_while_a_stop_makes_its_calls(start: Start) -> None:
    machine = start({"before_transition": hook(RIG_PUMP, PUMP)})
    machine.hang()
    stop = machine.press()
    machine.until("the call that hangs", lambda: machine.received("rig") != [])
    began = time.monotonic()
    status = requests.get(f"{machine.url}/v0/runtime/status", timeout=30).json()
    assert time.monotonic() - began < TIMEOUT_S / 3
    assert stop.is_alive(), "control: the stop had ended"
    assert (status["mode"], status["estop"]["latched"]) == ("MANUAL", True)
    stop.done()


def test_an_observed_stop_enters_fault_while_a_press_makes_its_calls(start: Start) -> None:
    """The main loop takes it, so it goes on watching the providers and the stop chain."""
    chain = {"status": {"signal": "rig2/estop0/open"}, "devices": ["rig/heater0"]}
    machine = start({"before_transition": hook(RIG_PUMP, PUMP)}, stop_chain=chain)
    machine.hang()
    stop = machine.press()
    machine.until("the call that hangs", lambda: machine.received("rig") != [])
    machine.scripts["rig2"].read_as("estop0", reading("open", "bool", True))
    machine.until("FAULT", lambda: not stop.is_alive() or machine.mode() == "FAULT")
    assert stop.is_alive(), "FAULT came only with the end of the press"
    stop.done()
    assert machine.received() == ["pump0/set_speed"]


def test_leaving_fault_while_the_stop_runs(start: Start) -> None:
    """MANUAL and IDLE do not keep a call from being made, and the stop ends in FAULT."""
    machine = start({"before_transition": hook(RIG_PUMP, HEATER, PUMP)})
    machine.enter("FAULT").done()
    before = len(machine.received())
    machine.hang()
    sent = len(machine.received("rig"))
    stop = machine.press()
    machine.until("the call that hangs", lambda: len(machine.received("rig")) > sent)
    machine.enter("MANUAL").done()
    machine.enter("IDLE").done()
    assert stop.is_alive(), "control: the stop had ended"
    stop.done()
    assert machine.received()[before:] == BOTH
    assert machine.mode() == "FAULT"


def test_a_press_during_a_providers_restart_and_one_after(start: Start) -> None:
    machine = start({"before_transition": hook(RIG_PUMP, HEATER, PUMP)}, restart_after_ms=1500)
    machine.process("rig").kill()
    machine.until("the loss", lambda: "crashed" in machine.log())
    reply = machine.press().done()
    assert [(entry["device_handle"], entry["may_have_run"]) for entry in reply["failed_actions"]] == [
        ("rig/pump0", False)
    ], reply
    assert (machine.received("rig"), machine.received()) == ([], BOTH)

    machine.until("the restart", lambda: "Provider restarted successfully: rig" in machine.log())
    assert machine.press().done()["failed_actions"] == []
    assert (machine.received("rig"), machine.received()) == (["pump0/set_speed"], BOTH * 2)


def test_a_provider_that_restarts_during_a_press_gets_its_call(start: Start) -> None:
    """While the press waits for the other provider."""
    machine = start({"before_transition": hook(PUMP, RIG_PUMP)}, restart_after_ms=100)
    machine.spoil("rig2/pump0", "set_speed", SILENT)
    press = machine.press()
    machine.until("the call that hangs", lambda: machine.received() != [])
    machine.process("rig").kill()
    machine.until("the restart", lambda: "Provider rig restarted and devices rediscovered" in machine.log())
    assert press.is_alive(), "control: the press had ended"
    assert [entry["device_handle"] for entry in press.done()["failed_actions"]] == ["rig2/pump0"]
    assert machine.received("rig") == ["pump0/set_speed"]


def test_no_hook_that_matches_is_said_in_the_log(start: Start) -> None:
    machine = start({"after_transition": hook(HEATER, PUMP, from_mode="IDLE", to="*")})
    before = len(machine.received())  # from leaving IDLE at the start
    reply = machine.press().done()
    assert (machine.received()[before:], reply["failed_actions"]) == ([], [])
    line = "E-stop drove nothing: its plan drives no actuating output, and no -> FAULT hook matches MANUAL"
    machine.until("the log line", lambda: line in machine.log())


def test_the_log_does_not_say_that_the_stops_own_calls_were_not_made(start: Start) -> None:
    machine = start({"before_transition": hook(HEATER), "after_transition": hook(PUMP)})
    machine.press().done()
    machine.until("the end", lambda: "E-stop ladder=none" in machine.log())
    assert "not made" not in machine.log()
    assert "E-stop drove rig2/heater0/set_duty (-> FAULT hook)" in machine.log()


@pytest.mark.skipif(sys.platform == "win32", reason="ends the runtime with SIGTERM")
def test_a_signal_during_a_health_report_costs_a_stop_none_of_its_calls(start: Start) -> None:
    """rig2 answers its health in 2 s and the stop's first call in 2 s, each within its timeout
    of 3 s. That holds only while the call is not sent before the health is answered (#1234)."""
    machine = start({}, safe_state={"hooks": [PUMP, HEATER]}, timeout_s=3.0)
    machine.scripts["rig2"].content["waits"] = {"health": 2000, "pump0/set_speed": 2000}
    machine.scripts["rig2"].write()

    def health_asked() -> int:
        return (machine.directory / "rig2.jsonl").read_bytes().count(b'"getHealth"')

    before = health_asked()
    page = threading.Thread(target=requests.get, args=(f"{machine.url}/v0/providers/health",), daemon=True)
    page.start()
    machine.until("the question for its health", lambda: health_asked() > before)
    stop = machine.press()
    time.sleep(0.2)  # for the stop to wait behind it
    assert machine.fixture.process_info is not None
    runtime = machine.fixture.process_info.process
    runtime.send_signal(signal.SIGTERM)
    reply = stop.done()
    runtime.wait(30)
    assert machine.received() == ["pump0/set_speed", "heater0/set_duty"], machine.log()[-3000:]
    assert [entry["success"] for entry in reply["actions"]] == [True, True], reply
    assert reply["safe_state_achieved"] is True, reply
