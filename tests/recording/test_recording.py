"""Holds still what the runtime says over HTTP and sends to a provider.

A scripted machine goes through fixed runs, each one life of the runtime. Every
reply is recorded, with what the provider was asked for and the events a client
saw, and compared with the files in golden/. Work that is meant to change nothing
(docs/rfcs/kernel.md) leaves them as they are; work that changes behaviour
changes them in the same PR.

    uv run pytest tests/recording --runtime build/<preset>/core/anolis-runtime
    uv run pytest tests/recording --runtime ... --record    # write golden/ again

What a run cannot repeat is replaced by a placeholder (times, paths, the
version, tick counts), and a poll or a call that the behaviour tree makes on every tick is
recorded once. Nothing here sleeps for a fixed time and hopes: each step waits
until what it caused has shown up, so a busy host makes the run slower and not
different.
"""

from __future__ import annotations

import difflib
import json
import re
import threading
import time
from collections.abc import Callable
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any

import psutil
import pytest
import requests

from tests.recording.machine import PROVIDER_ID, Script, config, reading
from tests.support.runtime_fixture import RuntimeFixture

GOLDEN = Path(__file__).resolve().parent / "golden"

# Values that differ between two runs of the same runtime.
DURATIONS = re.compile(r"(^age.*|^uptime.*|^staleness.*|_ago_ms|^ticks_since_progress)$")
CLOCK = re.compile(r"_(epoch_)?ms$")
CONFIGURED = {"polling_interval_ms", "min_interval_ms", "stale_after_ms", "timeout_ms"}
COUNTS = {"total_ticks"}
BUILD = {"version", "runtime_version", "clientVersion", "build"}
LATENESS = {"window_ticks", "p50_ms", "p99_ms", "max_ms", "ticks", "missed_ticks", "run_max_ms", "overdue_ms"}
MARKER = "marker"  # the parameter that marks the end of a phase in the event stream


def steady(node: Any, key: str = "") -> Any:
    if key == "build" and node is not None:
        return "<build>"
    if key == "tick_lateness" and node is not None:
        # The numbers are the machine's; the fields and the period are not.
        return {
            name: "<number>" if name in LATENESS and type(held) in (int, float) and held >= 0 else held
            for name, held in sorted(node.items())
        }
    if isinstance(node, dict):
        return {name: steady(held, name) for name, held in sorted(node.items())}
    if isinstance(node, list):
        held_list = [steady(held, key) for held in node]
        # Signals come out of a hash table, so their order is the library's.
        if held_list and all(isinstance(held, dict) and "signal_id" in held for held in held_list):
            held_list.sort(key=lambda held: str(held["signal_id"]))
        return sorted(held_list) if key == "signalIds" else held_list
    if node is None or isinstance(node, bool):
        return node
    if key in BUILD:
        return "<build>"
    if key in COUNTS:
        return "<count>" if node > 0 else node
    if isinstance(node, (int, float)) and key not in CONFIGURED:
        if DURATIONS.search(key):
            # One out of range is kept, so it shows.
            return "<long>" if node > 60_000 else "<short>" if node >= 0 else node
        if CLOCK.search(key):
            return node if node <= 0 else "<now>" if abs(node - time.time() * 1000) < 3_600_000 else "<then>"
    if isinstance(node, str):
        node = re.sub(r"/[^\s\"']*/(tests/recording|anolis-recording[^/\s\"']*)/", r"<path>/", node)
        node = re.sub(r"\bestop/[0-9a-f]{16}\.json", "estop/<config>.json", node)
        node = re.sub(r"retry in \d+ ms", "retry in <time> ms", node)
        node = re.sub(r"\d+ ms old", "<time> ms old", node)
    return node


