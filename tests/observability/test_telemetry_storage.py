"""The storage estimator (#442), and how measure_storage.py judges InfluxDB's files. No stack needed."""

from __future__ import annotations

import json
import sys
from pathlib import Path
from typing import Any

import pytest

from tests.observability import measure_storage as measure
from tests.observability.measure_storage import rows as storage

REPO = Path(__file__).resolve().parents[2]
SINK_ROWS = REPO / "tests" / "contracts" / "telemetry-timeseries" / "sink-rows.json"
SIM = REPO / "tests" / "observability" / "fixtures" / "inventory-sim.json"

CONFIG = """
runtime: {name: rig}
providers: [{id: sim0}]
polling: {interval_ms: 1000}
telemetry: {enabled: true, health_interval_ms: 60000, influxdb: {token: hush-hush}}
"""


def run(capsys: pytest.CaptureFixture[str], *args: object) -> tuple[int, str, str]:
    code = storage.main([str(arg) for arg in args])
    out, err = capsys.readouterr()
    return code, out, err


def line(out: str, label: str) -> list[str]:
    """The expected and the high figure of one line of the table."""
    found = next(text for text in out.splitlines() if text.startswith(label))
    return found.removeprefix(label).split()


@pytest.fixture
def config(tmp_path: Path) -> Path:
    path = tmp_path / "runtime.yaml"
    path.write_text(CONFIG)
    return path


def inventory(tmp_path: Path, signals: list[dict[str, Any]]) -> Path:
    path = tmp_path / "inventory.json"
    device = {"provider_id": "sim0", "device_id": "d0"}
    path.write_text(
        json.dumps(
            {"devices": {"devices": [device]}, "capabilities": [{**device, "capabilities": {"signals": signals}}]}
        )
    )
    return path


# tests/unit/health_line_protocol_test.cpp compares the same file with what the
# sink writes, so a new tag or field fails one of the two.
def test_rows_are_the_ones_the_sink_writes() -> None:
    held = json.loads(SINK_ROWS.read_text())["rows"]
    where = ("rig 1", "sim0", "tempctl0")
    t = storage.TIMESTAMP_MS
    made = {
        f"signal_{kind}": storage.signal_row(
            *where, "tc1_temp", kind, value, t, quality="STALE" if kind == "bytes" else "OK"
        )
        for kind, value in storage.USUAL_VALUES.items()
    }
    made["provider_health"] = storage.provider_health_row("rig 1", "sim0", 4, t)
    made["device_health"] = storage.device_health_row(*where, t)
    made["device_health_all_metrics"] = storage.device_health_row(*where, t, metrics=storage.DEVICE_METRICS)
    made["automation_health"] = storage.automation_health_row("rig 1", t)
    assert made == held
    assert storage.row_bytes(held["signal_double"]) == len(held["signal_double"]) + 1


def test_disabled_telemetry_writes_nothing(capsys: pytest.CaptureFixture[str], tmp_path: Path) -> None:
    for text in ("telemetry: {enabled: false}", "polling: {interval_ms: 500}"):
        path = tmp_path / "off.yaml"
        path.write_text(text)
        code, out, _ = run(capsys, "--config", path, "--inventory", SIM)
        assert code == 0
        assert out == "Telemetry is disabled in the config (telemetry.enabled): the runtime writes nothing.\n"


def test_signal_rows_follow_the_polls_and_the_count(capsys: pytest.CaptureFixture[str], config: Path) -> None:
    code, out, _ = run(capsys, "--config", config, "--signals", 10)
    assert code == 0
    assert line(out, "signal rows/day") == ["432,000", "864,000"]  # 86,400 polls a day
    _, out, _ = run(capsys, "--config", config, "--signals", 20, "--change", 0.1, "--polling-ms", 500)
    assert line(out, "signal rows/day") == ["345,600", "3,456,000"]


