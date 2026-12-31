"""What was asked for before a stop, or while it held, and still waits does not act after the clear (#1196).

Only what makes outputs safe still acts. See StopMark in core/control/i_actuation_latch.hpp.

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
        hook: dict[str, Any] | None = None,
        before_hook: dict[str, Any] | None = None,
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
        if before_hook:
            settings["automation"]["mode_transition_hooks"]["before_transition"].append(before_hook)
        if hook:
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


STOP_SINCE = "Refused: this call is from before a stop, or from while it held; it was not sent"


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

        # Which refusal it is depends on time: on a slow host the call's turn
        # can come before the clear, while the latch holds. Both are right, and
        # the test below, where the stop does not need rig2, has only one.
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
    # The stop calls only the other provider, so rig2 keeps its session.
    machine = start(off=OFF_AT_RIG)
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


WAITS = {"device_handle": "rig2/heater0", "function_name": "read_id", "args": {}}
DRIVES = {**OFF, "args": {"rpm": 33.0}}


@pytest.mark.parametrize("calls", [[OFF], [WAITS, OFF]], ids=["the-hook-that-waits", "the-hook-after-it"])
def test_hooks_that_make_safe_are_sent_after_a_stop(start: Start, calls: list[Any]) -> None:
    """Leaving AUTO, the first hook waits through the stop and the clear. The last turns the pump off (#775)."""
    machine = start(off=OFF_AT_RIG, hook={"from": "AUTO", "to": "MANUAL", "calls": calls})
    assert machine.post("/v0/mode", {"mode": "AUTO"}).status_code == 200
    machine.hold_still()
    leaving = machine.send("/v0/mode", {"mode": "MANUAL"})
    machine.until("MANUAL", lambda: machine.status()["mode"] == "MANUAL")
    assert machine.post("/v0/estop").status_code == 200
    assert machine.post("/v0/estop/clear").status_code == 200
    machine.rig2.resume()
    assert leaving.wait().json()["failed_actions"] == []
    assert machine.speeds() == [0.0]


def test_hooks_toward_actuation_asked_for_while_the_latch_held_send_nothing(start: Start) -> None:
    """MANUAL is asked for while the latch holds. Its first hook waits through the clear, its second would drive."""
    machine = start(off=OFF_AT_RIG, hook={"from": "FAULT", "to": "MANUAL", "calls": [WAITS, DRIVES]})
    assert machine.post("/v0/estop").status_code == 200
    machine.hold_still()
    recovery = machine.send("/v0/mode", {"mode": "MANUAL"})
    machine.until("MANUAL", lambda: machine.status()["mode"] == "MANUAL")
    assert machine.post("/v0/estop/clear").status_code == 200
    machine.rig2.resume()
    (failed,) = recovery.wait().json()["failed_actions"]
    assert failed["error"] == STOP_SINCE and failed["may_have_run"] is False
    assert machine.speeds() == []


class Crowded:
    """Every HTTP thread is busy but the one of a connection that is open already. What is sent waits for one."""

    def __init__(self, machine: Machine):
        self.machine = machine
        self.session = requests.Session()
        self.over_the_open_connection("GET", "/v0/mode")
        machine.hold_still()
        self.reads = [machine.send("/v0/call", READ) for _ in range(3)]
        time.sleep(0.2)

    def over_the_open_connection(self, method: str, path: str, body: dict[str, Any] | None = None) -> dict[str, Any]:
        reply = self.session.request(method, f"{self.machine.fixture.base_url}{path}", json=body or {}, timeout=30)
        assert reply.status_code == 200, reply.text
        answer: dict[str, Any] = reply.json()
        return answer

    def send(self, path: str, body: dict[str, Any] | None = None) -> Answer:
        waiting = self.machine.send(path, body)
        time.sleep(0.2)
        return waiting

    def let_go(self) -> None:
        self.session.close()
        self.machine.rig2.resume()
        for read in self.reads:  # answered 200, or refused if the mode is IDLE by then
            assert read.wait().status_code in (200, 409)


@pytest.mark.parametrize("asked", ["before-the-stop", "while-the-latch-held"])
def test_a_call_that_waited_for_an_http_thread_is_not_sent_after_the_clear(start: Start, asked: str) -> None:
    machine = start(off=OFF_AT_RIG, threads=4)
    crowded = Crowded(machine)
    if asked == "while-the-latch-held":
        crowded.over_the_open_connection("POST", "/v0/estop")
        late = crowded.send("/v0/call", on())
    else:
        late = crowded.send("/v0/call", on())
        crowded.over_the_open_connection("POST", "/v0/estop")
    crowded.over_the_open_connection("POST", "/v0/estop/clear")
    crowded.let_go()
    expect_refused(late.wait())
    assert machine.speeds() == []
    # A connection opened before a stop, and served since, sends a call after the clear.
    with requests.Session() as opened:
        url = machine.fixture.base_url
        assert opened.get(f"{url}/v0/mode", timeout=30).status_code == 200
        assert machine.post("/v0/estop").status_code == 200
        assert machine.post("/v0/estop/clear").status_code == 200
        assert opened.post(f"{url}/v0/call", json=on(50.0), timeout=30).status_code == 200
    assert machine.speeds() == [50.0]


@pytest.mark.parametrize("asked", ["before-the-stop", "while-the-latch-held"])
def test_a_change_toward_actuation_that_waited_for_an_http_thread_is_refused(start: Start, asked: str) -> None:
    machine = start(off=OFF_AT_RIG, threads=4, hook={"from": "FAULT", "to": "MANUAL", "calls": [DRIVES]})
    assert machine.post("/v0/mode", {"mode": "FAULT"}).status_code == 200
    crowded = Crowded(machine)
    if asked == "while-the-latch-held":
        crowded.over_the_open_connection("POST", "/v0/estop")
        late = crowded.send("/v0/mode", {"mode": "MANUAL"})
    else:
        late = crowded.send("/v0/mode", {"mode": "MANUAL"})
        crowded.over_the_open_connection("POST", "/v0/estop")
    crowded.over_the_open_connection("POST", "/v0/estop/clear")
    crowded.let_go()
    assert late.wait().status_code == 409, late.wait().text
    assert "from before a stop, or from while it held" in late.wait().json()["status"]["message"]
    assert (machine.status()["mode"], machine.speeds()) == ("FAULT", [])
    # Asked for again, it runs.
    assert machine.post("/v0/mode", {"mode": "MANUAL"}).status_code == 200
    assert machine.speeds() == [33.0]


def test_a_change_that_is_refused_sends_none_of_its_hooks(start: Start) -> None:
    """Refused before its hooks, not after them: one that only reads would be sent, and wait for its provider."""
    reads = {"device_handle": "rig/heater0", "function_name": "read_id", "args": {}}
    machine = start(off=OFF_AT_RIG, threads=4, before_hook={"from": "FAULT", "to": "MANUAL", "calls": [reads]})
    assert machine.post("/v0/mode", {"mode": "FAULT"}).status_code == 200
    crowded = Crowded(machine)
    late = crowded.send("/v0/mode", {"mode": "MANUAL"})
    crowded.over_the_open_connection("POST", "/v0/estop")
    crowded.over_the_open_connection("POST", "/v0/estop/clear")
    crowded.let_go()
    assert late.wait().status_code == 409, late.wait().text
    assert machine.status()["mode"] == "FAULT"
    rig = machine.log.with_name("rig.jsonl")
    assert '"read_id"' not in rig.read_text(encoding="utf-8")
    # Asked for again, the hook is sent.
    assert machine.post("/v0/mode", {"mode": "MANUAL"}).status_code == 200
    assert '"read_id"' in rig.read_text(encoding="utf-8")


@pytest.mark.parametrize("mode", ["AUTO", "FAULT", "IDLE"])
def test_only_a_change_that_makes_safe_is_made_late(start: Start, mode: str) -> None:
    """The operator has gone to MANUAL after the clear, when a request from before the stop gets its thread."""
    machine = start(off=OFF_AT_RIG, threads=4)
    crowded = Crowded(machine)
    late = crowded.send("/v0/mode", {"mode": mode})
    for path, body in (("/v0/estop", {}), ("/v0/estop/clear", {}), ("/v0/mode", {"mode": "MANUAL"})):
        crowded.over_the_open_connection("POST", path, body)
    crowded.let_go()
    ends = {"AUTO": (409, "MANUAL"), "FAULT": (200, "FAULT"), "IDLE": (200, "IDLE")}
    assert (late.wait().status_code, machine.status()["mode"]) == ends[mode], late.wait().text


def test_a_clear_does_not_release_a_stop_that_came_after_it_was_sent(start: Start) -> None:
    machine = start(off=OFF_AT_RIG, threads=4)
    assert machine.post("/v0/estop").status_code == 200
    crowded = Crowded(machine)
    clear = crowded.send("/v0/estop/clear")
    crowded.over_the_open_connection("POST", "/v0/estop")
    crowded.let_go()
    assert clear.wait().status_code == 409, clear.wait().text
    assert "a stop was engaged after this clear arrived" in clear.wait().json()["status"]["message"]
    assert machine.status()["estop"]["latched"] is True
    assert machine.post("/v0/estop/clear").status_code == 200


def test_a_parameter_that_waited_for_an_http_thread_is_not_set_after_the_clear(start: Start) -> None:
    """A tree in AUTO would act on it, and it would undo a value set since."""
    machine = start(off=OFF_AT_RIG, threads=4)
    crowded = Crowded(machine)
    late = crowded.send("/v0/parameters", {"name": "speed", "value": 100.0})
    crowded.over_the_open_connection("POST", "/v0/estop")
    crowded.over_the_open_connection("POST", "/v0/estop/clear")
    crowded.over_the_open_connection("POST", "/v0/parameters", {"name": "speed", "value": 7.0})
    crowded.let_go()
    assert late.wait().status_code == 409, late.wait().text
    listed = requests.get(f"{machine.fixture.base_url}/v0/parameters", timeout=30).json()["parameters"]
    assert next(held["value"] for held in listed if held["name"] == "speed") == 7.0
