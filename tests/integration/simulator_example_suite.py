"""examples/automation, run as someone who followed docs/quickstart-simulator.md runs it (#820)."""

from __future__ import annotations

import shutil
import time
from pathlib import Path
from typing import Any, Callable

import requests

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
    config = (root / CONFIG).read_text(encoding="utf-8")
    assert config.count("port: 8080") == 1, config
    (root / CONFIG).write_text(config.replace("port: 8080", f"port: {port}"), encoding="utf-8")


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

    def set_mode(self, mode: str) -> None:
        response = requests.post(f"{self.base_url}/v0/mode", json={"mode": mode}, timeout=5)
        assert response.status_code == 200, f"{mode}: {response.text}"

    def set_target(self, value: float) -> None:
        response = requests.post(
            f"{self.base_url}/v0/parameters", json={"name": "temp_setpoint", "value": value}, timeout=5
        )
        assert response.status_code == 200, response.text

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
    assert runtime.value("tc1_temp") < 35.0

    # The parameter with the tree running.
    runtime.set_target(45.0)
    steps = set()

    def arrived() -> bool:
        setpoint = runtime.value("setpoint")
        steps.add(setpoint)
        return bool(setpoint == 45.0 and runtime.value("tc1_temp") > 42.0)

    runtime.wait("45 C", arrived)
    # On the way it asked for 10 C above the reading, so the comparison ran.
    assert any(35.0 < step < 45.0 for step in steps), steps


def check_fault_turns_heat_off(runtime: SimulatorExample) -> None:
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
        runtime.wait(
            f"heat off after {stop}",
            lambda: runtime.value("control_mode") == "open" and runtime.value("relay1_state") is False,
            timeout=3.0,
        )
        if stop == "FAULT":
            runtime.set_mode("MANUAL")


def check_bad_reading_turns_heat_off(runtime: SimulatorExample) -> None:
    runtime.set_mode("MANUAL")
    capabilities = requests.get(f"{runtime.base_url}/v0/devices/sim0/chaos_control/capabilities", timeout=2).json()
    functions = {f["name"]: f["function_id"] for f in capabilities["capabilities"]["functions"]}
    response = requests.post(
        f"{runtime.base_url}/v0/call",
        json={
            "provider_id": "sim0",
            "device_id": "chaos_control",
            "function_id": functions["inject_signal_fault"],
            "args": {
                "device_id": {"type": "string", "string": "tempctl0"},
                "signal_id": {"type": "string", "string": "tc1_temp"},
                "duration_ms": {"type": "int64", "int64": 6000},
            },
        },
        timeout=5,
    )
    assert response.status_code == 200, response.text
    runtime.wait("tc1_temp FAULT", lambda: runtime.signals()["tc1_temp"]["quality"] == "FAULT", timeout=3.0)

    runtime.set_mode("AUTO")
    runtime.wait("a request for no heat", lambda: runtime.value("setpoint") == 0.0, timeout=3.0)
    assert runtime.value("relay1_state") is False
    # The reading comes back, and with it the heat.
    runtime.wait("the setpoint again", lambda: runtime.value("setpoint") == 30.0)


CHECKS = [check_follows_parameter, check_fault_turns_heat_off, check_bad_reading_turns_heat_off]


def break_function(root: Path, name: str) -> None:
    tree = (root / TREE).read_text(encoding="utf-8")
    assert tree.count(f'function_name="{name}"') == 1, tree
    (root / TREE).write_text(tree.replace(f'function_name="{name}"', f'function_name="{name}_gone"'), encoding="utf-8")
