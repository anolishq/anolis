#!/usr/bin/env python3
"""How the folders of core/ depend on each other, from their includes.

    structure.py [<checkout>] [--json]

A module is a folder of core/. Prints the sizes, the modules that include each
other in a loop, the includes that point the wrong way for LAYERS, and how much
of the code names generated protobuf types. Counts tracked .cpp and .hpp files.
"""

from __future__ import annotations

import argparse
import collections
import json
import pathlib
import re
import subprocess

# Lowest first. An include from a module to a later one closes the loop. Files
# directly in core/ are a module of their own, first. .ci/check-core-layers.py
# holds the same order and refuses a wrong-way include in CI.
LAYERS = """(core/) values logging events provider registry state control automation
health telemetry runs http runtime src""".split()
PROTOBUF = re.compile(r"deviceprovider::v1|protocol\.pb\.h|google::protobuf")
INCLUDE = re.compile(r'^\s*#\s*include\s+"([^"]+)"', re.M)


def git(root: pathlib.Path, *args: str) -> str:
    return subprocess.run(["git", "-C", str(root), *args], check=True, capture_output=True, text=True).stdout


def code_lines(text: str) -> int:
    text = re.sub(r"/\*.*?\*/", lambda block: "\n" * block.group().count("\n"), text, flags=re.S)
    return sum(1 for line in text.splitlines() if line.strip() and not line.strip().startswith("//"))


def loops(edges: dict[str, set[str]], modules: list[str]) -> list[list[str]]:
    """The strongly connected components with more than one module."""

    def reach(start: str) -> set[str]:
        seen: set[str] = set()
        todo = [start]
        while todo:
            for module in edges[todo.pop()] - seen:
                seen.add(module)
                todo.append(module)
        return seen

    reached = {module: reach(module) for module in modules}
    found = {tuple(sorted(m for m in modules if m in reached[a] and a in reached[m])) for a in modules}
    return sorted(list(loop) for loop in found if len(loop) > 1)


def measure(root: pathlib.Path) -> dict[str, object]:
    core = root / "core"
    files = [root / name for name in git(root, "ls-files", "core").split() if name.endswith((".cpp", ".hpp"))]
    module_of = {
        file.resolve(): (parts[0] if len(parts := file.relative_to(core).parts) > 1 else "(core/)") for file in files
    }
    lines: collections.Counter[str] = collections.Counter()
    code = 0
    edges: dict[str, set[str]] = collections.defaultdict(set)
    inversions, protobuf_files, protobuf_lines = [], 0, 0
    if unplaced := set(module_of.values()) - set(LAYERS):
        raise SystemExit(f"not a folder that LAYERS places: {', '.join(sorted(unplaced))}")
    for file in files:
        text = file.read_text(encoding="utf-8")
        module = module_of[file.resolve()]
        lines[module] += text.count("\n")
        code += code_lines(text)
        named = sum(1 for line in text.splitlines() if PROTOBUF.search(line))
        protobuf_files += named > 0
        protobuf_lines += named
        for include in INCLUDE.findall(text):
            # A quoted include is looked for beside the file first, then from core/.
            for target in ((file.parent / include).resolve(), (core / include).resolve()):
                if target in module_of:
                    other = module_of[target]
                    if other != module:
                        edges[module].add(other)
                        if LAYERS.index(other) > LAYERS.index(module):
                            inversions.append(f"{file.relative_to(core)} -> {target.relative_to(core.resolve())}")
                    break
    modules = sorted(lines)
    in_loops = loops(edges, modules)
    return {
        "commit": git(root, "rev-parse", "HEAD").strip(),
        "files": len(files),
        "lines": sum(lines.values()),
        "code_lines": code,
        "modules": len(modules),
        "loops": in_loops,
        "lines_in_loops": sum(lines[module] for loop in in_loops for module in loop),
        "inversions": sorted(inversions),
        "protobuf_files": protobuf_files,
        "protobuf_lines": protobuf_lines,
    }


def main() -> None:
    parser = argparse.ArgumentParser(description=(__doc__ or "").splitlines()[0])
    parser.add_argument("checkout", nargs="?", type=pathlib.Path, default=pathlib.Path(__file__).parents[2])
    parser.add_argument("--json", action="store_true")
    options = parser.parse_args()
    found = measure(options.checkout.resolve())
    if options.json:
        print(json.dumps(found, indent=1))
        return
    for name, value in found.items():
        if isinstance(value, list):
            print(f"{name}: {len(value)}")
            for item in value:
                print("  " + (", ".join(item) if isinstance(item, list) else item))
        else:
            print(f"{name}: {value}")


if __name__ == "__main__":
    main()
