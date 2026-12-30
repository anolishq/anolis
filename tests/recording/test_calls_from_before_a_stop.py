"""A call that waited while a stop came is not sent after the clear (#1196).

The provider `rig2` is held still, so calls to it wait. Then a stop comes and is
cleared, and rig2 goes on. The provider logs each request before it answers, so
its log is the record of what it received and in which order.
"""

from __future__ import annotations

import copy
import json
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

OFF = {"device_handle": "rig2/pump0", "function_name": "set_speed", "args": {"rpm": 0.0}}
OFF_AT_RIG = {**OFF, "device_handle": "rig/pump0"}
READ = {"provider_id": "rig2", "device_id": "heater0", "function_id": 3, "args": {}}

# Reads `speed`, waits for rig2 in a call that only reads, and then writes the speed.
WAITS_THEN_WRITES = """<root BTCPP_format="4" main_tree_to_execute="Main"><BehaviorTree ID="Main"><Sequence>
<GetParameter param="speed" value="{rpm}"/>
<CallDevice device_handle="rig2/heater0" function_name="read_id"/>
<BuildArgsJson arg1_name="rpm" arg1_num="{rpm}" json="{args}"/>
<CallDevice device_handle="rig2/pump0" function_name="set_speed" args="{args}"/>
</Sequence></BehaviorTree></root>"""


def on(rpm: float = 100.0) -> dict[str, Any]:
    return {
        "provider_id": "rig2",
        "device_id": "pump0",
        "function_id": 1,
        "args": {"rpm": {"type": "double", "double": rpm}},
    }


class Answer:
    """A request sent on a thread of its own."""

    def __init__(self, url: str, body: dict[str, Any]):
        self.reply: requests.Response | None = None
        self._thread = threading.Thread(target=self._send, args=(url, body))
        self._thread.start()

    def _send(self, url: str, body: dict[str, Any]) -> None:
        self.reply = requests.post(url, json=body, timeout=60)

    def wait(self) -> requests.Response:
        self._thread.join(timeout=60)
        assert self.reply is not None, "no answer"
        return self.reply


class Machine:
    def __init__(self, fixture: RuntimeFixture, script: Script, log: Path):
        self.fixture = fixture
        self.script = script
        self.log = log
        pid = fixture.get_pid()
        assert pid is not None
        (self.rig2,) = (p for p in psutil.Process(pid).children(recursive=True) if str(log) in p.cmdline())

    def send(self, path: str, body: dict[str, Any] | None = None) -> Answer:
        return Answer(f"{self.fixture.base_url}{path}", body or {})

    def post(self, path: str, body: dict[str, Any] | None = None) -> requests.Response:
        return self.send(path, body).wait()

    def status(self) -> dict[str, Any]:
        reply: dict[str, Any] = requests.get(f"{self.fixture.base_url}/v0/runtime/status", timeout=30).json()
        return reply

    def until(self, what: str, holds: Callable[[], bool]) -> None:
        deadline = time.monotonic() + 20
        while not holds():
            assert time.monotonic() < deadline, f"waited 20 s for {what}"
            time.sleep(0.01)

    def speeds(self) -> list[float]:
        """The speeds rig2 was told, in order."""
        calls = [json.loads(line).get("call") for line in self.log.read_bytes().rpartition(b"\n")[0].splitlines()]
        return [c["args"]["rpm"].get("doubleValue", 0.0) for c in calls if c and c["functionName"] == "set_speed"]

    def hold_still(self) -> None:
        """From here on every request to rig2 waits, behind the one it is in the middle of."""
        self.rig2.suspend()
        time.sleep(0.15)  # a poll is due every 100 ms, and now has the provider's turn

    def queue(self, call: dict[str, Any]) -> tuple[list[Answer], Answer]:
        """Twenty calls that only read, and behind them `call`."""
        reads = [self.send("/v0/call", READ) for _ in range(20)]
        time.sleep(0.1)
        last = self.send("/v0/call", call)
        time.sleep(0.1)
        return reads, last


Start = Callable[..., Machine]


