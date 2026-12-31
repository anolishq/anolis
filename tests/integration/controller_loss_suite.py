"""Heartbeats against a real runtime and provider-sim (#987).

Two simulators. `watcher` watches for the loss of the runtime, with a short
heartbeat timeout. The behavior tree calls `slow` on every tick, and latency
injected there makes the tick take long, or wait for another client's call,
while the watcher's polls go on.
"""

from __future__ import annotations

import threading
import time
from pathlib import Path
from typing import Any, Callable, Dict, List, Tuple

import requests

from tests.support.api_helpers import assert_http_available
from tests.support.runtime_fixture import RuntimeFixture

LOSS_LINE = "reports the loss of its controller"
OBSERVES_LINE = "Provider 'watcher' reports when no heartbeat has come for"
STALL_LINE = "No heartbeat goes to provider 'watcher': the behavior tree has made no progress for"

TREE = """<?xml version="1.0"?>
<root BTCPP_format="4">
  <BehaviorTree ID="Main">
    <CallDevice device_handle="slow/relayio0" function_name="set_relay_ch1" args='json:{"enabled": true}'/>
  </BehaviorTree>
</root>
"""


class ControllerLossTester:
    """An automation machine with one provider that watches the runtime and one the tree calls."""

    def __init__(
        self,
        runtime_path: Path,
        provider_path: Path,
        port: int,
        directory: Path,
        *,
        heartbeat_timeout_ms: int,
        progress_timeout_ms: int,
        slow_timeout_ms: int,
    ):
        self.base_url = f"http://127.0.0.1:{port}"
        tree = directory / "tree.xml"
        tree.write_text(TREE, encoding="utf-8")
        sim_config = Path(__file__).parent / "fixtures" / "provider-sim-default.yaml"

        def sim(provider_id: str, timeout_ms: int, controller_loss: Dict[str, Any]) -> Dict[str, Any]:
            return {
                "id": provider_id,
                "command": str(provider_path).replace("\\", "/"),
                "args": ["--config", str(sim_config).replace("\\", "/")],
                "timeout_ms": timeout_ms,
                "controller_loss": controller_loss,
            }

        relay_off = {"device_handle": "slow/relayio0", "function_name": "set_relay_ch1", "args": {"enabled": False}}
        config: Dict[str, Any] = {
            "runtime": {},
            "http": {"enabled": True, "bind": "127.0.0.1", "port": port},
            "providers": [
                sim(
                    "watcher",
                    5000,
                    {"heartbeat_timeout_ms": heartbeat_timeout_ms, "progress_timeout_ms": progress_timeout_ms},
                ),
                sim("slow", slow_timeout_ms, {"policy": "disabled"}),
            ],
            "polling": {"interval_ms": 200},
            "telemetry": {"enabled": False},
            "automation": {
                "enabled": True,
                "behavior_tree": str(tree).replace("\\", "/"),
                "manual_gating_policy": "OVERRIDE",
                "mode_transition_hooks": {"before_transition": [{"to": "FAULT", "calls": [relay_off]}]},
            },
            "safety": {"safe_state": {"hooks": [relay_off]}, "on_startup": "leave"},
            "logging": {"level": "info"},
        }
        self.fixture = RuntimeFixture(Path(runtime_path), Path(provider_path), http_port=port, config_dict=config)

    def start_runtime(self) -> None:
        started = self.fixture.start(wait_for_ready=True, provider_id="slow", min_device_count=2, startup_timeout=30.0)
        assert started and assert_http_available(self.base_url, timeout=30.0), self.log()[-6000:]
        for mode in ("MANUAL", "AUTO"):
            response = requests.post(f"{self.base_url}/v0/mode", json={"mode": mode}, timeout=10)
            assert response.status_code == 200, response.text
        self.wait_for(OBSERVES_LINE)

    def cleanup(self) -> None:
        self.fixture.cleanup()

    def log(self) -> str:
        capture = self.fixture.get_output_capture()
        return capture.get_all_output() if capture else "(no output capture)"

    def wait_for(self, line: str, timeout: float = 10.0) -> None:
        deadline = time.monotonic() + timeout
        while line not in self.log():
            assert time.monotonic() < deadline, f"no {line!r} in the log:\n{self.log()[-6000:]}"
            time.sleep(0.05)

    def call(self, device_id: str, function: str, args: Dict[str, Any], timeout: float = 30.0) -> None:
        capabilities = requests.get(f"{self.base_url}/v0/devices/slow/{device_id}/capabilities", timeout=10).json()
        function_id = next(
            entry["function_id"] for entry in capabilities["capabilities"]["functions"] if entry["name"] == function
        )
        response = requests.post(
            f"{self.base_url}/v0/call",
            json={"provider_id": "slow", "device_id": device_id, "function_id": function_id, "args": args},
            timeout=timeout,
        )
        assert response.status_code == 200, response.text

    def inject_latency(self, device_id: str, latency_ms: int) -> None:
        self.call(
            "chaos_control",
            "inject_call_latency",
            {
                "device_id": {"type": "string", "string": device_id},
                "latency_ms": {"type": "int64", "int64": latency_ms},
            },
        )

    def watcher_read_at_ms(self) -> int:
        state = requests.get(f"{self.base_url}/v0/state/watcher/relayio0", timeout=10).json()
        return max(int(value["timestamp_epoch_ms"]) for value in state["values"])


