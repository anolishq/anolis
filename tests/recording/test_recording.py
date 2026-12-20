"""Holds still what the runtime says over HTTP and sends to a provider.

A scripted machine goes through one fixed run. Every reply is recorded, with what
the provider was asked for and the events a client saw, and compared with the
files in golden/. Work that is meant to change nothing (docs/rfcs/kernel.md)
leaves them as they are; work that changes behaviour changes them in the same PR.

    uv run pytest tests/recording --runtime build/<preset>/core/anolis-runtime
    uv run pytest tests/recording --runtime ... --record    # write golden/ again

What a run cannot repeat is replaced by a placeholder (times, ids, paths), and
what only differs in how often it happens is recorded once: a poll, or a call the
behaviour tree makes on every tick.
"""

from __future__ import annotations

import difflib
import json
import re
import threading
import time
from collections.abc import Callable
from pathlib import Path
from typing import Any

import pytest
import requests

from tests.recording.machine import PROVIDER_ID, Script, config, reading
from tests.support.runtime_fixture import RuntimeFixture

GOLDEN = Path(__file__).resolve().parent / "golden"

# Values that differ between two runs of the same runtime.
TIME_KEYS = re.compile(r"(_ms|_at|_s|timestamp|uptime.*|last_seen.*|since.*|age.*)$")
TIME_KEYS_KEPT = {"interval_ms", "min_interval_ms", "stale_after_ms", "timeout_ms", "keepalive_s"}
ID_KEYS = {"run_id", "event_id", "instance_id", "pid"}
BUILD_KEYS = {"version", "runtime_version", "clientVersion", "git_sha", "build_id"}


def steady(node: Any, key: str = "") -> Any:
    if isinstance(node, dict):
        return {name: steady(held, name) for name, held in sorted(node.items())}
    if isinstance(node, list):
        return [steady(held, key) for held in node]
    if node is None or isinstance(node, bool):
        return node
    if key in ID_KEYS:
        return "<id>"
    if key in BUILD_KEYS:
        return "<build>"
    if isinstance(node, (int, float)) and TIME_KEYS.search(key) and key not in TIME_KEYS_KEPT:
        return "<time>"
    if isinstance(node, str):
        node = re.sub(r"/[^\s\"']*/(tests/recording|anolis-recording[^/\s\"']*)/", r"<path>/", node)
        node = re.sub(r"\d{4}-\d\d-\d\dT[\d:.]+Z?", "<time>", node)
        node = re.sub(r"retry in \d+ ms", "retry in <time> ms", node)
        node = re.sub(r"\b\d+ ms (ago|old)", r"<time> ms \1", node)
    return node


