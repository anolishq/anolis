"""examples/automation, run as someone who followed docs/quickstart-simulator.md runs it (#820)."""

from __future__ import annotations

import re
import shutil
import statistics
import time
from datetime import datetime
from pathlib import Path
from typing import Any, Callable

import psutil
import requests
import yaml

from tests.support.api_helpers import wait_for_condition
from tests.support.runtime_fixture import RuntimeFixture

EXAMPLE = Path("examples/automation")
TREE = EXAMPLE / "temperature-ramp.xml"
CONFIG = EXAMPLE / "anolis-runtime.yaml"
REPO_ROOT = Path(__file__).resolve().parents[2]


def lay_out(root: Path, provider_exe: Path, port: int) -> None:
    """Put bin/ and the shipped files where the quickstart has them. Only the port differs."""
    (root / "bin").mkdir()
    (root / "bin/anolis-provider-sim").symlink_to(provider_exe)
    (root / EXAMPLE).mkdir(parents=True)
    for source in (REPO_ROOT / EXAMPLE).iterdir():
        if source.is_file():
            shutil.copy(source, root / EXAMPLE)
    edit(root / CONFIG, "port: 8080", f"port: {port}")


def edit(path: Path, old: str, new: str) -> None:
    text = path.read_text(encoding="utf-8")
    assert text.count(old) == 1, f"{old!r} is not in {path} once:\n{text}"
    path.write_text(text.replace(old, new), encoding="utf-8")


class SimulatorExample(RuntimeFixture):
    """The runtime on the example's own config. The current directory must be the laid-out root."""

    def _create_config(self) -> bool:
        self.config_path = CONFIG
        return True

    def signals(self) -> dict[str, dict[str, Any]]:
        body = requests.get(f"{self.base_url}/v0/state/sim0/tempctl0", timeout=2).json()
        return {entry["signal_id"]: entry for entry in body["values"]}

    def value(self, signal_id: str) -> Any:
        value = self.signals()[signal_id]["value"]
        return value[value["type"]]

    def begin(self) -> None:
        assert self.start(wait_for_ready=True, provider_id="sim0", min_device_count=1)

    def mode(self) -> str:
        return str(requests.get(f"{self.base_url}/v0/mode", timeout=5).json()["mode"])

    def set_mode(self, mode: str) -> None:
        response = requests.post(f"{self.base_url}/v0/mode", json={"mode": mode}, timeout=5)
        assert response.status_code == 200, f"{mode}: {response.text}"

    def set_target(self, value: float) -> None:
        response = requests.post(
            f"{self.base_url}/v0/parameters", json={"name": "temp_setpoint", "value": value}, timeout=5
        )
        assert response.status_code == 200, response.text

    def call(self, device: str, function: str, **args: str | int | float | bool) -> None:
        url = f"{self.base_url}/v0/devices/sim0/{device}/capabilities"
        functions = requests.get(url, timeout=5).json()["capabilities"]["functions"]
        types = {str: "string", bool: "bool", int: "int64", float: "double"}
        response = requests.post(
            f"{self.base_url}/v0/call",
            json={
                "provider_id": "sim0",
                "device_id": device,
                "function_id": next(f["function_id"] for f in functions if f["name"] == function),
                "args": {name: {"type": types[type(v)], types[type(v)]: v} for name, v in args.items()},
            },
            timeout=5,
        )
        assert response.status_code == 200, response.text

    def writes(self, function: str) -> list[datetime]:
        """When each successful call the tree made was logged."""
        assert self.capture is not None
        pattern = rf"\[([\d: .-]+)\].*Call succeeded: sim0/tempctl0/{function}\b"
        return [datetime.fromisoformat(at) for at in re.findall(pattern, self.capture.get_all_output())]

    def kill_provider(self) -> None:
        (provider,) = psutil.Process(self.get_pid()).children()
        provider.kill()

    def wait(self, what: str, condition: Callable[[], bool], timeout: float = 20.0) -> None:
        if not wait_for_condition(condition, timeout=timeout, interval=0.1, description=what):
            output = self.capture.get_recent_output(30) if self.capture else ""
            raise AssertionError(f"not reached: {what}\n{self.signals()}\n{output}")

    def assert_stays(self, setpoint: float, control_mode: str, seconds: float = 3.0) -> None:
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            seen = (self.value("setpoint"), self.value("control_mode"))
            assert seen == (setpoint, control_mode), f"expected {(setpoint, control_mode)}, got {seen}"
            time.sleep(0.1)


