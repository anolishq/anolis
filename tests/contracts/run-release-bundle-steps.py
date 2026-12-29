#!/usr/bin/env python3
"""
Run release.yml's contract and example bundle steps without a release (#899).

The release job packs each contract's schema, fixtures and validators, then runs
the bundled validators from an extract. It packs the simulator example (#820) and
checks its configs from an extract too. A file missing from a bundle would show
only after a tag, so CI runs the same steps, read from the workflow itself, on a
copy of the tracked files.
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

import yaml

ROOT = Path(__file__).resolve().parents[2]
BUNDLES = 6  # telemetry, runtime-config, machine-profile, runtime-http, node-model, simulator example


def _copy_tracked_files(dest: Path) -> None:
    names = subprocess.run(["git", "ls-files", "-z"], cwd=ROOT, check=True, capture_output=True, text=True).stdout
    for name in filter(None, names.split("\0")):
        if (ROOT / name).is_file():
            (dest / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(ROOT / name, dest / name)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--runtime-bin", required=True, type=Path)
    parser.add_argument("--provider-bin", required=True, type=Path)
    args = parser.parse_args()

    workflow = yaml.safe_load((ROOT / ".github/workflows/release.yml").read_text(encoding="utf-8"))
    steps = [
        step
        for step in workflow["jobs"]["release-contracts"]["steps"]
        if re.fullmatch(r"(Package|Verify) .* (schema|example) artifact", step.get("name", ""))
    ]
    # What this does not do must not be in those steps, or the release would run
    # something else than CI did.
    for step in steps:
        if extra := step.keys() - {"name", "id", "run"}:
            print(f"ERROR: '{step['name']}' has {', '.join(sorted(extra))}, which this script does not handle")
            return 1
    fetch = [s for s in workflow["jobs"]["release-contracts"]["steps"] if s.get("id") == "binaries"]
    if len(fetch) != 1 or not all(f'echo "{name}=' in fetch[0]["run"] for name in ("runtime", "provider")):
        print("ERROR: no step 'binaries' that outputs 'runtime' and 'provider' for the Verify steps")
        return 1
    packed = [s for s in steps if s["name"].startswith("Package")]
    verified = [s for s in steps if s["name"].startswith("Verify")]
    if len(packed) != BUNDLES or len(verified) != BUNDLES:
        print(f"ERROR: expected {BUNDLES} Package and Verify steps, found {len(packed)} and {len(verified)}")
        return 1

    values = {
        "steps.version.outputs.version": "0.0.0",
        "steps.binaries.outputs.runtime": str(args.runtime_bin.resolve(strict=True)),
        "steps.binaries.outputs.provider": str(args.provider_bin.resolve(strict=True)),
    }
    with tempfile.TemporaryDirectory(prefix="anolis-bundles-") as tmp:
        work = Path(tmp) / "repo"
        _copy_tracked_files(work)
        output = Path(tmp) / "github-output"
        for step in steps:
            print(f"== {step['name']}", flush=True)
            script = re.sub(r"\$\{\{ *(.*?) *\}\}", lambda m: values[m.group(1)], step["run"])
            script = script.replace("uv run python", f'"{sys.executable}"')
            output.write_text("", encoding="utf-8")
            # The shell GitHub uses for a step that names none.
            result = subprocess.run(
                ["bash", "-e", "-c", script], cwd=work, env={**os.environ, "GITHUB_OUTPUT": str(output), "TMPDIR": tmp}
            )
            if result.returncode != 0:
                print(f"ERROR: '{step['name']}' exited {result.returncode}")
                return 1
            for line in output.read_text(encoding="utf-8").splitlines():
                key, _, value = line.partition("=")
                values[f"steps.{step['id']}.outputs.{key}"] = value
            # Each file that a Package step names is in its bundle, also those
            # that no validator reads.
            if step in packed:
                with tarfile.open(work / values[f"steps.{step['id']}.outputs.artifact"]) as bundle:
                    inside = {name.removeprefix("./") for name in bundle.getnames()}
                wanted = set(re.findall(r'^ *[A-Z_]+_PATH="([^"$]+)"', step["run"], re.MULTILINE))
                if not wanted or wanted - inside:
                    print(f"ERROR: '{step['name']}' left out {', '.join(sorted(wanted - inside)) or 'everything'}")
                    return 1
    print(f"\nAll {BUNDLES} bundles check out from an extract.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
