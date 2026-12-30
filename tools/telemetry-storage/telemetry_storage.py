#!/usr/bin/env python3
"""Estimate how much telemetry a runtime writes to InfluxDB, and what it keeps on disk.

The method, its limits and the measured disk figures are in
docs/telemetry-storage.md. Not shipped in any release. Standard library only,
but for ``--config``, which needs PyYAML.

    python3 tools/telemetry-storage/telemetry_storage.py \\
        --config anolis-runtime.yaml --inventory inventory.json --retention 30d

The inventory is the runtime's HTTP inventory, saved verbatim, as
tools/process-dashboard takes it: the body of ``GET /v0/devices`` and of each
device's ``GET /v0/devices/{provider_id}/{device_id}/capabilities``::

    {"devices": <GET /v0/devices>, "capabilities": [<capabilities>, ...]}

Whatever is not given is assumed, and every assumption is printed.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from collections import Counter
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

DAY_MS = 86_400_000
DAY_S = 86_400

# Bytes InfluxDB keeps per row in a compacted shard's data file, as measured by
# tests/observability/measure_storage.py on 2026-12-29 (docs/telemetry-storage.md
# has the run), and the most a shard group took besides, most of it index. A signal
# row's depends on its values and on how regularly it changes: the least and the
# most a double took.
SIGNAL_DISK_BYTES = (4.1, 12.3)
HEALTH_DISK_BYTES = {"device": 14.4, "device_all_metrics": 53.0, "provider": 28.5, "automation": 28.5}
SHARD_GROUP_BYTES = 103_000

# The runtime's defaults (docs/configuration-schema.md).
DEFAULT_POLLING_MS = 500
DEFAULT_HEALTH_MS = 15_000
DEFAULT_RUNTIME_NAME = "default"

# How often a numeric signal changes between two polls, unless told otherwise.
DEFAULT_CHANGE = 0.5

NUMERIC = ("double", "int64", "uint64")
FIELDS = {"double": "value_double", "int64": "value_int", "uint64": "value_uint"} | {
    "bool": "value_bool",
    "string": "value_string",
}
# A value as the runtime writes it, of a usual width. A double with noise takes 17
# characters, as the simulator's do.
USUAL_VALUES = {"double": "3.303925797413887", "int64": "1200i", "uint64": "1200u", "bool": "false"} | {
    "string": '"closed"',
    "bytes": "",
}
TIMESTAMP_MS = 1_710_000_000_000


class InputError(ValueError):
    pass


# -- rows, as core/telemetry writes them ------------------------------------------
#
# tests/contracts/telemetry-timeseries/sink-rows.json holds one of each. A test of
# the runtime compares it with what the sink writes, and
# tests/observability/test_telemetry_storage.py with what these return.


def tag(value: str) -> str:
    return re.sub(r"([,= ])", r"\\\1", value)


def signal_row(
    runtime: str, provider: str, device: str, signal: str, value_type: str, value: str, t_ms: int, quality: str = "OK"
) -> str:
    text = f"{FIELDS[value_type]}={value}," if value_type in FIELDS else ""
    return (
        f"anolis_signal,runtime_name={tag(runtime)},provider_id={tag(provider)},device_id={tag(device)},"
        f'signal_id={tag(signal)} {text}quality="{quality}" {t_ms}'
    )


def provider_health_row(runtime: str, provider: str, devices: int, t_ms: int, *, uptime_s: int = DAY_S) -> str:
    return (
        f"anolis_provider_health,runtime_name={tag(runtime)},provider_id={tag(provider)} "
        f'state="AVAILABLE",lifecycle_state="RUNNING",degraded=false,failed_device_count=0i,device_count={devices}i,'
        f"uptime_seconds={uptime_s}i,supervision_enabled=true,attempt_count=0i,crash_detected=false,"
        f"circuit_open=false,startup_configured_devices={devices}i,startup_initialized_devices={devices}i,"
        f"startup_failed_devices=0i {t_ms}"
    )


# Every metric a provider can report for a device and the runtime writes.
DEVICE_METRICS = (
    ",io_ok=1234567i,io_failed=12i,io_retried_attempts=34i,watchdog_timeout_ms=5000i,watchdog_trip_count=1i,"
    "watchdog_status_age_ms=250i,sample_success_count=1234567i,sample_failure_count=12i,call_success_count=1234i,"
    "call_failure_count=1i,watchdog_armed=true,watchdog_tripped=false,missing=false,excluded=false,"
    'startup_firmware="1.4.2",startup_product_code="EZO-pH",firmware_version="1.4.2"'
)


def device_health_row(
    runtime: str, provider: str, device: str, t_ms: int, *, staleness_ms: int = 250, metrics: str = ""
) -> str:
    return (
        f"anolis_device_health,runtime_name={tag(runtime)},provider_id={tag(provider)},device_id={tag(device)} "
        f'health="OK",registered=true,staleness_ms={staleness_ms}i,stale_signal_count=0i,fault_signal_count=0i,'
        f'type_version="1.0"{metrics} {t_ms}'
    )


def automation_health_row(runtime: str, t_ms: int, *, ticks: int = 864_000, lateness: str = "0.068") -> str:
    return (
        f"anolis_automation_health,runtime_name={tag(runtime)} "
        f'execution_status="running",period_ms=100i,window_ticks=600i,p50_ms={lateness},p99_ms=40.15,max_ms=640.141,'
        f"ticks={ticks}i,missed_ticks=6i,run_max_ms=640.141,overdue_ms=0 {t_ms}"
    )


def row_bytes(row: str) -> int:
    return len(row.encode()) + 1  # its newline


# -- inputs -----------------------------------------------------------------------


@dataclass(frozen=True)
class Signal:
    provider: str
    device: str
    name: str
    value_type: str


@dataclass
class Inputs:
    enabled: bool = True
    runtime_name: str = DEFAULT_RUNTIME_NAME
    polling_ms: int = DEFAULT_POLLING_MS
    health_ms: int = DEFAULT_HEALTH_MS
    automation: bool = False
    providers: list[str] = field(default_factory=list)
    devices: list[tuple[str, str]] = field(default_factory=list)
    signals: list[Signal] = field(default_factory=list)
    change: float = DEFAULT_CHANGE
    rows_per_day: float | None = None
    calls: dict[tuple[str, str], float] = field(default_factory=dict)  # successful calls a second
    calls_anywhere: float = 0  # the same, of no device in particular
    known_devices: bool = False  # which signal is on which device is from an inventory
    warnings: list[str] = field(default_factory=list)
    assumed: list[str] = field(default_factory=list)


def load_config(path: Path) -> dict[str, Any]:
    try:
        import yaml
    except ImportError:
        raise InputError(
            "--config needs PyYAML (python3-yaml on Debian, or pip install pyyaml). "
            "Without it, leave --config out and give --polling-ms, --health-ms, --runtime-name and --automation"
        ) from None
    try:
        config = yaml.safe_load(path.read_text(encoding="utf-8"))
    except yaml.YAMLError as err:
        # Not its text, which quotes the file and so could show the token.
        mark = getattr(err, "problem_mark", None)
        raise InputError(f"{path} is not valid YAML" + (f", line {mark.line + 1}" if mark else "")) from None
    except UnicodeDecodeError:
        raise InputError(f"{path} is not UTF-8 text") from None
    if not isinstance(config, dict):
        raise InputError(f"{path} is not a runtime config")
    return config


def _section(config: dict[str, Any], name: str) -> dict[str, Any]:
    section = config.get(name)
    if section is None:
        return {}
    if not isinstance(section, dict):
        raise InputError(f"{name} in the config is not a section")
    return section


def _whole(value: Any, name: str, least: int) -> int:
    if isinstance(value, str) and re.fullmatch(r"[0-9]+", value):
        value = int(value)  # quoted: the runtime reads it as a number
    if isinstance(value, bool) or not isinstance(value, int) or value < least:
        raise InputError(f"{name} must be a whole number, {least} or more; got {value!r}")
    return value


def _switch(section: dict[str, Any], key: str, name: str) -> bool:
    """A bool as the runtime reads it: quoted or not, and false when absent."""
    value = section.get(key, False)
    if isinstance(value, bool):
        return value
    if isinstance(value, str) and value in (value.lower(), value.upper(), value.capitalize()):
        if value.lower() in ("y", "yes", "true", "on"):
            return True
        if value.lower() in ("n", "no", "false", "off"):
            return False
    raise InputError(f"{name} must be true or false; got {value!r}")


def read_inventory(document: Any) -> tuple[list[tuple[str, str]], list[Signal], list[str]]:
    """The devices, the signals the runtime polls, and what had to be assumed."""
    try:
        devices = [(d["provider_id"], d["device_id"]) for d in document["devices"]["devices"]]
        found = [
            (Signal(c["provider_id"], c["device_id"], s["signal_id"], s["value_type"]), s.get("poll_hint_hz", 0) > 0)
            for c in document["capabilities"]
            for s in c["capabilities"]["signals"]
        ]
        described = {(c["provider_id"], c["device_id"]) for c in document["capabilities"]}
    except (AttributeError, KeyError, TypeError) as err:
        raise InputError(
            'the inventory is not {"devices": <GET /v0/devices>, "capabilities": [<capabilities>, ...]}: '
            f"{type(err).__name__} {err}"
        ) from None
    if missing := sorted(set(devices) - described):
        names = ", ".join("/".join(d) for d in missing)
        raise InputError(f"the inventory has no capabilities for {names}; its signals would be left out")
    assumed = []
    polled = [signal for signal, hinted in found if hinted]
    if found and not polled:
        polled = [signal for signal, _ in found]
        assumed.append(
            "every signal is polled: the inventory gives no poll_hint_hz, as one from a runtime up to 0.20.0. "
            "From a later runtime it means that no signal is polled"
        )
    elif len(polled) < len(found):
        assumed.append(f"{len(found) - len(polled)} signals without a poll_hint_hz are never polled, so never written")
    return devices, polled, assumed


def gather(args: argparse.Namespace) -> Inputs:
    inputs = Inputs()
    assumed = inputs.assumed
    config = load_config(args.config) if args.config else None
    telemetry = _section(config or {}, "telemetry")

    if config is None:
        assumed.append("telemetry is enabled (no --config)")
    else:
        inputs.enabled = _switch(telemetry, "enabled", "telemetry.enabled")

    def setting(flag: Any, given: dict[str, Any], key: str, default: Any, what: str) -> Any:
        if flag is not None:
            return flag
        if key in given:
            return given[key]
        source = "not in the config" if config is not None else "no --config"
        assumed.append(f"{what} is the runtime's default, {default} ({source})")
        return default

    runtime, polling = _section(config or {}, "runtime"), _section(config or {}, "polling")
    inputs.runtime_name = str(setting(args.runtime_name, runtime, "name", DEFAULT_RUNTIME_NAME, "runtime.name"))
    inputs.polling_ms = _whole(
        setting(args.polling_ms, polling, "interval_ms", DEFAULT_POLLING_MS, "polling.interval_ms"),
        "the polling interval",
        1,
    )
    inputs.health_ms = _whole(
        setting(args.health_ms, telemetry, "health_interval_ms", DEFAULT_HEALTH_MS, "telemetry.health_interval_ms"),
        "the health interval",
        0,
    )
    inputs.automation = args.automation or _switch(
        _section(config or {}, "automation"), "enabled", "automation.enabled"
    )
    if config is None and not args.automation:
        assumed.append("automation is off (no --config or --automation)")

    listed = (config or {}).get("providers") or []
    if not isinstance(listed, list):
        raise InputError("providers in the config is not a list")
    configured = [str(p["id"]) for p in listed if isinstance(p, dict) and "id" in p]
    if args.inventory:
        try:
            document = json.loads(args.inventory.read_text(encoding="utf-8"))
        except ValueError as err:
            raise InputError(f"{args.inventory} is not JSON: {err}") from None
        inputs.devices, inputs.signals, notes = read_inventory(document)
        assumed.extend(notes)
        inputs.providers = sorted({p for p, _ in inputs.devices} | set(configured))
        inputs.known_devices = True
        if inputs.health_ms:
            assumed.append("left out: health rows for devices a provider reports and the runtime has not registered")
    elif args.signals is not None:
        inputs.providers = configured or ["provider0"]
        if not configured:
            assumed.append("there is one provider (no --config or --inventory)")
        count = args.devices
        if count is None:
            count = len(inputs.providers)
            assumed.append(f"{count} device(s), one for each provider (no --devices or --inventory)")
        inputs.devices = [(inputs.providers[i % len(inputs.providers)], f"device{i:02}") for i in range(count)]
        if args.signals and not count:
            raise InputError("--signals needs at least one device")
        for i in range(args.signals):
            provider, device = inputs.devices[i % count]
            inputs.signals.append(Signal(provider, device, f"signal_{i:03}", "double"))
        assumed.append(
            "every signal is a polled double, spread evenly over the devices, "
            "and names are as long as device00 and signal_000"
        )
    elif inputs.enabled:
        raise InputError("give --inventory, or --signals (and --devices): nothing else says what the runtime polls")

    if not 0 <= args.change <= 1:
        raise InputError("--change is a share of the polls, from 0 to 1")
    inputs.change, inputs.rows_per_day = args.change, args.rows_per_day
    if inputs.enabled:
        gather_calls(inputs, args.calls_per_second or [])
        if inputs.rows_per_day is None:
            assumed.append(
                f"expected: a numeric signal has changed at {inputs.change:.0%} of its reads (--change), "
                "a bool, string or bytes signal never. Measure the real rate and give --rows-per-day instead"
            )
        else:
            assumed.append("expected: every row that is not health is a signal row, spread evenly over the signals")
        assumed.append("high activity: every polled signal has changed at every read, and devices report every metric")
        assumed.append("rows for mode and parameter changes are left out: about 100 bytes for each change")
        assumed.append("a double's text is 17 characters, as with noise; a rounded one is shorter")
    return inputs


def _numeric(signals: list[Signal]) -> list[Signal]:
    return [s for s in signals if s.value_type in NUMERIC]


def busiest(signals: list[Signal]) -> tuple[str, ...]:
    """The device with the most of these signals, where a call adds the most rows; empty when there are none."""
    counts = Counter((s.provider, s.device) for s in signals)
    return max(sorted(counts), key=lambda device: counts[device]) if counts else ()


def gather_calls(inputs: Inputs, given: list[tuple[str, float]]) -> None:
    """Each successful call reads its whole device once more, besides the polls."""
    polled = {(s.provider, s.device) for s in inputs.signals}
    for device, rate in given:
        if device:
            provider, _, name = device.partition("/")
            if (provider, name) not in polled:
                raise InputError(f"--calls-per-second: {device} is no provider/device with a polled signal")
            target = (provider, name)
            inputs.calls[target] = inputs.calls.get(target, 0) + rate
        else:
            inputs.calls_anywhere += rate
    if inputs.calls_anywhere:
        note = f"{inputs.calls_anywhere:g} calls a second name no device: "
        if inputs.known_devices:
            cases = [("high activity", inputs.signals, "polled")]
            if inputs.rows_per_day is None:
                cases.insert(0, ("expected", _numeric(inputs.signals), "numeric"))
            note += ", ".join(
                f"{case} counts them for {'/'.join(busiest(signals)) or 'none'}, with the most {kind} signals"
                for case, signals, kind in cases
            )
        else:
            note += "each is counted as reading every signal, as if one device had them all"
        inputs.assumed.append(note)
    if given:
        return
    inputs.assumed.append("no device is called (--calls-per-second): each successful call reads its device once more")
    if inputs.automation:
        inputs.warnings.append(
            "automation is on and no --calls-per-second is given, so "
            + ("neither case covers" if inputs.rows_per_day is None else "high activity does not cover")
            + " a tree that calls devices. One that calls at each tick can write many times these rows: a call that "
            "succeeds reads the whole device again. Give the rate"
            + (", or measure the rows (--rows-per-day)" if inputs.rows_per_day is None else "")
        )


# -- the estimate -------------------------------------------------------------------


@dataclass
class Case:
    name: str
    signal_rows: float = 0
    health_rows: float = 0
    signal_bytes: float = 0
    health_bytes: float = 0
    health_kinds: dict[str, float] = field(default_factory=dict)  # rows/day, as in HEALTH_DISK_BYTES

    @property
    def rows(self) -> float:
        return self.signal_rows + self.health_rows

    @property
    def bytes(self) -> float:
        return self.signal_bytes + self.health_bytes


def estimate(inputs: Inputs) -> list[Case]:
    """Rows and bytes of line protocol a day: the expected case, then the high one."""
    expected, high = Case("expected" if inputs.rows_per_day is None else "measured rate"), Case("high activity")
    if not inputs.enabled:
        return [expected, high]

    def size(signal: Signal) -> int:
        value = USUAL_VALUES.get(signal.value_type, "")
        row = signal_row(
            inputs.runtime_name, signal.provider, signal.device, signal.name, signal.value_type, value, TIMESTAMP_MS
        )
        return row_bytes(row)

    polls = DAY_MS / inputs.polling_ms
    if inputs.health_ms:
        times = DAY_MS / inputs.health_ms
        name = inputs.runtime_name
        for case, metrics in ((expected, ""), (high, DEVICE_METRICS)):
            rows = [
                provider_health_row(name, p, sum(1 for q, _ in inputs.devices if q == p), TIMESTAMP_MS)
                for p in inputs.providers
            ]
            rows += [device_health_row(name, p, d, TIMESTAMP_MS, metrics=metrics) for p, d in inputs.devices]
            if inputs.automation:
                rows.append(automation_health_row(name, TIMESTAMP_MS))
            case.health_rows = times * len(rows)
            case.health_bytes = times * sum(map(row_bytes, rows))
            case.health_kinds = {
                "device_all_metrics" if metrics else "device": times * len(inputs.devices),
                "provider": times * len(inputs.providers),
                "automation": times if inputs.automation else 0.0,
            }

    def written(signals: list[Signal]) -> tuple[float, float]:
        """Rows and bytes a day if each of these had changed at every read."""
        called = busiest(signals)
        count = size_sum = 0.0
        for signal in signals:
            device = (signal.provider, signal.device)
            calls = inputs.calls.get(device, 0)
            if not inputs.known_devices or device == called:
                calls += inputs.calls_anywhere
            reads = polls + calls * DAY_S
            count += reads
            size_sum += reads * size(signal)
        return count, size_sum

    high.signal_rows, high.signal_bytes = written(inputs.signals)
    numeric = _numeric(inputs.signals)
    if inputs.rows_per_day is None:
        expected.signal_rows, expected.signal_bytes = (inputs.change * total for total in written(numeric))
    else:
        expected.signal_rows = inputs.rows_per_day - expected.health_rows
        if expected.signal_rows < 0:
            raise InputError(
                f"--rows-per-day {inputs.rows_per_day:.0f} is less than the health rows alone, "
                f"{expected.health_rows:.0f} a day: total_written counts those too"
            )
        writers = numeric or inputs.signals
        if expected.signal_rows and not writers:
            raise InputError("--rows-per-day counts more than the health rows, but no signal is polled")
        if writers:
            expected.signal_bytes = expected.signal_rows * sum(map(size, writers)) / len(writers)
    return [expected, high]


def parse_duration(text: str) -> int:
    """Seconds, from 30d, 720h or 1d12h, as install.sh's OBSERVABILITY_RETENTION; 0 keeps everything."""
    if text == "0":
        return 0
    if not re.fullmatch(r"([0-9]+[wdhms])+", text):
        raise argparse.ArgumentTypeError(f"{text!r} is not a duration such as 30d, 720h or 0 (keep everything)")
    unit = {"w": 604_800, "d": DAY_S, "h": 3600, "m": 60, "s": 1}
    return sum(int(n) * unit[u] for n, u in re.findall(r"([0-9]+)([wdhms])", text))