def check_follows_parameter(runtime: SimulatorExample) -> None:
    """The setpoint and the temperature move because of the tree and the parameter, and not without either."""
    runtime.begin()
    device_default = runtime.value("setpoint")

    # The parameter without the tree: nothing moves.
    runtime.set_mode("MANUAL")
    runtime.set_target(45.0)
    runtime.assert_stays(device_default, "open")
    assert runtime.value("tc1_temp") < 24.0
    runtime.set_target(30.0)

    # The tree with the parameter unchanged: it settles there and stays.
    runtime.set_mode("AUTO")
    runtime.wait("30 C in closed mode", lambda: runtime.value("control_mode") == "closed", timeout=5.0)
    runtime.wait("30 C", lambda: runtime.value("tc1_temp") > 27.0)
    runtime.assert_stays(30.0, "closed")
    assert runtime.value("tc1_temp") < 40.0

    # The parameter with the tree running.
    runtime.set_target(45.0)
    runtime.wait("45 C", lambda: runtime.value("setpoint") == 45.0 and runtime.value("tc1_temp") > 42.0)


def check_climbs_with_the_reading(runtime: SimulatorExample) -> None:
    runtime.begin()
    runtime.set_mode("MANUAL")
    runtime.set_target(55.0)
    before, ambient = runtime.value("setpoint"), runtime.value("tc1_temp")
    runtime.set_mode("AUTO")
    seen: list[float] = []

    def arrived() -> bool:
        setpoint = runtime.value("setpoint")
        if setpoint != before and setpoint not in seen:
            seen.append(setpoint)
        return bool(setpoint == 55.0)

    runtime.wait("a request for 55 C", arrived)
    # The reading does not move until the first request heats it.
    assert abs(seen[0] - (ambient + 10.0)) < 0.1, f"from {ambient}: {seen}"
    # About one write a second. The reading changes twice a second, and so would
    # the writes without min_spacing_ms. The median ignores a late log line.
    times = runtime.writes("set_setpoint")
    gaps = [(b - a).total_seconds() for a, b in zip(times, times[1:], strict=False)]
    assert len(gaps) >= 3 and statistics.median(gaps) > 0.75, gaps


def check_fault_turns_heat_off(runtime: SimulatorExample) -> None:
    runtime.begin()
    runtime.set_mode("MANUAL")
    runtime.set_target(60.0)
    for stop in ("FAULT", "estop"):
        runtime.set_mode("AUTO")
        runtime.wait("heating", lambda: runtime.value("relay1_state") is True)
        if stop == "FAULT":
            runtime.set_mode("FAULT")
        else:
            body = requests.post(f"{runtime.base_url}/v0/estop", timeout=5).json()
            assert body["safe_state_achieved"] is True, body
        runtime.wait(f"heat off after {stop}", lambda: heat_is_off(runtime), timeout=3.0)
        if stop == "FAULT":
            runtime.set_mode("MANUAL")


def heat_is_off(runtime: SimulatorExample) -> bool:
    return (runtime.value("control_mode"), runtime.value("relay1_state"), runtime.value("relay2_state")) == (
        "open",
        False,
        False,
    )


def break_sensor(runtime: SimulatorExample, seconds: int) -> None:
    runtime.call(
        "chaos_control", "inject_signal_fault", device_id="tempctl0", signal_id="tc1_temp", duration_ms=seconds * 1000
    )


def check_bad_reading_in_auto_turns_heat_off(runtime: SimulatorExample) -> None:
    # OVERRIDE only so that the sensor can be broken while the tree runs.
    edit(CONFIG, "  enabled: true\n  # Looked", "  enabled: true\n  manual_gating_policy: OVERRIDE\n  # Looked")
    runtime.begin()
    runtime.set_mode("MANUAL")
    runtime.set_target(60.0)
    runtime.set_mode("AUTO")
    runtime.wait("heating", lambda: runtime.value("relay1_state") is True)

    break_sensor(runtime, 8)
    runtime.wait("heat off", lambda: heat_is_off(runtime), timeout=5.0)
    assert runtime.signals()["tc1_temp"]["quality"] == "FAULT"
    assert runtime.mode() == "AUTO"
    runtime.wait("heating again", lambda: runtime.value("relay1_state") is True)
    assert runtime.value("control_mode") == "closed"