def check_a_stalled_tick_is_reported_while_polls_go_on(tester: ControllerLossTester) -> None:
    """The tick waits behind many calls of other clients, for longer than one exchange may take."""
    tester.inject_latency("motorctl0", 1200)
    read_before = tester.watcher_read_at_ms()
    motor_off = {"motor_index": {"type": "int64", "int64": 1}, "duty": {"type": "double", "double": 0.0}}
    others = [
        threading.Thread(target=tester.call, args=("motorctl0", "set_motor_duty", motor_off, 60.0)) for _ in range(12)
    ]
    for other in others:
        other.start()
    try:
        tester.wait_for(STALL_LINE, timeout=20.0)
        assert LOSS_LINE not in tester.log(), "a loss before the heartbeat timeout ran out"
        time.sleep(1.0)
        assert tester.watcher_read_at_ms() > read_before + 1000, "the watcher's polls stopped"
    finally:
        for other in others:
            other.join()
    # The heartbeat that ends the silence carries the report.
    tester.wait_for(LOSS_LINE)
    assert tester.log().count(LOSS_LINE) == 1
    mode = requests.get(f"{tester.base_url}/v0/mode", timeout=10).json()["mode"]
    assert mode == "AUTO", "a report changes nothing in the runtime"


def check_a_healthy_runtime_reports_no_loss(tester: ControllerLossTester) -> None:
    """Neither ordinary ticks nor slow exchanges within their time are a loss."""
    time.sleep(6.0)
    # The tree's own call now takes longer than the heartbeat timeout.
    tester.inject_latency("relayio0", 4500)
    time.sleep(12.0)
    # So does another client's, while the tree waits behind it.
    tester.inject_latency("motorctl0", 6000)
    motor_off = {"motor_index": {"type": "int64", "int64": 1}, "duty": {"type": "double", "double": 0.0}}
    tester.call("motorctl0", "set_motor_duty", motor_off, 60.0)
    log = tester.log()
    assert LOSS_LINE not in log, log[-6000:]
    assert STALL_LINE not in log, log[-6000:]


# Each check's timeouts. The stalled tick must outlast one exchange of `slow`, so
# that one's are short; the healthy one has room for a slow host.
CONTROLLER_LOSS_CHECKS: List[Tuple[str, Callable[[ControllerLossTester], None], Dict[str, int]]] = [
    (
        "a_stalled_tick_is_reported_while_polls_go_on",
        check_a_stalled_tick_is_reported_while_polls_go_on,
        {"heartbeat_timeout_ms": 1500, "progress_timeout_ms": 500, "slow_timeout_ms": 2500},
    ),
    (
        "a_healthy_runtime_reports_no_loss",
        check_a_healthy_runtime_reports_no_loss,
        {"heartbeat_timeout_ms": 3000, "progress_timeout_ms": 1500, "slow_timeout_ms": 20000},
    ),
]
