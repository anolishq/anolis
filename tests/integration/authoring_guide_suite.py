"""Every XML block of docs/automation-authoring.md, run on the simulator with the page's own config (#821)."""

from __future__ import annotations

import re
import time
import xml.etree.ElementTree as ET
from datetime import datetime
from pathlib import Path
from typing import Any, Callable

import requests

from tests.integration.simulator_example_suite import CONFIG, EXAMPLE, REPO_ROOT, SimulatorExample, edit, heat_is_off

PAGE = REPO_ROOT / "docs/automation-authoring.md"
AMBIENT = 23.0


def fenced_blocks(page: str) -> tuple[list[tuple[str, str]], str]:
    """The (language, text) of each fenced block, and the text outside them. Quoted and indented ones count."""
    blocks: list[tuple[str, str]] = []
    outside: list[str] = []
    body: list[str] = []
    fence = language = ""
    for raw in page.splitlines():
        line = re.sub(r"^[\s>]*", "", raw)
        if fence:
            if re.fullmatch(rf"{re.escape(fence)}{fence[0]}*\s*", line):
                blocks.append((language, "\n".join(body) + "\n"))
                fence = ""
            else:
                body.append(raw)
        elif opening := re.match(r"(`{3,}|~{3,})\s*([^\s`]*)", line):
            fence, language, body = opening[1], opening[2].lower(), []
        else:
            outside.append(line)
    assert not fence, "a fenced block of the page does not end"
    return blocks, "\n".join(outside)


def trees(page: str) -> dict[str, str]:
    """The page's XML blocks by the ID of the tree each runs. XML that is not a whole tree with a check fails."""
    blocks, outside = fenced_blocks(page)
    stray = re.findall(r"^(?:[-*+]\s+|\d+[.)]\s+)?<(?!!--).*", outside, re.MULTILINE)
    assert not stray, f"XML outside a fenced block: {stray}"
    found: dict[str, str] = {}
    for language, text in blocks:
        if language != "xml" and not re.search(r"<[A-Za-z?!/]", text):
            continue
        try:
            root = ET.fromstring(text)
        except ET.ParseError as error:
            raise AssertionError(f"an XML block does not parse ({error}):\n{text}") from error
        ids = [tree.get("ID") for tree in root.findall("BehaviorTree")]
        name = root.get("main_tree_to_execute") or (ids[0] if len(ids) == 1 else None)
        assert root.tag == "root" and name in ids, f"an XML block is not a whole tree:\n{text}"
        assert name in CHECKS, f"no check for the tree {name}: add one to CHECKS"
        assert name not in found, f"two trees are called {name}"
        found[str(name)] = text
    missing = set(CHECKS) - set(found)
    assert not missing, f"the page no longer has {missing}"
    return found


def lay_out_page(root: Path, page: str, name: str) -> None:
    """Do what the page says: its tree in a file, and its automation block in the example's config."""
    configs = [text for language, text in fenced_blocks(page)[0] if language == "yaml"]
    assert len(configs) == 1, f"{len(configs)} YAML blocks"
    config = root / CONFIG
    text, count = re.subn(
        r"^automation:\n(?: .*\n)+", lambda _: configs[0], config.read_text(encoding="utf-8"), flags=re.MULTILINE
    )
    assert count == 1, text
    config.write_text(text, encoding="utf-8")
    (behavior_tree,) = re.findall(r"^  behavior_tree: (\S+)$", configs[0], re.MULTILINE)
    (root / EXAMPLE / behavior_tree).write_text(trees(page)[name], encoding="utf-8")


class GuideTree(SimulatorExample):
    def relays(self) -> tuple[bool, bool]:
        _, relay1, relay2 = self.snapshot()
        return relay1, relay2

    def snapshot(self) -> tuple[float, bool, bool]:
        """The reading and both relays, from one reply."""
        signals = self.signals()
        return (
            signals["tc1_temp"]["value"]["double"],
            signals["relay1_state"]["value"]["bool"],
            signals["relay2_state"]["value"]["bool"],
        )

    def chaos(self, function: str, **args: Any) -> None:
        self.call("chaos_control", function, device_id="tempctl0", **args)

    def assert_relays_stay(self, relays: tuple[bool, bool], seconds: float) -> None:
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            assert self.relays() == relays, f"expected {relays}, got {self.relays()}"
            time.sleep(0.1)

    def log(self, pattern: str) -> list[tuple[datetime, str]]:
        """When each line that matches was logged, and the pattern's first group."""
        assert self.capture is not None
        lines = re.findall(rf"^\[([\d: .-]+)\].*{pattern}", self.capture.get_all_output(), re.MULTILINE)
        return [(datetime.fromisoformat(at), group) for at, group in lines]

    def begin_manual(self, target: float) -> None:
        # OVERRIDE only so that faults can be injected while the tree runs.
        edit(
            CONFIG,
            "  enabled: true\n  behavior_tree",
            "  enabled: true\n  manual_gating_policy: OVERRIDE\n  behavior_tree",
        )
        self.begin()
        self.set_mode("MANUAL")
        self.set_target(target)