def test_health_rows_follow_the_interval(capsys: pytest.CaptureFixture[str], config: Path) -> None:
    # A row for the provider and for each device, 1440 times a day.
    _, out, _ = run(capsys, "--config", config, "--signals", 0, "--devices", 3)
    assert line(out, "health rows/day") == ["5,760", "5,760"]
    assert line(out, "signal rows/day") == ["0", "0"]
    _, out, _ = run(capsys, "--config", config, "--signals", 0, "--devices", 3, "--automation")
    assert line(out, "health rows/day") == ["7,200", "7,200"]
    _, out, _ = run(capsys, "--config", config, "--signals", 0, "--devices", 3, "--health-ms", 0)
    assert line(out, "rows/day") == ["0", "0"]


def test_bytes_are_those_of_the_rows(capsys: pytest.CaptureFixture[str], config: Path, tmp_path: Path) -> None:
    path = inventory(tmp_path, [{"signal_id": "t", "value_type": "double", "poll_hint_hz": 1.0}])
    args = storage.argparse.Namespace(config=config, inventory=path, health_ms=0, automation=False, change=0.5)
    for name in ("signals", "devices", "runtime_name", "polling_ms", "rows_per_day", "calls_per_second"):
        setattr(args, name, None)
    expected, high = storage.estimate(storage.gather(args))
    row = 'anolis_signal,runtime_name=rig,provider_id=sim0,device_id=d0,signal_id=t value_double=3.303925797413887,quality="OK" 1710000000000\n'  # noqa: E501
    assert high.bytes == 86_400 * len(row)
    assert expected.bytes == 43_200 * len(row)


def test_the_expected_case_counts_only_numeric_signals(capsys: pytest.CaptureFixture[str], tmp_path: Path) -> None:
    kinds = ["double", "int64", "uint64", "bool", "string", "bytes"]
    path = inventory(tmp_path, [{"signal_id": k, "value_type": k, "poll_hint_hz": 1.0} for k in kinds])
    _, out, _ = run(capsys, "--inventory", path, "--polling-ms", 1000)
    assert line(out, "signal rows/day") == ["129,600", "518,400"]


def test_a_signal_with_no_poll_hint_is_not_written(capsys: pytest.CaptureFixture[str], tmp_path: Path) -> None:
    signals: list[dict[str, Any]] = [
        {"signal_id": "a", "value_type": "double", "poll_hint_hz": 1.0},
        {"signal_id": "b", "value_type": "double"},
    ]
    _, out, _ = run(capsys, "--inventory", inventory(tmp_path, signals), "--polling-ms", 1000)
    assert line(out, "signal rows/day") == ["43,200", "86,400"]
    assert "1 signals without a poll_hint_hz are never polled" in out
    # From a runtime that did not report the hints, which to leave out is unknown.
    _, out, _ = run(capsys, "--inventory", inventory(tmp_path, signals[1:]), "--polling-ms", 1000)
    assert line(out, "signal rows/day") == ["43,200", "86,400"]
    assert "every signal is polled: the inventory gives no poll_hint_hz" in out


def test_every_missing_input_is_named(capsys: pytest.CaptureFixture[str], config: Path) -> None:
    _, out, _ = run(capsys, "--signals", 4)
    for assumed in (
        "telemetry is enabled (no --config)",
        "polling.interval_ms is the runtime's default, 500 (no --config)",
        "telemetry.health_interval_ms is the runtime's default, 15000 (no --config)",
        "runtime.name is the runtime's default",
        "automation is off",
        "there is one provider",
        "1 device(s), one for each provider",
        "every signal is a polled double",
        "has changed at 50% of its reads (--change)",
        "no device is called (--calls-per-second)",
        "no --retention, so no total",
    ):
        assert assumed in out, assumed
    _, out, _ = run(capsys, "--config", config, "--inventory", SIM)
    assert "runtime's default" not in out and "--config)" not in out
    assert "has changed at 50% of its reads (--change)" in out, "always an assumption"


def test_without_signals_there_is_no_estimate(capsys: pytest.CaptureFixture[str], config: Path) -> None:
    code, out, err = run(capsys, "--config", config)
    assert (code, out) == (2, "")
    assert "give --inventory, or --signals" in err


