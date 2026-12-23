"""The generated process dashboard's queries, run through Grafana against fixture telemetry."""

from __future__ import annotations

from typing import Any

import process_dashboard as gen
import pytest

from tests.observability.harness import Dashboard, Telemetry, UInt, Window
from tests.observability.scenarios import MINUTE

RUNTIME = "r1"
SIGNALS = [
    {"signal_id": "x", "value_type": "double", "label": "X", "unit": "V"},
    {"signal_id": "n", "value_type": "int64", "label": "N"},
    {"signal_id": "u", "value_type": "uint64", "label": "U"},
    {"signal_id": "b", "value_type": "bool", "label": "B"},
    {"signal_id": "s", "value_type": "string", "label": "S"},
]


def _inventory() -> dict[str, Any]:
    ok = {"code": "OK", "message": "ok"}
    devices = [("p1", "d1", SIGNALS), ("p1", "d2", SIGNALS[:1])]  # x on two devices
    return {
        "devices": {
            "status": ok,
            "devices": [
                {"provider_id": p, "device_id": d, "display_name": d, "type": "test.device"} for p, d, _ in devices
            ],
        },
        "capabilities": [
            {"status": ok, "provider_id": p, "device_id": d, "capabilities": {"signals": s, "functions": []}}
            for p, d, s in devices
        ],
    }


@pytest.fixture(scope="module")
def dashboard() -> Dashboard:
    model = gen.generate(_inventory(), RUNTIME)
    return Dashboard(model["uid"], model)


def _points(grafana, dashboard, panel_id, window) -> list[tuple[int, Any]]:
    """(time, value) of every non-null point, across the panel's series, by time."""
    points = []
    for frame in grafana.panel(dashboard, panel_id, window):
        time_column = next((c for c in frame.columns if c.name in ("Time", "_time")), None)
        if time_column is None:  # an empty result
            assert not any(c.values for c in frame.value_columns()), frame
            continue
        times = time_column.values
        for column in frame.value_columns():
            points += [(t, v) for t, v in zip(times, column.values, strict=True) if v is not None]
    return sorted(points)


def _series(grafana, dashboard, panel_id, window) -> dict[str, list[Any]]:
    """signal_id -> values, for the quality panel's one series per signal."""
    found: dict[str, list[Any]] = {}
    for frame in grafana.panel(dashboard, panel_id, window):
        for column in frame.value_columns():
            found.setdefault(column.labels.get("signal_id", column.name), []).extend(
                v for v in column.values if v is not None
            )
    return found


def signal(device: str, signal_id: str) -> int:
    return gen._stable_id("signal", "p1", device, signal_id)


def quality(device: str) -> int:
    return gen._stable_id("quality", "p1", device)


def live(now_ms: int) -> Telemetry:
    """A runtime that ran through the last hour and more: provider health every minute (#497)."""
    t = Telemetry()
    for minute in range(62, 0, -1):
        t.provider_health(now_ms - minute * MINUTE, runtime=RUNTIME, provider="p1")
    return t


@pytest.mark.parametrize(
    "signal_id, value, drawn",
    [("x", 2.5, 2.5), ("n", -4, -4.0), ("u", UInt(7), 7.0), ("b", True, 1), ("s", "RUNNING", "RUNNING")],
)
def test_each_value_type_is_drawn(grafana, dashboard, load, now_ms, hour, signal_id, value, drawn):
    load(live(now_ms).signal(now_ms - 5 * MINUTE, provider="p1", device="d1", signal=signal_id, value=value))
    points = _points(grafana, dashboard, signal("d1", signal_id), hour)
    assert points and points[-1][1] == drawn
    # The panel's value mappings are keyed 0 and 1; True == 1 in Python, so check the type too.
    assert isinstance(points[-1][1], bool) == isinstance(drawn, bool)


@pytest.mark.parametrize("signal_id, value", [("x", 4.25), ("b", True), ("s", "IDLE")])
def test_a_value_unchanged_since_before_the_range_is_held_across_it(
    grafana, dashboard, load, now_ms, hour, signal_id, value
):
    """A window with no new events still shows the value, from the start of the range to its end."""
    load(live(now_ms).signal(now_ms - 3 * 60 * MINUTE, provider="p1", device="d1", signal=signal_id, value=value))
    points = _points(grafana, dashboard, signal("d1", signal_id), hour)
    assert points, "nothing drawn"
    assert points[0][0] <= hour.start_ms + hour.interval_ms
    assert points[-1][0] > hour.stop_ms - hour.interval_ms
    assert len({v for _, v in points}) == 1


