#!/usr/bin/env python3
"""Check the bounded model in this directory. See README.md for the rules."""

from __future__ import annotations

import argparse
import hashlib
import re
import shutil
import subprocess
import sys
import tempfile
import urllib.request
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
MODE_DISPATCH = "ModeDispatch.tla"
DEVICE_LOSS = "DeviceLoss.tla"
PINS = ROOT / ".ci" / "dependency-pins.yml"
JAR = ROOT / ".tla-tools" / "tla2tools.jar"

TLC_OK = 0
TLC_INVARIANT_VIOLATED = 12

INVARIANTS = (
    "TypeOK",
    "SafeWhenSettledOutsideAuto",
    "FaultAlwaysCommits",
    "NoAutoWhenHookless",
    "NoAutoEntryWhileLatched",
    "SafeWhileStopHolds",
    "NothingFromBeforeAStopActs",
)

DEVICE_LOSS_INVARIANTS = (
    "TypeOK",
    "LatchedAfterTransportLoss",
    "LatchAgreesAtRest",
    "ReassertAfterReturn",
    "ReassertAfterLastReturn",
    "ReturnedReleasedWithoutAutomation",
    "NoTreeCallToLatched",
    "DroppedDarkLatched",
    "NoAutoWhileReassertDue",
    "NoReleaseWhileReassertDue",
    "LatchedWhileReassertDue",
)
# Out-of-order delivery breaks ReassertAfterReturn (#1164), and with automation
# on ReassertAfterLastReturn too, through a re-arm; those passing configurations
# check the rest, and regressions/device-loss-issue-1164.cfg the gap.
DEVICE_LOSS_ANY_RETURN = tuple(name for name in DEVICE_LOSS_INVARIANTS if name != "ReassertAfterReturn")
DEVICE_LOSS_ANY_AUTO = tuple(name for name in DEVICE_LOSS_ANY_RETURN if name != "ReassertAfterLastReturn")


# The ordinary callers are alike (ModeDispatch.tla, Symmetry). A file from before
# it, an unreached rule's among them, is checked with it all the same.
SYMMETRY = "SYMMETRY Symmetry"


def expected_lines(hook: str) -> list[str]:
    fixed = ["INIT Init", "NEXT Next", SYMMETRY, "CONSTANT Ops = {o1, o2}", f'CONSTANT HookAt = "{hook}"']
    return fixed + [f"INVARIANT {name}" for name in INVARIANTS]


def device_loss_lines(delivery: str, release: str, invariants: tuple[str, ...]) -> list[str]:
    fixed = [
        "INIT Init",
        "NEXT Next",
        f'CONSTANT Delivery = "{delivery}"',
        f'CONSTANT Release = "{release}"',
        "CONSTANT MaxReads = 4",
    ]
    return fixed + [f"INVARIANT {name}" for name in invariants]


# Exact text and state counts. A narrowed guard or a shrunken model shows up as a
# changed number in the diff, which a reviewer has to explain.
PASSING = {
    "before-hook.cfg": (MODE_DISPATCH, expected_lines("before"), 13318879),
    "after-hook.cfg": (MODE_DISPATCH, expected_lines("after"), 13505847),
    "device-loss-inorder-auto.cfg": (DEVICE_LOSS, device_loss_lines("inorder", "auto", DEVICE_LOSS_INVARIANTS), 3384),
    "device-loss-inorder-return.cfg": (
        DEVICE_LOSS,
        device_loss_lines("inorder", "return", DEVICE_LOSS_INVARIANTS),
        749,
    ),
    "device-loss-any-auto.cfg": (DEVICE_LOSS, device_loss_lines("any", "auto", DEVICE_LOSS_ANY_AUTO), 8212),
    "device-loss-any-return.cfg": (DEVICE_LOSS, device_loss_lines("any", "return", DEVICE_LOSS_ANY_RETURN), 1789),
}

