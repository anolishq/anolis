"""Measure what a real InfluxDB keeps on disk for the runtime's rows (#442).

Run it with ``just measure-storage`` (needs Docker). It is no test: it measures
InfluxDB, takes minutes, and the figures it printed last are recorded in
docs/telemetry-storage.md.

Each workload is written to a bucket of its own, as line protocol from
tools/telemetry-storage, with past timestamps. Then it waits until InfluxDB has
emptied its cache and fully compacted every shard, and adds up the files. If that
does not happen in time it says what was left and exits 1, with no figure.
"""

from __future__ import annotations

import argparse
import csv
import io
import itertools
import json
import math
import os
import random
import re
import sys
import time
from collections import defaultdict
from collections.abc import Callable, Iterable, Iterator
from dataclasses import dataclass, field
from pathlib import Path

import requests

from tests.observability.harness import Influx

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools" / "telemetry-storage"))
import telemetry_storage as rows  # type: ignore[import-not-found]  # noqa: E402

ENGINE = Path("/var/lib/influxdb2/engine")
SETTINGS = ("storage-cache-snapshot-write-cold-duration", "storage-compact-full-write-cold-duration")
RETENTION_S = 30 * rows.DAY_S  # install.sh's, which gives one shard group a day
BATCH_ROWS = 10_000
SETTLE_TIMEOUT_S = 360
STEADY_S = 30
POLL_MS, HEALTH_MS = 500, 15_000
RUNTIME, PROVIDER = "anolis-telemetry", "sim0"
DEVICES = ("analogsensor0", "chaos_control", "motorctl0", "relayio0", "tempctl0")

_started = time.monotonic()


class MeasurementError(RuntimeError):
    pass


def say(text: str) -> None:
    print(f"[{time.monotonic() - _started:6.1f}s] {text}", flush=True)


# -- workloads ----------------------------------------------------------------------

Value = Callable[[random.Random], str]


def noisy(level: float) -> Value:
    """A reading with noise in every digit, as the simulator's: hard to compress."""
    return lambda rng: repr(rng.gauss(level, level / 100))


def around_zero(rng: random.Random) -> str:
    """Noise that changes sign, as an idle load cell's: harder still to compress."""
    return repr(rng.gauss(0, 0.01))


def to_hundredths(value: Value) -> Value:
    """The same readings, rounded to 2 decimals."""
    return lambda rng: repr(round(float(value(rng)), 2))


def stepped(level: float, step: float) -> Value:
    """A reading in fixed steps that moves a little at every poll, as a converter's does."""
    state = [round(level / step)]

    def value(rng: random.Random) -> str:
        state[0] += rng.choice((-3, -2, -1, 1, 2, 3))
        return repr(round(state[0] * step, 6))

    return value


def cycle(*values: str) -> Value:
    turn = itertools.cycle(values)
    return lambda _: next(turn)


def signal_rows(
    signals: list[tuple[str, str, str, Value]],
    start_ms: int,
    days: float,
    step_ms: int,
    rng: random.Random,
    share: float = 1,
) -> Iterator[str]:
    """A row for each reading that differs from the last. `share`: how many of the polls bring a new one."""
    parts = []
    for device, name, kind, value in signals:
        head, tail = rows.signal_row(RUNTIME, PROVIDER, device, name, kind, "@", 0).split("@")
        parts.append((head, tail.removesuffix("0"), value))
    last = [""] * len(parts)
    for t in range(start_ms, start_ms + int(days * rows.DAY_MS), step_ms):
        polled = t + rng.randint(0, 5)  # a poll is not on time to the millisecond
        for i, (head, tail, value) in enumerate(parts):
            if share < 1 and rng.random() >= share:
                continue
            if (now := value(rng)) != last[i]:
                last[i] = now
                yield f"{head}{now}{tail}{polled}"