class Recorder:
    """One phase is one golden file: the replies, the provider's side, the events."""

    def __init__(self, base_url: str, provider_log: Path, script: Script, log_at: int = 0):
        self.base_url = base_url
        self.provider_log = provider_log
        self.script = script
        self.log_at = log_at
        self.replies: list[dict[str, Any]] = []
        self.events: list[tuple[str, Any]] = []
        self.phases: dict[str, dict[str, Any]] = {}
        self._stream = requests.get(f"{base_url}/v0/events", stream=True, timeout=(5, None))
        self._stream.encoding = "utf-8"  # as a browser reads it, whatever the header says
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
        reply = requests.request(method, f"{self.base_url}{path}", json=body, timeout=30)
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

    def wait(self, what: str, holds: Callable[[], bool]) -> None:
        deadline = time.monotonic() + 30
        while not holds():
            assert time.monotonic() < deadline, f"waited 30 s for {what}"
            time.sleep(0.01)

    def until(self, what: str, path: str, holds: Callable[[Any], bool]) -> None:
        self.wait(what, lambda: holds(self.ask("GET", path, record=False)))

    def log_end(self) -> int:
        return self.provider_log.stat().st_size

    def logged(self, start: int) -> list[dict[str, Any]]:
        with self.provider_log.open("rb") as log:
            log.seek(start)
            whole = log.read().rpartition(b"\n")[0]
        return [json.loads(line) for line in whole.splitlines()]

    def take(self) -> tuple[list[dict[str, Any]], int]:
        """The whole lines since the last phase, and where they end."""
        with self.provider_log.open("rb") as log:
            log.seek(self.log_at)
            whole = log.read().rpartition(b"\n")[0]
        lines = whole.splitlines()
        return [json.loads(line) for line in lines], self.log_at + (len(whole) + 1 if lines else 0)

    def until_called(self, device: str, function: str, start: int, **args: Any) -> None:
        """Until the provider has had this call, counted from `start` in its log."""
        wanted = {"deviceId": device, "functionName": function}

        def had() -> bool:
            for request in self.logged(start):
                call = request.get("call", {})
                if wanted.items() <= call.items() and args == {
                    name: held.get("doubleValue") for name, held in call.get("args", {}).items()
                }:
                    return True
            return False

        self.wait(f"{function} {args} at {device}", had)

    def polled(self) -> None:
        """Until every device has been read twice more, so one whole pass lies between."""
        start = self.log_end()
        devices = [device["device"]["deviceId"] for device in self.script.content["devices"]]

        def twice() -> bool:
            read = [r["readSignals"]["deviceId"] for r in self.logged(start) if "readSignals" in r]
            return all(read.count(device) >= 2 for device in devices)

        self.wait("two polls", twice)

    def end(self, name: str, *, tree: bool = False, in_order: bool = False, unsteady: tuple[str, ...] = ()) -> None:
        """Close the phase: what the provider was asked, and what clients saw.

        `tree`: the behaviour tree ran, so a call it repeats to the pump is kept
        once. `in_order`: keep the order in which requests first came.
        `unsteady`: events that a run may or may not have, and why is said there.
        """
        self.polled()
        mark = len(self.phases) + 1
        self.ask("POST", "/v0/parameters", {"name": MARKER, "value": mark}, record=False)
        last = {"parameter_name": MARKER, "new_value": str(mark)}
        self.wait("the last event", lambda: any(last.items() <= data.items() for _, data in list(self.events)))
        requests_made, self.log_at = self.take()

        calls: dict[str, list[Any]] = {}
        first: list[Any] = []
        for request in map(steady, requests_made):
            if "call" in request:
                made = calls.setdefault(request["call"]["deviceId"], [])
                if not (tree and request["call"]["deviceId"] == "pump0" and made and made[-1] == request["call"]):
                    made.append(request["call"])
            if request not in first and (in_order or "call" not in request):
                first.append(request)
        if not in_order:
            first.sort(key=lambda request: json.dumps(request, sort_keys=True))

        seen: dict[str, list[Any]] = {}
        events, self.events = self.events, []
        for kind, data in events:
            if kind in unsteady or (kind == "parameter_change" and data.get("parameter_name") == MARKER):
                continue
            seen.setdefault(kind, []).append(steady(data))
        # A provider that goes away is noticed at whichever device is next.
        if "device_availability" in seen:
            seen["device_availability"].sort(key=lambda data: (data["available"], data["device_id"]))
        self.phases[name] = {
            "replies": self.replies,
            "provider_calls": calls,
            "provider_requests_in_order" if in_order else "provider_requests": first,
            "events": seen,
        }
        self.replies = []


