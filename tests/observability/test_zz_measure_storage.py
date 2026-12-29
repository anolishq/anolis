"""Draft only: runs the storage measurement in the CI job, after the suite, and prints it."""

import pytest

from tests.observability import measure_storage
from tests.observability.harness import Influx


def test_shard_groups_after_a_change_of_retention(capsys: pytest.CaptureFixture[str]) -> None:
    """What docs/telemetry-storage.md says a bucket made to keep everything does, read in the sources."""
    influx = Influx()
    orgs = influx.session.get(f"{influx.url}/api/v2/orgs", params={"org": influx.org}, timeout=30).json()
    keep_all = {"orgID": orgs["orgs"][0]["id"], "name": "storage-retention", "retentionRules": []}
    made = influx.session.post(f"{influx.url}/api/v2/buckets", json=keep_all, timeout=30)
    month, days = 30 * 86400, 5 * 86400
    with capsys.disabled():
        print(f"\nshard groups: made to keep everything: {made.status_code} {made.json().get('retentionRules')}")
        for what, rule in (
            ("--retention 5d", {"everySeconds": days}),
            ("--retention 30d", {"everySeconds": month}),
            ("--retention 30d --shard-group-duration 0", {"everySeconds": month, "shardGroupDurationSeconds": 0}),
        ):
            reply = influx.session.patch(
                f"{influx.url}/api/v2/buckets/{made.json()['id']}",
                json={"retentionRules": [{"type": "expire", **rule}]},
                timeout=30,
            )
            shown = influx.session.get(f"{influx.url}/api/v2/buckets/{made.json()['id']}", timeout=30).json()
            print(
                f"shard groups: {what}: {reply.status_code} {reply.json().get('message', '')} {shown['retentionRules']}"
            )


def test_measure_storage(capsys: pytest.CaptureFixture[str]) -> None:
    with capsys.disabled():
        print()
        assert measure_storage.main([]) == 0, "see MEASUREMENT FAILED above"
