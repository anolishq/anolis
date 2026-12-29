"""Automation integration checks (pytest-oriented)."""

from __future__ import annotations

from pathlib import Path
from typing import Any, Callable, Dict, List, Tuple, cast

import jsonschema
import requests
import yaml

from tests.support.api_helpers import assert_http_available, wait_for_condition
from tests.support.runtime_fixture import RuntimeFixture

REPO_ROOT = Path(__file__).resolve().parents[2]
DEMO_TREE = REPO_ROOT / "tests" / "integration" / "fixtures" / "behaviors" / "demo.xml"


def get_automation_status(base_url: str) -> Dict[str, Any]:
    """GET /v0/automation/status, checked against the OpenAPI schema."""
    response = requests.get(f"{base_url}/v0/automation/status", timeout=5)
    assert response.status_code == 200, response.text
    body = cast(Dict[str, Any], response.json())
    spec = yaml.safe_load((REPO_ROOT / "schemas/http/runtime-http.openapi.v0.yaml").read_text(encoding="utf-8"))
    schema = {"$ref": "#/components/schemas/AutomationStatusResponse", "components": spec["components"]}
    jsonschema.Draft202012Validator(schema).validate(body)
    return body


class AutomationTester:
    """Automation API check harness."""

    def __init__(
        self,
        runtime_path: Path | str,
        provider_path: Path | str,
        port: int,
        timeout: float = 30.0,
        automation_enabled: bool = True,
        manual_gating_policy: str = "BLOCK",
        with_safe_state_hooks: bool = True,
        behavior_tree: Path | None = None,
    ):
        self.port = port
        self.base_url = f"http://127.0.0.1:{port}"
        self.timeout = timeout
        self.repo_root = Path(__file__).resolve().parents[2]

        fixture_config = Path(__file__).parent / "fixtures" / "provider-sim-default.yaml"
        config: Dict[str, Any] = {
            "runtime": {},
            "http": {"enabled": True, "bind": "127.0.0.1", "port": port},
            "providers": [
                {
                    "id": "sim0",
                    "command": str(provider_path).replace("\\", "/"),
                    "args": ["--config", str(fixture_config).replace("\\", "/")],
                    "timeout_ms": 5000,
                }
            ],
            "polling": {"interval_ms": 500},
            "telemetry": {"enabled": False},
            "automation": {
                "enabled": automation_enabled,
                "behavior_tree": str(behavior_tree or DEMO_TREE),
                "tick_rate_hz": 10,
                "manual_gating_policy": manual_gating_policy,
                "parameters": [
                    {
                        "name": "temp_setpoint",
                        "type": "double",
                        "default": 25.0,
                        "min": 10.0,
                        "max": 50.0,
                    },
                    {
                        "name": "motor_duty_cycle",
                        "type": "int64",
                        "default": 50,
                        "min": 0,
                        "max": 100,
                    },
                    {"name": "control_enabled", "type": "bool", "default": True},
                    {
                        "name": "operating_mode",
                        "type": "string",
                        "default": "normal",
                        "allowed_values": ["normal", "test", "emergency"],
                    },
                ],
            },
            "logging": {"level": "info"},
        }

        # Safe-state hook so AUTO is permitted by the refuse-hookless gate
        # (automation with actuating outputs must declare one). Omitting it lets a
        # test assert that AUTO is refused.
        if with_safe_state_hooks:
            config["automation"]["mode_transition_hooks"] = {
                "before_transition": [
                    {
                        "to": "FAULT",
                        "fail_on_error": False,
                        "calls": [
                            {
                                "device_handle": "sim0/motorctl0",
                                "function_name": "set_motor_duty",
                                "args": {"motor_index": 1, "duty": 0.0},
                            }
                        ],
                    }
                ]
            }

        self.fixture = RuntimeFixture(
            Path(runtime_path),
            Path(provider_path),
            http_port=port,
            config_dict=config,
        )

    def start_runtime(self) -> None:
        if not self.fixture.start(
            wait_for_ready=True,
            provider_id="sim0",
            min_device_count=1,
            startup_timeout=min(self.timeout, 30.0),
        ):
            capture = self.fixture.get_output_capture()
            output_tail = capture.get_recent_output(80) if capture else "(no output capture)"
            raise AssertionError(f"Failed to start runtime process\n{output_tail}")

        if not assert_http_available(self.base_url, timeout=min(self.timeout, 30.0)):
            capture = self.fixture.get_output_capture()
            output_tail = capture.get_recent_output(120) if capture else "(no output capture)"
            if not self.fixture.is_running():
                raise AssertionError(f"Runtime process terminated\n{output_tail}")
            raise AssertionError(f"Runtime HTTP endpoint did not become available\n{output_tail}")

    def cleanup(self) -> None:
        self.fixture.cleanup()

    def assert_logged(self, marker: str) -> None:
        capture = self.fixture.get_output_capture()
        assert capture is not None
        # A reply can arrive before the reader thread has taken the line.
        assert capture.wait_for_marker(marker), f"'{marker}' not in the runtime log\n{capture.get_recent_output(40)}"

    def get_mode(self) -> Dict[str, Any]:
        try:
            resp = requests.get(f"{self.base_url}/v0/mode", timeout=2)
        except requests.RequestException as err:
            raise AssertionError(f"GET /v0/mode failed: {err}") from err
        return cast(Dict[str, Any], resp.json())

    def set_mode(self, mode: str) -> Dict[str, Any]:
        try:
            resp = requests.post(f"{self.base_url}/v0/mode", json={"mode": mode}, timeout=2)
        except requests.RequestException as err:
            raise AssertionError(f"POST /v0/mode failed for mode={mode}: {err}") from err
        return cast(Dict[str, Any], resp.json())

    def manual_actuation_ok(self) -> bool:
        """Issue a manual actuating /v0/call and report whether it succeeded."""
        caps = requests.get(f"{self.base_url}/v0/devices/sim0/motorctl0/capabilities", timeout=2).json()
        fid = next(f["function_id"] for f in caps["capabilities"]["functions"] if f["name"] == "set_motor_duty")
        resp = requests.post(
            f"{self.base_url}/v0/call",
            json={
                "provider_id": "sim0",
                "device_id": "motorctl0",
                "function_id": fid,
                "args": {
                    "motor_index": {"type": "int64", "int64": 1},
                    "duty": {"type": "double", "double": 0.3},
                },
            },
            timeout=2,
        )
        return resp.status_code == 200

    def _wait_for_mode(self, expected_mode: str, timeout: float = 3.0) -> None:
        ok = wait_for_condition(
            lambda: self.get_mode().get("mode") == expected_mode,
            timeout=timeout,
            description=f"mode {expected_mode}",
        )
        assert ok, f"Expected mode {expected_mode}, got {self.get_mode()}"

    def test_get_mode_when_automation_enabled(self) -> None:
        result = self.get_mode()
        assert "mode" in result, f"Response missing mode: {result}"
        assert result["mode"] == "IDLE", f"Expected IDLE safe default, got {result['mode']}"

    def test_mode_transition_manual_to_auto(self) -> None:
        result = self.set_mode("MANUAL")
        assert result.get("mode") == "MANUAL", f"Failed to transition to MANUAL: {result}"
        self._wait_for_mode("MANUAL")

        result = self.set_mode("AUTO")
        assert result.get("mode") == "AUTO", f"Expected AUTO, got {result}"

    def test_mode_transition_auto_to_manual(self) -> None:
        self.set_mode("MANUAL")
        self._wait_for_mode("MANUAL")

        self.set_mode("AUTO")
        self._wait_for_mode("AUTO")

        result = self.set_mode("MANUAL")
        assert result.get("mode") == "MANUAL", f"Expected MANUAL, got {result}"

    def test_mode_transition_manual_to_idle(self) -> None:
        self.set_mode("MANUAL")
        self._wait_for_mode("MANUAL")

        result = self.set_mode("IDLE")
        assert result.get("mode") == "IDLE", f"Expected IDLE, got {result}"

    def test_mode_transition_to_fault(self) -> None:
        self.set_mode("MANUAL")
        self._wait_for_mode("MANUAL")

        result = self.set_mode("FAULT")
        assert result.get("mode") == "FAULT", f"Expected FAULT, got {result}"

    def test_invalid_transition_fault_to_auto(self) -> None:
        self.set_mode("FAULT")
        self._wait_for_mode("FAULT")

        result = self.set_mode("AUTO")
        status = cast(Dict[str, Any], result.get("status", {}))
        assert status.get("code") == "FAILED_PRECONDITION", (
            f"Expected FAILED_PRECONDITION for FAULT->AUTO, got {result}"
        )

    def test_recovery_path_fault_to_manual_to_auto(self) -> None:
        self.set_mode("FAULT")
        self._wait_for_mode("FAULT")

        result = self.set_mode("MANUAL")
        assert result.get("mode") == "MANUAL", f"Failed to recover to MANUAL: {result}"

        result = self.set_mode("AUTO")
        assert result.get("mode") == "AUTO", f"Failed MANUAL->AUTO after recovery: {result}"

    def test_execution_status_idle_outside_auto(self) -> None:
        # The tick thread runs in every mode but only ticks in AUTO (#270).
        for mode in ("MANUAL", "IDLE", "FAULT"):
            self.set_mode(mode)
            self._wait_for_mode(mode)
            body = cast(Dict[str, Any], requests.get(f"{self.base_url}/v0/automation/status", timeout=2).json())
            assert body.get("execution_status") == "idle", f"{mode}: expected idle, got {body}"
            assert body.get("execution_reason") == "mode_gate", f"{mode}: expected mode_gate, got {body}"

    def test_preflight_finds_nothing_in_a_right_tree(self) -> None:
        assert get_automation_status(self.base_url)["preflight"] == {
            "finding_count": 0,
            "findings": [],
            "checked": {"calls": 2, "call_arguments": 2, "signals": 3},
            "not_checked": {"calls": 0, "call_arguments": 0, "signals": 0},
        }

    def test_invalid_mode_string(self) -> None:
        result = self.set_mode("INVALID")
        status = cast(Dict[str, Any], result.get("status", {}))
        assert status.get("code") == "INVALID_ARGUMENT", f"Expected INVALID_ARGUMENT, got {result}"

    def test_get_parameters(self) -> None:
        try:
            resp = requests.get(f"{self.base_url}/v0/parameters", timeout=2)
        except requests.RequestException as err:
            raise AssertionError(f"GET /v0/parameters failed: {err}") from err

        assert resp.status_code == 200, f"Expected 200 from /v0/parameters, got {resp.status_code}: {resp.text}"

        body = cast(Dict[str, Any], resp.json())
        assert "parameters" in body, f"Response missing 'parameters': {body}"

        names = [entry.get("name") for entry in cast(List[Dict[str, Any]], body.get("parameters", []))]
        assert "temp_setpoint" in names, f"Expected temp_setpoint in parameters, got {names}"

        # Nothing has been set yet, so every parameter is at its config default (#273).
        sources = {entry.get("name"): entry.get("source") for entry in cast(List[Dict[str, Any]], body["parameters"])}
        assert set(sources.values()) == {"default"}, f"Expected every source to be default, got {sources}"

        # The startup log names each parameter at its default.
        for name in sources:
            self.assert_logged(f"Parameter '{name}' at config default")

    def test_update_parameter_valid(self) -> None:
        try:
            resp = requests.post(
                f"{self.base_url}/v0/parameters",
                json={"name": "temp_setpoint", "value": 30.0},
                timeout=2,
            )
        except requests.RequestException as err:
            raise AssertionError(f"POST /v0/parameters failed: {err}") from err

        assert resp.status_code == 200, f"Expected 200 from valid parameter update, got {resp.status_code}: {resp.text}"

        body = cast(Dict[str, Any], resp.json())
        value = body.get("parameter", {}).get("value")
        assert value == 30.0, f"Expected updated value 30.0, got {value}"

        listed = requests.get(f"{self.base_url}/v0/parameters", timeout=2).json()["parameters"]
        sources = {entry["name"]: entry.get("source") for entry in listed}
        assert sources.get("temp_setpoint") == "operator", f"Expected temp_setpoint source operator, got {sources}"
        assert sources.get("motor_duty_cycle") == "default", f"An unset parameter changed source: {sources}"

    def test_update_parameter_out_of_range(self) -> None:
        try:
            resp = requests.post(
                f"{self.base_url}/v0/parameters",
                json={"name": "temp_setpoint", "value": 100.0},
                timeout=2,
            )
        except requests.RequestException as err:
            raise AssertionError(f"POST /v0/parameters failed: {err}") from err

        assert resp.status_code != 200, "Expected out-of-range parameter update to be rejected"

        body = cast(Dict[str, Any], resp.json())
        status = cast(Dict[str, Any], body.get("status", {}))
        assert status.get("code") == "INVALID_ARGUMENT", f"Expected INVALID_ARGUMENT, got {body}"

    def test_idle_blocks_control_operations(self) -> None:
        self.set_mode("IDLE")
        self._wait_for_mode("IDLE")

        try:
            resp = requests.post(
                f"{self.base_url}/v0/call",
                json={
                    "provider_id": "sim0",
                    "device_id": "tempctl0",
                    "function_id": 3,
                    "args": {
                        "relay_index": {"type": "int64", "int64": 1},
                        "state": {"type": "bool", "bool": True},
                    },
                },
                timeout=5,
            )
        except requests.RequestException as err:
            raise AssertionError(f"Control operation request failed in IDLE: {err}") from err

        body = cast(Dict[str, Any], resp.json())
        status = cast(Dict[str, Any], body.get("status", {}))
        assert status.get("code") == "FAILED_PRECONDITION", (
            f"Expected FAILED_PRECONDITION for control call in IDLE mode, got: {body}"
        )

    def test_idle_allows_read_operations(self) -> None:
        self.set_mode("IDLE")
        self._wait_for_mode("IDLE")

        status_resp = requests.get(f"{self.base_url}/v0/runtime/status", timeout=5)
        assert status_resp.status_code == 200, f"Runtime status query failed in IDLE: {status_resp.status_code}"

        devices_resp = requests.get(f"{self.base_url}/v0/devices", timeout=5)
        assert devices_resp.status_code == 200, f"Device list query failed in IDLE: {devices_resp.status_code}"

        state_resp = requests.get(f"{self.base_url}/v0/state/sim0/tempctl0", timeout=5)
        assert state_resp.status_code == 200, f"State query failed in IDLE: {state_resp.status_code}"

        state_body = cast(Dict[str, Any], state_resp.json())
        assert "values" in state_body, f"State query missing values in IDLE: {state_body}"