class Recorder:
    """One phase is one golden file: the replies, the provider's side, the events."""

    def __init__(self, base_url: str, provider_log: Path):
        self.base_url = base_url
        self.provider_log = provider_log
        self.log_at = 0
        self.replies: list[dict[str, Any]] = []
        self.events: list[tuple[str, Any]] = []
        self.phases: dict[str, dict[str, Any]] = {}
        self._stream = requests.get(f"{base_url}/v0/events", stream=True, timeout=(5, None))
        self._listener = threading.Thread(target=self._listen, daemon=True)
        self._listener.start()

    def _listen(self) -> None:
        kind = ""
        try:
            for line in self._stream.iter_lines(chunk_size=1, decode_unicode=True):
                if line.startswith("event:"):
                    kind = line[6:].strip()
                elif line.startswith("data:") and kind:
                    self.events.append((kind, json.loads(line[5:])))
        except (requests.RequestException, AttributeError, ValueError):
            pass  # the runtime stopped in the middle of a line

    def finish(self) -> None:
        """After the runtime has stopped, which ends the stream. Closing it here
        first would wait for the listener's read, up to a 15 s keep-alive."""
        self._listener.join(timeout=5)
        self._stream.close()

    def ask(self, method: str, path: str, body: Any = None, *, record: bool = True) -> Any:
        reply = requests.request(method, f"{self.base_url}{path}", json=body, timeout=10)
        payload = reply.json()
        if record:
            entry = {"request": f"{method} {path}", "status": reply.status_code, "reply": steady(payload)}
            if body is not None:
                entry["body"] = body
            self.replies.append(entry)
        return payload

    def get(self, path: str) -> Any:
        return self.ask("GET", path)

    def call(self, device: str, function_id: int, **args: dict[str, Any]) -> Any:
        return self.ask(
            "POST",
            "/v0/call",
            {"provider_id": PROVIDER_ID, "device_id": device, "function_id": function_id, "args": args},
        )

    def mode(self, target: str) -> None:
        self.ask("POST", "/v0/mode", {"mode": target})

    def until(self, what: str, path: str, holds: Callable[[Any], bool]) -> None:
        deadline = time.monotonic() + 10
        while not holds(self.ask("GET", path, record=False)):
            assert time.monotonic() < deadline, f"waited 10 s for {what}"
            time.sleep(0.02)

    def requests_since(self) -> list[dict[str, Any]]:
        text = self.provider_log.read_text(encoding="utf-8")
        lines = text[self.log_at :]
        lines = lines[: lines.rfind("\n") + 1]
        self.log_at += len(lines)
        return [steady(json.loads(line)) for line in lines.splitlines()]

    def end(self, name: str) -> None:
        """Close the phase: what the provider was asked, and what clients saw."""
        time.sleep(0.25)  # two polls: the calls and events of the last step arrive
        calls: dict[str, list[Any]] = {}
        other: list[Any] = []
        for request in self.requests_since():
            if "call" in request:
                made = calls.setdefault(request["call"]["deviceId"], [])
                if not made or made[-1] != request["call"]:
                    made.append(request["call"])
            elif request not in other:
                other.append(request)
        seen: dict[str, list[Any]] = {}
        events, self.events = self.events, []
        for kind, data in events:
            kept = seen.setdefault(kind, [])
            data = steady(data)
            if not kept or kept[-1] != data:
                kept.append(data)
        other.sort(key=lambda request: json.dumps(request, sort_keys=True))
        self.phases[name] = {
            "replies": self.replies,
            "provider_calls": calls,
            "provider_requests": other,
            "events": seen,
        }
        self.replies = []


def typed(kind: str, held: Any) -> dict[str, Any]:
    return {"type": kind, kind: held}