def busy_metrics(i: int, rng: random.Random) -> str:
    """Every metric, with the counters counting and the age moving."""
    text = re.sub(r"(io_ok|sample_success_count)=\d+", lambda m: f"{m[1]}={1_000_000 + i * 30}", rows.DEVICE_METRICS)
    return re.sub(r"watchdog_status_age_ms=\d+", f"watchdog_status_age_ms={rng.randint(0, 4999)}", text)


def health_rows(kinds: tuple[str, ...], start_ms: int, days: float, rng: random.Random) -> Iterator[str]:
    for i, t in enumerate(range(start_ms, start_ms + int(days * rows.DAY_MS), HEALTH_MS)):
        now = t + rng.randint(0, 5)
        if "automation" in kinds:
            yield rows.automation_health_row(RUNTIME, now, ticks=1 + i * 150, lateness=f"0.0{rng.randint(60, 99)}")
        if "provider" in kinds:
            yield rows.provider_health_row(RUNTIME, PROVIDER, len(DEVICES), now, uptime_s=i * 15)
        for device in DEVICES if "device" in kinds else ():
            yield rows.device_health_row(RUNTIME, PROVIDER, device, now, staleness_ms=rng.randint(0, 499))
        for device in DEVICES if "device_all_metrics" in kinds else ():
            age = rng.randint(0, 499)
            yield rows.device_health_row(RUNTIME, PROVIDER, device, now, staleness_ms=age, metrics=busy_metrics(i, rng))


DOUBLES = [("analogsensor0", f"voltage_ch{i}", "double", 3.3) for i in range(1, 5)] + [
    ("tempctl0", f"tc{i}_temp", "double", 25.0) for i in (1, 2)
]
# So that each of these rare changes is weighed, and not the shard they are in.
MANY = [(f"device{d:02}", f"signal_{n}", "double", 3.3) for d in range(10) for n in range(6)]
STATES: list[tuple[str, str, str, Callable[[], Value]]] = [
    *(("relayio0", f"relay_ch{i}_state", "bool", lambda: cycle("true", "false")) for i in range(1, 5)),
    ("tempctl0", "control_mode", "string", lambda: cycle('"open"', '"closed"')),
    ("tempctl0", "cycles", "int64", lambda: cycle(*(f"{n}i" for n in range(1000)))),
]


Rows = Callable[[int, float, random.Random], Iterable[str]]


@dataclass
class Workload:
    name: str
    what: str
    days: float
    make: Rows
    # filled in by the run
    rows: int = 0
    signal_rows: int = 0
    wire: int = 0
    bucket_id: str = ""
    fresh: int = 0
    disk: Disk | None = None

    @property
    def data(self) -> float:
        """Bytes a row in the data files, without the index."""
        assert self.disk is not None
        return self.disk.summed("tsm") / self.rows

    @property
    def shard_groups(self) -> int:
        return math.ceil(self.days)


HEALTH_KINDS = ("device", "device_all_metrics", "provider", "automation")
DOUBLE_WORKLOADS = ("noisy", "noisy rounded", "rounded walk", "sixteenths", "around zero", "sparse")