# Each must fail on exactly this invariant. A failure for any other reason, a
# parse error included, is not a pass.
MUST_FAIL = {
    "regressions/auto-gate-ignores-stop-latch.cfg": (MODE_DISPATCH, "NoAutoEntryWhileLatched"),
    "regressions/issue-239-no-commit-gate.cfg": (MODE_DISPATCH, "NoAutoWhenHookless"),
    "regressions/issue-528-fault-refused.cfg": (MODE_DISPATCH, "FaultAlwaysCommits"),
    "regressions/issue-762-after-hook.cfg": (MODE_DISPATCH, "SafeWhenSettledOutsideAuto"),
    "regressions/issue-762-before-hook.cfg": (MODE_DISPATCH, "SafeWhenSettledOutsideAuto"),
    "regressions/issue-762-mode-recheck-only.cfg": (MODE_DISPATCH, "SafeWhenSettledOutsideAuto"),
    "regressions/issue-774-fault-counted-only-in-fault.cfg": (MODE_DISPATCH, "FaultAlwaysCommits"),
    "regressions/issue-774-fault-during-recovery.cfg": (MODE_DISPATCH, "FaultAlwaysCommits"),
    "regressions/issue-776-idle-before-after-hook.cfg": (MODE_DISPATCH, "SafeWhenSettledOutsideAuto"),
    "regressions/issue-776-idle-checked-at-request-only.cfg": (MODE_DISPATCH, "SafeWhenSettledOutsideAuto"),
    "regressions/stop-latch-not-rechecked.cfg": (MODE_DISPATCH, "SafeWhileStopHolds"),
    "regressions/settled-ignores-stop.cfg": (MODE_DISPATCH, "SafeWhenSettledOutsideAuto"),
    "regressions/issue-763-without-the-mark.cfg": (MODE_DISPATCH, "SafeWhenSettledOutsideAuto"),
    "regressions/issue-1196-stale-mark-ignored.cfg": (MODE_DISPATCH, "NothingFromBeforeAStopActs"),
    # Since #1222 an observed stop enters FAULT before its ladder, which this old
    # ladder then leaves driven: five steps in, a state that breaks this and
    # SafeWhileStopHolds, and TLC names the first in the configuration's order.
    "regressions/issue-1195-ladder-hooks-on-entry.cfg": (MODE_DISPATCH, "SafeWhenSettledOutsideAuto"),
    "regressions/issue-1222-stop-fault-not-counted.cfg": (MODE_DISPATCH, "FaultAlwaysCommits"),
    "regressions/device-loss-issue-1164.cfg": (DEVICE_LOSS, "ReassertAfterReturn"),
    "regressions/device-loss-issue-285.cfg": (DEVICE_LOSS, "NoTreeCallToLatched"),
    "regressions/device-loss-issue-403.cfg": (DEVICE_LOSS, "LatchAgreesAtRest"),
    "regressions/device-loss-issue-424.cfg": (DEVICE_LOSS, "ReassertAfterReturn"),
    "regressions/device-loss-issue-764.cfg": (DEVICE_LOSS, "ReassertAfterReturn"),
    "regressions/device-loss-issue-765.cfg": (DEVICE_LOSS, "LatchedAfterTransportLoss"),
    "regressions/device-loss-issue-801.cfg": (DEVICE_LOSS, "DroppedDarkLatched"),
    "regressions/device-loss-drop-loss-forgotten.cfg": (DEVICE_LOSS, "ReassertAfterReturn"),
    "regressions/device-loss-latch-never-engages.cfg": (DEVICE_LOSS, "LatchedAfterTransportLoss"),
    "regressions/device-loss-return-keeps-latch.cfg": (DEVICE_LOSS, "ReturnedReleasedWithoutAutomation"),
    "regressions/device-loss-stale-transport-loss-dropped.cfg": (DEVICE_LOSS, "ReassertAfterLastReturn"),
    "regressions/device-loss-d9-auto-enters-regardless.cfg": (DEVICE_LOSS, "NoAutoWhileReassertDue"),
    "regressions/device-loss-d9-release-ignores-reassert.cfg": (DEVICE_LOSS, "NoReleaseWhileReassertDue"),
    "witnesses/fault-from-auto.cfg": (MODE_DISPATCH, "NeverFaultFromAuto"),
    "witnesses/hookless.cfg": (MODE_DISPATCH, "NeverHookless"),
    "witnesses/output-driven.cfg": (MODE_DISPATCH, "NeverDriven"),
    "witnesses/stop-holds.cfg": (MODE_DISPATCH, "NeverStopHolds"),
    "witnesses/fault-finds-fault.cfg": (MODE_DISPATCH, "NeverFaultFindsFault"),
    "witnesses/fault-before-ladder.cfg": (MODE_DISPATCH, "NeverFaultBeforeLadder"),
    "witnesses/device-loss-dropped.cfg": (DEVICE_LOSS, "NeverDropped"),
    "witnesses/device-loss-latched.cfg": (DEVICE_LOSS, "NeverLatched"),
    "witnesses/device-loss-reasserted.cfg": (DEVICE_LOSS, "NeverReasserted"),
    "witnesses/device-loss-in-auto.cfg": (DEVICE_LOSS, "NeverInAuto"),
}