def drive(record: Recorder, script: Script) -> None:
    def heater(wanted: str) -> Callable[[Any], bool]:
        return lambda state: state.get("quality") == wanted

    def latched(wanted: bool) -> Callable[[Any], bool]:
        return lambda status: status["estop"]["latched"] is wanted

    def chain(wanted: str) -> Callable[[Any], bool]:
        return lambda status: status["stop_chain"]["state"] == wanted

    # What a client can learn before anything is done. Automation starts in IDLE.
    for path in (
        "/v0/runtime/status",
        "/v0/providers/health",
        "/v0/devices",
        f"/v0/devices/{PROVIDER_ID}/heater0/capabilities",
        f"/v0/devices/{PROVIDER_ID}/pump0/capabilities",
        f"/v0/devices/{PROVIDER_ID}/absent/capabilities",
        "/v0/state",
        f"/v0/state/{PROVIDER_ID}/heater0",
        f"/v0/state/{PROVIDER_ID}/absent",
        "/v0/mode",
        "/v0/parameters",
        "/v0/automation/status",
        "/v0/automation/tree",
        "/v0/telemetry/status",
        "/v0/runs",
    ):
        record.get(path)
    record.call("heater0", 3)  # a READ function, refused in IDLE like the rest
    record.call("absent", 1)  # IDLE is what it hears of, not the missing device
    record.end("01-start")

    record.mode("MANUAL")
    record.call("heater0", 1, duty=typed("uint64", 40))
    record.call("heater0", 1, duty=typed("int64", 41))  # widened to the declared type
    record.call("heater0", 2, gain=typed("double", 1.5), mode=typed("string", "fast"))
    record.call(
        "heater0",
        2,
        gain=typed("int64", 1),
        mode=typed("string", "slow"),
        offset=typed("int64", -4),
        hold=typed("bool", True),
    )
    record.call("heater0", 3)
    record.call("heater0", 4)
    record.call("heater0", 5, level=typed("int64", 1))  # too soon after the safe state at startup
    record.call("heater0", 6)  # the provider refuses it
    record.end("02-calls")

    record.call("heater0", 1)
    record.call("heater0", 1, duty=typed("uint64", 101))
    record.call("heater0", 1, duty=typed("int64", -1))
    record.call("heater0", 1, duty=typed("string", "40"))
    record.call("heater0", 1, duty=typed("uint64", 4), extra=typed("bool", True))
    record.call("heater0", 2, gain=typed("double", 1.0), mode=typed("string", "sideways"))
    record.call("heater0", 99)
    record.call("absent", 1)
    record.ask("POST", "/v0/call", {"provider_id": "absent", "device_id": "x", "function_id": 1, "args": {}})
    record.ask("POST", "/v0/call", {"device_id": "heater0"})
    record.ask("POST", "/v0/mode", {"mode": "SIDEWAYS"})
    record.ask("POST", "/v0/parameters", {"name": "speed", "value": 501.0})
    record.ask("POST", "/v0/parameters", {"name": "absent", "value": 1})
    record.ask("POST", "/v0/parameters", {"name": "recipe", "value": "b"})
    record.end("03-refusals")

    # Readings that are not simply good.
    script.read_as(
        "heater0",
        reading("temp", "double", 30.25, "STALE"),
        reading("on", "bool", True, "FAULT"),
        reading("count", "int64", 8, "UNKNOWN"),
        reading("total", "uint64", 9, "UNSPECIFIED"),
        reading("label", "string", "running"),
    )
    record.until(
        "the new readings",
        f"/v0/state/{PROVIDER_ID}/heater0",
        lambda state: any(held["value"].get("double") == 30.25 for held in state["values"]),
    )
    record.get(f"/v0/state/{PROVIDER_ID}/heater0")
    record.get("/v0/providers/health")
    script.restore_reads("heater0")
    record.until("good readings", f"/v0/state/{PROVIDER_ID}/heater0", heater("OK"))
    record.end("04-qualities")

    record.mode("AUTO")
    record.call("heater0", 1, duty=typed("uint64", 1))  # refused: automation has it
    time.sleep(0.2)
    record.ask("POST", "/v0/parameters", {"name": "speed", "value": 150.0})
    time.sleep(0.2)
    record.get("/v0/automation/status")
    record.get("/v0/parameters")
    record.mode("MANUAL")
    record.end("05-automation")

    record.mode("AUTO")
    time.sleep(0.2)
    record.ask("POST", "/v0/estop", {"reason": "recorded"})
    record.get("/v0/runtime/status")
    record.call("heater0", 1, duty=typed("uint64", 1))
    record.call("heater0", 1)  # the latch is what it hears of, not the missing argument
    record.call("heater0", 3)
    record.mode("MANUAL")
    record.mode("AUTO")
    record.ask("POST", "/v0/estop/clear", {})
    record.call("heater0", 1, duty=typed("uint64", 2))
    record.end("06-software-stop")

    script.read_as("estop0", reading("open", "bool", True))
    record.until("the stop chain", "/v0/runtime/status", latched(True))
    record.get("/v0/runtime/status")
    record.ask("POST", "/v0/estop/clear", {})
    script.read_as("estop0", reading("open", "bool", False, "UNSPECIFIED"))
    record.until("an unknown stop chain", "/v0/runtime/status", chain("unknown"))
    script.restore_reads("estop0")
    record.until("a clear stop chain", "/v0/runtime/status", chain("clear"))
    record.get("/v0/runtime/status")
    record.ask("POST", "/v0/estop/clear", {})
    record.mode("MANUAL")
    record.end("07-stop-chain")

    record.mode("AUTO")
    script.fail_reads("pump0", "UNAVAILABLE", "pump0 did not answer")
    record.until("the loss", f"/v0/state/{PROVIDER_ID}/pump0", lambda state: state.get("quality") != "OK")
    time.sleep(0.3)
    record.get(f"/v0/state/{PROVIDER_ID}/pump0")
    record.get("/v0/mode")
    script.restore_reads("pump0")
    record.until("its return", f"/v0/state/{PROVIDER_ID}/pump0", lambda state: state.get("quality") == "OK")
    time.sleep(0.3)
    record.get("/v0/automation/status")
    record.get("/v0/mode")
    record.end("08-device-loss")