def check_holds_and_fails_safe(runtime: GuideTree) -> None:
    """What every tree on the page does: holds the target, and leaves no heat on when it cannot."""
    runtime.begin_manual(45.0)
    status = requests.get(f"{runtime.base_url}/v0/automation/status", timeout=5).json()
    assert status["preflight"]["finding_count"] == 0, status["preflight"]
    # Without the tree nothing heats.
    runtime.assert_relays_stay((False, False), 2.0)

    # The hook into AUTO turns off what an operator left on. The target is below ambient, so no tree asks for heat.
    runtime.set_target(20.0)
    for relay in (1, 2):
        runtime.call("tempctl0", "set_relay", relay_index=relay, state=True)
    runtime.wait("both relays on", lambda: runtime.relays() == (True, True))
    runtime.set_mode("AUTO")
    runtime.wait("both relays off", lambda: runtime.relays() == (False, False), timeout=3.0)
    runtime.assert_relays_stay((False, False), 1.5)

    runtime.set_target(45.0)
    runtime.wait("45 C", lambda: runtime.snapshot()[0] > 42.0)
    seen = []
    deadline = time.monotonic() + 10.0
    while time.monotonic() < deadline:
        seen.append(runtime.snapshot())
        time.sleep(0.1)
    readings = [temp for temp, _, _ in seen]
    assert 35.0 < min(readings) and max(readings) < 56.0, (min(readings), max(readings))
    assert {relay1 for _, relay1, _ in seen} == {True, False}, "relay 1 did not switch"

    # A bad reading, while the target still asks for heat.
    runtime.set_target(60.0)
    runtime.wait("heating", lambda: runtime.relays()[0])
    runtime.chaos("inject_signal_fault", signal_id="tc1_temp", duration_ms=7000)
    runtime.wait("heat off", lambda: runtime.relays() == (False, False), timeout=4.0)
    runtime.assert_relays_stay((False, False), 1.0)
    assert runtime.signals()["tc1_temp"]["quality"] == "FAULT"
    assert runtime.mode() == "AUTO"
    runtime.wait("heating again", lambda: runtime.relays()[0])

    # Leaving AUTO leaves no heat on, and a new run heats again.
    runtime.set_mode("MANUAL")
    runtime.wait("heat off in MANUAL", lambda: runtime.relays() == (False, False), timeout=3.0)
    runtime.assert_relays_stay((False, False), 1.5)
    runtime.set_mode("AUTO")
    runtime.wait("heating in the next run", lambda: runtime.relays()[0])

    runtime.kill_provider()
    runtime.wait("FAULT", lambda: runtime.mode() == "FAULT", timeout=10.0)


WRITE = r"Call succeeded: sim0/tempctl0/set_relay()"
WRITE_REASON = r"Call succeeded: sim0/tempctl0/set_relay \(reason=(\w+)\)"
FAILED_WRITE = r"Automation call sim0/tempctl0 set_relay failed \((\d+) in a row"


def check_writes_every_tick(runtime: GuideTree) -> None:
    runtime.begin_manual(20.0)
    runtime.set_mode("AUTO")
    time.sleep(3.0)
    writes = len(runtime.log(WRITE))
    assert 15 <= writes <= 35, f"{writes} writes in 3 s"


def check_writes_when_due(runtime: GuideTree) -> None:
    runtime.begin_manual(20.0)
    runtime.set_mode("AUTO")
    time.sleep(7.0)
    writes = runtime.log(WRITE_REASON)
    assert [reason for _, reason in writes] == ["first", "keepalive"], writes
    assert 4.5 < (writes[1][0] - writes[0][0]).total_seconds() < 6.5, writes
    runtime.set_target(45.0)
    runtime.wait("a change is sent", lambda: runtime.log(WRITE_REASON)[-1][1] == "changed", timeout=3.0)


def check_failed_write(runtime: GuideTree, gates: int) -> None:
    """A failed write leaves the rest of the tick alone, is repeated after a second and ends in FAULT."""
    runtime.begin_manual(20.0)
    runtime.set_mode("AUTO")
    runtime.wait("the first write", lambda: bool(runtime.log(WRITE_REASON)))
    runtime.chaos("inject_call_failure", function_id="3", failure_rate=1.0)
    runtime.set_target(60.0)
    runtime.wait("FAULT", lambda: runtime.mode() == "FAULT", timeout=7.0)
    failures = [at for at, _ in runtime.log(FAILED_WRITE)]
    assert len(failures) == 3, failures
    gap = (failures[1] - failures[0]).total_seconds()
    assert gap < 0.5 if gates == 2 else 0.75 < gap < 2.0, f"{gates} gate(s), {gap} s between the first two failures"
    assert not runtime.log(r"(BT failed)"), "a failed write failed the tick"


