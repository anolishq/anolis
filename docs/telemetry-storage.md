# Telemetry storage

How much telemetry a runtime writes to InfluxDB, how much disk that takes, and
how to plan for it. [Telemetry and dashboards](observability.md) covers what is
written and how to turn it on.

Three sizes are easy to mix up:

- **Line protocol**: the text the runtime sends to InfluxDB. It is mostly names,
  about 150 to 170 bytes for a signal row. It is what the network carries.
- **InfluxDB's files**: what the database keeps after compressing the rows,
  far less than the line protocol. It is what a retention period limits.
- **Everything else on the host**: the runtime's run journal and logs,
  InfluxDB's and Grafana's own logs, the system. Nothing here estimates it.

## Estimate it

`tools/telemetry-storage/telemetry_storage.py` in the anolis repository
estimates a day's rows and bytes from a runtime config and the machine's
signals. It needs Python 3.10, and PyYAML only for `--config`.

```bash
python3 tools/telemetry-storage/telemetry_storage.py \
  --config anolis-runtime.yaml --inventory inventory.json --retention 30d
```

The inventory is the runtime's own description of the machine, saved from its
HTTP API in the form `tools/process-dashboard` reads too:

```bash
api=http://127.0.0.1:8080
curl -s $api/v0/devices > devices.json
jq -r '.devices[] | "\(.provider_id)/\(.device_id)"' devices.json \
  | while read -r device; do curl -s "$api/v0/devices/$device/capabilities"; done \
  | jq -s --slurpfile devices devices.json '{devices: $devices[0], capabilities: .}' \
  > inventory.json
```

Without a machine to ask, give `--signals` and `--devices`. The tool prints
everything it had to assume.

It gives two cases:

- **Expected**: numeric signals change at half of the polls, bools and strings
  never. This is an assumption, not a finding. `--change` sets another share.
- **High activity**: every polled signal changes at every poll, and every device
  reports every health metric. Polling cannot write more than this. What comes on
  top is small: a successful call polls its device once more, and each mode or
  parameter change is a row.

### Better than assuming: measure the rate

Run the machine as it will be used for ten minutes, and read `total_written` at
the start and at the end:

```bash
curl -s http://127.0.0.1:8080/v0/telemetry/status | jq .total_written
```

It counts every row InfluxDB accepted since the runtime started. Rows a day are
the difference, times 86400, over the seconds between the two. Give them as
`--rows-per-day` in place of the assumption. A machine that runs experiments has
more than one rate, so measure it at rest and at work.

To see which signals write the most, count their rows in InfluxDB:

```flux
from(bucket: "anolis")
  |> range(start: -10m)
  |> filter(fn: (r) => r._measurement == "anolis_signal" and r._field == "quality")
  |> count()
```

## The formula

```text
polls/day   = 86,400,000 / polling.interval_ms
health/day  = 86,400,000 / telemetry.health_interval_ms      (0 if that is 0)

signal rows/day = polls/day × Σ over polled signals (share of polls at which it changed)
health rows/day = health/day × (providers + devices + 1 with automation)

line protocol/day = Σ rows/day × bytes of that row, its newline included
on disk/day       = Σ rows/day × measured bytes per row of that kind
held on disk      = on disk/day × (retention + one shard group)
```

- **Writing follows change, not polling.** The runtime writes a signal when its
  value or quality differs from the last poll's, so polling sets the most it can
  write. A double with noise differs at nearly every poll; a setpoint hardly
  ever does. Doubles are compared exactly: there is no deadband.
- **`polling.interval_ms` is the cadence of every polled signal.** A signal's
  `poll_hint_hz` does not change it, but one that declares none is never polled
  and never written.
- **Automation adds a health row once its first tick has run**, and from then on in
  every mode. The estimate counts it all day.
- **The size of a row is exact but for its value.** The tool builds the rows as
  the runtime does, with your names. A test compares both with the same sample.
  It takes 17 characters for a double, the usual length of one with noise.
- **A shard group is deleted whole.** InfluxDB cuts a bucket into groups by time:
  an hour each if it keeps less than 2 days, a day up to 6 months, 7 days beyond
  that or for a bucket that keeps everything. A group goes once all of it is past
  the retention, so up to one more group is held. The tool assumes these
  defaults. A bucket made with its own shard group duration differs.

One data point for the share of polls: 4 devices of the simulator with 23 polled
signals, 14 of them doubles, at 500 ms (2026-12-29). At rest 6 signals changed,
at every poll, and the rest never. With both motors started, 10 did. That was
about 12 and 14 signal rows a second, of 46 possible.

## What InfluxDB keeps