def typed(kind: str, held: Any) -> dict[str, Any]:
    return {"type": kind, kind: held}


def drive(record: Recorder, script: Script) -> None:
    def quality(wanted: str) -> Callable[[Any], bool]:
        return lambda state: state.get("quality") == wanted

    heater, pump = f"/v0/state/{PROVIDER_ID}/heater0", f"/v0/state/{PROVIDER_ID}/pump0"

    # What a client can learn before anything is done. Automation starts in IDLE.
    for path in (
        "/v0/runtime/status",
        "/v0/providers/health",
        "/v0/devices",
        f"/v0/devices/{PROVIDER_ID}/heater0/capabilities",
        f"/v0/devices/{PROVIDER_ID}/pump0/capabilities",
        f"/v0/devices/{PROVIDER_ID}/absent/capabilities",
        "/v0/state",
        heater,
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
    record.end("01-start", in_order=True)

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
    record.call("heater0", 5)  # the missing argument is what it hears of, not the interval
    record.call("heater0", 6)  # the provider refuses it
    # The device is read again before the reply, so a client sees what its call did.
    script.read_as("heater0", reading("temp", "double", 99.0))
    record.call("heater0", 1, duty=typed("uint64", 42))
    record.get(f"/v0/state/{PROVIDER_ID}/heater0")
    script.restore_reads("heater0")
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

    # Readings that are not simply good: each quality, one long out of date, one
    # whose declared type is not the one it holds, and one left out.
    script.read_as(
        "heater0",
        reading("temp", "double", 30.25, "STALE"),
        reading("on", "bool", True, "FAULT"),
        reading("count", "int64", 8, "UNKNOWN"),
        reading("total", "uint64", 9, "UNSPECIFIED"),
        {**reading("label", "string", "running"), "timestamp": "2020-01-01T00:00:00Z"},
    )
    script.read_as(
        "pump0",
        {"signalId": "speed", "value": {"type": "VALUE_TYPE_INT64", "doubleValue": 2.5}, "quality": "QUALITY_OK"},
    )
    record.polled()
    record.get("/v0/state")
    record.get("/v0/providers/health")
    script.restore_reads("heater0")
    script.restore_reads("pump0")
    record.polled()
    record.get("/v0/state")
    record.end("04-qualities")

    start = record.log_end()
    record.mode("AUTO")
    record.call("heater0", 1, duty=typed("uint64", 1))  # refused: automation has it
    record.until_called("pump0", "set_speed", start, rpm=120.0)
    record.ask("POST", "/v0/parameters", {"name": "speed", "value": 150.0})
    record.until_called("pump0", "set_speed", start, rpm=150.0)
    record.get("/v0/automation/status")
    record.get("/v0/parameters")
    record.mode("MANUAL")
    record.end("05-automation", tree=True)

    start = record.log_end()
    record.mode("AUTO")
    record.until_called("pump0", "set_speed", start, rpm=150.0)
    record.ask("POST", "/v0/estop", {"reason": "recorded"})
    record.get("/v0/runtime/status")
    record.call("heater0", 1, duty=typed("uint64", 1))
    record.call("heater0", 1)  # the latch is what it hears of, not the missing argument
    record.call("heater0", 3)
    record.mode("MANUAL")
    record.mode("AUTO")
    record.ask("POST", "/v0/estop/clear", {})
    record.call("heater0", 1, duty=typed("uint64", 2))
    # A tick that falls between the latch and FAULT is refused, and counted.
    record.end("06-software-stop", tree=True, unsteady=("automation_call_failed", "automation_fault"))

    start = record.log_end()
    record.mode("AUTO")
    record.until_called("pump0", "set_speed", start, rpm=150.0)
    script.fail_reads("pump0", "UNAVAILABLE", "pump0 did not answer")
    record.until("the tree's refusals", "/v0/mode", lambda mode: mode["mode"] == "FAULT")
    record.get(pump)
    record.call("heater0", 4)  # allowed only in MANUAL
    start = record.log_end()
    script.restore_reads("pump0")
    record.until_called("pump0", "set_speed", start, rpm=0.0)  # its safe state, again
    record.until("its return", pump, quality("OK"))
    record.get("/v0/automation/status")
    record.mode("MANUAL")
    record.end("07-device-loss", tree=True)

    start = record.log_end()
    record.mode("AUTO")  # which lets the tree drive it again
    record.until_called("pump0", "set_speed", start, rpm=150.0)
    record.get("/v0/runtime/status")
    record.mode("MANUAL")
    # A tick between entering AUTO and the release of the loss is refused, and counted.
    record.end("07-device-rearmed", tree=True, unsteady=("automation_call_failed",))


def drive_provider_restart(record: Recorder, script: Script, kill_provider: Callable[[], None]) -> None:
    # The provider dies and is started again, and no longer has the pump.
    record.mode("MANUAL")
    start = record.log_end()
    gone = script.content["devices"].pop(1)
    script.write()
    kill_provider()
    record.wait("a new provider", lambda: any("describeDevice" in request for request in record.logged(start)))
    record.until("its devices", "/v0/state", lambda state: len(state["devices"]) == 2)
    record.polled()
    record.get("/v0/providers/health")
    record.get("/v0/devices")
    record.get("/v0/runtime/status")
    record.call("pump0", 1, rpm=typed("double", 10.0))
    record.call("heater0", 1, duty=typed("uint64", 3))
    record.end("08-provider-restart")
    script.content["devices"].insert(1, gone)
    script.write()


def drive_stop_chain(record: Recorder, script: Script) -> None:
    def latched(status: Any) -> bool:
        calls = status["estop"].get("background_calls", {})
        return status["estop"]["latched"] is True and status["mode"] == "FAULT" and calls.get("state") == "done"

    def unknown(status: Any) -> bool:
        # With the stop in force before, the calls to its scope are due only now.
        return (
            latched(status)
            and status["stop_chain"]["state"] == "unknown"
            and status["estop"]["background_calls"]["skipped_devices"] == []
        )

    def chain(wanted: str) -> Callable[[Any], bool]:
        return lambda status: status["stop_chain"]["state"] == wanted

    record.until("a clear stop chain", "/v0/runtime/status", chain("clear"))
    record.get("/v0/runtime/status")
    record.mode("MANUAL")
    script.read_as("estop0", reading("open", "bool", True))
    record.until("the stop chain", "/v0/runtime/status", latched)
    record.get("/v0/runtime/status")
    record.ask("POST", "/v0/estop/clear", {})
    script.read_as("estop0", reading("open", "bool", False, "UNSPECIFIED"))
    record.until("an unknown stop chain", "/v0/runtime/status", unknown)
    record.get("/v0/runtime/status")
    script.restore_reads("estop0")
    record.until("a clear stop chain", "/v0/runtime/status", chain("clear"))
    record.ask("POST", "/v0/estop/clear", {})
    script.fail_reads("estop0", "UNAVAILABLE", "estop0 did not answer")
    record.until("a stop chain with no reading", "/v0/runtime/status", unknown)
    record.get("/v0/runtime/status")
    script.restore_reads("estop0")
    record.until("a clear stop chain", "/v0/runtime/status", chain("clear"))
    record.ask("POST", "/v0/estop/clear", {})
    record.mode("MANUAL")
    record.end("09-stop-chain")


@pytest.fixture
def recording(request: pytest.FixtureRequest, runtime_exe: Path, unique_port: int, tmp_path_factory: Any) -> Any:
    beside = runtime_exe.resolve().parents[1] / "tests" / "recording" / f"scripted_provider{runtime_exe.suffix}"
    assert beside.exists(), f"build the scripted_provider target first: {beside} is missing"
    home = tmp_path_factory.mktemp("anolis-recording")
    script, log = Script(home / "script.json"), home / "requests.jsonl"

    def start(**options: Any) -> RuntimeFixture:
        settings = config(beside, script.path, log, unique_port, home / "data", **options)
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
    phases: dict[str, Any] = {}

    def run(steps: Callable[[Recorder, RuntimeFixture], None], **options: bool) -> None:
        """One life of the runtime, from start to a clean stop."""
        fixture = start(**options)
        record = Recorder(fixture.base_url, log, script, log_at[0])
        steps(record, fixture)
        fixture.cleanup()
        record.finish()
        log_at[0] = record.log_end()
        phases.update(record.phases)

    log_at = [0]

    def first(record: Recorder, _: RuntimeFixture) -> None:
        drive(record, script)

    def provider_restart(record: Recorder, fixture: RuntimeFixture) -> None:
        def kill_provider() -> None:
            for child in psutil.Process(fixture.get_pid()).children():
                child.kill()

        drive_provider_restart(record, script, kill_provider)

    def chain(record: Recorder, _: RuntimeFixture) -> None:
        drive_stop_chain(record, script)

    def stopped(record: Recorder, _: RuntimeFixture) -> None:
        record.ask("POST", "/v0/estop", {"reason": "before the restart"})
        record.end("10-stop-before-restart", in_order=True)

    def after_a_stop(record: Recorder, _: RuntimeFixture) -> None:
        record.get("/v0/runtime/status")
        record.mode("MANUAL")
        record.call("heater0", 1, duty=typed("uint64", 1))
        record.ask("POST", "/v0/estop/clear", {})
        record.call("heater0", 1, duty=typed("uint64", 1))
        record.end("11-restart-after-a-stop", in_order=True)

    def after_a_clear(record: Recorder, _: RuntimeFixture) -> None:
        record.get("/v0/runtime/status")
        record.end("12-restart-after-a-clear", in_order=True)

    def no_way_out(record: Recorder, _: RuntimeFixture) -> None:
        record.mode("MANUAL")
        record.mode("AUTO")  # refused: nothing would make the outputs safe on a fault
        record.end("13-auto-without-a-hook")

    run(first)
    run(provider_restart)
    run(chain, stop_chain=True)
    for steps in (stopped, after_a_stop, after_a_clear):
        run(steps)
    run(no_way_out, hooks=False)

    if request.config.getoption("--record"):
        GOLDEN.mkdir(exist_ok=True)
        for old in GOLDEN.glob("*.json"):
            old.unlink()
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


def test_health_snapshots_carry_the_tick_lateness(recording: Any, monkeypatch: pytest.MonkeyPatch) -> None:
    """The runtime writes status's tick_lateness as an anolis_automation_health row (#1106)."""
    lines: list[str] = []

    class Influx(BaseHTTPRequestHandler):
        def do_POST(self) -> None:
            lines.extend(self.rfile.read(int(self.headers["Content-Length"])).decode().splitlines())
            self.send_response(204)
            self.end_headers()

        def log_message(self, *_: Any) -> None:
            pass

    monkeypatch.setenv("INFLUXDB_TOKEN", "unused")
    server = ThreadingHTTPServer(("127.0.0.1", 0), Influx)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        _, _, start = recording
        base_url = start(influx_url=f"http://127.0.0.1:{server.server_port}").base_url
        for mode in ("MANUAL", "AUTO"):
            requests.post(f"{base_url}/v0/mode", json={"mode": mode}, timeout=30).raise_for_status()
        head = 'anolis_automation_health,runtime_name=recording execution_status="running",'
        deadline = time.monotonic() + 30
        while not (rows := [line for line in list(lines) if line.startswith(head)]):
            assert time.monotonic() < deadline, f"no automation row in 30 s among {len(lines)}"
            time.sleep(0.05)
        fields = dict(field.split("=") for field in rows[0].removeprefix(head).split(" ")[0].split(","))
        assert fields["period_ms"] == "50i"
        assert (
            fields.keys() == requests.get(f"{base_url}/v0/automation/status", timeout=30).json()["tick_lateness"].keys()
        )
    finally:
        server.shutdown()
        server.server_close()


def _text(phase: dict[str, Any]) -> str:
    return json.dumps(phase, indent=1, sort_keys=True, ensure_ascii=False) + "\n"
