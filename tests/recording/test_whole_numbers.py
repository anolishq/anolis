"""A whole number that a client gets wrong is refused, not changed (#1178).

Bodies are sent as text, since a JSON library would write some of these numbers
its own way. The provider logs each request before it answers, so its log is the
record of what it received.
"""

from __future__ import annotations

import json
from collections.abc import Iterator
from pathlib import Path
from typing import Any

import pytest
import requests

from tests.recording.machine import PROVIDER_ID, Script, _arg, _function, config
from tests.support.runtime_fixture import RuntimeFixture

INT64 = (-(2**63), 2**63 - 1)
UINT64 = (0, 2**64 - 1)
NOT_WHOLE = ["true", "false", "null", '"7"', "7.9", "-7.9", "[7]", '{"a": 7}']


class Machine:
    def __init__(self, base_url: str, log: Path):
        self.base_url = base_url
        self.log = log

    def post(self, path: str, body: str) -> tuple[int, Any]:
        reply = requests.post(
            f"{self.base_url}{path}", data=body, headers={"Content-Type": "application/json"}, timeout=30
        )
        return reply.status_code, reply.json()

    def calls(self) -> list[dict[str, Any]]:
        whole = self.log.read_bytes().rpartition(b"\n")[0]
        requests_made = [json.loads(line) for line in whole.splitlines()]
        return [request["call"] for request in requests_made if "call" in request]

    def call(self, function_id: str, args: str = "{}") -> tuple[int, str, list[dict[str, Any]]]:
        """The status, its message, and the calls the provider got from it."""
        before = len(self.calls())
        status, reply = self.post(
            "/v0/call",
            f'{{"provider_id": "{PROVIDER_ID}", "device_id": "heater0", "function_id": {function_id}, "args": {args}}}',
        )
        return status, reply["status"]["message"], self.calls()[before:]

    def parameter(self, name: str) -> Any:
        listed = requests.get(f"{self.base_url}/v0/parameters", timeout=30).json()["parameters"]
        return next(held["value"] for held in listed if held["name"] == name)


@pytest.fixture
def machine(runtime_exe: Path, unique_port: int, tmp_path: Path) -> Iterator[Machine]:
    provider = runtime_exe.resolve().parents[1] / "tests" / "recording" / f"scripted_provider{runtime_exe.suffix}"
    assert provider.exists(), f"build the scripted_provider target first: {provider} is missing"
    script, log = Script(tmp_path / "script.json"), tmp_path / "requests.jsonl"
    limits = {"int64": {"minInt64": "0", "maxInt64": "10"}, "uint64": {"minUint64": "0", "maxUint64": "10"}}
    script.content["devices"][0]["capabilities"]["functions"] += [
        _function(7, "seven", "ACTUATE", []),
        _function(8, "free", "ACTUATE", [_arg(kind, kind, required=False) for kind in limits]),
        _function(9, "bounded", "ACTUATE", [_arg(kind, kind, required=False, **held) for kind, held in limits.items()]),
        _function(2**32 - 1, "last", "ACTUATE", []),
    ]
    script.write()
    settings = config(provider, script.path, log, unique_port, tmp_path / "data")
    settings["automation"]["parameters"].append(
        {"name": "bounded", "type": "int64", "default": 3, "min": -10, "max": 10}
    )
    fixture = RuntimeFixture(runtime_exe, provider, http_port=unique_port, config_dict=settings)
    try:
        assert fixture.start(wait_for_ready=True, provider_id=PROVIDER_ID, min_device_count=3), (
            fixture.capture.get_all_output() if fixture.capture else "no output"
        )
        held = Machine(fixture.base_url, log)
        assert held.post("/v0/mode", '{"mode": "MANUAL"}')[0] == 200
        yield held
    finally:
        fixture.cleanup()