Measured on 29 December 2026 with InfluxDB 2.10.3 on a GitHub-hosted Ubuntu 26.04
runner ([CI run 52615018763](https://github.com/anolishq/anolis/actions/runs/52615018763)),
by `tests/observability/measure_storage.py`, which `just measure-storage` runs:

| Workload | Rows | Line protocol, B/row | On disk just after writing, B/row | Compacted, B/row |
| --- | --- | --- | --- | --- |
| 6 doubles with noise in every digit, a row each 500 ms, 1 day | 1,036,800 | 162.9 | 19.4 | 9.48 |
| 6 doubles rounded to 2 decimals, a row each 500 ms, 1 day | 1,036,800 | 149.7 | 11.9 | 9.65 |
| 6 doubles in steps of 1/16, a row each 500 ms, 1 day | 1,036,800 | 151.7 | 11.8 | 4.26 |
| 4 bools, a string and an integer, a row each second, 1 day | 518,400 | 148.0 | 10.3 | 3.22 |
| health of 5 devices, a provider and automation each 15 s, 7 days | 282,240 | 238.1 | 50.0 | 19.82 |
| 3 noisy doubles and 4 in sixteenths each 500 ms, health each 15 s, 1 day | 1,249,920 | 159.8 | 8.8 | 6.89 |

- **The estimator** takes 4.3 to 9.7 bytes for a signal row, the least and the
  most a double took, and 19.8 for a health row. The top is the rounded doubles,
  not the noisy ones: rounding to decimals saved nothing.
- **Observed error:** the last workload, predicted from the figures of the others,
  came out 0.5% too large. That checks that they add up. It says nothing about
  values unlike these.
- **A shard group takes about 50 kB** even for a signal that writes once an hour,
  most of it index. That is little at a group a day, and 1.2 MB a day at one an
  hour.

The measurement writes whole days of rows with past timestamps, then waits until
InfluxDB has compacted each shard into one file, which took 53 s. It needs two
settings an install does not have: InfluxDB flushed its cache after 10 s without a
write instead of 10 minutes, and compacted a shard fully after 10 s without one
instead of 4 hours.

### The newest rows take more

In that run, rows took 1.2 to 3.2 times their compacted size just after they were
written, and health rows 2.5 times. On an install, a shard is compacted fully only
once nothing has been written to it for 4 hours. With groups of a day, which start
at midnight UTC, that is today's group and, until about 04:00 UTC, yesterday's.
InfluxDB compacts part of a group while it is written, so how much more it takes
varies through the day.

### A worked example

The simulator at rest: 6 of its doubles change at every poll of 500 ms, and it has
5 devices, one provider and automation, with health every 15 s.

```bash
python3 tools/telemetry-storage/telemetry_storage.py \
  --signals 6 --devices 5 --automation --change 1 --retention 30d
```

| Expected | |
| --- | --- |
| Rows a day | 1,077,120, of which 40,320 health |
| Line protocol a day | 170 MB |
| On disk a day | 5.3 to 10.9 MB |
| On disk, 30 days kept | 163 to 337 MB |

Its values have noise in every digit, so the high end is the one to expect. The
network carries about 15 times what the disk keeps.

### What the figures do not say

- **They are not bytes per sample.** Compression depends on the values. Rounding
  to decimals does not make a double small, since 0.01 has no exact binary form;
  steps such as 1/16 or 0.25 do. A constant or repeating value takes almost
  nothing beyond its timestamp.
- **They are after compaction.** Compacting also writes the new file before it
  deletes the old ones, so for a moment it needs room for both.
- **They are for few series.** Many more signals, devices or runtimes in one
  bucket make the index larger.
- **They are for one filesystem.** An SD card's block size differs, and nothing
  here says how much compaction wears it.

## Plan the disk

With a retention period, storage grows until the first groups expire and then
levels off. It needs:

```text
held on disk (high end) + one shard group's line protocol + room for the rest of the host
```

The middle term covers the newest group while it is not compacted, generously.
It is several times what the measurement saw. Then leave free space on top: a fifth
of the disk is a rule of thumb, not a measurement.

`install.sh --with-observability` sets 30 days, which makes groups of one day.
The Docker Compose stack keeps everything.

With no retention limit there is no level to reach. Take the time until the disk
is full from growth you have seen rather than from the estimate:

```text
days until full = free space / (growth over some days / those days)
```

Measure over at least a few whole shard groups, since the size drops as they are
compacted. `du -sh` on InfluxDB's engine directory shows it, or
`storage_shard_disk_size` in InfluxDB's `/metrics`, which leaves out the index.
`ls -l` and `du --apparent-size` read about 33 MB more for each bucket: InfluxDB
reserves that length in its files, and the disk does not hold it yet.

The same reading shows whether a bucket with a retention period has levelled off
where the estimate said.

If it is too much, in the order I would try: shorten the retention, run InfluxDB
on another host, or have the provider report a noisy reading in the steps the
sensor resolves. Raising `polling.interval_ms` writes less too, but polls are
also what keeps a device's command watchdog fed and what the freshness checks
expect ([Safety](safety.md)), so I would not change it for storage alone.