def check_failed_write_one_gate(runtime: GuideTree) -> None:
    check_failed_write(runtime, 1)


def check_failed_write_two_gates(runtime: GuideTree) -> None:
    check_failed_write(runtime, 2)


def check_write_rate(runtime: GuideTree, gates: int) -> None:
    """A decision that flips five times a second is still written about once a second by each gate."""
    runtime.begin_manual(20.0)
    runtime.set_mode("AUTO")
    runtime.wait("the first write", lambda: bool(runtime.log(WRITE_REASON)))
    before = len(runtime.log(WRITE_REASON))
    # The target jumps, since the simulator's reading cannot: the comparison sees the same thing.
    for step in range(30):
        runtime.set_target(20.0 if step % 2 else 60.0)
        time.sleep(0.2)
    writes = len(runtime.log(WRITE_REASON)) - before
    assert 3 * gates <= writes <= 8 * gates, f"{writes} writes in about 6 s from {gates} gate(s)"


def check_write_rate_one_gate(runtime: GuideTree) -> None:
    check_write_rate(runtime, 1)


def check_write_rate_two_gates(runtime: GuideTree) -> None:
    check_write_rate(runtime, 2)


def close_the_loop(runtime: GuideTree) -> None:
    """What an operator can leave behind: the device heats to a setpoint of its own and refuses set_relay."""
    runtime.call("tempctl0", "set_setpoint", value=60.0)
    runtime.call("tempctl0", "set_mode", mode="closed")
    runtime.wait("closed mode", lambda: runtime.value("control_mode") == "closed")


def enter_auto_from_closed_mode(runtime: GuideTree) -> None:
    runtime.begin_manual(20.0)
    close_the_loop(runtime)
    runtime.set_mode("AUTO")
    runtime.wait("open mode, no heat", lambda: heat_is_off(runtime), timeout=3.0)
    runtime.assert_relays_stay((False, False), 1.0)
    assert runtime.mode() == "AUTO"


def check_closed_mode_ends_in_fault(runtime: GuideTree) -> None:
    enter_auto_from_closed_mode(runtime)
    close_the_loop(runtime)
    runtime.wait("FAULT", lambda: runtime.mode() == "FAULT", timeout=3.0)
    runtime.wait("open mode, no heat", lambda: heat_is_off(runtime), timeout=3.0)


def check_closed_mode_is_undone(runtime: GuideTree) -> None:
    enter_auto_from_closed_mode(runtime)
    close_the_loop(runtime)
    runtime.wait("open mode, no heat", lambda: heat_is_off(runtime), timeout=8.0)
    assert runtime.mode() == "AUTO"


def kill_a_provider_that_restarts(runtime: GuideTree) -> None:
    args = '    args: ["--config", "examples/automation/provider-sim.yaml"]\n'
    policy = "    restart_policy: { enabled: true, max_attempts: 3, backoff_ms: [1000, 1000, 1000] }\n"
    edit(CONFIG, args, args + policy)
    runtime.begin_manual(60.0)
    runtime.set_mode("AUTO")
    runtime.wait("heating", lambda: runtime.relays()[0])
    runtime.kill_provider()


def check_restart_ends_in_fault(runtime: GuideTree) -> None:
    kill_a_provider_that_restarts(runtime)
    runtime.wait("FAULT", lambda: runtime.mode() == "FAULT", timeout=3.0)


def check_restart_heats_again(runtime: GuideTree) -> None:
    kill_a_provider_that_restarts(runtime)
    restarted = r"Provider restarted successfully: (\w+)"
    runtime.wait("the restart", lambda: bool(runtime.log(restarted)))
    ((restart, _),) = runtime.log(restarted)
    runtime.wait("a write to the new process", lambda: runtime.log(WRITE_REASON)[-1][0] > restart)
    # The new process has no signals until its first poll, and starts with its relays off.
    runtime.wait("heating again", lambda: "relay1_state" in runtime.signals() and runtime.relays()[0])
    assert runtime.mode() == "AUTO"


