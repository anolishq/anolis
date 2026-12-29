"""The committed node model holds to its contract, and docs/automation-nodes.md to the model (#817)."""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
MODEL = "schemas/automation/node-model.xml"
PAGE = "docs/automation-nodes.md"
VALIDATOR = "tests/contracts/node-model/validate-node-model.py"
GENERATOR = "tools/node-model-docs.py"


@pytest.fixture
def checkout(tmp_path: Path) -> Path:
    for name in (MODEL, PAGE, VALIDATOR, GENERATOR):
        (tmp_path / name).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(ROOT / name, tmp_path / name)
    return tmp_path


def _run(checkout: Path, script: str, *args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run([sys.executable, str(checkout / script), *args], capture_output=True, text=True, check=False)


def _replace(file: Path, old: str, new: str) -> None:
    text = file.read_text(encoding="utf-8")
    assert old in text
    file.write_text(text.replace(old, new, 1), encoding="utf-8")


def test_the_page_is_what_the_model_gives() -> None:
    result = _run(ROOT, GENERATOR, "--check")
    assert result.returncode == 0, result.stderr


@pytest.mark.parametrize("name", [MODEL, PAGE])
def test_a_change_to_either_alone_fails_the_page_check(checkout: Path, name: str) -> None:
    _replace(checkout / name, "Signal identifier", "Signal name")
    result = _run(checkout, GENERATOR, "--check")
    assert result.returncode == 1
    assert "run python3 tools/node-model-docs.py" in result.stderr
    assert _run(checkout, GENERATOR).returncode == 0
    assert _run(checkout, GENERATOR, "--check").returncode == 0


def test_the_model_holds_to_its_structure() -> None:
    result = _run(ROOT, VALIDATOR)
    assert result.returncode == 0, result.stdout


@pytest.mark.parametrize(
    ("old", "new", "message"),
    [
        ('name="args"', 'name="zargs"', "CallDevice: ports are not inputs then outputs"),
        ('name="json"', 'name="arg1_str"', "BuildArgsJson: ports are not inputs then outputs"),
        ('ID="CallDevice"', 'ID="ZCallDevice"', "nodes are not in order of name"),
        ("Condition", "Test", "not XML"),
        ("TreeNodesModel", "Models", "not XML"),
        (">Signal identifier<", "><", "lacks a name, a type or a description"),
    ],
)
def test_a_model_out_of_contract_fails(checkout: Path, old: str, new: str, message: str) -> None:
    _replace(checkout / MODEL, old, new)
    result = _run(checkout, VALIDATOR)
    assert result.returncode == 1
    assert message in result.stdout


def test_a_runtime_that_prints_another_model_fails(checkout: Path) -> None:
    runtime = checkout / "runtime"
    runtime.write_text(f'#!/bin/sh\ncat "{checkout / MODEL}"\n', encoding="utf-8")
    runtime.chmod(0o755)
    assert _run(checkout, VALIDATOR, "--runtime-bin", str(runtime)).returncode == 0
    runtime.write_text(f'#!/bin/sh\ncat "{checkout / MODEL}"\necho\n', encoding="utf-8")
    result = _run(checkout, VALIDATOR, "--runtime-bin", str(runtime))
    assert result.returncode == 1
    assert "prints another model" in result.stdout
