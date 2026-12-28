"""
Signal Handling Integration Test

Validates that the runtime gracefully handles SIGINT and SIGTERM signals
using async-signal-safe atomic flag pattern.

Tests:
1. SIGINT triggers clean shutdown (Ctrl+C simulation)
2. SIGTERM triggers clean shutdown (graceful termination)
3. No hangs or crashes during signal handling
4. Shutdown completes within reasonable timeout
5. A signal while providers are still starting stops them too (#559)

"""

from __future__ import annotations

import os
import re
import signal
import subprocess
import sys
import time
from pathlib import Path

import pytest
import yaml

from tests.support.runtime_fixture import RuntimeFixture


def test_signal_handling(
    runtime_path: str,
    provider_path: str,
    test_signal: signal.Signals,
    signal_name: str,
    port: int,
) -> None:
    """Verify runtime responds to signal and shuts down cleanly."""
    fixture_config = Path(__file__).parent / "fixtures" / "provider-sim-default.yaml"
    config = {
        "runtime": {},
        "http": {"enabled": True, "bind": "127.0.0.1", "port": port},
        "providers": [
            {
                "id": "sim",
                "command": str(provider_path).replace("\\", "/"),
                "args": ["--config", str(fixture_config).replace("\\", "/")],
            }
        ],
        "polling": {"interval_ms": 1000},
        "logging": {"level": "info"},
        "automation": {"enabled": False},
        "telemetry": {"enabled": False},
    }
    fixture = RuntimeFixture(Path(runtime_path), Path(provider_path), http_port=port, config_dict=config)

    try:
        assert fixture.start(), "Failed to start runtime"

        capture = fixture.get_output_capture()
        assert capture is not None, "No output capture available"

        if not capture.wait_for_marker("Runtime Ready", timeout=15):
            output_tail = capture.get_recent_output(80)
            raise AssertionError(f"Runtime did not become ready within 15s\nOutput tail:\n{output_tail}")

        time.sleep(0.5)

        proc_info = fixture.process_info
        assert proc_info is not None and proc_info.process is not None, "No process info available"
        proc = proc_info.process

        if sys.platform == "win32":
            proc.send_signal(signal.CTRL_BREAK_EVENT)
        else:
            proc.send_signal(test_signal)

        start_time = time.time()
        timeout = 5.0
        while time.time() - start_time < timeout:
            if not fixture.is_running():
                break
            time.sleep(0.1)

        assert not fixture.is_running(), f"Runtime hung after {signal_name} (timeout after 5s)"

        exit_code = proc.returncode if proc.returncode is not None else -1
        if sys.platform != "win32":
            # The reader thread may not have taken the last line yet.
            capture.wait_for_marker("Shutdown complete", timeout=2)
        output = capture.get_all_output()

        if sys.platform != "win32":
            # "Shutdown complete" is said once the shutdown has run (#1060).
            done = output.rfind("Shutdown complete")
            http_stop = output.find("[Runtime] Stopping HTTP server")
            assert done != -1, f"no 'Shutdown complete' after {signal_name}\n{capture.get_recent_output(40)}"
            assert http_stop != -1 and done > http_stop, (
                f"'Shutdown complete' came before the shutdown steps after {signal_name}\n"
                f"{capture.get_recent_output(40)}"
            )

        has_shutdown_msg = "Signal received" in output or "stopping" in output.lower() or "Shutting down" in output
        if has_shutdown_msg or exit_code == 0:
            return
        assert exit_code in [0, 255], f"Unexpected exit code after {signal_name}: {exit_code}"
    finally:
        fixture.cleanup()


def test_stop_during_startup(
    runtime_path: Path, provider_path: Path, test_signal: signal.Signals, port: int, tmp_path: Path
) -> None:
    """Stop the runtime while its second provider has yet to answer Hello.

    That provider ignores the end of its stdin, so only the runtime's own
    shutdown ends it. The first provider is up by then, and is stopped too.
    """
    if sys.platform == "win32":
        pytest.skip("uses /bin/sleep and POSIX signals")

    sim_config = Path(__file__).parent / "fixtures" / "provider-sim-default.yaml"
    config = {
        "runtime": {"data_dir": str(tmp_path / "data"), "startup_timeout_ms": 60000, "shutdown_timeout_ms": 1000},
        "http": {"enabled": True, "bind": "127.0.0.1", "port": port},
        "providers": [
            {"id": "sim", "command": str(provider_path), "args": ["--config", str(sim_config)]},
            {"id": "slow", "command": "/bin/sleep", "args": ["45"], "hello_timeout_ms": 30000},
        ],
    }
    config_path = tmp_path / "runtime.yaml"
    config_path.write_text(yaml.safe_dump(config))
    log_path = tmp_path / "runtime.log"

    def spawned() -> dict[str, int]:
        found = re.findall(r"\[(\w+)\] Process spawned successfully \(PID=(\d+)\)", log_path.read_text())
        return {provider: int(pid) for provider, pid in found}

    def alive(pid: int) -> bool:
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return False
        return True

    with log_path.open("w") as log:
        runtime = subprocess.Popen(
            [str(runtime_path), "--config", str(config_path)], stdout=log, stderr=subprocess.STDOUT
        )
    try:
        deadline = time.monotonic() + 15
        while "slow" not in spawned() and time.monotonic() < deadline:
            time.sleep(0.05)
        assert spawned().keys() == {"sim", "slow"}, f"both providers did not start\n{log_path.read_text()}"
        time.sleep(0.3)  # into the wait for Hello

        runtime.send_signal(test_signal)
        exit_code = runtime.wait(timeout=10)

        output = log_path.read_text()
        left = [provider for provider, pid in spawned().items() if alive(pid)]
        assert not left, f"still running after the runtime stopped: {left}\n{output}"
        assert exit_code == 0, f"exit code {exit_code}\n{output}"
        assert "[sim] Clean shutdown" in output, output
        assert "Shutdown complete" in output, output
        assert "Runtime Ready" not in output, output
    finally:
        if runtime.poll() is None:
            runtime.kill()
            runtime.wait()
        for pid in spawned().values():
            if alive(pid):
                os.kill(pid, signal.SIGKILL)