def parse_shard_group(text: str) -> int:
    """Seconds, from what a bucket shows: 168h0m0s in the CLI, 604800 in the API; n/a or 0 for InfluxDB's default."""
    if text in ("n/a", "0"):
        return 0
    try:
        seconds = parse_duration(f"{text}s" if text.isdecimal() else text)
    except argparse.ArgumentTypeError:
        raise argparse.ArgumentTypeError(
            f"{text!r} is not a shard group duration such as 1d, 168h0m0s or 604800, or n/a"
        ) from None
    if seconds < 3600:
        raise argparse.ArgumentTypeError(f"{text!r} is under an hour, the least InfluxDB uses")
    return seconds


def shard_group_s(retention_s: int) -> int:
    """InfluxDB's default shard group duration for a bucket's retention."""
    if retention_s == 0 or retention_s >= 180 * DAY_S:
        return 7 * DAY_S
    return DAY_S if retention_s >= 2 * DAY_S else 3600


def disk_bytes_a_day(case: Case, given: tuple[float, float] | None, group_s: int) -> tuple[float, float]:
    """What a day of rows takes on disk once compacted: the low and the high end."""
    if given:
        return case.rows * given[0], case.rows * given[1]
    rest = SHARD_GROUP_BYTES * DAY_S / group_s
    rest += sum(rows * HEALTH_DISK_BYTES[kind] for kind, rows in case.health_kinds.items())
    return case.signal_rows * SIGNAL_DISK_BYTES[0] + rest, case.signal_rows * SIGNAL_DISK_BYTES[1] + rest