def workloads() -> list[Workload]:
    def signals(kinds: list[tuple[str, str, str, Value]], step_ms: int = POLL_MS, share: float = 1) -> Rows:
        return lambda start, days, rng: signal_rows(kinds, start, days, step_ms, rng, share)

    def health(*kinds: str) -> Rows:
        return lambda start, days, rng: health_rows(kinds, start, days, rng)

    def mix(start: int, days: float, rng: random.Random) -> Iterator[str]:
        noise = [(d, s, k, noisy(level)) for d, s, k, level in DOUBLES[:3]]
        steps = [
            ("motorctl0", f"motor{i}_{what}", "double", stepped(50, 1 / 16))
            for i in (1, 2)
            for what in ("duty", "speed")
        ]
        yield from signal_rows(noise + steps, start, days, POLL_MS, rng)
        yield from health_rows(("device", "provider", "automation"), start, days, rng)

    def doubles(make: Callable[[float], Value]) -> list[tuple[str, str, str, Value]]:
        return [(d, s, k, make(level)) for d, s, k, level in DOUBLES]

    return [
        Workload("noisy", "6 doubles with 1% noise, 1 day", 1, signals(doubles(noisy))),
        Workload(
            "noisy rounded",
            "the same readings rounded to 2 decimals",
            1,
            signals(doubles(lambda level: to_hundredths(noisy(level)))),
        ),
        Workload(
            "rounded walk",
            "6 doubles that move by 0.01 to 0.03, 1 day",
            1,
            signals(doubles(lambda v: stepped(v, 0.01))),
        ),
        Workload(
            "sixteenths",
            "6 doubles that move by 1/16 to 3/16, 1 day",
            1,
            signals(doubles(lambda v: stepped(v, 1 / 16))),
        ),
        Workload(
            "around zero",
            "6 doubles with noise around zero, new at half the polls, 1 day",
            1,
            signals(doubles(lambda _: around_zero), share=0.5),
        ),
        Workload(
            "sparse",
            "60 doubles with 1% noise, new about once a minute, 1 day",
            1,
            signals([(d, s, k, noisy(level)) for d, s, k, level in MANY], share=1 / 120),
        ),
        Workload(
            "states",
            "4 bools, a string and an integer, new each second, 1 day",
            1,
            signals([(d, s, k, value()) for d, s, k, value in STATES], 1000),
        ),
        Workload("device", "health of 5 devices, 7 days", 7, health("device")),
        Workload(
            "device_all_metrics", "health of 5 devices with all 17 metrics, 7 days", 7, health("device_all_metrics")
        ),
        Workload("provider", "health of a provider, 7 days", 7, health("provider")),
        Workload("automation", "health of automation, 7 days", 7, health("automation")),
        Workload("quiet", "1 double, new once an hour, 7 days", 7, signals([(*DOUBLES[4][:3], noisy(25))], 3_600_000)),
        Workload("mix", "3 noisy doubles, 4 in sixteenths, and health, 1 day", 1, mix),
    ]


# -- what is on disk ------------------------------------------------------------------


@dataclass
class Shard:
    tsm: int = 0
    tsm_files: int = 0
    unfinished: int = 0  # a compaction's output, still being written
    index: int = 0
    wal: int = 0


@dataclass
class Disk:
    """A bucket's files. Sizes are what the filesystem allocated, as du counts."""

    shards: dict[str, Shard] = field(default_factory=lambda: defaultdict(Shard))
    series: int = 0
    apparent: int = 0  # the files' lengths, which count holes too

    @property
    def total(self) -> int:
        return self.series + sum(s.tsm + s.index + s.wal for s in self.shards.values())

    def summed(self, what: str) -> int:
        return sum(getattr(s, what) for s in self.shards.values())

    def __str__(self) -> str:
        return (
            f"{self.total:,} B = {len(self.shards)} shard(s): tsm {self.summed('tsm'):,} in "
            f"{self.summed('tsm_files')} file(s), {self.summed('unfinished')} unfinished, "
            f"index {self.summed('index'):,}, wal {self.summed('wal'):,}; series file {self.series:,} "
            f"(lengths add up to {self.apparent:,})"
        )


def _unless_gone(err: OSError) -> None:
    if not isinstance(err, FileNotFoundError):
        raise err


def read_disk(engine: Path, bucket_id: str) -> Disk:
    disk = Disk()
    for part in ("data", "wal"):
        top = engine / part / bucket_id
        for folder, _, names in os.walk(top, onerror=_unless_gone):
            for name in names:
                path = Path(folder) / name
                try:
                    stat = path.stat()
                except FileNotFoundError:
                    continue  # compacted away since it was listed
                size = stat.st_blocks * 512
                disk.apparent += stat.st_size
                inside = path.relative_to(top).parts  # autogen/<shard>/..., or _series/...
                if inside[0] == "_series" or len(inside) < 3:
                    disk.series += size
                    continue
                shard = disk.shards[inside[1]]
                if part == "wal":
                    shard.wal += size
                elif name.endswith(".tsm"):
                    shard.tsm += size
                    shard.tsm_files += 1
                elif name.endswith(".tmp"):
                    shard.unfinished += 1
                    shard.tsm += size
                else:
                    shard.index += size
    return disk


