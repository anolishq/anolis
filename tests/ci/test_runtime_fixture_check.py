"""The integration fixture's inventory check (#1131), with stand-ins for the runtime.

A runtime built with ANOLIS_CHECK_INVENTORY writes a difference marker and
aborts when a kept answer differs from a fresh one. The fixture must fail the
test then, and when the runtime dies on a signal the fixture did not send,
since an abort on the polling thread can come after the test's last assertion.
"""

from __future__ import annotations

import pathlib
import sys
import time

import pytest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[2]))

from tests.support.runtime_fixture import RuntimeFixture  # noqa: E402

pytestmark = pytest.mark.skipif(sys.platform == "win32", reason="the stand-ins are POSIX shell scripts")


def stand_in(tmp_path: pathlib.Path, name: str, body: str) -> pathlib.Path:
    script = tmp_path / name
    script.write_text("#!/bin/sh\n" + body, encoding="utf-8")
    script.chmod(0o755)
    return script


def run_and_clean_up(runtime: pathlib.Path) -> None:
    fixture = RuntimeFixture(runtime, runtime, http_port=1)
    assert fixture.start()
    time.sleep(0.5)
    fixture.cleanup()


def test_a_difference_marker_fails_the_test(tmp_path: pathlib.Path) -> None:
    runtime = stand_in(
        tmp_path,
        "difference.sh",
        "printf 'plan\\nkept:  a\\nfresh: b\\n' > \"$ANOLIS_CHECK_INVENTORY_DIR/difference-1\"\nkill -ABRT $$\n",
    )
    with pytest.raises(AssertionError, match="inventory check failed:\nplan"):
        run_and_clean_up(runtime)


def test_a_signal_the_fixture_did_not_send_fails_the_test(tmp_path: pathlib.Path) -> None:
    runtime = stand_in(tmp_path, "crash.sh", "kill -SEGV $$\n")
    with pytest.raises(AssertionError, match="exited on signal 11, which the fixture did not send"):
        run_and_clean_up(runtime)


def test_a_clean_exit_passes(tmp_path: pathlib.Path) -> None:
    run_and_clean_up(stand_in(tmp_path, "clean.sh", "exit 0\n"))


def test_a_runtime_the_fixture_stops_passes(tmp_path: pathlib.Path) -> None:
    run_and_clean_up(stand_in(tmp_path, "sleeper.sh", "exec sleep 30\n"))
