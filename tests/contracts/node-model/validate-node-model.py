#!/usr/bin/env python3
"""
Behavior tree node model contract validator.

Checks that schemas/automation/node-model.xml is a <TreeNodesModel> in the order
the contract gives, and with --runtime-bin that the runtime prints the same bytes.
Standard library only.
"""

from __future__ import annotations

import argparse
import subprocess
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

MODEL = "schemas/automation/node-model.xml"
KINDS = {"Action", "Condition", "Control", "Decorator"}
DIRECTIONS = {"input_port": 0, "inout_port": 1, "output_port": 2}


def structure_failures(model: bytes) -> list[str]:
    try:
        root = ET.fromstring(model)
    except ET.ParseError as exc:
        return [f"not XML: {exc}"]
    if root.tag != "root" or root.get("BTCPP_format") != "4" or [child.tag for child in root] != ["TreeNodesModel"]:
        return ['expected <root BTCPP_format="4"> holding one <TreeNodesModel>']
    failures = []
    nodes = [node.get("ID", "") for node in root[0]]
    if not nodes or "" in nodes:
        failures.append("no nodes, or a node without an ID")
    if nodes != sorted(set(nodes)):
        failures.append(f"nodes are not in order of name, each once: {', '.join(nodes)}")
    for node in root[0]:
        name = node.get("ID")
        if node.tag not in KINDS:
            failures.append(f"{name}: unknown kind <{node.tag}>")
        if unknown := {port.tag for port in node} - DIRECTIONS.keys():
            failures.append(f"{name}: unknown element <{'>, <'.join(sorted(unknown))}>")
            continue
        ports = [(DIRECTIONS[port.tag], port.get("name", "")) for port in node]
        names = [port for _, port in ports]
        if ports != sorted(ports) or len(set(names)) != len(names):
            failures.append(f"{name}: ports are not inputs then outputs, each by name and once: {', '.join(names)}")
        for port in node:
            if not (port.get("name") and port.get("type") and port.text):
                failures.append(f"{name}: port '{port.get('name')}' lacks a name, a type or a description")
    return failures


def main() -> int:
    parser = argparse.ArgumentParser(description="Validate the behavior tree node model contract.")
    parser.add_argument("--repo-root", type=Path, default=Path(__file__).resolve().parents[3])
    parser.add_argument("--runtime-bin", type=Path, help="Also compare with this runtime's --dump-node-model.")
    args = parser.parse_args()

    path = args.repo_root / MODEL
    if not path.is_file():
        print(f"ERROR: node model not found: {path}", file=sys.stderr)
        return 1
    model = path.read_bytes()
    failures = structure_failures(model)
    if args.runtime_bin:
        dump = subprocess.run([str(args.runtime_bin.resolve()), "--dump-node-model"], capture_output=True, check=False)
        if dump.returncode != 0:
            failures.append(f"--dump-node-model exited {dump.returncode}: {dump.stderr.decode(errors='replace')}")
        elif dump.stdout != model:
            failures.append("the runtime's --dump-node-model prints another model")
    print("Node model validation summary:")
    print(f"  model: {path}")
    print(f"  runtime binary: {args.runtime_bin or 'none, so its dump was not compared (pass --runtime-bin)'}")
    for failure in failures:
        print(f"  - {failure}")
    print("Node model contract: " + ("FAILED" if failures else "OK"))
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
