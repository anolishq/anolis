"""What a failed POST /v0/call says of whether the call may have run (#1170).

The provider logs each request before it answers, so its log is the record of
which calls it received.
"""

from __future__ import annotations

import json
from collections.abc import Iterator
from pathlib import Path
from typing import Any

import pytest
import requests

from tests.recording.machine import PROVIDER_ID, Script, config
from tests.support.runtime_fixture import RuntimeFixture

# read_id: nothing but these tests calls it.
CALL = {"provider_id": PROVIDER_ID, "device_id": "heater0", "function_id": 3, "args": {}}


class Machine:
    def __init__(self, base_url: str, script: Script, log: Path):
        self.base_url = base_url
        self.script = script
        self.log = log

    def received(self) -> int:
        whole = self.log.read_bytes().rpartition(b"\n")[0]
        calls = [json.loads(line).get("call", {}) for line in whole.splitlines()]
        return sum(call.get("functionName") == "read_id" for call in calls)

    def call(self, **changes: Any) -> tuple[int, dict[str, Any], int]:
        """The status, the reply, and how many calls the provider got from it."""
        before = self.received()
        reply = requests.post(f"{self.base_url}/v0/call", json={**CALL, **changes}, timeout=30)
        return reply.status_code, reply.json(), self.received() - before

    def leave_idle(self) -> None:
        requests.post(f"{self.base_url}/v0/mode", json={"mode": "MANUAL"}, timeout=30).raise_for_status()

    def answer_with(self, entry: dict[str, Any]) -> None:
        self.script.content["calls"]["heater0/read_id"] = entry
        self.script.write()


@pytest.fixture
def machine(runtime_exe: Path, unique_port: int, tmp_path: Path) -> Iterator[Machine]:
    provider = runtime_exe.resolve().parents[1] / "tests" / "recording" / f"scripted_provider{runtime_exe.suffix}"
    assert provider.exists(), f"build the scripted_provider target first: {provider} is missing"
    script, log = Script(tmp_path / "script.json"), tmp_path / "requests.jsonl"
    settings = config(provider, script.path, log, unique_port, tmp_path / "data")
    settings["providers"][0]["timeout_ms"] = 2000
    # A provider that is lost stays away for the rest of the test.
    settings["providers"][0]["restart_policy"]["backoff_ms"] = [600_000] * 3
    fixture = RuntimeFixture(runtime_exe, provider, http_port=unique_port, config_dict=settings)
    try:
        assert fixture.start(wait_for_ready=True, provider_id=PROVIDER_ID, min_device_count=3), (
            fixture.capture.get_all_output() if fixture.capture else "no output"
        )
        yield Machine(fixture.base_url, script, log)
    finally:
        fixture.cleanup()


def test_a_refused_call_says_it_did_not_run(machine: Machine) -> None:
    status, reply, received = machine.call()  # the runtime starts in IDLE
    assert (status, received, reply.get("may_have_run")) == (409, 0, False), reply

    machine.leave_idle()
    for wanted, changes in (
        (400, {"args": {"extra": {"type": "bool", "bool": True}}}),
        (400, {"args": 1}),
        (404, {"function_id": 99}),
        (404, {"device_id": "absent"}),
        (404, {"provider_id": "absent"}),
    ):
        status, reply, received = machine.call(**changes)
        assert (status, received, reply.get("may_have_run")) == (wanted, 0, False), (changes, reply)

    # The log does show a call that is sent.
    status, reply, received = machine.call()
    assert (status, received) == (200, 1), reply
    assert "may_have_run" not in reply


@pytest.mark.parametrize(
    ("entry", "wanted"),
    [
        pytest.param({"status": {"code": "CODE_INTERNAL", "message": "it broke"}}, 500, id="failed"),
        pytest.param({"status": {"code": "CODE_INVALID_ARGUMENT", "message": "no"}}, 400, id="refused-by-provider"),
        pytest.param({"operationId": "op-1"}, 500, id="still-running"),
        pytest.param({"fault": "silent"}, 504, id="timeout"),
        pytest.param({"fault": "unparsable"}, 500, id="unparsable"),
        pytest.param({"fault": "oversized"}, 503, id="oversized"),
        pytest.param({"fault": "exit"}, 503, id="exit"),
    ],
)
def test_a_call_the_provider_received_says_it_may_have_run(
    machine: Machine, entry: dict[str, Any], wanted: int
) -> None:
    machine.leave_idle()
    machine.answer_with(entry)
    status, reply, received = machine.call()
    assert (status, received, reply.get("may_have_run")) == (wanted, 1, True), reply


def test_a_provider_that_is_not_available_did_not_run_the_call(machine: Machine) -> None:
    machine.leave_idle()
    machine.answer_with({"fault": "exit"})
    status, reply, received = machine.call()
    assert (status, received) == (503, 1), reply

    # The same status, and now nothing is sent.
    status, reply, received = machine.call()
    assert (status, received, reply.get("may_have_run")) == (503, 0, False), reply
    assert reply["status"]["message"] == f"Provider not available: {PROVIDER_ID}"