# Rules of the code that no invariant of the model reaches alone: each
# configuration is a passing one with exactly one substitution, which drops one
# rule, and must still pass, so a later change that makes it matter is seen (it
# then fails here and becomes a regression). Since kernel step 9 (#1208) the
# model has the code's rules. The pending-FAULT guard at the commit (#763) and a
# FAULT request marking every transition each stop a move toward actuation from
# committing while a FAULT is pending, so each passes alone;
# regressions/issue-763-without-the-mark.cfg drops both and fails.
UNREACHED = {
    "regressions/issue-763-ordinary-during-fault.cfg": (MODE_DISPATCH, "before", "a FAULT pending at the commit"),
    "unreached/fault-marks-recoveries-only.cfg": (MODE_DISPATCH, "before", "a FAULT request marks every transition"),
    "unreached/overtaken-refuses-all.cfg": (
        MODE_DISPATCH,
        "before",
        "only a move toward actuation is refused overtaken",
    ),
    "unreached/hook-ignores-latch.cfg": (MODE_DISPATCH, "before", "the latch refuses a hook's call"),
    # Since #1207 a FAULT hook's call passes the IDLE gate, so this fix for #776
    # no longer has to hold IDLE back for FAULT's after-hooks.
    "regressions/issue-776-fault-after-hook.cfg": (MODE_DISPATCH, "after", "IDLE waits for FAULT's after-hooks"),
    "unreached/fault-hooks-meet-idle-gate.cfg": (MODE_DISPATCH, "after", "a FAULT hook's call passes the IDLE gate"),
}

WEAKENING = re.compile(r"\b(ACTION_CONSTRAINTS?|CONSTRAINTS?|CHECK_DEADLOCK)\b")
OVERCLAIM = re.compile(r"formally verified|provably|proven safe|mathematically", re.IGNORECASE)
COVERAGE = re.compile(r"^<(\w+) line [^>]*>: (\d+):(\d+)$", re.MULTILINE)


class CheckError(Exception):
    """A check failed; the message says which and why."""


def pinned_tool() -> tuple[str, str]:
    match = re.search(r"tla_tools:\n\s+repository: \S+\n\s+ref: (\S+)\n\s+sha256: (\w+)", PINS.read_text())
    if match is None:
        raise CheckError(f"no tla_tools entry in {PINS}")
    return match.group(1), match.group(2)


