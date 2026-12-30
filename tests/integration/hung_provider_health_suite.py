"""GET /v0/providers/health with a provider that is frozen while its session is idle (#454)."""

from __future__ import annotations

import signal
import time
from pathlib import Path
from typing import Any, Dict

import psutil
import requests

from tests.support.runtime_fixture import RuntimeFixture

TIMEOUT_MS = 15000


def check(runtime_path: Path, provider_path: Path, port: int) -> None:
    sim_config = Path(__file__).parent / "fixtures" / "provider-sim-default.yaml"
    config: Dict[str, Any] = {
        "runtime": {},
        "http": {"enabled": True, "bind": "127.0.0.1", "port": port},
        "providers": [
            {
                "id": provider_id,
                "command": str(provider_path),
                "args": ["--config", str(sim_config)],
                "timeout_ms": TIMEOUT_MS,
            }
            for provider_id in ("frozen", "well")
        ],
        # No poll while it is frozen, so that its session is idle.
        "polling": {"interval_ms": 60000},
        "telemetry": {"enabled": False},
        "automation": {"enabled": False},
        "logging": {"level": "info"},
    }
    fixture = RuntimeFixture(Path(runtime_path), Path(provider_path), http_port=port, config_dict=config)
    frozen = None

    def reported() -> Dict[str, bool]:
        reply = requests.get(f"http://127.0.0.1:{port}/v0/providers/health", timeout=60).json()
        return {entry["provider_id"]: entry["reported"] is not None for entry in reply["providers"]}

    try:
        assert fixture.start(wait_for_ready=True, provider_id="well", min_device_count=2, startup_timeout=30.0)
        assert fixture.process_info is not None
        assert reported() == {"frozen": True, "well": True}
        # Started in the order of the config.
        children = sorted(psutil.Process(fixture.process_info.pid).children(), key=lambda child: child.create_time())
        frozen = children[0]
        frozen.send_signal(signal.SIGSTOP)

        began = time.monotonic()
        assert reported() == {"frozen": False, "well": True}
        assert time.monotonic() - began < TIMEOUT_MS / 1000 / 2, "the reply waited for the frozen provider"
    finally:
        if frozen is not None:
            frozen.send_signal(signal.SIGCONT)
        fixture.cleanup()
