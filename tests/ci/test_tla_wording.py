"""Tests for tla/check.py --wording-only, on small git checkouts without Java."""

from __future__ import annotations

import os
import pathlib
import shutil
import subprocess
import sys

SCRIPT = pathlib.Path(__file__).resolve().parents[2] / "tla" / "check.py"


def run(root: pathlib.Path, markdown: str) -> subprocess.CompletedProcess[str]:
    (root / "tla").mkdir()
    shutil.copy(SCRIPT, root / "tla" / "check.py")
    (root / "notes.md").write_text(markdown, encoding="utf-8")
    subprocess.run(["git", "init", "-q", str(root)], check=True)
    subprocess.run(["git", "-C", str(root), "add", "-A"], check=True)
    # Only git on PATH: the wording check must not need Java.
    bin_dir = root / "bin"
    bin_dir.mkdir()
    (bin_dir / "git").symlink_to(shutil.which("git") or "/usr/bin/git")
    env = {**os.environ, "PATH": str(bin_dir)}
    return subprocess.run(
        [sys.executable, str(root / "tla" / "check.py"), "--wording-only"],
        capture_output=True,
        text=True,
        check=False,
        env=env,
    )


def test_plain_wording_passes(tmp_path: pathlib.Path) -> None:
    result = run(tmp_path, "A bounded model of mode dispatch.\n")
    assert result.returncode == 0, result.stderr
    assert "wording check passed" in result.stdout


def test_overclaim_fails(tmp_path: pathlib.Path) -> None:
    result = run(tmp_path, "Mode dispatch is provably correct.\n")
    assert result.returncode == 1
    assert "notes.md says 'provably'" in result.stderr