def size_text(low: float, high: float | None = None) -> str:
    top = high if high is not None else low
    unit, scale = ("GB", 1e9) if top >= 1e9 else ("MB", 1e6)
    text = f"{top / scale:.1f} {unit}"
    return text if high is None or f"{low / scale:.1f}" == f"{high / scale:.1f}" else f"{low / scale:.1f} to {text}"


def report(
    inputs: Inputs,
    cases: list[Case],
    retention_s: int | None,
    given: tuple[float, float] | None,
    group_s: int | None = None,
) -> str:
    if not inputs.enabled:
        return "Telemetry is disabled in the config (telemetry.enabled): the runtime writes nothing.\n"
    lines = [f"WARNING: {warning}\n" for warning in inputs.warnings] + [
        f"{len(inputs.signals)} polled signals, {len(inputs.devices)} devices, {len(inputs.providers)} providers; "
        f"polled every {inputs.polling_ms} ms, "
        + (f"health every {inputs.health_ms} ms" if inputs.health_ms else "no health snapshots"),
        "",
    ]
    table = [["", *(c.name for c in cases)]]
    table.append(["signal rows/day", *(f"{c.signal_rows:,.0f}" for c in cases)])
    table.append(["health rows/day", *(f"{c.health_rows:,.0f}" for c in cases)])
    table.append(["rows/day", *(f"{c.rows:,.0f}" for c in cases)])
    table.append(["line protocol/day", *(size_text(c.bytes) for c in cases)])
    default_s = shard_group_s(retention_s or 0)
    group = group_s or default_s
    disks = [disk_bytes_a_day(c, given, group) for c in cases]
    notes = []
    table.append(["on disk/day", *(size_text(*d) for d in disks)])
    if retention_s:
        days = (retention_s + group) / DAY_S
        table.append([f"on disk, {days:.4g} days", *(size_text(d[0] * days, d[1] * days) for d in disks)])
    elif retention_s == 0:
        notes.append("retention 0 deletes nothing: the size on disk grows by the daily figure until the disk is full")
    else:
        notes.append("no --retention, so no total")
    notes.append("on disk is after compaction. The newest shard group takes more until then")
    if retention_s:
        source = "as given" if group_s else "InfluxDB's default for a bucket made with that retention (--shard-group)"
        notes.append(
            f"the bucket keeps {retention_s / DAY_S:.4g} days in shard groups of {group / DAY_S:.4g} days, {source}. "
            f"It deletes whole groups, so it holds up to {(retention_s + group) / DAY_S:.4g} days"
        )
    widths = [max(len(row[i]) for row in table) for i in range(len(table[0]))]
    lines += [
        "  ".join([row[0].ljust(widths[0]), *(c.rjust(w) for c, w in zip(row[1:], widths[1:], strict=True))])
        for row in table
    ]
    lines += ["", "Assumed:", *(f"- {note}" for note in inputs.assumed + notes)]
    lines += ["", "MB and GB are 10^6 and 10^9 bytes. Method and limits: docs/telemetry-storage.md"]
    return "\n".join(line.rstrip() for line in lines) + "\n"


