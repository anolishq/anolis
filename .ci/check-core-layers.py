#!/usr/bin/env python3
"""Refuse an include in core/ that points to a later folder (#1080).

    check-core-layers.py [<checkout>]

The folders of core/ are ordered, lowest first, in ORDER. A file may include
its own folder and earlier ones, never a later one, so the folders cannot
include each other in a loop. Files directly in core/ come first and include
nothing from a folder. A new folder goes into ORDER in the same change, where
review sees it. Exits 1 with file and line for each refusal.
"""

from __future__ import annotations

import pathlib
import re
import subprocess
import sys

ROOT = "(core/)"
ORDER = [
    ROOT,
    "values",
    "logging",
    "events",
    "provider",
    "registry",
    "state",
    "control",
    "automation",
    "health",
    "telemetry",
    "runs",
    "http",
    "runtime",
    "src",
]
SKIPPED = re.compile(r"(^|/)(CMakeLists\.txt|[^/]*\.cmake|[^/]*\.md)$")
INCLUDE = re.compile(r"^\s*#\s*include\b\s*(.*)$")


def module_of(core: pathlib.Path, file: pathlib.Path) -> str:
    parts = file.relative_to(core).parts
    return parts[0] if len(parts) > 1 else ROOT


def check(checkout: pathlib.Path) -> list[str]:
    core = checkout / "core"
    listed = subprocess.run(
        ["git", "-C", str(checkout), "ls-files", "-z", "core"], check=True, capture_output=True, text=True
    ).stdout.split("\0")
    files = [(checkout / name).resolve() for name in listed if name and not SKIPPED.search(name)]
    tracked = set(files)
    core = core.resolve()
    folders = set(ORDER) - {ROOT}
    refusals = []
    for file in files:
        where = str(file.relative_to(checkout.resolve()))
        module = module_of(core, file)
        if module not in ORDER:
            refusals.append(f"{where}: folder core/{module} is not in ORDER in .ci/check-core-layers.py")
            continue
        # Every file is read, whatever its encoding: an include is ASCII, and a
        # file the check skipped would be a way past it.
        text = file.read_bytes().decode("utf-8-sig", errors="replace")
        for number, line in enumerate(text.splitlines(), start=1):
            found = INCLUDE.match(line)
            if not found:
                continue
            spec = found.group(1).strip()
            if spec.startswith("<"):
                name = spec[1:].split(">", 1)[0]
                if name.split("/", 1)[0] in folders:
                    refusals.append(f"{where}:{number}: <{name}> names core/; include it with quotes")
                continue
            if not spec.startswith('"'):
                refusals.append(f"{where}:{number}: #include of a macro ({spec}) cannot be checked")
                continue
            name = spec[1:].split('"', 1)[0]
            # A quoted include is looked for beside the file first, then from core/.
            for target in ((file.parent / name).resolve(), (core / name).resolve()):
                if target in tracked:
                    other = module_of(core, target)
                    if other == module:
                        break
                    if module == ROOT:
                        refusals.append(f"{where}:{number}: a file directly in core/ includes core/{other}")
                    elif other in ORDER and ORDER.index(other) > ORDER.index(module):
                        refusals.append(f"{where}:{number}: core/{module} includes core/{other}, a later folder")
                    break
    return refusals


def main() -> int:
    checkout = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).parents[1])
    refusals = check(checkout)
    for refusal in refusals:
        print(refusal)
    if refusals:
        print(f"{len(refusals)} include(s) point the wrong way; ORDER, lowest first: {', '.join(ORDER)}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