@pytest.fixture
def start(runtime_exe: Path, unique_port: int, tmp_path: Path) -> Iterator[Start]:
    provider = runtime_exe.resolve().parents[1] / "tests" / "recording" / f"scripted_provider{runtime_exe.suffix}"
    assert provider.exists(), f"build the scripted_provider target first: {provider} is missing"
    started: list[tuple[RuntimeFixture, psutil.Process]] = []

    def machine(
        *,
        safe_state: bool = True,
        tree: str = "",
        off: dict[str, Any] = OFF,
        leaving_auto: list[Any] | None = None,
        threads: int = 40,
    ) -> Machine:
        rig, log = Script(tmp_path / "rig.json"), tmp_path / "rig2.jsonl"
        settings = config(provider, rig.path, tmp_path / "rig.jsonl", unique_port, tmp_path / "data")
        settings["http"]["thread_pool_size"] = threads
        first = settings["providers"][0]
        second = copy.deepcopy(first)
        second["id"] = "rig2"
        second["args"] = ["--script", str(Script(tmp_path / "rig2.json").path), "--log", str(log)]
        settings["providers"].append(second)
        # A fault in AUTO turns the pump off by a hook, which is all a stop has
        # when no safe state is declared.
        settings["automation"]["mode_transition_hooks"] = {"before_transition": [{"to": "FAULT", "calls": [off]}]}
        if leaving_auto:
            hook = {"from": "AUTO", "to": "MANUAL", "calls": leaving_auto}
            settings["automation"]["mode_transition_hooks"]["after_transition"] = [hook]
        settings["safety"] = {
            "on_startup": "leave",
            "stop_chain": {"status": {"signal": "rig/estop0/open"}, "devices": ["rig/heater0"]},
        }
        if safe_state:
            settings["safety"]["safe_state"] = {"setpoints": [off]}
        if tree:
            (tmp_path / "tree.xml").write_text(tree, encoding="utf-8")
            settings["automation"]["behavior_tree"] = str(tmp_path / "tree.xml")
        fixture = RuntimeFixture(runtime_exe, provider, http_port=unique_port, config_dict=settings)
        up = fixture.start(wait_for_ready=True, provider_id="rig2", min_device_count=6)
        made = Machine(fixture, rig, log) if up else None
        if made is None:
            fixture.cleanup()
            raise AssertionError(fixture.capture.get_all_output() if fixture.capture else "no output")
        started.append((fixture, made.rig2))
        made.until("a clear stop chain", lambda: made.status()["stop_chain"]["state"] == "clear")
        assert made.post("/v0/mode", {"mode": "MANUAL"}).status_code == 200
        return made

    yield machine
    for fixture, rig2 in started:
        if rig2.is_running():
            rig2.resume()
        fixture.cleanup()


STOP_SINCE = "Refused: a stop came after this call was made; it was not sent"


def expect_refused(late: requests.Response, *messages: str) -> None:
    reply = late.json()
    assert late.status_code == 409, reply
    assert reply["status"]["message"] in (STOP_SINCE, *messages)
    assert reply["may_have_run"] is False


@pytest.mark.parametrize("safe_state", [True, False], ids=["safe-state", "fault-hooks-only"])
def test_a_waiting_call_is_not_sent_after_a_stop_cleared_as_it_ends(start: Start, safe_state: bool) -> None:
    """The stop's own call to rig2 goes ahead of all that wait, and the clear takes effect behind it."""
    machine = start(safe_state=safe_state)
    for _ in range(3):
        before = len(machine.speeds())
        machine.hold_still()
        reads, late = machine.queue(on())
        stop = machine.send("/v0/estop")
        time.sleep(0.1)
        clear = machine.send("/v0/estop/clear")
        time.sleep(0.1)
        machine.rig2.resume()
        assert stop.wait().status_code == 200 and clear.wait().status_code == 200, clear.wait().text

        # On a slow host the call's turn can come before the clear.
        expect_refused(late.wait(), "Actuation latched by e-stop (POST /v0/estop/clear to release)")
        assert [read.wait().status_code for read in reads] == [200] * 20, "a call that only reads is not affected"
        told = machine.speeds()[before:]
        assert told and set(told) == {0.0}, f"rig2 was told {told}"

        # One made after the clear is sent.
        assert machine.post("/v0/call", on(50.0)).status_code == 200
        assert machine.speeds()[-1] == 50.0
        assert machine.post("/v0/mode", {"mode": "MANUAL"}).status_code == 200


@pytest.mark.parametrize("stops", [1, 2])
@pytest.mark.parametrize("safe_state", [True, False], ids=["safe-state", "fault-hooks-only"])
def test_a_waiting_call_is_not_sent_after_a_stop_and_a_later_clear(start: Start, safe_state: bool, stops: int) -> None:
    """The stop calls only the other provider, so all of it is over while the call waits."""
    machine = start(safe_state=safe_state, off=OFF_AT_RIG)
    machine.hold_still()
    reads, late = machine.queue(on())
    for _ in range(stops):
        assert machine.post("/v0/estop").status_code == 200
    assert machine.post("/v0/estop/clear").status_code == 200
    machine.rig2.resume()

    expect_refused(late.wait())
    assert [read.wait().status_code for read in reads] == [200] * 20
    assert machine.speeds() == []