def test_an_inventory_without_a_devices_capabilities_is_refused(
    capsys: pytest.CaptureFixture[str], tmp_path: Path
) -> None:
    document = json.loads(SIM.read_text())
    left_out = document["capabilities"].pop()
    path = tmp_path / "partial.json"
    path.write_text(json.dumps(document))
    code, _, err = run(capsys, "--inventory", path)
    assert code == 2 and f"no capabilities for sim0/{left_out['device_id']}" in err
    path.write_text(json.dumps(document["devices"]))
    code, _, err = run(capsys, "--inventory", path)
    assert code == 2 and "the inventory is not" in err


def test_a_measured_rate_takes_the_place_of_the_assumption(capsys: pytest.CaptureFixture[str], config: Path) -> None:
    code, out, _ = run(capsys, "--config", config, "--signals", 10, "--rows-per-day", 100_000)
    assert code == 0
    assert "measured rate" in out and "(--change)" not in out
    assert line(out, "rows/day")[0] == "100,000"
    assert line(out, "signal rows/day")[0] == "97,120"  # total_written counts the 2,880 health rows too
    code, _, err = run(capsys, "--config", config, "--signals", 10, "--rows-per-day", 100)
    assert code == 2 and "less than the health rows alone" in err


def test_config_needs_pyyaml_and_says_so(
    capsys: pytest.CaptureFixture[str], config: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setitem(sys.modules, "yaml", None)
    code, _, err = run(capsys, "--config", config, "--signals", 1)
    assert code == 2 and "--config needs PyYAML" in err and "--polling-ms" in err
    assert run(capsys, "--signals", 1)[0] == 0, "nothing else needs it"


def test_the_token_is_never_shown(capsys: pytest.CaptureFixture[str], config: Path, tmp_path: Path) -> None:
    _, out, err = run(capsys, "--config", config, "--signals", 1)
    assert "hush" not in out + err
    broken = tmp_path / "broken.yaml"
    broken.write_text("telemetry:\n  influxdb: {token: hush-hush\n")
    code, out, err = run(capsys, "--config", broken, "--signals", 1)
    assert code == 2 and "not valid YAML, line" in err and "hush" not in out + err


@pytest.mark.parametrize(
    ("retention", "held", "group"),
    [
        ("1d12h", "1.542 days", "0.04167 days"),
        ("2d", "3 days", "1 days"),
        ("720h", "31 days", "1 days"),
        ("179d", "180 days", "1 days"),
        ("180d", "187 days", "7 days"),
        ("52w", "371 days", "7 days"),
    ],
)
def test_the_size_held_includes_a_shard_group(
    capsys: pytest.CaptureFixture[str], retention: str, held: str, group: str
) -> None:
    _, out, _ = run(capsys, "--signals", 10, "--retention", retention, "--disk-bytes-per-row", 10, 10)
    assert f"on disk, {held}" in out
    assert f"in shard groups of {group}, InfluxDB's default" in out


@pytest.mark.parametrize("shown", ["7d", "168h0m0s", "604800"])
def test_a_bucket_can_have_shard_groups_of_its_own(capsys: pytest.CaptureFixture[str], shown: str) -> None:
    args = ("--signals", 10, "--retention", "30d", "--shard-group", shown, "--disk-bytes-per-row", 10, 10)
    _, out, _ = run(capsys, *args)
    assert "on disk, 37 days" in out and "in shard groups of 7 days, as given" in out


@pytest.mark.parametrize("shown", ["0", "n/a"])
def test_a_bucket_that_shows_no_shard_group_has_the_default(capsys: pytest.CaptureFixture[str], shown: str) -> None:
    _, out, _ = run(capsys, "--signals", 10, "--retention", "30d", "--shard-group", shown)
    assert "on disk, 31 days" in out and "in shard groups of 1 days, InfluxDB's default" in out


@pytest.mark.parametrize(
    ("shown", "said"),
    [("30m", "under an hour"), ("7", "under an hour"), ("60d", "longer than --retention"), ("weekly", "or n/a")],
)
def test_a_shard_group_influxdb_cannot_have_is_refused(
    capsys: pytest.CaptureFixture[str], shown: str, said: str
) -> None:
    with pytest.raises(SystemExit):
        run(capsys, "--signals", 1, "--retention", "30d", "--shard-group", shown)
    err = capsys.readouterr().err
    assert said in err and "keep everything" not in err


def test_no_retention_limit_has_no_total(capsys: pytest.CaptureFixture[str]) -> None:
    _, out, _ = run(capsys, "--signals", 10, "--retention", "0", "--disk-bytes-per-row", 5, 10)
    assert "until the disk is full" in out and "on disk/day" in out
    assert not any(text.startswith("on disk, ") for text in out.splitlines())


def test_disk_size_is_the_rows_times_the_figures(
    capsys: pytest.CaptureFixture[str], monkeypatch: pytest.MonkeyPatch
) -> None:
    _, out, _ = run(capsys, "--signals", 10, "--health-ms", 0, "--retention", "30d", "--disk-bytes-per-row", 5, 10)
    assert " ".join(line(out, "on disk/day")) == "4.3 to 8.6 MB 8.6 to 17.3 MB"  # 864,000 and 1,728,000 rows
    assert " ".join(line(out, "on disk, 31 days")) == "133.9 to 267.8 MB 267.8 to 535.7 MB"
    monkeypatch.setattr(storage, "SIGNAL_DISK_BYTES", (5.0, 10.0))
    figures = {"device": 100.0, "device_all_metrics": 1000.0, "provider": 200.0, "automation": 300.0}
    monkeypatch.setattr(storage, "HEALTH_DISK_BYTES", figures)
    monkeypatch.setattr(storage, "SHARD_GROUP_BYTES", 1e6)
    # 5,760 snapshots a day of 2 devices, a provider and automation: 4.0 MB, and
    # 14.4 MB with every metric. A shard group is a day at 30 days, an hour at 1.
    args = ("--signals", 0, "--devices", 2, "--automation", "--retention")
    _, out, _ = run(capsys, *args, "30d")
    assert " ".join(line(out, "on disk/day")) == "5.0 MB 15.4 MB"
    _, out, _ = run(capsys, *args, "1d")
    assert " ".join(line(out, "on disk/day")) == "28.0 MB 38.4 MB"


def test_disk_figures_in_the_wrong_order_are_refused(capsys: pytest.CaptureFixture[str]) -> None:
    with pytest.raises(SystemExit):
        run(capsys, "--signals", 1, "--disk-bytes-per-row", 10, 5)
    assert "LOW is above HIGH" in capsys.readouterr().err


# -- calls: each that succeeds reads its device once more -------------------------------


def two_devices(tmp_path: Path) -> Path:
    """d0 with 1 polled double, d1 with 2 and a bool."""
    documents = []
    for device, kinds in (("d0", ["double"]), ("d1", ["double", "double", "bool"])):
        signals = [{"signal_id": f"s{i}", "value_type": k, "poll_hint_hz": 1.0} for i, k in enumerate(kinds)]
        documents.append({"provider_id": "sim0", "device_id": device, "capabilities": {"signals": signals}})
    devices = [{"provider_id": d["provider_id"], "device_id": d["device_id"]} for d in documents]
    path = tmp_path / "two.json"
    path.write_text(json.dumps({"devices": {"devices": devices}, "capabilities": documents}))
    return path


def test_calls_add_reads_of_the_called_device(capsys: pytest.CaptureFixture[str], tmp_path: Path) -> None:
    base = ("--inventory", two_devices(tmp_path), "--polling-ms", 500, "--change", 1, "--calls-per-second")
    # Polls: 2 a second for 4 signals, 3 of them numeric.
    _, out, _ = run(capsys, *base, "sim0/d0=10")
    assert line(out, "signal rows/day") == [f"{(3 * 2 + 10) * 86400:,}", f"{(4 * 2 + 10) * 86400:,}"]
    _, out, _ = run(capsys, *base, "sim0/d1=10", "--calls-per-second", "sim0/d1=5")
    assert line(out, "signal rows/day") == [f"{(3 * 2 + 2 * 15) * 86400:,}", f"{(4 * 2 + 3 * 15) * 86400:,}"]
    code, _, err = run(capsys, *base, "sim0/other=1")
    assert code == 2 and "sim0/other is no provider/device" in err


# The device a call adds the most to is not the same in the two cases.
def test_calls_of_no_device_go_where_each_case_gains_most(capsys: pytest.CaptureFixture[str], tmp_path: Path) -> None:
    documents = []
    for device, kinds in (("board", ["bool"] * 16), ("sensor", ["double"] * 5)):
        signals = [{"signal_id": f"s{i}", "value_type": k, "poll_hint_hz": 1.0} for i, k in enumerate(kinds)]
        documents.append({"provider_id": "sim0", "device_id": device, "capabilities": {"signals": signals}})
    path = tmp_path / "board.json"
    devices = [{"provider_id": "sim0", "device_id": d["device_id"]} for d in documents]
    path.write_text(json.dumps({"devices": {"devices": devices}, "capabilities": documents}))
    _, out, _ = run(capsys, "--inventory", path, "--polling-ms", 500, "--change", 1, "--calls-per-second", 10)
    assert line(out, "signal rows/day") == [f"{5 * (2 + 10) * 86400:,}", f"{(21 * 2 + 16 * 10) * 86400:,}"]
    assert "expected counts them for sim0/sensor, with the most numeric signals" in out
    assert "high activity counts them for sim0/board, with the most polled signals" in out


# Which signal is on which device is not known, so one device could have them all.
def test_calls_without_an_inventory_read_every_signal(capsys: pytest.CaptureFixture[str]) -> None:
    args = ("--signals", 23, "--devices", 5, "--polling-ms", 500, "--change", 1, "--calls-per-second", 10)
    _, out, _ = run(capsys, *args)
    assert line(out, "signal rows/day") == [f"{23 * (2 + 10) * 86400:,}"] * 2
    assert "10 calls a second name no device: each is counted as reading every signal" in out


def test_automation_without_a_call_rate_is_warned_about(capsys: pytest.CaptureFixture[str], tmp_path: Path) -> None:
    path = two_devices(tmp_path)
    _, out, _ = run(capsys, "--inventory", path, "--automation")
    assert out.startswith("WARNING: automation is on and no --calls-per-second is given")
    assert "so neither case covers a tree" in out
    _, out, _ = run(capsys, "--inventory", path, "--automation", "--rows-per-day", 1e6)
    assert "so high activity does not cover a tree" in out and "or measure" not in out, "a measured rate has them"
    _, out, _ = run(capsys, "--inventory", path, "--automation", "--calls-per-second", 0)
    assert "WARNING" not in out
    _, out, _ = run(capsys, "--inventory", path)
    assert "WARNING" not in out and "no device is called (--calls-per-second)" in out


# -- the config is read as the runtime reads it -----------------------------------------


@pytest.mark.parametrize("on", ["true", '"true"', "True", "yes", "y", "ON"])
def test_enabled_is_read_as_the_runtime_reads_it(capsys: pytest.CaptureFixture[str], tmp_path: Path, on: str) -> None:
    path = tmp_path / "c.yaml"
    path.write_text(f'telemetry: {{enabled: {on}}}\npolling: {{interval_ms: "1000"}}\n')
    code, out, _ = run(capsys, "--config", path, "--signals", 1)
    assert code == 0 and "polled every 1000 ms" in out


@pytest.mark.parametrize(
    ("text", "said"),
    [
        ("telemetry: {enabled: maybe}", "telemetry.enabled must be true or false; got 'maybe'"),
        ("telemetry: {enabled: 1}", "telemetry.enabled must be true or false; got 1"),
        ("telemetry: {enabled: tRue}", "telemetry.enabled must be true or false"),
        ("providers: 5", "providers in the config is not a list"),
        ("telemetry: 5", "telemetry in the config is not a section"),
        ("polling: {interval_ms: fast}", "the polling interval must be a whole number"),
        ("- 1", "is not a runtime config"),
        ("runtime: {name: \xff}", "is not UTF-8 text"),
    ],
)
def test_a_config_it_cannot_read_is_refused_in_a_line(
    capsys: pytest.CaptureFixture[str], tmp_path: Path, text: str, said: str
) -> None:
    path = tmp_path / "c.yaml"
    path.write_bytes(text.encode("latin-1"))
    code, out, err = run(capsys, "--config", path, "--signals", 1)
    assert (code, out) == (2, "") and said in err and err.count("\n") == 1


# -- measure_storage.py ---------------------------------------------------------------


def lay_out(engine: Path, *files: str) -> None:
    for name in files:
        path = engine / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b"x" * 100_000)