def test_a_function_id_that_is_none_is_refused(machine: Machine) -> None:
    ran = []
    duty = '{"duty": {"type": "uint64", "uint64": 5}}'  # what function 1, set_duty, needs to run
    out_of_range = ["0", "-0.0", "-1", "4294967296", "4294967303", "4294967303.0", "-4294967289"]
    for sent in [*NOT_WHOLE, *out_of_range, str(2**64 - 1), str(2**64), "1e19", "-0.5"]:
        for args in ("{}", duty):
            status, message, received = machine.call(sent, args)
            named = message.startswith("'function_id' must be a whole number from 1 to 4294967295, got ")
            if (status, received, named) != (400, [], True):
                ran.append((sent, status, message, received))
    assert not ran

    for sent, wanted in (("7", 7), ("7.0", 7), ("0.7e1", 7), ("4294967295", 2**32 - 1), ("4294967295.0", 2**32 - 1)):
        status, message, received = machine.call(sent)
        assert (status, [call["functionId"] for call in received]) == (200, [wanted]), (sent, message)
    assert machine.call("1", duty)[0] == 200


def test_an_integer_argument_is_refused_or_passed_on_as_sent(machine: Machine) -> None:
    changed = []
    beyond: dict[str, list[Any]] = {
        "int64": [2**63, 2**64 - 1, 2**64, -(2**63) - 1, "1e19", "-1e19", "9223372036854775807.0"],
        "uint64": [-1, 2**64, -(2**64) + 5, "2e19", "-0.9", "-1.0", "18446744073709551615.0"],
    }
    for kind, (low, high) in (("int64", INT64), ("uint64", UINT64)):
        for function_id in ("8", "9"):  # with and without declared limits
            for sent in [*NOT_WHOLE, "10.9", "-0.9", *map(str, beyond[kind])]:
                status, message, received = machine.call(
                    function_id, f'{{"{kind}": {{"type": "{kind}", "{kind}": {sent}}}}}'
                )
                wanted = f"Invalid value for arg '{kind}': '{kind}' must be a whole number from {low} to {high}, got "
                if (status, received, message.startswith(wanted)) != (400, [], True):
                    changed.append((kind, function_id, sent, status, message, received))
    assert not changed

    whole: dict[str, list[tuple[str, Any]]] = {
        "int64": [(str(INT64[0]), INT64[0]), (str(INT64[1]), INT64[1]), ("-7.0", -7), ("9223372036854774784.0", None)],
        "uint64": [("0", 0), (str(UINT64[1]), UINT64[1]), ("-0.0", 0), ("1e19", 10**19)],
    }
    for kind, rows in whole.items():
        for sent, held in [*rows, ("7.0", 7), ("1e3", 1000)]:
            status, message, received = machine.call("8", f'{{"{kind}": {{"type": "{kind}", "{kind}": {sent}}}}}')
            exact = str(int(float(sent)) if held is None else held)
            assert status == 200, (kind, sent, message)
            assert [call["args"][kind][f"{kind}Value"] for call in received] == [exact], (kind, sent)


def test_an_int64_parameter_is_refused_or_set_as_sent(machine: Machine) -> None:
    changed = []
    for name in ("batch", "bounded"):
        for sent in [*NOT_WHOLE, *map(str, (2**63, 2**64 - 1, 2**64 + 5, -(2**63) - 1)), "1e19", "-0.9"]:
            status, reply = machine.post("/v0/parameters", f'{{"name": "{name}", "value": {sent}}}')
            message = reply["status"]["message"]
            wanted = f"Invalid value: 'value' must be a whole number from {INT64[0]} to {INT64[1]}, got "
            if (status, message.startswith(wanted), machine.parameter(name)) != (400, True, 3):
                changed.append((name, sent, status, message, machine.parameter(name)))
    assert not changed

    for sent, held in ((str(INT64[0]), INT64[0]), (str(INT64[1]), INT64[1]), ("7.0", 7), ("0", 0)):
        status, reply = machine.post("/v0/parameters", f'{{"name": "batch", "value": {sent}}}')
        assert (status, machine.parameter("batch")) == (200, held), (sent, reply)


def test_a_huge_value_is_named_by_its_type_and_the_runtime_stays_up(machine: Machine) -> None:
    for sent, named in (("[" * 200_000 + "]" * 200_000, "an array"), ('"' + "7" * 200_000 + '"', "a string")):
        status, message, received = machine.call(sent)
        assert (status, message.endswith(f", got {named}"), received) == (400, True, []), message[:200]
    assert machine.call("7")[0] == 200
