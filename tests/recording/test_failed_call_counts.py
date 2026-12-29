"""When failed calls of a tree lead to FAULT (#678, #1177), in a real runtime.

`pick` drives one of two channels, chosen by an argument, which is what the
runtime cannot see: a call for channel 3 is refused, whatever channel 2 does.
"""

from __future__ import annotations

import time
from collections.abc import Callable, Iterator
from pathlib import Path
from typing import Any

import pytest
import requests

from tests.recording.machine import PROVIDER_ID, Script, _arg, _function, config
from tests.support.runtime_fixture import RuntimeFixture


def call(args: str, name: str = "CallDevice") -> str:
    """A call that does not end the tick when it fails."""
    node = f'<CallDevice name="{name}" device_handle="{PROVIDER_ID}/heater0" function_name="pick" args=\'{args}\'/>'
    return f"<ForceSuccess>{node}</ForceSuccess>"


def pick(channel: int, value: int = 1) -> str:
    return f'json:{{"channel":{channel},"value":{value}}}'


def tree(body: str, more: str = "") -> str:
    main = f'<BehaviorTree ID="Main"><Sequence>{body}</Sequence></BehaviorTree>'
    return f'<root BTCPP_format="4" main_tree_to_execute="Main">{main}{more}</root>'


# {n} goes 1, 2, 3, 0 over the ticks; {args} is channel 2 with the value {v}.
COUNT = '<RunOnce><Script code="n:=0; v:=0.0"/></RunOnce><Script code="n:=(n==3?0:n+1); {}"/>'
BUILD = (
    '<BuildArgsJson arg1_name="channel" arg1_type="int64" arg1_num="2" '
    'arg2_name="value" arg2_type="int64" arg2_num="{v}" json="{args}"/>'
)

ENDS_IN_FAULT = {
    # The tree of #1177.
    "one-of-two-nodes": tree(call(pick(2)) + call(pick(3), "Broken")),
    "new-arguments-each-time": tree(COUNT.format("v:=v+1000") + BUILD + call(pick(2)) + call("{args}", "Broken")),
    "one-of-two-subtrees": tree(
        '<SubTree ID="Write" args="{}"/><SubTree ID="Write" args="{}"/>'.format(
            pick(2).replace('"', "&quot;"), pick(3).replace('"', "&quot;")
        ),
        f'<BehaviorTree ID="Write">{call("{args}", "Broken")}</BehaviorTree>',
    ),
    "args-that-cannot-be-read": tree(call(pick(2)) + call("{nobody_wrote_it}", "Broken")),
}
STAYS_IN_AUTO = {
    # Every fourth value is out of range: the output works in between.
    "a-bad-value-now-and-then": tree(COUNT.format("v:=(n==0?999:n)") + BUILD + call("{args}")),
    # The gap the documentation names: one node that writes two outputs in turn.
    "one-node-for-two-outputs": tree(
        COUNT.format("v:=0")
        + "<Script code=\"args:=(n==0||n==2?'{}':'{}')\"/>".format(
            pick(2).replace('"', "&quot;"), pick(3).replace('"', "&quot;")
        )
        + call("{args}")
    ),
}


class Machine:
    def __init__(self, fixture: RuntimeFixture):
        self.fixture = fixture

    def mode(self) -> str:
        return str(requests.get(f"{self.fixture.base_url}/v0/mode", timeout=10).json()["mode"])

    def status(self) -> dict[str, Any]:
        reply: dict[str, Any] = requests.get(f"{self.fixture.base_url}/v0/automation/status", timeout=10).json()
        return reply

    def failures(self) -> list[str]:
        assert self.fixture.capture is not None
        return [line for line in self.fixture.capture.get_all_output().splitlines() if "Automation call" in line]

    def wait(self, what: str, holds: Callable[[], bool]) -> None:
        deadline = time.monotonic() + 30
        while not holds():
            assert time.monotonic() < deadline, f"waited 30 s for {what}: {self.mode()}, {self.failures()[-3:]}"
            time.sleep(0.02)


@pytest.fixture
def run(runtime_exe: Path, unique_port: int, tmp_path: Path) -> Iterator[Callable[[str], Machine]]:
    provider = runtime_exe.resolve().parents[1] / "tests" / "recording" / f"scripted_provider{runtime_exe.suffix}"
    assert provider.exists(), f"build the scripted_provider target first: {provider} is missing"
    script = Script(tmp_path / "script.json")
    script.content["devices"][0]["capabilities"]["functions"].append(
        _function(
            7,
            "pick",
            "ACTUATE",
            [_arg("channel", "int64", minInt64="1", maxInt64="2"), _arg("value", "int64", maxInt64="100")],
        )
    )
    script.write()
    settings = config(provider, script.path, tmp_path / "requests.jsonl", unique_port, tmp_path / "data")
    settings["automation"]["behavior_tree"] = (tmp_path / "tree.xml").as_posix()
    fixture = RuntimeFixture(runtime_exe, provider, http_port=unique_port, config_dict=settings)

    def in_auto(xml: str) -> Machine:
        (tmp_path / "tree.xml").write_text(xml, encoding="utf-8")
        assert fixture.start(wait_for_ready=True, provider_id=PROVIDER_ID, min_device_count=3), (
            fixture.capture.get_all_output() if fixture.capture else "no output"
        )
        for mode in ("MANUAL", "AUTO"):
            reply = requests.post(f"{fixture.base_url}/v0/mode", json={"mode": mode}, timeout=30)
            assert reply.status_code == 200, reply.text
        return Machine(fixture)

    try:
        yield in_auto
    finally:
        fixture.cleanup()


@pytest.mark.parametrize("name", ENDS_IN_FAULT)
def test_a_node_that_always_fails_ends_in_fault(run: Callable[[str], Machine], name: str) -> None:
    machine = run(ENDS_IN_FAULT[name])
    machine.wait("FAULT", lambda: machine.mode() == "FAULT")
    assert len(machine.failures()) == 3, machine.failures()
    status = machine.status()
    assert "heater0 pick failed 3 times in a row at one node (node " in status["last_error"], status["last_error"]
    assert "Broken" in status["last_error"]
    # The other node's calls work, so the count by device and function does not get there.
    (entry,) = status["call_failures"]
    assert (entry["function"], entry["consecutive_failures"]) == ("pick", 1)


@pytest.mark.parametrize("name", STAYS_IN_AUTO)
def test_a_node_that_works_in_between_stays_in_auto(run: Callable[[str], Machine], name: str) -> None:
    machine = run(STAYS_IN_AUTO[name])
    machine.wait("ten failed calls", lambda: len(machine.failures()) >= 10)
    assert machine.mode() == "AUTO"
