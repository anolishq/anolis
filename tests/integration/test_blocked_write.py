"""A call larger than the pipe to a provider that is frozen, then a stop and a shutdown (#1232)."""

from __future__ import annotations

import signal
import sys
import time
from collections.abc import Iterator
from pathlib import Path
from typing import Any

import psutil
import pytest
import requests

from tests.support.runtime_fixture import RuntimeFixture

TIMEOUT_MS = 1000
# The pipe to a provider holds 64 KiB.
LARGER_THAN_THE_PIPE = 300_000

pytestmark = [
    pytest.mark.integration,
    pytest.mark.timeout(120),
    pytest.mark.skipif(sys.platform == "win32", reason="freezes a provider with SIGSTOP"),
]


def _set_mode(provider_id: str, mode: str) -> dict[str, Any]:
    return {
        "provider_id": provider_id,
        "device_id": "tempctl0",
        "function_id": 1,
        "args": {"mode": {"type": "string", "string": mode}},
    }


@pytest.fixture
def machine(runtime_exe: Path, provider_exe: Path, unique_port: int) -> Iterator[RuntimeFixture]:
    sim_config = Path(__file__).parent / "fixtures" / "provider-sim-default.yaml"
    config: dict[str, Any] = {
        "http": {"enabled": True, "bind": "127.0.0.1", "port": unique_port},
        # Started in this order, and the stop calls "frozen" first.
        "providers": [
            {
                "id": provider_id,
                "command": str(provider_exe),
                "args": ["--config", str(sim_config)],
                "timeout_ms": TIMEOUT_MS,
            }
            for provider_id in ("frozen", "well")
        ],
        "polling": {"interval_ms": 200},
        "telemetry": {"enabled": False},
        "automation": {"enabled": False},
        "safety": {
            "safe_state": {
                "hooks": [
                    {"device_handle": f"{provider_id}/tempctl0", "function_name": "set_mode", "args": {"mode": "open"}}
                    for provider_id in ("frozen", "well")
                ]
            }
        },
    }
    fixture = RuntimeFixture(runtime_exe, provider_exe, http_port=unique_port, config_dict=config)
    try:
        assert fixture.start(wait_for_ready=True, provider_id="well", min_device_count=2, startup_timeout=30.0)
        yield fixture
    finally:
        fixture.cleanup()


def _mode_of(base_url: str, provider_id: str) -> str:
    state = requests.get(f"{base_url}/v0/state/{provider_id}/tempctl0", timeout=5).json()
    return str(next(v["value"]["string"] for v in state["values"] if v["signal_id"] == "control_mode"))


def test_a_call_to_a_frozen_provider_ends_and_so_do_the_stop_and_the_shutdown(machine: RuntimeFixture) -> None:
    base_url = machine.base_url
    requests.post(f"{base_url}/v0/call", json=_set_mode("well", "closed"), timeout=10).raise_for_status()
    deadline = time.monotonic() + 10
    while _mode_of(base_url, "well") != "closed":
        assert time.monotonic() < deadline
        time.sleep(0.1)

    assert machine.process_info is not None
    runtime = psutil.Process(machine.process_info.pid)
    frozen = min(runtime.children(), key=lambda child: child.create_time())
    frozen.send_signal(signal.SIGSTOP)
    try:
        call = requests.post(f"{base_url}/v0/call", json=_set_mode("frozen", "x" * LARGER_THAN_THE_PIPE), timeout=20)
        assert call.status_code == 503, call.text
        providers = requests.get(f"{base_url}/v0/runtime/status", timeout=5).json()["providers"]
        assert {p["provider_id"]: p["state"] for p in providers} == {"frozen": "UNAVAILABLE", "well": "AVAILABLE"}

        requests.post(f"{base_url}/v0/estop", json={}, timeout=20).raise_for_status()
        deadline = time.monotonic() + 10
        while _mode_of(base_url, "well") != "open":
            assert time.monotonic() < deadline, "the stop did not reach the healthy provider"
            time.sleep(0.1)

        runtime.terminate()
        runtime.wait(timeout=20)
    finally:
        if frozen.is_running():
            frozen.send_signal(signal.SIGCONT)