def check_bad_reading_at_start_turns_a_relay_off(runtime: SimulatorExample) -> None:
    """A relay left on in open mode, which setting open mode again does not turn off."""
    runtime.begin()
    runtime.set_mode("MANUAL")
    for relay in (1, 2):
        runtime.call("tempctl0", "set_relay", relay_index=relay, state=True)
    runtime.wait("both relays on", lambda: runtime.value("relay1_state") and runtime.value("relay2_state"))
    break_sensor(runtime, 20)
    runtime.wait("a bad reading", lambda: runtime.signals()["tc1_temp"]["quality"] == "FAULT")
    runtime.set_mode("AUTO")
    runtime.wait("heat off", lambda: heat_is_off(runtime), timeout=5.0)


def check_failing_write_is_repeated(runtime: SimulatorExample) -> None:
    """Three failures in a row reach FAULT: within about 2 s when repeated, 10 s if only the keepalive sends."""
    runtime.begin()
    runtime.set_mode("MANUAL")
    runtime.call("chaos_control", "inject_call_failure", device_id="tempctl0", function_id="1", failure_rate=1.0)
    runtime.set_mode("AUTO")
    runtime.wait("FAULT", lambda: runtime.mode() == "FAULT", timeout=7.0)


def check_lost_provider_reaches_fault(runtime: SimulatorExample) -> None:
    runtime.begin()
    runtime.set_mode("MANUAL")
    runtime.set_mode("AUTO")
    runtime.wait("30 C in closed mode", lambda: runtime.value("control_mode") == "closed")
    runtime.kill_provider()
    runtime.wait("FAULT", lambda: runtime.mode() == "FAULT")


def check_restarted_provider_is_commanded_again(runtime: SimulatorExample) -> None:
    """The new process starts in open mode at its own setpoint, and the request has not changed."""
    args = '    args: ["--config", "examples/automation/provider-sim.yaml"]\n'
    edit(CONFIG, args, args + "    restart_policy: { enabled: true, max_attempts: 3, backoff_ms: [200, 500, 1000] }\n")
    runtime.begin()
    runtime.set_mode("MANUAL")
    runtime.set_mode("AUTO")
    runtime.wait("30 C in closed mode", lambda: runtime.value("control_mode") == "closed")
    runtime.kill_provider()
    before = len(runtime.writes("set_mode"))
    runtime.wait("a write to the new process", lambda: len(runtime.writes("set_mode")) > before)
    runtime.wait("30 C in closed mode", lambda: runtime.value("control_mode") == "closed")
    runtime.assert_stays(30.0, "closed")
    assert runtime.mode() == "AUTO"


CHECKS = [
    check_follows_parameter,
    check_climbs_with_the_reading,
    check_fault_turns_heat_off,
    check_bad_reading_in_auto_turns_heat_off,
    check_bad_reading_at_start_turns_a_relay_off,
    check_failing_write_is_repeated,
    check_lost_provider_reaches_fault,
    check_restarted_provider_is_commanded_again,
]


def break_function(root: Path, name: str) -> None:
    tree = (root / TREE).read_text(encoding="utf-8")
    assert f'function_name="{name}"' in tree, tree
    (root / TREE).write_text(tree.replace(f'function_name="{name}"', f'function_name="{name}_gone"'), encoding="utf-8")


SNIPPETS = ["README.md", "docs/getting-started.md", "docs/automation.md", "core/automation/README.md"]


def configs_from_snippets(root: Path) -> list[Path]:
    """examples/anolis-runtime.yaml with each automation block the docs give for it, and with its own uncommented."""
    base = (REPO_ROOT / "examples/anolis-runtime.yaml").read_text(encoding="utf-8")
    before = base.partition("\nautomation:\n")[0]
    _, first, commented = base.partition("  # behavior_tree:")
    blocks = {"its-own": "automation:\n  enabled: true\n" + (first + commented).replace("  # ", "  ")}
    for name in SNIPPETS:
        text = (REPO_ROOT / name).read_text(encoding="utf-8")
        found = [b for b in re.findall(r"```yaml\n(.*?)```", text, re.DOTALL) if TREE.name in b]
        assert len(found) == 1, f"{name}: {len(found)} snippets name {TREE.name}"
        blocks[name.replace("/", "-")] = found[0]
    configs = []
    for name, block in blocks.items():
        config = root / "examples" / f"{name}.yaml"
        config.write_text(f"{before}\n{block}", encoding="utf-8")
        automation = yaml.safe_load(config.read_text(encoding="utf-8"))["automation"]
        assert automation["enabled"] is True
        setpoint = next(p for p in automation["parameters"] if p["name"] == "temp_setpoint")
        assert setpoint["max"] <= 60, f"{name}: this tree heats, so its setpoint needs a limit"
        configs.append(config)
    return configs