def _count(text: str) -> int:
    value = int(text)
    if value < 0:
        raise argparse.ArgumentTypeError("must be 0 or more")
    return value


def _amount(text: str) -> float:
    value = float(text)
    if not 0 <= value < float("inf"):
        raise argparse.ArgumentTypeError("must be 0 or more")
    return value


def _calls(text: str) -> tuple[str, float]:
    device, _, rate = text.rpartition("=")
    try:
        return device, _amount(rate)
    except ValueError:
        raise argparse.ArgumentTypeError(f"{text!r} is not RATE or PROVIDER/DEVICE=RATE") from None


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Estimate the telemetry a runtime writes and what InfluxDB keeps.")
    parser.add_argument("--config", type=Path, help="the runtime config (needs PyYAML)")
    parser.add_argument("--inventory", type=Path, help="the saved HTTP inventory (see the file's docstring)")
    parser.add_argument("--signals", type=_count, help="how many signals are polled, without an inventory")
    parser.add_argument("--devices", type=_count, help="how many devices there are, without an inventory")
    parser.add_argument("--runtime-name", help="runtime.name, over the config's")
    parser.add_argument("--polling-ms", type=int, help="polling.interval_ms, over the config's")
    parser.add_argument("--health-ms", type=int, help="telemetry.health_interval_ms, over the config's; 0 for none")
    parser.add_argument("--automation", action="store_true", help="automation is enabled, without a config")
    rate = parser.add_mutually_exclusive_group()
    rate.add_argument(
        "--change",
        type=float,
        default=DEFAULT_CHANGE,
        help="expected case: the share of polls at which a numeric signal has changed (default: %(default)s)",
    )
    rate.add_argument(
        "--rows-per-day",
        type=_amount,
        help="the measured rate in place of --change: the rise of total_written in GET /v0/telemetry/status "
        "over some minutes, times 86400 over those seconds",
    )
    parser.add_argument(
        "--calls-per-second",
        type=_calls,
        action="append",
        metavar="[PROVIDER/DEVICE=]RATE",
        help="successful calls a second, by a tree or a client: to one device, or to any. A tree's is its ticks a "
        "second times the calls it makes at a tick. May be repeated",
    )
    parser.add_argument(
        "--shard-group",
        type=parse_shard_group,
        help="the bucket's shard group duration, as `influx bucket list` shows it (default: InfluxDB's for a bucket "
        "made with that retention)",
    )
    parser.add_argument("--retention", type=parse_duration, help="the bucket's, such as 30d; 0 keeps everything")
    parser.add_argument(
        "--disk-bytes-per-row", type=_amount, nargs=2, metavar=("LOW", "HIGH"), help="over the measured figures"
    )
    args = parser.parse_args(argv)
    given = tuple(args.disk_bytes_per_row) if args.disk_bytes_per_row else None
    if given and given[0] > given[1]:
        parser.error("--disk-bytes-per-row: LOW is above HIGH")
    if args.shard_group and args.retention and args.shard_group > args.retention:
        parser.error("--shard-group is longer than --retention, which InfluxDB refuses")
    try:
        inputs = gather(args)
        text = report(inputs, estimate(inputs), args.retention, given, args.shard_group)
    except (InputError, OSError) as err:
        print(f"telemetry_storage: {err}", file=sys.stderr)
        return 2
    sys.stdout.write(text)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
