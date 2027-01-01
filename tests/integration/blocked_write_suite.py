"""A call larger than the pipe to a provider that is frozen, with a stop and a shutdown (#1232)."""

from __future__ import annotations

import signal
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from typing import Any

import psutil
import requests

from tests.support.runtime_fixture import RuntimeFixture

TIMEOUT_MS = 1000
# The pipe to a provider holds 64 KiB.
LARGER_THAN_THE_PIPE = 300_000


def _call(base_url: str, provider_id: str, mode: str) -> requests.Response:
    body = {
        "provider_id": provider_id,
        "device_id": "tempctl0",
        "function_id": 1,
        "args": {"mode": {"type": "string", "string": mode}},
    }
    return requests.post(f"{base_url}/v0/call", json=body, timeout=20)


def _wait_for_mode(base_url: str, provider_id: str, mode: str) -> None:
    deadline = time.monotonic() + 10
    while True:
        state = requests.get(f"{base_url}/v0/state/{provider_id}/tempctl0", timeout=5).json()
        now = next(v["value"]["string"] for v in state["values"] if v["signal_id"] == "control_mode")
        if now == mode:
            return
        assert time.monotonic() < deadline, f"{provider_id} is {now}, not {mode}"
        time.sleep(0.1)


def check(runtime_path: Path, provider_path: Path, port: int, *, stop_during_the_write: bool) -> None:
    sim_config = Path(__file__).parent / "fixtures" / "provider-sim-default.yaml"
    config: dict[str, Any] = {
        "http": {"enabled": True, "bind": "127.0.0.1", "port": port},
        # Started in this order, and the stop calls "frozen" first.
        "providers": [
            {
                "id": provider_id,
                "command": str(provider_path),
                "args": ["--config", str(sim_config)],
                "timeout_ms": TIMEOUT_MS,
            }
            for provider_id in ("frozen", "well")
        ],
        # No poll while it is frozen: one could have its turn when the call comes.
        "polling": {"interval_ms": 60000},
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
    fixture = RuntimeFixture(runtime_path, provider_path, http_port=port, config_dict=config)
    frozen = None
    try:
        assert fixture.start(wait_for_ready=True, provider_id="well", min_device_count=2, startup_timeout=30.0)
        base_url = fixture.base_url
        _call(base_url, "well", "closed").raise_for_status()
        _wait_for_mode(base_url, "well", "closed")

        assert fixture.process_info is not None
        runtime = psutil.Process(fixture.process_info.pid)
        frozen = min(runtime.children(), key=lambda child: child.create_time())
        frozen.send_signal(signal.SIGSTOP)

        with ThreadPoolExecutor() as pool:
            call = pool.submit(_call, base_url, "frozen", "x" * LARGER_THAN_THE_PIPE)
            if stop_during_the_write:
                time.sleep(TIMEOUT_MS / 1000 * 0.3)
                assert not call.done()
            else:
                call.result()
            requests.post(f"{base_url}/v0/estop", json={}, timeout=20).raise_for_status()
            _wait_for_mode(base_url, "well", "open")
            reply = call.result()

        assert reply.status_code == 503, reply.text
        assert "Failed to write request" in reply.text, "the call never got to the write"
        assert reply.json()["may_have_run"] is False, reply.text
        providers = requests.get(f"{base_url}/v0/runtime/status", timeout=5).json()["providers"]
        assert {p["provider_id"]: p["state"] for p in providers} == {"frozen": "UNAVAILABLE", "well": "AVAILABLE"}

        runtime.terminate()
        runtime.wait(timeout=20)
    finally:
        if frozen is not None and frozen.is_running():
            frozen.send_signal(signal.SIGCONT)
        fixture.cleanup()