def test_a_waiting_call_is_not_sent_after_an_observed_stop(start: Start) -> None:
    machine = start()
    machine.hold_still()
    reads, late = machine.queue(on())
    machine.script.read_as("estop0", reading("open", "bool", True))
    machine.until("the latch", lambda: machine.status()["estop"]["latched"])
    machine.script.read_as("estop0", reading("open", "bool", False))
    machine.until("a clear stop chain", lambda: machine.status()["stop_chain"]["state"] == "clear")
    assert machine.post("/v0/estop/clear").status_code == 200
    machine.rig2.resume()

    expect_refused(late.wait())
    assert [read.wait().status_code for read in reads] == [200] * 20
    assert 100.0 not in machine.speeds()


def test_a_tick_from_before_a_stop_sends_nothing_after_it(start: Start) -> None:
    """The tick waits in its first call through the stop, the clear and a new run of AUTO."""
    # The stop calls only the other provider, so it does not wait for rig2.
    machine = start(tree=WAITS_THEN_WRITES, off=OFF_AT_RIG)
    assert machine.post("/v0/parameters", {"name": "speed", "value": 100.0}).status_code == 200
    assert machine.post("/v0/mode", {"mode": "AUTO"}).status_code == 200
    machine.until("the first write", lambda: 100.0 in machine.speeds())
    machine.hold_still()
    before = len(machine.speeds())
    assert machine.post("/v0/estop").status_code == 200
    assert machine.post("/v0/estop/clear").status_code == 200
    assert machine.post("/v0/parameters", {"name": "speed", "value": 7.0}).status_code == 200
    for mode in ("MANUAL", "AUTO"):
        assert machine.post("/v0/mode", {"mode": mode}).status_code == 200
    machine.rig2.resume()
    machine.until("a write of the new run", lambda: 7.0 in machine.speeds())
    assert 100.0 not in machine.speeds()[before:]


def test_hooks_from_before_a_stop_send_nothing_after_it(start: Start) -> None:
    """The first hook of AUTO to MANUAL waits through the stop and the clear. The second would drive the pump."""
    waits = {"device_handle": "rig2/heater0", "function_name": "read_id", "args": {}}
    drives = {**OFF, "args": {"rpm": 33.0}}
    machine = start(off=OFF_AT_RIG, leaving_auto=[waits, drives])
    assert machine.post("/v0/mode", {"mode": "AUTO"}).status_code == 200
    machine.hold_still()
    leaving = machine.send("/v0/mode", {"mode": "MANUAL"})
    machine.until("MANUAL", lambda: machine.status()["mode"] == "MANUAL")
    assert machine.post("/v0/estop").status_code == 200
    assert machine.post("/v0/estop/clear").status_code == 200
    machine.rig2.resume()
    assert leaving.wait().status_code == 200
    assert machine.speeds() == []
    assert machine.fixture.capture is not None
    assert STOP_SINCE in machine.fixture.capture.get_all_output()


def test_a_call_that_waited_for_an_http_thread_is_not_sent_after_a_stop(start: Start) -> None:
    """The stop and the clear come over a connection that has a thread. The call has none until both are done."""
    machine = start(off=OFF_AT_RIG, threads=4)
    machine.hold_still()
    base = machine.fixture.base_url
    with requests.Session() as open_connection:
        assert open_connection.get(f"{base}/v0/mode", timeout=30).status_code == 200
        reads = [machine.send("/v0/call", READ) for _ in range(3)]
        time.sleep(0.2)
        late = machine.send("/v0/call", on())
        time.sleep(0.2)
        for path in ("/v0/estop", "/v0/estop/clear"):
            assert open_connection.post(f"{base}{path}", json={}, timeout=30).status_code == 200
        machine.rig2.resume()
        expect_refused(late.wait())
    assert [read.wait().status_code for read in reads] == [200] * 3
    assert machine.speeds() == []
    # A connection opened before a stop, and served since, sends a call after the clear.
    with requests.Session() as open_connection:
        assert open_connection.get(f"{base}/v0/mode", timeout=30).status_code == 200
        assert machine.post("/v0/estop").status_code == 200
        assert machine.post("/v0/estop/clear").status_code == 200
        assert open_connection.post(f"{base}/v0/call", json=on(50.0), timeout=30).status_code == 200
    assert machine.speeds() == [50.0]