def ensure_jar() -> None:
    ref, expected = pinned_tool()
    if not JAR.exists():
        JAR.parent.mkdir(exist_ok=True)
        url = f"https://github.com/tlaplus/tlaplus/releases/download/{ref}/tla2tools.jar"
        print(f"fetching {url}")
        with urllib.request.urlopen(url, timeout=120) as response:  # noqa: S310 - fixed https URL, hash checked below
            JAR.write_bytes(response.read())
    actual = hashlib.sha256(JAR.read_bytes()).hexdigest()
    if actual != expected:
        JAR.unlink()
        raise CheckError(f"tla2tools.jar sha256 is {actual}, pinned {expected}")


def java(tmp: Path, *args: str) -> subprocess.CompletedProcess[str]:
    # TLC unpacks its standard modules into Java's temp directory.
    command = ["java", f"-Djava.io.tmpdir={tmp}", "-XX:+UseParallelGC", "-cp", str(JAR), *args]
    return subprocess.run(command, cwd=HERE, capture_output=True, text=True, check=False)


def tlc(tmp: Path, spec: str, config: str, *flags: str, workers: str = "auto") -> subprocess.CompletedProcess[str]:
    meta = tmp / config.replace("/", "-")
    # Distinct-state counts, and whether every state passes, do not depend on
    # the number of workers; which violated invariant is found first does.
    return java(tmp, "tlc2.TLC", "-workers", workers, "-metadir", str(meta), *flags, "-config", config, spec)


def check_no_weakening() -> None:
    for config in sorted(HERE.rglob("*.cfg")):
        found = WEAKENING.search(config.read_text())
        if found:
            raise CheckError(f"{config.relative_to(ROOT)} uses {found.group(1)}, which is not allowed")
    known = set(PASSING) | set(MUST_FAIL) | set(UNREACHED)
    actual = {str(path.relative_to(HERE)) for path in HERE.rglob("*.cfg")}
    if actual != known:
        raise CheckError(f"configurations not matching the manifest: {sorted(actual ^ known)}")


def check_config_is_exact(config: str, expected: list[str]) -> None:
    # Compared as text, not parsed: a substitution or a block comment could make
    # TLC check something other than what a parser saw.
    lines = [line for line in (HERE / config).read_text().splitlines() if not line.startswith("\\*")]
    if lines != expected:
        raise CheckError(f"{config} differs from the configuration check.py expects")


def check_passing(tmp: Path, config: str, spec: str, expected: list[str], states: int) -> None:
    check_config_is_exact(config, expected)
    result = tlc(tmp, spec, config, "-coverage", "1")
    if result.returncode != TLC_OK:
        raise CheckError(f"{config}: expected exit 0, got {result.returncode}\n{result.stdout[-3000:]}")
    distinct = re.search(r"(\d+) distinct states found, 0 states left", result.stdout)
    if distinct is None or int(distinct.group(1)) != states:
        found = distinct.group(1) if distinct else "none"
        raise CheckError(f"{config}: expected {states} distinct states, found {found}")
    # new:taken counts per action, so an action never taken is a dead one.
    actions = COVERAGE.findall(result.stdout)
    if not actions:
        raise CheckError(f"{config}: TLC reported no action coverage")
    dead = [name for name, _, taken in actions if int(taken) == 0]
    if dead:
        raise CheckError(f"{config}: actions never taken: {dead}")
    print(f"ok   {config}: {states} states")


def check_must_fail(tmp: Path, config: str, spec: str, invariant: str) -> None:
    # One worker, so the invariant reported is the same every run: a regression
    # can break two at the same depth (issue-239 does), and several workers race.
    result = tlc(tmp, spec, config, workers="1")
    wanted = f"Invariant {invariant} is violated"
    if result.returncode != TLC_INVARIANT_VIOLATED or wanted not in result.stdout:
        raise CheckError(
            f"{config}: expected '{wanted}' with exit 12, got {result.returncode}\n{result.stdout[-3000:]}"
        )
    print(f"ok   {config}: fails on {invariant}")