def check_deadband(runtime: GuideTree) -> None:
    runtime.begin_manual(AMBIENT + 2.0)
    runtime.set_mode("AUTO")
    # Below the target, but by less than 3 C.
    runtime.assert_relays_stay((False, False), 3.0)
    # One relay levels off at 68 C, so at 60 C the reading climbs slowly enough to see where the heat stops.
    runtime.set_target(60.0)
    runtime.wait("heat on above the target", lambda: runtime.snapshot()[0] > 61.5 and runtime.snapshot()[1])
    runtime.wait("heat off", lambda: not runtime.relays()[0], timeout=5.0)
    assert runtime.snapshot()[0] < 65.0


def check_second_relay_helps(runtime: GuideTree) -> None:
    # The reading climbs 8 C a second, so 4 C from one poll to the next at the default interval.
    config = CONFIG.read_text(encoding="utf-8")
    CONFIG.write_text(config + "\npolling:\n  interval_ms: 100\n", encoding="utf-8")
    runtime.begin_manual(AMBIENT + 13.0)
    runtime.set_mode("AUTO")
    runtime.wait("relay 1 alone, 13 C below", lambda: runtime.relays()[0], timeout=5.0)
    runtime.assert_relays_stay((True, False), 0.5)
    runtime.set_target(60.0)
    runtime.wait("both relays on", lambda: runtime.relays() == (True, True), timeout=5.0)
    assert runtime.snapshot()[0] < 50.0
    # Still on 10 C below, where it would not have come on.
    seen: list[tuple[float, bool, bool]] = []

    def relay2_goes_off() -> bool:
        seen.append(runtime.snapshot())
        return not seen[-1][2]

    runtime.wait("relay 2 off", relay2_goes_off)
    last_on = max(temp for temp, _, relay2 in seen if relay2)
    assert last_on > 50.0, f"relay 2 went off at {last_on} C"
    runtime.wait("relay 1 alone", lambda: runtime.relays() == (True, False))


def check_one_refused_relay_reaches_fault(runtime: GuideTree) -> None:
    """However often the other relay's writes work and set the count of the function back."""
    edit(EXAMPLE / "hold-temperature.xml", 'relay="1"', 'relay="3"')
    runtime.begin_manual(20.0)
    runtime.set_mode("AUTO")
    deadline = time.monotonic() + 10.0
    high = True
    while runtime.mode() != "FAULT":
        assert time.monotonic() < deadline, runtime.log(FAILED_WRITE)
        # Both relays change with it, so each gate writes about once a second.
        runtime.set_target(60.0 if high else 20.0)
        high = not high
        time.sleep(0.2)
    # Each time the count of the function started again, because a write to relay 2 had worked.
    failed = runtime.log(FAILED_WRITE)
    assert [count for _, count in failed] == ["1", "1", "1"], failed


CHECKS: dict[str, list[Callable[[GuideTree], None]]] = {
    "EveryTick": [
        check_holds_and_fails_safe,
        check_writes_every_tick,
        check_restart_ends_in_fault,
        check_closed_mode_ends_in_fault,
    ],
    "Gated": [
        check_holds_and_fails_safe,
        check_writes_when_due,
        check_failed_write_one_gate,
        check_restart_heats_again,
        check_write_rate_one_gate,
        check_closed_mode_is_undone,
    ],
    "Deadband": [
        check_holds_and_fails_safe,
        check_deadband,
        check_failed_write_one_gate,
        check_write_rate_one_gate,
        check_closed_mode_is_undone,
    ],
    "TwoRelays": [
        check_holds_and_fails_safe,
        check_second_relay_helps,
        check_failed_write_two_gates,
        check_write_rate_two_gates,
        check_closed_mode_is_undone,
        check_one_refused_relay_reaches_fault,
    ],
}

_TREE = '<root BTCPP_format="4"><BehaviorTree ID="{}"><AlwaysSuccess/></BehaviorTree></root>'
# Added to the page, each of these must fail the test, not be passed over.
UNRECOGNISED = {
    "no-check": (f"```xml\n{_TREE.format('Unknown')}\n```", "no check for the tree Unknown"),
    "other-language": (f"~~~text\n{_TREE.format('Unknown')}\n~~~", "no check for the tree Unknown"),
    "no-language": (f"````\n{_TREE.format('Unknown')}\n````", "no check for the tree Unknown"),
    "in-a-list": (f"- item\n\n  ```xml\n  {_TREE.format('Unknown')}\n  ```", "no check for the tree Unknown"),
    "in-a-quote": ('> ```xml\n> <Script code="x := 1"/>\n> ```', "does not parse"),
    "fragment": ('```xml\n<Script code="x := 1"/>\n```', "not a whole tree"),
    "two-fragments": ("```xml\n<A/>\n<B/>\n```", "does not parse"),
    "indented": ('    <Script code="x := 1"/>', "outside a fenced block"),
    "same-name": (f"```xml\n{_TREE.format('Gated')}\n```", "two trees are called Gated"),
}