def unsettled(disk: Disk, shards: int) -> list[str]:
    """Why the bucket is not fully compacted; empty when it is."""
    why = []
    if len(disk.shards) != shards:
        why.append(f"{len(disk.shards)} shards on disk, not {shards}")
    for name, shard in sorted(disk.shards.items()):
        if shard.tsm_files != 1 or shard.unfinished:
            why.append(f"shard {name} has {shard.tsm_files} tsm file(s) and {shard.unfinished} unfinished, not one")
        if shard.wal > max(65_536, shard.tsm // 100):
            why.append(f"shard {name} still has {shard.wal:,} B in its write-ahead log")
    return why


# -- InfluxDB -------------------------------------------------------------------------


def checked(response: requests.Response, what: str) -> requests.Response:
    if not response.ok:
        raise MeasurementError(f"{what} failed: HTTP {response.status_code}: {response.text[:2000]}")
    return response


def describe(influx: Influx, engine: Path) -> None:
    health = checked(influx.session.get(f"{influx.url}/health", timeout=30), "reading /health").json()
    say(f"InfluxDB {health.get('version')} ({health.get('commit')}), {health.get('status')}")
    response = influx.session.get(f"{influx.url}/api/v2/config", timeout=30)
    if response.ok:
        config = response.json().get("config", {})
        say("its settings: " + ", ".join(f"{name}={config.get(name)}" for name in SETTINGS))
    else:
        say(f"its settings could not be read: HTTP {response.status_code}: {response.text[:300]}")
    if not (engine / "data").is_dir():
        seen = sorted(p.name for p in engine.parent.iterdir()) if engine.parent.is_dir() else "nothing"
        raise MeasurementError(f"no {engine / 'data'} here; {engine.parent} holds {seen}. See compose.storage.yml")
    space = os.statvfs(engine)
    say(f"{engine}: blocks of {space.f_frsize} B, {space.f_bavail * space.f_frsize / 1e9:.1f} GB free")


def make_bucket(influx: Influx, name: str) -> str:
    orgs = checked(influx.session.get(f"{influx.url}/api/v2/orgs", params={"org": influx.org}, timeout=30), "orgs")
    body = {
        "orgID": orgs.json()["orgs"][0]["id"],
        "name": f"storage-{name}",
        "retentionRules": [{"type": "expire", "everySeconds": RETENTION_S}],
    }
    made = checked(influx.session.post(f"{influx.url}/api/v2/buckets", json=body, timeout=30), f"making bucket {name}")
    say(f"{name}: bucket {made.json()['id']}, retention {made.json().get('retentionRules')}")
    return str(made.json()["id"])


def write(influx: Influx, work: Workload, start_ms: int) -> None:
    began = time.monotonic()
    made = iter(work.make(start_ms, work.days, random.Random(442)))
    first = ""
    while batch := list(itertools.islice(made, BATCH_ROWS)):
        first = first or batch[0]
        body = ("\n".join(batch) + "\n").encode()
        response = influx.session.post(
            f"{influx.url}/api/v2/write",
            params={"org": influx.org, "bucket": f"storage-{work.name}", "precision": "ms"},
            data=body,
            timeout=120,
        )
        checked(response, f"{work.name}: the write after {work.rows:,} rows")
        work.rows += len(batch)
        work.signal_rows += sum(row.startswith("anolis_signal,") for row in batch)
        work.wire += len(body)
    took = time.monotonic() - began
    say(f"{work.name}: wrote {work.rows:,} rows, {work.wire:,} B, in {took:.1f} s. First: {first}")


# One of these is in every row, and only once.
ROW_FIELDS = ("quality", "health", "state", "execution_status")


def count_rows(influx: Influx, work: Workload) -> int:
    wanted = " or ".join(f'r._field == "{name}"' for name in ROW_FIELDS)
    flux = f'from(bucket: "storage-{work.name}") |> range(start: 0) |> filter(fn: (r) => {wanted})'
    flux += " |> count() |> group() |> sum()"
    response = influx.session.post(
        f"{influx.url}/api/v2/query",
        params={"org": influx.org},
        json={"query": flux, "type": "flux"},
        headers={"Accept": "application/csv"},
        timeout=180,
    )
    table = [row for row in csv.reader(io.StringIO(checked(response, f"counting {work.name}").text)) if row]
    try:
        return int(table[1][table[0].index("_value")])
    except (IndexError, ValueError):
        raise MeasurementError(f"counting {work.name}: no count in {response.text[:500]!r}") from None


def storage_metrics(influx: Influx, bucket_ids: Iterable[str]) -> dict[str, float]:
    """InfluxDB's own storage gauges, summed over the buckets."""
    text = checked(influx.session.get(f"{influx.url}/metrics", timeout=30), "reading /metrics").text
    names = "cache_inuse_bytes|wal_size|shard_disk_size|tsm_files_total|compactions_active|compactions_queued"
    totals: dict[str, float] = dict.fromkeys((f"storage_{name}" for name in names.split("|")), 0.0)
    ids = set(bucket_ids)
    for name, labels, value in re.findall(rf"^(storage_(?:{names}))\{{(.*)\}} (\S+)", text, re.MULTILINE):
        bucket = re.search(r'bucket="([^"]*)"', labels)
        if bucket and bucket.group(1) in ids:
            totals[name] += float(value)
    return totals


def settle(influx: Influx, engine: Path, works: list[Workload], timeout_s: float, steady_s: float) -> None:
    """Until every shard is one compacted file and nothing has changed for `steady_s`."""
    began = steady_since = time.monotonic()
    last: list[str] = []
    said = 0.0
    while True:
        disks = {w.name: read_disk(engine, w.bucket_id) for w in works}
        metrics = storage_metrics(influx, (w.bucket_id for w in works))
        why = [f"{w.name}: {reason}" for w in works for reason in unsettled(disks[w.name], w.shard_groups)]
        if metrics["storage_compactions_active"]:
            why.append(f"{metrics['storage_compactions_active']:.0f} compactions are running")
        now = time.monotonic()
        seen = [str(disk) for disk in disks.values()]
        if seen != last or why:
            last, steady_since = seen, now
        done = not why and now - steady_since >= steady_s
        if done or now - said >= 10:
            said = now
            say("waiting: " + ("; ".join(why[:4]) + (f"; {len(why) - 4} more" if len(why) > 4 else "") or "steady"))
            say("   " + ", ".join(f"{name.removeprefix('storage_')}={value:.0f}" for name, value in metrics.items()))
        if done:
            say(f"settled in {now - began:.0f} s")
            for work in works:
                work.disk = disks[work.name]
            return
        if now - began > timeout_s:
            for work in works:
                say(f"{work.name}: {disks[work.name]}")
                for name, shard in sorted(disks[work.name].shards.items()):
                    say(f"   shard {name}: {shard}")
            raise MeasurementError(
                f"InfluxDB did not finish compacting in {timeout_s:.0f} s, so there is no figure: " + "; ".join(why)
                if why
                else f"the files kept changing for {timeout_s:.0f} s, so there is no figure"
            )
        time.sleep(2)


# -- the result -----------------------------------------------------------------------


def summary(works: list[Workload]) -> str:
    by_name = {work.name: work for work in works}
    lines = [
        "| Workload | Rows | Line protocol, B/row | Just written, B/row | Compacted, B/row | Of it data, B/row |",
        "| --- | --- | --- | --- | --- | --- |",
    ]
    besides = {}
    for work in works:
        assert work.disk is not None
        besides[work.name] = (work.disk.total - work.disk.summed("tsm")) / len(work.disk.shards)
        lines.append(
            f"| {work.what} | {work.rows:,} | {work.wire / work.rows:.1f} | {work.fresh / work.rows:.1f} "
            f"| {work.disk.total / work.rows:.2f} | {work.data:.2f} |"
        )
    mix = by_name["mix"]
    assert mix.disk is not None
    times = (mix.rows - mix.signal_rows) / (len(DEVICES) + 2)
    expected = mix.signal_rows * (3 * by_name["noisy"].data + 4 * by_name["sixteenths"].data) / 7 + besides["quiet"]
    expected += times * (len(DEVICES) * by_name["device"].data + by_name["provider"].data + by_name["automation"].data)
    doubles = [by_name[name].data for name in DOUBLE_WORKLOADS]
    lines += [
        "",
        f"mix: {mix.disk.total:,} B on disk. From the other figures: {expected:,.0f} B, "
        f"{(expected - mix.disk.total) / mix.disk.total:+.1%}",
        "besides the data, a shard group: " + ", ".join(f"{name} {size:,.0f} B" for name, size in besides.items()),
        "",
        "For tools/telemetry-storage/telemetry_storage.py, the least rounded down and the rest up:",
        f"SIGNAL_DISK_BYTES = ({math.floor(min(doubles) * 10) / 10}, {math.ceil(max(doubles) * 10) / 10})",
        f"HEALTH_DISK_BYTES = { {kind: math.ceil(by_name[kind].data * 10) / 10 for kind in HEALTH_KINDS} }",
        f"SHARD_GROUP_BYTES = {math.ceil(max(besides.values()) / 1000) * 1000}",
        "",
        "JSON: "
        + json.dumps(
            {
                w.name: {
                    "rows": w.rows,
                    "wire": w.wire,
                    "fresh": w.fresh,
                    "disk": w.disk.total if w.disk else None,
                    "tsm": w.disk.summed("tsm") if w.disk else None,
                    "index": w.disk.summed("index") if w.disk else None,
                    "series": w.disk.series if w.disk else None,
                    "apparent": w.disk.apparent if w.disk else None,
                }
                for w in works
            }
        ),
    ]
    return "\n".join(lines)


def measure(engine: Path, scale: float, timeout_s: float, steady_s: float) -> None:
    influx = Influx()
    describe(influx, engine)
    works = workloads()
    today_ms = int(time.time() * 1000) // rows.DAY_MS * rows.DAY_MS
    for work in works:
        work.days *= scale
        work.bucket_id = make_bucket(influx, work.name)
        # Whole days that are over: a shard group is a UTC day at this retention.
        write(influx, work, today_ms - work.shard_groups * rows.DAY_MS)
        fresh = read_disk(engine, work.bucket_id)
        work.fresh = fresh.total
        say(f"{work.name}: just written, {fresh}")
        if (kept := count_rows(influx, work)) != work.rows:
            raise MeasurementError(f"{work.name}: wrote {work.rows:,} rows, InfluxDB has {kept:,}")
    settle(influx, engine, works, timeout_s, steady_s)
    for work in works:
        say(f"{work.name}: compacted, {work.disk}")
    print(f"\n{summary(works)}\n", flush=True)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Measure what InfluxDB keeps on disk for the runtime's rows.")
    parser.add_argument(
        "--engine", type=Path, default=ENGINE, help="InfluxDB's engine directory (default: %(default)s)"
    )
    parser.add_argument("--scale", type=float, default=1.0, help="a share of the days to write, for a quick trial")
    parser.add_argument("--timeout", type=float, default=SETTLE_TIMEOUT_S, help="seconds to wait for compaction")
    parser.add_argument("--steady", type=float, default=STEADY_S, help="seconds without a change that count as done")
    args = parser.parse_args(argv)
    try:
        measure(args.engine, args.scale, args.timeout, args.steady)
    except (MeasurementError, requests.RequestException, OSError) as err:
        say(f"MEASUREMENT FAILED: {err}")
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
