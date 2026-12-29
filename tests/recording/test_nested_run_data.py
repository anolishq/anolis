"""Run params and marker payloads nested too deeply are refused or skipped (#1182).

Copying or writing a deep JSON value recurses once for each level, so a deep
enough one ended the process. Bodies and records are sent and stored as text,
since Python's JSON writer refuses such depths itself.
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

LIMIT = 64


def arrays(levels: int) -> str:
    """An object with `levels` levels, itself included."""
    return '{"a": ' + "[" * (levels - 1) + "]" * (levels - 1) + "}"


def objects(levels: int) -> str:
    return '{"a": ' * levels + "1" + "}" * levels


class Life:
    """One life of the runtime."""

    def __init__(self, fixture: RuntimeFixture):
        self.fixture = fixture
        self.base_url = fixture.base_url

    def post(self, path: str, body: str) -> tuple[int, Any]:
        reply = requests.post(
            f"{self.base_url}{path}", data=body, headers={"Content-Type": "application/json"}, timeout=30
        )
        return reply.status_code, reply.json()

    def get(self, path: str) -> Any:
        reply = requests.get(f"{self.base_url}{path}", timeout=30)
        assert reply.status_code == 200, reply.text[:300]
        return reply.json()

    def open(self, body: str = "{}") -> str:
        status, reply = self.post("/v0/runs", body)
        assert status == 200, reply
        return str(reply["run"]["run_id"])

    def listed(self) -> dict[str, Any]:
        return {run["run_id"]: run for run in self.get("/v0/runs")["runs"]}

    def log(self) -> str:
        assert self.fixture.capture is not None
        return self.fixture.capture.get_all_output()


Start = Callable[[], Life]


@pytest.fixture
def machine(runtime_exe: Path, unique_port: int, tmp_path: Path) -> Iterator[tuple[Start, Path]]:
    """Starts the runtime, each time on the same data, and where its journal is."""
    provider = runtime_exe.resolve().parents[1] / "tests" / "recording" / f"scripted_provider{runtime_exe.suffix}"
    assert provider.exists(), f"build the scripted_provider target first: {provider} is missing"
    settings = config(
        provider, Script(tmp_path / "script.json").path, tmp_path / "requests.jsonl", unique_port, tmp_path / "data"
    )
    started: list[RuntimeFixture] = []

    def start() -> Life:
        for before in started:
            before.cleanup()
        fixture = RuntimeFixture(runtime_exe, provider, http_port=unique_port, config_dict=settings)
        started.append(fixture)
        assert fixture.start(wait_for_ready=True, provider_id=PROVIDER_ID, min_device_count=3), (
            fixture.capture.get_all_output() if fixture.capture else "no output"
        )
        return Life(fixture)

    yield start, tmp_path / "data" / "runs"
    for fixture in started:
        fixture.cleanup()


@pytest.mark.parametrize("nested", [arrays, objects])
@pytest.mark.parametrize("levels", [LIMIT + 1, 1000, 80_000, 200_000, 2_000_000])
def test_a_deeper_body_is_refused(machine: tuple[Start, Path], nested: Callable[[int], str], levels: int) -> None:
    start, runs = machine
    life = start()
    status, reply = life.post("/v0/runs", f'{{"params": {nested(levels)}}}')
    assert (status, reply["status"]["code"]) == (400, "INVALID_ARGUMENT"), reply["status"]
    assert reply["status"]["message"] == "'params' is nested deeper than 64 levels"
    assert life.listed() == {}

    run_id = life.open()
    events = f"/v0/runs/{run_id}/events"
    status, reply = life.post(events, f'{{"type": "x", "payload": {nested(levels)}}}')
    assert (status, reply["status"]["code"]) == (400, "INVALID_ARGUMENT"), reply["status"]
    assert reply["status"]["message"] == "'payload' is nested deeper than 64 levels"
    assert [event["category"] for event in life.get(events)["events"]] == ["run_opened"]

    # What else a body may hold is not kept, so its depth does not matter.
    status, _ = life.post(events, f'{{"type": {nested(levels)}}}')
    assert status == 400
    status, reply = life.post(f"/v0/runs/{run_id}/close", f'{{"close_reason": {nested(levels)}}}')
    assert (status, reply["run"]["close_reason"]) == (200, "operator_stop")


@pytest.mark.parametrize("nested", [arrays, objects])
def test_the_deepest_allowed_value_is_kept_over_a_restart(
    machine: tuple[Start, Path], nested: Callable[[int], str]
) -> None:
    start, _ = machine
    life = start()
    held = json.loads(nested(LIMIT))
    run_id = life.open(f'{{"params": {nested(LIMIT)}}}')
    status, reply = life.post(f"/v0/runs/{run_id}/events", f'{{"type": "x", "payload": {nested(LIMIT)}}}')
    assert (status, reply["event"]["payload"]) == (200, held)

    life = start()
    run = life.listed()[run_id]
    assert (run["params"], run["close_reason"]) == (held, "abandoned")
    events = life.get(f"/v0/runs/{run_id}/events")["events"]
    assert [event["payload"] for event in events if event["category"] == "annotation"] == [held]
    assert "nested deeper" not in life.log()


# 74,644 was the deepest a runtime stored; from about 131,000 reading it back
# ended every start, whatever the stack held.
@pytest.mark.parametrize("levels", [LIMIT + 1, 74_644, 200_000])
def test_a_stored_record_that_is_deeper_is_skipped(machine: tuple[Start, Path], levels: int) -> None:
    start, runs = machine
    life = start()
    closed = life.open('{"params": {"a": 1}}')
    assert life.post(f"/v0/runs/{closed}/close", "{}")[0] == 200
    left_open = life.open('{"params": {"a": 2}}')
    assert life.post(f"/v0/runs/{left_open}/events", '{"type": "before"}')[0] == 200
    life.fixture.cleanup()

    # A run left open with deep params, a closed one, and a deep marker in the
    # run that was left open.
    index, events = runs / "index.jsonl", runs / f"{left_open}.events.jsonl"
    record = next(line for line in index.read_text().splitlines() if left_open in line)
    deep = record.replace('{"a":2}', arrays(levels))
    assert deep != record
    with index.open("a") as out:
        out.write((deep.replace(left_open, "deep-open") + "\n") * 2)
        out.write(deep.replace(left_open, "deep-closed").replace('"state":"open"', '"state":"closed"') + "\n")
    marker = events.read_text().splitlines()[-1]
    sequence = json.loads(marker)["sequence"]
    deep = marker.replace('"payload":{}', f'"payload":{arrays(levels)}').replace(
        f'"sequence":{sequence}', f'"sequence":{sequence + 1}'
    )
    assert deep.count(f'"sequence":{sequence + 1}') == 1 and len(deep) > len(marker)
    with events.open("a") as out:
        out.write(deep + "\n")
    stored = index.read_bytes(), events.read_bytes()

    for _ in range(2):
        life = start()
        listed = life.listed()
        assert {run_id: run["close_reason"] for run_id, run in listed.items() if run_id in (closed, left_open)} == {
            closed: "operator_stop",
            left_open: "abandoned",
        }
        assert not {"deep-open", "deep-closed"} & set(listed)
        # The skipped marker keeps its sequence number, so no later event has it.
        seen = life.get(f"/v0/runs/{left_open}/events")["events"]
        assert [event["sequence"] for event in seen] == [*range(1, sequence + 1), sequence + 2]
        assert seen[-1]["category"] == "run_closed"
        for query in ("", "?limit=1", "?offset=2", "", ""):
            life.get(f"/v0/runs/{left_open}/events{query}")
        # One line for each run, however many records it has and reads it gets.
        log = life.log()
        for skipped in ("2 record(s) of run deep-open", "1 record(s) of run deep-closed", f"events of run {left_open}"):
            assert sum(skipped in line and "nested deeper" in line for line in log.splitlines()) == 1, skipped
        # Another run can be opened, and nothing written before is changed.
        assert life.post(f"/v0/runs/{life.open()}/close", "{}")[0] == 200
        assert index.read_bytes().startswith(stored[0]) and events.read_bytes().startswith(stored[1])
