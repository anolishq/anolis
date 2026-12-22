"""Every operation of the HTTP contract is held by both static validators (#583)."""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

import yaml

ROOT = Path(__file__).resolve().parents[2]
SPEC = "schemas/http/runtime-http.openapi.v0.yaml"
HTTP = "tests/contracts/runtime-http"
METHODS = {"get", "post", "put", "patch", "delete", "head", "options"}


def _copy(tmp_path: Path) -> tuple[Path, Path]:
    for name in (SPEC, HTTP):
        (tmp_path / name).parent.mkdir(parents=True, exist_ok=True)
    shutil.copy(ROOT / SPEC, tmp_path / SPEC)
    shutil.copytree(ROOT / HTTP, tmp_path / HTTP)
    return tmp_path / SPEC, tmp_path / HTTP / "examples/manifest.yaml"


def _run(root: Path, validator: str) -> subprocess.CompletedProcess[str]:
    script = root / HTTP / f"validate-runtime-http-{validator}.py"
    return subprocess.run([sys.executable, str(script)], capture_output=True, text=True, check=False)


def _operations(spec: Path) -> list[tuple[str, str]]:
    paths = yaml.safe_load(spec.read_text(encoding="utf-8"))["paths"]
    return [(method, path) for path, item in paths.items() for method in item if method in METHODS]


def _unreported(stdout: str, operations: list[tuple[str, str]]) -> list[tuple[str, str]]:
    """Those of the operations that no failure line ends with."""
    lines = [line for line in stdout.splitlines() if line.startswith("  - [")]
    return [(m, p) for m, p in operations if not any(line.endswith(f"{m.upper()} {p}") for line in lines)]


def test_losing_or_adding_an_operation_fails_the_openapi_validator(tmp_path: Path) -> None:
    spec, _ = _copy(tmp_path)
    assert _run(tmp_path, "openapi").returncode == 0
    document = yaml.safe_load(spec.read_text(encoding="utf-8"))
    operations = _operations(spec)
    for method, path in operations:
        del document["paths"][path][method]
    del document["paths"]["/v0/estop"]  # a whole path, not only its methods
    document["paths"]["/v0/mode"]["delete"] = {"responses": {}}
    document["paths"]["/v0/mode"]["options"] = {"responses": {}}
    spec.write_text(yaml.safe_dump(document), encoding="utf-8")
    result = _run(tmp_path, "openapi")
    assert result.returncode == 1
    assert _unreported(result.stdout, [*operations, ("delete", "/v0/mode"), ("options", "/v0/mode")]) == []


def test_a_path_with_nothing_under_it_is_reported_not_a_crash(tmp_path: Path) -> None:
    spec, _ = _copy(tmp_path)
    document = yaml.safe_load(spec.read_text(encoding="utf-8"))
    document["paths"]["/v0/estop"] = None
    spec.write_text(yaml.safe_dump(document), encoding="utf-8")
    for validator in ("openapi", "examples"):
        result = _run(tmp_path, validator)
        assert result.returncode == 1, validator
        assert "Traceback" not in result.stderr, result.stderr


def test_losing_every_example_of_an_operation_fails_the_examples_validator(tmp_path: Path) -> None:
    spec, manifest = _copy(tmp_path)
    examples = yaml.safe_load(manifest.read_text(encoding="utf-8"))["examples"]
    assert _run(tmp_path, "examples").returncode == 0
    # An empty manifest is refused as a whole, so one example stays in each run.
    for kept in (examples[0], examples[-1]):
        manifest.write_text(yaml.safe_dump({"examples": [kept]}), encoding="utf-8")
        result = _run(tmp_path, "examples")
        assert result.returncode == 1
        assert _unreported(result.stdout, _operations(spec)) == [(kept["method"].lower(), kept["path"])]
