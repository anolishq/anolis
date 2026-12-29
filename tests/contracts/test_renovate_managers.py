"""Each custom manager in renovate.json still matches the pin it watches (#1058).

Renovate says nothing when a regex stops matching, so a reformatted line would
go stale unseen.
"""

from __future__ import annotations

import json
import re
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
MANAGERS = json.loads((ROOT / "renovate.json").read_text(encoding="utf-8"))["customManagers"]


def _regex(pattern: str) -> re.Pattern[str]:
    """A JavaScript regex as Python writes it; they differ here only in how a group is named."""
    return re.compile(re.sub(r"\(\?<(?=[A-Za-z])", "(?P<", pattern))


@pytest.fixture(scope="module")
def tracked() -> list[str]:
    listed = subprocess.run(["git", "ls-files"], cwd=ROOT, capture_output=True, text=True, check=True)
    return listed.stdout.splitlines()


@pytest.mark.parametrize("manager", MANAGERS, ids=[m["description"][:40] for m in MANAGERS])
def test_a_manager_matches_one_pin(manager: dict, tracked: list[str]) -> None:
    patterns = manager["managerFilePatterns"]
    # Without the slashes Renovate takes a pattern for a glob, and matches nothing.
    assert all(re.fullmatch(r"/.+/", p) for p in patterns), patterns
    files = [f for f in tracked if any(re.search(p[1:-1], f) for p in patterns)]
    assert len(files) == 1, f"{patterns} names {files}"
    text = (ROOT / files[0]).read_text(encoding="utf-8")
    pins = [m["currentValue"] for p in manager["matchStrings"] for m in _regex(p).finditer(text)]
    assert len(pins) == 1, f"matched {len(pins)} times in {files[0]}, not once"
    assert re.fullmatch(r"v?[0-9]+(\.[0-9]+)+", pins[0]), pins[0]