def test_a_compacted_bucket_is_told_from_one_that_is_not(tmp_path: Path) -> None:
    whole = ("data/b1/autogen/7/000000003-000000004.tsm", "data/b1/autogen/7/index/0/L0-00000001.tsl")
    lay_out(tmp_path, *whole, "data/b1/_series/00/0000", "data/other/autogen/9/000000001-000000001.tsm")
    disk = measure.read_disk(tmp_path, "b1")
    assert measure.unsettled(disk, 1) == []
    assert (disk.summed("tsm_files"), disk.apparent) == (1, 300_000), "another bucket's files are not counted"
    assert disk.total >= 300_000 and disk.series >= 100_000 and disk.summed("index") >= 100_000

    assert "1 shards on disk, not 7" in measure.unsettled(disk, 7)[0]
    lay_out(tmp_path, "data/b1/autogen/7/000000004-000000001.tsm")
    assert "2 tsm file(s)" in measure.unsettled(measure.read_disk(tmp_path, "b1"), 1)[0]
    (tmp_path / "data/b1/autogen/7/000000004-000000001.tsm").unlink()
    lay_out(tmp_path, "data/b1/autogen/7/000000005-000000001.tsm.tmp")
    assert "1 unfinished" in measure.unsettled(measure.read_disk(tmp_path, "b1"), 1)[0]
    (tmp_path / "data/b1/autogen/7/000000005-000000001.tsm.tmp").unlink()
    lay_out(tmp_path, "wal/b1/autogen/7/_00001.wal")
    assert "write-ahead log" in measure.unsettled(measure.read_disk(tmp_path, "b1"), 1)[0]