def check_unreached(tmp: Path, config: str, spec: str, hook: str, rule: str) -> None:
    # The file gives a passing configuration of its time and one substitution.
    # Its configuration lines may predate an invariant added since, and it is
    # append-only, so only its substitution is taken: it is checked against
    # today's passing configuration, every invariant included.
    lines = [line for line in (HERE / config).read_text().splitlines() if not line.startswith("\\*")]
    substitutions = [line for line in lines if "<-" in line]
    one = re.fullmatch(r"CONSTANT (\w+) <- (\w+)", substitutions[0]) if len(substitutions) == 1 else None
    rest = [line for line in lines if "<-" not in line]
    today = expected_lines(hook)
    fixed = [line for line in today if not line.startswith("INVARIANT ") and line != SYMMETRY]
    invariants = [line for line in rest if line.startswith("INVARIANT ")]
    if (
        not set(rest) <= set(today)
        or not set(fixed) <= set(rest)
        or not invariants
        or len(rest) != len(set(rest))
        or one is None
        or one[1] == one[2]
        or one[1] in INVARIANTS
    ):
        raise CheckError(f"{config} is not a passing configuration with one substitution")
    checked = tmp / ("unreached-" + config.replace("/", "-"))
    checked.write_text("\n".join([*today, substitutions[0]]) + "\n")
    result = java(
        tmp, "tlc2.TLC", "-workers", "auto", "-metadir", str(tmp / checked.stem), "-config", str(checked), spec
    )
    if result.returncode != TLC_OK:
        raise CheckError(
            f"{config}: dropping '{rule}' now breaks an invariant; make it a regression\n{result.stdout[-3000:]}"
        )
    print(f"ok   {config}: no invariant reaches '{rule}'")


def check_frozen(base: str) -> None:
    # Regressions, witnesses and unreached rules are append-only: weakening one must be visible.
    args = ["git", "diff", "--name-status", base, "--", "tla/regressions", "tla/witnesses", "tla/unreached"]
    output = subprocess.run(args, cwd=ROOT, capture_output=True, text=True, check=True).stdout
    changed = [line for line in output.splitlines() if not line.startswith("A")]
    if changed:
        raise CheckError(f"regressions and witnesses are append-only, but these changed: {changed}")


def check_wording() -> None:
    tracked = subprocess.run(["git", "ls-files", "*.md"], cwd=ROOT, capture_output=True, text=True, check=True).stdout
    for name in tracked.splitlines():
        text = (ROOT / name).read_text(errors="replace")
        found = OVERCLAIM.search(text)
        if found:
            raise CheckError(f"{name} says '{found.group(0)}', which a bounded model does not support")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", help="git ref whose regressions and witnesses must be unchanged")
    parser.add_argument("--wording-only", action="store_true", help="check only the tracked Markdown's wording")
    args = parser.parse_args()
    if args.wording_only:
        try:
            check_wording()
        except CheckError as error:
            print(f"error: {error}", file=sys.stderr)
            return 1
        print("wording check passed")
        return 0
    if shutil.which("java") is None:
        print("error: java is not on PATH; tla2tools.jar needs Java 11 or later", file=sys.stderr)
        return 2
    try:
        check_wording()
        check_no_weakening()
        if args.base:
            check_frozen(args.base)
        ensure_jar()
        with tempfile.TemporaryDirectory() as directory:
            tmp = Path(directory)
            for config, (spec, expected, states) in PASSING.items():
                check_passing(tmp, config, spec, expected, states)
            for config, (spec, invariant) in MUST_FAIL.items():
                check_must_fail(tmp, config, spec, invariant)
            for config, (spec, hook, rule) in UNREACHED.items():
                check_unreached(tmp, config, spec, hook, rule)
    except CheckError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    print("model checks passed; this says nothing about the C++, see tla/README.md")
    return 0


if __name__ == "__main__":
    sys.exit(main())
