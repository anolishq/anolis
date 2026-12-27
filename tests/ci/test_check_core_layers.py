"""Tests for .ci/check-core-layers.py (#1080), on small git checkouts."""

from __future__ import annotations

import pathlib
import subprocess
import sys

import pytest

SCRIPT = pathlib.Path(__file__).resolve().parents[2] / ".ci" / "check-core-layers.py"


def checkout(root: pathlib.Path, files: dict[str, str]) -> pathlib.Path:
    for name, text in files.items():
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
    subprocess.run(["git", "init", "-q", str(root)], check=True)
    subprocess.run(["git", "-C", str(root), "add", "-A"], check=True)
    return root


def run(root: pathlib.Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run([sys.executable, str(SCRIPT), str(root)], capture_output=True, text=True, check=False)


BASE = {
    "core/logging/logger.hpp": "#pragma once\n",
    "core/control/router.hpp": '#pragma once\n#include "logging/logger.hpp"\n',
    "core/runtime/config.hpp": "#pragma once\n",
}


def test_includes_of_earlier_folders_pass(tmp_path: pathlib.Path) -> None:
    files = dict(BASE)
    files["core/runtime/runtime.cpp"] = '#include "control/router.hpp"\n#include "config.hpp"\n#include <vector>\n'
    result = run(checkout(tmp_path, files))
    assert result.returncode == 0, result.stdout


@pytest.mark.parametrize(
    ("name", "text", "message"),
    [
        ("core/control/router.cpp", '#include "runtime/config.hpp"\n', "core/control includes core/runtime"),
        ("core/control/router.cpp", '#include "../runtime/config.hpp"\n', "core/control includes core/runtime"),
        ("core/control/inline.ipp", '#include "runtime/config.hpp"\n', "core/control includes core/runtime"),
        ("core/control/router.cpp", "#include <runtime/config.hpp>\n", "names core/"),
        ("core/control/router.cpp", "#include CONFIG_HEADER\n", "of a macro"),
        ("core/extras/x.cpp", "", "core/extras is not in ORDER"),
        ("core/version.hpp", '#include "logging/logger.hpp"\n', "directly in core/ includes core/logging"),
    ],
    ids=["later-folder", "relative-path", "other-extension", "angle-brackets", "macro", "unknown-folder", "root-file"],
)
def test_refused(tmp_path: pathlib.Path, name: str, text: str, message: str) -> None:
    files = dict(BASE)
    files[name] = text
    result = run(checkout(tmp_path, files))
    assert result.returncode == 1, result.stdout
    assert message in result.stdout, result.stdout
    assert name in result.stdout, result.stdout


def test_a_refusal_names_the_line(tmp_path: pathlib.Path) -> None:
    files = dict(BASE)
    files["core/control/router.cpp"] = '// first\n  #  include "runtime/config.hpp"  // a later folder\n'
    result = run(checkout(tmp_path, files))
    assert result.returncode == 1, result.stdout
    assert "core/control/router.cpp:2: core/control includes core/runtime" in result.stdout, result.stdout


@pytest.mark.parametrize("prefix", [b"\xef\xbb\xbf", b"// caf\xe9\n"], ids=["byte-order-mark", "not-utf-8"])
def test_an_encoding_does_not_hide_an_include(tmp_path: pathlib.Path, prefix: bytes) -> None:
    root = checkout(tmp_path, dict(BASE))
    (root / "core/control/router.cpp").write_bytes(prefix + b'#include "runtime/config.hpp"\n')
    subprocess.run(["git", "-C", str(root), "add", "-A"], check=True)
    result = run(root)
    assert result.returncode == 1, result.stdout
    assert "core/control includes core/runtime" in result.stdout, result.stdout


def test_cmake_and_markdown_are_not_read(tmp_path: pathlib.Path) -> None:
    files = dict(BASE)
    files["core/CMakeLists.txt"] = "#include runtime/config.hpp\n"
    files["core/control/README.md"] = '#include "runtime/config.hpp"\n'
    result = run(checkout(tmp_path, files))
    assert result.returncode == 0, result.stdout


def test_an_untracked_file_is_not_read(tmp_path: pathlib.Path) -> None:
    root = checkout(tmp_path, dict(BASE))
    (root / "core/control/stray.cpp").write_text('#include "runtime/config.hpp"\n', encoding="utf-8")
    result = run(root)
    assert result.returncode == 0, result.stdout