class FakeInflux:
    url = "http://influx"

    class session:  # noqa: N801
        @staticmethod
        def get(url: str, timeout: float) -> Any:
            class Reply:
                ok = True
                text = 'storage_compactions_active{bucket="b1",level="full"} 0\n'

            return Reply()


def test_a_run_that_never_settles_fails_and_gives_no_figure(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    work = measure.workloads()[0]
    work.bucket_id = "b1"
    lay_out(tmp_path, "data/b1/autogen/7/000000001-000000001.tsm", "data/b1/autogen/7/000000002-000000001.tsm")
    influx: Any = FakeInflux()
    with pytest.raises(measure.MeasurementError, match="there is no figure: noisy: shard 7 has 2 tsm"):
        measure.settle(influx, tmp_path, [work], timeout_s=0, steady_s=0)
    assert work.disk is None
    assert "tsm_files=2" in capsys.readouterr().out, "the log says what was left"
    (tmp_path / "data/b1/autogen/7/000000002-000000001.tsm").unlink()
    measure.settle(influx, tmp_path, [work], timeout_s=0, steady_s=0)
    assert work.disk is not None


def test_the_workloads_are_rows_the_runtime_writes() -> None:
    for work in measure.workloads():
        made = list(measure.itertools.islice(work.make(storage.DAY_MS, 1, measure.random.Random(1)), 400))
        last: dict[str, str] = {}
        for row in made:
            assert row.startswith(("anolis_signal,", "anolis_device_health,", "anolis_provider_health,", "anolis_auto"))
            assert row.rsplit(" ", 1)[1].isdigit() and "@" not in row
            assert sum(row.count(f"{',' if name == 'quality' else ' '}{name}=") for name in measure.ROW_FIELDS) == 1
            series, fields, _ = row.rsplit(" ", 2)
            if row.startswith("anolis_signal,"):
                assert last.get(series) != fields, "a reading that has not changed is not written"
                last[series] = fields
        keys = [(row.rsplit(" ", 2)[0], row.rsplit(" ", 1)[1]) for row in made]
        assert len(set(keys)) == len(keys), "two rows of a series at one time are one point"


def test_every_figure_the_estimator_needs_is_measured() -> None:
    names = {work.name for work in measure.workloads()}
    assert names >= {*measure.HEALTH_KINDS, *measure.DOUBLE_WORKLOADS, "quiet", "mix"}
    assert set(storage.HEALTH_DISK_BYTES) == set(measure.HEALTH_KINDS)