def test_a_window_shows_the_last_value_in_it_not_a_mean(grafana, dashboard, load, now_ms):
    window = Window.last(3600, now_ms=now_ms, interval_ms=60_000)
    start = now_ms - 30 * MINUTE - (now_ms % MINUTE)
    t = live(now_ms)
    t.signal(start + 1_000, provider="p1", device="d1", signal="x", value=0.0)
    t.signal(start + 2_000, provider="p1", device="d1", signal="x", value=10.0)
    load(t)
    assert {v for _, v in _points(grafana, dashboard, signal("d1", "x"), window)} == {10.0}


def test_a_stopped_runtime_is_not_seeded(grafana, dashboard, load, now_ms, hour):
    """No provider health in the range: the runtime is gone, so its old values are not carried in."""
    t = Telemetry().provider_health(now_ms - 3 * 60 * MINUTE, runtime=RUNTIME, provider="p1")
    t.signal(now_ms - 3 * 60 * MINUTE, provider="p1", device="d1", signal="x", value=1.0)
    load(t)
    assert _points(grafana, dashboard, signal("d1", "x"), hour) == []


def _between(points, start_ms, stop_ms):
    return [v for at, v in points if start_ms < at < stop_ms]


def test_a_runtime_that_stops_inside_the_range_is_not_drawn_on(grafana, dashboard, load, now_ms, hour):
    """#497: nothing is written at a stop, so the last value and quality must not run to the end."""
    t = Telemetry()
    for minute in range(58, 29, -1):  # a heartbeat a minute, then the runtime stops at -30 min
        t.provider_health(now_ms - minute * MINUTE, runtime=RUNTIME, provider="p1")
    t.signal(now_ms - 50 * MINUTE, provider="p1", device="d1", signal="x", value=3.0)
    load(t)
    points = _points(grafana, dashboard, signal("d1", "x"), hour)
    assert set(_between(points, now_ms - 49 * MINUTE, now_ms - 31 * MINUTE)) == {3.0}  # running
    assert _between(points, now_ms - 28 * MINUTE, now_ms) == []  # stopped, past the hold
    assert _series(grafana, dashboard, quality("d1"), hour)["x"]  # quality was drawn while running
    quality_points = _points(grafana, dashboard, quality("d1"), hour)
    assert _between(quality_points, now_ms - 28 * MINUTE, now_ms) == []


def test_a_stop_and_a_restart_inside_the_range_leave_a_gap(grafana, dashboard, load, now_ms, hour):
    t = Telemetry()
    for minute in (*range(58, 39, -1), *range(20, 0, -1)):  # down from -40 to -20 min
        t.provider_health(now_ms - minute * MINUTE, runtime=RUNTIME, provider="p1")
    t.signal(now_ms - 55 * MINUTE, provider="p1", device="d1", signal="x", value=3.0)
    load(t)
    points = _points(grafana, dashboard, signal("d1", "x"), hour)
    assert set(_between(points, now_ms - 54 * MINUTE, now_ms - 41 * MINUTE)) == {3.0}
    assert _between(points, now_ms - 38 * MINUTE, now_ms - 21 * MINUTE) == []
    assert set(_between(points, now_ms - 19 * MINUTE, now_ms)) == {3.0}  # held again after the restart


def test_a_window_shorter_than_the_health_interval_is_not_a_gap(grafana, dashboard, load, now_ms):
    """Windows of 5 s, heartbeats 15 s apart: the hold bridges them while the runtime runs."""
    window = Window.last(10 * 60, now_ms=now_ms, interval_ms=5_000)
    t = Telemetry()
    for second in range(600, 0, -15):
        t.provider_health(now_ms - second * 1000, runtime=RUNTIME, provider="p1")
    t.signal(now_ms - 590 * 1000, provider="p1", device="d1", signal="x", value=3.0)
    load(t)
    points = _points(grafana, dashboard, signal("d1", "x"), window)
    held = _between(points, now_ms - 585 * 1000, now_ms - 20 * 1000)
    assert held and set(held) == {3.0}
    times = [at for at, _ in points if now_ms - 585 * 1000 < at < now_ms - 20 * 1000]
    assert max(b - a for a, b in zip(times, times[1:], strict=False)) <= 5_000  # no window dropped