AutomationCheck = Tuple[str, Callable[[AutomationTester], None]]

AUTOMATION_CHECKS: List[AutomationCheck] = [
    ("get_mode_when_automation_enabled", AutomationTester.test_get_mode_when_automation_enabled),
    ("mode_transition_manual_to_auto", AutomationTester.test_mode_transition_manual_to_auto),
    ("mode_transition_auto_to_manual", AutomationTester.test_mode_transition_auto_to_manual),
    ("mode_transition_manual_to_idle", AutomationTester.test_mode_transition_manual_to_idle),
    ("idle_blocks_control_operations", AutomationTester.test_idle_blocks_control_operations),
    ("idle_allows_read_operations", AutomationTester.test_idle_allows_read_operations),
    ("mode_transition_to_fault", AutomationTester.test_mode_transition_to_fault),
    ("invalid_transition_fault_to_auto", AutomationTester.test_invalid_transition_fault_to_auto),
    ("recovery_path_fault_to_manual_to_auto", AutomationTester.test_recovery_path_fault_to_manual_to_auto),
    ("invalid_mode_string", AutomationTester.test_invalid_mode_string),
    ("execution_status_idle_outside_auto", AutomationTester.test_execution_status_idle_outside_auto),
    ("preflight_finds_nothing_in_a_right_tree", AutomationTester.test_preflight_finds_nothing_in_a_right_tree),
    ("get_parameters", AutomationTester.test_get_parameters),
    ("update_parameter_valid", AutomationTester.test_update_parameter_valid),
    ("update_parameter_out_of_range", AutomationTester.test_update_parameter_out_of_range),
]


