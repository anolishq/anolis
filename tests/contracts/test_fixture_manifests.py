"""The runtime-config and machine-profile validators hold their manifest to the fixtures on disk (#589)."""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
CONTRACTS = {
    "runtime-config": ("validate-runtime-configs.py", "invalid/runtime"),
    "machine-profile": ("validate-machine-profiles.py", "invalid/references"),
}


@pytest.fixture(params=CONTRACTS)
def contract(request: pytest.FixtureRequest, tmp_path: Path) -> Path:
    """A copy with no core/, as in a release bundle, so that no runtime is needed."""
    shutil.copytree(ROOT / "schemas", tmp_path / "schemas")
    return Path(shutil.copytree(ROOT / "tests/contracts" / request.param, tmp_path / "tests/contracts" / request.param))


def _run(contract: Path) -> subprocess.CompletedProcess[str]:
    validator = contract / CONTRACTS[contract.name][0]
    return subprocess.run([sys.executable, str(validator)], capture_output=True, text=True, check=False)


def _entry(contract: Path, name: str, expect: str) -> str:
    return f"  - file: tests/contracts/{contract.name}/{name}\n    expect: {expect}\n"


def test_the_manifest_matches(contract: Path) -> None:
    result = _run(contract)
    assert result.returncode == 0, result.stdout + result.stderr


@pytest.mark.parametrize(
    "text", [None, "", "fixtures: 3\n", "fixtures: []\n", "fixtures: [\n", "fixtures:\n  - valid\n"]
)
def test_a_missing_or_malformed_manifest_fails(contract: Path, text: str | None) -> None:
    manifest = contract / "manifest.yaml"
    manifest.unlink() if text is None else manifest.write_text(text, encoding="utf-8")
    result = _run(contract)
    assert result.returncode == 1
    assert "manifest.yaml" in result.stdout + result.stderr
    assert "Traceback" not in result.stderr


def test_each_disagreement_fails(contract: Path) -> None:
    manifest = contract / "manifest.yaml"
    original = manifest.read_text(encoding="utf-8")
    first = "valid/01-minimal.yaml"
    entry = _entry(contract, first, "valid")
    assert original.count(entry) == 1
    last_kind = CONTRACTS[contract.name][1]
    cases = {
        original + _entry(contract, "valid/99-none.yaml", "valid"): "no such fixture",
        original + entry: "listed more than once",
        original.replace(entry, _entry(contract, first, "bogus")): "expect 'bogus'",
        original.replace(entry, _entry(contract, first, last_kind)): f"expect '{last_kind}'",
    }
    for text, message in cases.items():
        manifest.write_text(text, encoding="utf-8")
        result = _run(contract)
        assert result.returncode == 1, message
        assert message in result.stdout


def test_a_fixture_in_no_manifest_entry_fails(contract: Path) -> None:
    for kind in ("valid", "invalid/schema", CONTRACTS[contract.name][1]):
        source = sorted((contract / kind).glob("*.yaml"))[0]
        extra = source.with_name("98-unlisted.yaml")
        shutil.copy(source, extra)
        result = _run(contract)
        extra.unlink()
        assert result.returncode == 1
        assert f"{kind}/98-unlisted.yaml: not listed in manifest.yaml" in result.stdout


def test_a_listed_fixture_that_is_gone_fails(contract: Path) -> None:
    """What a bundle that lost a fixture looks like."""
    sorted((contract / "valid").glob("*.yaml"))[-1].unlink()
    result = _run(contract)
    assert result.returncode == 1
    assert "no such fixture" in result.stdout