@pytest.mark.parametrize("hours, interval_ms", [(3, 120_000), (24, 600_000)])
def test_windows_longer_than_the_hold_are_drawn_and_end_at_a_stop(grafana, dashboard, load, now_ms, hours, interval_ms):
    """Windows of 2 and 10 min, which do not divide the 1 min hold: every window of a running runtime
    is drawn, and none more than the hold and one window after its stop."""
    window = Window.last(hours * 3600, now_ms=now_ms, interval_ms=interval_ms)
    stop_ms = now_ms - hours * 3600_000 // 2
    t = Telemetry()
    for minute in range(hours * 60 + 2, 0, -1):
        if now_ms - minute * MINUTE <= stop_ms:
            t.provider_health(now_ms - minute * MINUTE, runtime=RUNTIME, provider="p1")
    t.signal(now_ms - (hours * 60 + 1) * MINUTE, provider="p1", device="d1", signal="x", value=3.0)
    load(t)
    times = [at for at, _ in _points(grafana, dashboard, signal("d1", "x"), window)]
    running = [at for at in times if at <= stop_ms]
    assert len(running) >= (stop_ms - window.start_ms) // interval_ms - 1  # no running window dropped
    assert max(times) <= stop_ms + MINUTE + interval_ms


def test_quality_changes_show_on_the_device_quality_panel(grafana, dashboard, load, now_ms, hour):
    t = live(now_ms)
    t.signal(now_ms - 40 * MINUTE, provider="p1", device="d1", signal="x", value=1.0)
    t.signal(now_ms - 20 * MINUTE, provider="p1", device="d1", signal="x", quality="FAULT")  # quality only
    t.signal(now_ms - 3 * 60 * MINUTE, provider="p1", device="d1", signal="n", quality="STALE", value=1)
    load(t)
    series = _series(grafana, dashboard, quality("d1"), hour)
    assert series["x"][0] == "OK" and series["x"][-1] == "FAULT"
    assert set(series["n"]) == {"STALE"}  # seeded from before the range
    assert "s" not in series  # no rows, no series


def test_a_panel_shows_only_its_own_runtime_and_device(grafana, dashboard, load, now_ms, hour):
    t = live(now_ms).provider_health(now_ms - MINUTE, runtime="r2", provider="p1")
    t.signal(now_ms - 5 * MINUTE, provider="p1", device="d1", signal="x", value=1.0)
    t.signal(now_ms - 5 * MINUTE, provider="p1", device="d2", signal="x", value=2.0)
    t.signal(now_ms - 5 * MINUTE, runtime="r2", provider="p1", device="d1", signal="x", value=3.0)
    t.signal(now_ms - 5 * MINUTE, provider="p2", device="d1", signal="x", value=4.0)
    load(t)
    assert {v for _, v in _points(grafana, dashboard, signal("d1", "x"), hour)} == {1.0}
    assert {v for _, v in _points(grafana, dashboard, signal("d2", "x"), hour)} == {2.0}


def test_annotations_show_this_runtime_and_untagged_rows(grafana, dashboard, load, now_ms, hour):
    t = Telemetry()
    t.mode_change(now_ms - 10 * MINUTE, "IDLE", "MANUAL", runtime=RUNTIME)
    t.mode_change(now_ms - 9 * MINUTE, "MANUAL", "AUTO", runtime="r2")
    t.mode_change(now_ms - 8 * MINUTE, "AUTO", "IDLE", runtime=None)
    t.parameter_change(now_ms - 7 * MINUTE, "rate", "1", "2", runtime=RUNTIME)
    t.parameter_change(now_ms - 6 * MINUTE, "rate", "2", "3", runtime="r2")
    load(t)
    modes = sorted(v for f in grafana.annotation(dashboard, "Mode Changes", hour) for v in f.column("text").values)
    assert modes == ["Mode: AUTO -> IDLE", "Mode: IDLE -> MANUAL"]
    params = [v for f in grafana.annotation(dashboard, "Parameter Changes", hour) for v in f.column("text").values]
    assert params == ["rate: 1 -> 2"]


def test_a_series_with_points_on_both_sides_of_the_range_start_is_drawn_held(grafana, dashboard, load, now_ms, hour):
    """#620: the seed and the changes are one series, not two tables with the same key."""
    t = live(now_ms)
    t.signal(hour.start_ms - 10 * MINUTE, provider="p1", device="d1", signal="x", value=1.5)
    t.signal(hour.start_ms + 30 * MINUTE, provider="p1", device="d1", signal="x", value=2.5, quality="FAULT")
    load(t)
    points = _points(grafana, dashboard, signal("d1", "x"), hour)
    assert points, "nothing drawn"
    assert points[0][0] <= hour.start_ms + hour.interval_ms and points[0][1] == 1.5
    assert points[-1][0] > hour.stop_ms - hour.interval_ms and points[-1][1] == 2.5
    series = _series(grafana, dashboard, quality("d1"), hour)
    assert series["x"][0] == "OK" and series["x"][-1] == "FAULT"