def assert_automation_disabled_returns_unavailable(
    runtime_path: Path,
    provider_path: Path,
    port: int,
    timeout: float = 30.0,
) -> None:
    """Validate mode APIs surface UNAVAILABLE when automation is disabled."""
    tester = AutomationTester(
        runtime_path,
        provider_path,
        port=port,
        timeout=timeout,
        automation_enabled=False,
    )
    try:
        tester.start_runtime()
        result = tester.get_mode()
        status = cast(Dict[str, Any], result.get("status", {}))
        assert status.get("code") == "UNAVAILABLE", f"Expected UNAVAILABLE when automation disabled, got {result}"
    finally:
        tester.cleanup()


def assert_preflight_names_a_wrong_function(
    runtime_path: Path, provider_path: Path, port: int, tmp_path: Path, timeout: float = 30.0
) -> None:
    """A function the device lacks is reported at startup, and AUTO is still accepted (#824)."""
    text = DEMO_TREE.read_text(encoding="utf-8")
    right = 'function_name="set_setpoint"'
    assert text.count(right) == 2
    tree = tmp_path / "wrong-function.xml"
    tree.write_text(text.replace(right, 'function_name="set_setpiont"', 1), encoding="utf-8")
    tester = AutomationTester(runtime_path, provider_path, port=port, timeout=timeout, behavior_tree=tree)
    try:
        tester.start_runtime()
        message = "Function not found: set_setpiont on device sim0/tempctl0"
        assert get_automation_status(tester.base_url)["preflight"] == {
            "finding_count": 1,
            "findings": [
                {
                    "device_handle": "sim0/tempctl0",
                    "function": "set_setpiont",
                    "signal_id": None,
                    "cause": "unknown_function",
                    "message": message,
                }
            ],
            "checked": {"calls": 2, "call_arguments": 1, "signals": 3},
            "not_checked": {"calls": 0, "call_arguments": 1, "signals": 0},
        }
        capture = tester.fixture.get_output_capture()
        logged = [line for line in (capture.get_all_output() if capture else "").splitlines() if message in line]
        assert len(logged) == 1 and "[ERROR]" in logged[0] and "SetTargetTemp25C" in logged[0], logged

        tester.set_mode("MANUAL")
        assert tester.set_mode("AUTO").get("mode") == "AUTO"
    finally:
        tester.cleanup()