@pytest.fixture
def recording(request: pytest.FixtureRequest, runtime_exe: Path, unique_port: int, tmp_path_factory: Any) -> Any:
    beside = runtime_exe.resolve().parents[1] / "tests" / "recording" / f"scripted_provider{runtime_exe.suffix}"
    assert beside.exists(), f"build the scripted_provider target first: {beside} is missing"
    home = tmp_path_factory.mktemp("anolis-recording")
    script, log = Script(home / "script.json"), home / "requests.jsonl"
    settings = config(beside, script.path, log, unique_port, home / "data")

    def start() -> RuntimeFixture:
        fixture = RuntimeFixture(runtime_exe, beside, http_port=unique_port, config_dict=settings)
        started.append(fixture)
        assert fixture.start(wait_for_ready=True, provider_id=PROVIDER_ID, min_device_count=3), (
            fixture.capture.get_all_output() if fixture.capture else "no output"
        )
        return fixture

    started: list[RuntimeFixture] = []
    yield script, log, start
    for fixture in started:
        fixture.cleanup()


def test_the_runtime_behaves_as_recorded(request: pytest.FixtureRequest, recording: Any) -> None:
    script, log, start = recording
    fixture = start()
    record = Recorder(fixture.base_url, log)
    drive(record, script)

    # A stop outlives a restart, which also shows the order of startup.
    record.ask("POST", "/v0/estop", {"reason": "before the restart"})
    record.end("09-stop-before-restart")
    fixture.cleanup()
    record.finish()
    record.requests_since()
    fixture = start()
    again = Recorder(fixture.base_url, log)
    again.log_at = record.log_at
    again.get("/v0/runtime/status")
    again.mode("MANUAL")
    again.call("heater0", 1, duty=typed("uint64", 1))
    again.ask("POST", "/v0/estop/clear", {})
    again.call("heater0", 1, duty=typed("uint64", 1))
    again.end("10-restart")
    fixture.cleanup()
    again.finish()

    phases = {**record.phases, **again.phases}
    if request.config.getoption("--record"):
        GOLDEN.mkdir(exist_ok=True)
        for name, phase in phases.items():
            (GOLDEN / f"{name}.json").write_text(_text(phase), encoding="utf-8", newline="\n")
        return
    assert sorted(path.stem for path in GOLDEN.glob("*.json")) == sorted(phases)
    changed: list[str] = []
    for name, phase in phases.items():
        before = (GOLDEN / f"{name}.json").read_text(encoding="utf-8")
        changed += difflib.unified_diff(
            before.splitlines(), _text(phase).splitlines(), f"golden/{name}.json", f"{name}, now", lineterm="", n=2
        )
    assert not changed, "the runtime no longer behaves as recorded:\n" + "\n".join(changed)


def _text(phase: dict[str, Any]) -> str:
    return json.dumps(phase, indent=1, sort_keys=True, ensure_ascii=False) + "\n"
