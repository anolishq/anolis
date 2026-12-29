"""What InfluxDB stores for the tag values the runtime writes (#1029).

`tests/contracts/telemetry-timeseries/tag-values.json` holds ids and the text escape_tag() in
core/telemetry/influx_sink.hpp writes for each; a unit test there checks that
it does. Here that text goes to a real InfluxDB.
"""

from __future__ import annotations

import csv
import json
from pathlib import Path

import requests

from tests.observability.harness import Influx

TABLE = Path(__file__).parents[1] / "contracts" / "telemetry-timeseries" / "tag-values.json"
CASES = json.loads(TABLE.read_text(encoding="utf-8"))["cases"]


def _write(influx: Influx, lines: list[str]) -> requests.Response:
    return influx.session.post(
        f"{influx.url}/api/v2/write",
        params={"org": influx.org, "bucket": influx.bucket, "precision": "ms"},
        data="\n".join(lines).encode(),
        timeout=10,
    )


def test_every_tag_value_the_runtime_writes_is_stored(influx: Influx, now_ms: int) -> None:
    """Alone in the first tag and alone in the last, where a comma and a space end the value.

    A string field with an `=` follows: a line split at the wrong space fails
    there. With the value in both tags, the second copy can hide such a split.
    """
    influx.clear()
    written = [pair for c in CASES for pair in ((c["written"], "plain"), ("plain", c["written"]))]
    stored = [pair for c in CASES for pair in ((c["stored"], "plain"), ("plain", c["stored"]))]
    lines = [
        f'tag_values,device_id={device},signal_id={signal} n={i}i,value_string="x=1" {now_ms}'
        for i, (device, signal) in enumerate(written)
    ]
    response = _write(influx, lines)
    assert response.status_code == 204, response.text

    flux = (
        f'from(bucket: "{influx.bucket}") |> range(start: -1h)'
        ' |> filter(fn: (r) => r._measurement == "tag_values" and r._field == "n")'
        ' |> group() |> keep(columns: ["device_id", "signal_id", "_value"])'
    )
    result = influx.session.post(
        f"{influx.url}/api/v2/query",
        params={"org": influx.org},
        headers={"Content-Type": "application/vnd.flux", "Accept": "application/csv"},
        data=flux.encode(),
        timeout=10,
    )
    assert result.status_code == 200, result.text
    rows = {int(r["_value"]): (r["device_id"], r["signal_id"]) for r in csv.DictReader(result.text.splitlines())}
    assert rows == dict(enumerate(stored))


def test_a_backslash_the_runtime_guards_costs_the_batch_without_it(influx: Influx, now_ms: int) -> None:
    """Why the runtime adds a character: at the end of a name, doubled or not, and before an escape.

    The plain row comes second: before an escape, it is the next row that is misread.
    """
    for written in ("dev\\", "dev\\\\", "a\\\\ b\\\\,c"):
        response = _write(
            influx,
            [
                f'tag_values,device_id={written},signal_id=plain n=1i,value_string="x=1" {now_ms}',
                f"tag_values,device_id=plain,signal_id=plain n=2i {now_ms}",
            ],
        )
        assert response.status_code == 400, f"{written!r}: {response.status_code} {response.text}"
