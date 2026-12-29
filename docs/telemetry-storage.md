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

- **Expected**: a numeric signal has changed at half of its reads, bools and
  strings never. This is an assumption, not a finding. `--change` sets another
  share.
- **High activity**: every polled signal has changed at every read, and every
  device reports every health metric. With the right call rate the runtime does
  not write more signal and health rows than this.

**Calls count.** After each call that succeeds, the runtime reads the whole called
device again, besides polling it. A tree that calls at every tick therefore writes
far more than polling does: one that called a device with 6 signals twice a tick at
10 Hz wrote 2.6 million rows a day, where polling alone could write 1.06 million.
Give the rate, which for a tree is its ticks a second times the calls it makes at a
tick:

```bash
--calls-per-second sim0/tempctl0=20
```

The option can be repeated, once for each device. A rate without a device counts for
the one where it adds the most rows, which can differ between the two cases, or, with
no inventory, as if one device had every signal. Without the option the tool counts no calls, and
warns if automation is on. [Gating a command](automation-authoring.md#step-2-gate-the-write)
so that it is sent only when it changes saves these rows, and the bus traffic with them.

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
reads/day of a device = 86,400,000 / polling.interval_ms + 86,400 × its successful calls/s
snapshots/day         = 86,400,000 / telemetry.health_interval_ms      (0 if that is 0)

signal rows/day = Σ over polled signals (reads/day of its device × share at which it changed)
health rows/day = snapshots/day × (providers + devices + 1 with automation)

line protocol/day = Σ rows/day × bytes of that row, its newline included
on disk/day       = Σ rows/day × measured bytes per row of that kind
                    + measured bytes per shard group × shard groups/day
held on disk      = on disk/day × (retention + one shard group)
```

- **Writing follows change, not polling.** The runtime writes a signal when its
  value or quality differs from the last read's, so how often it reads sets the
  most it can write. A double with noise differs at nearly every poll; a setpoint hardly
  ever does. Doubles are compared exactly: there is no deadband.
- **`polling.interval_ms` is the polling cadence of every polled signal.** A signal's
  `poll_hint_hz` does not change it, but one that declares none is never polled
  and never written.
- **A device can have a health row without being in the inventory**, when its provider
  reports it and the runtime has not registered it, such as one missing at startup. The
  estimate leaves those out.
- **Automation adds a health row once its first tick has run**, and from then on in
  every mode. The estimate counts it all day.
- **The size of a row is exact but for its value.** The tool builds the rows as
  the runtime does, with your names. A test compares both with the same sample.
  It takes 17 characters for a double, the usual length of one with noise.
- **A shard group is deleted whole.** InfluxDB cuts a bucket into groups by time,
  and a group goes once all of it is past the retention, so up to one more group is
  held. A bucket gets groups of an hour if it is made to keep less than 2 days, of a
  day for less than 180 days, and of 7 days for more or for everything.
- **Changing the retention later does not change the groups.** A bucket made to keep
  everything, as the Docker Compose stack's is, keeps its groups of 7 days after
  `influx bucket update --retention 30d`, so it holds 37 days and not 31. Give the
  length as well, `--shard-group-duration 1d` here, or that of the rule above for
  another retention. It must not be longer than the retention. By InfluxDB's sources
  it holds for new groups only: a group that exists keeps its length, takes new rows
  until its 7 days end, and goes once those are past the retention.
- **For a bucket with groups of its own**, give the tool what `influx bucket list`
  shows as the shard group duration, as `--shard-group`.

One data point for the share of reads: 4 devices of the simulator with 23 polled
signals, 11 of them doubles, at 500 ms (2026-12-29). At rest 6 signals had changed
at every poll and the rest never: 12 rows a second, of 46 possible. In the minute
after both motors were started it was 14 a second on average, as their two speeds
changed too until they had settled.

## What InfluxDB keeps

Measured on 29 December 2026 with InfluxDB 2.10.3 on a GitHub-hosted Ubuntu 26.04
runner ([CI run 52624404944](https://github.com/anolishq/anolis/actions/runs/52624404944)),
by `tests/observability/measure_storage.py`, which `just measure-storage` runs. A poll
is every 500 ms and a health snapshot every 15 s:

| Workload | Rows | Line protocol, B/row | Just written, B/row | Compacted, B/row | Of it data, B/row |
| --- | --- | --- | --- | --- | --- |
| 6 doubles with 1% noise, 1 day | 1,036,800 | 162.9 | 19.4 | 9.48 | 9.39 |
| the same readings rounded to 2 decimals | 974,362 | 149.4 | 12.1 | 9.49 | 9.40 |
| 6 doubles that move by 0.01 to 0.03, 1 day | 1,036,800 | 149.7 | 11.9 | 9.65 | 9.56 |
| 6 doubles that move by 1/16 to 3/16, 1 day | 1,036,800 | 151.7 | 11.8 | 4.26 | 4.18 |
| 6 doubles with noise around zero, new at half the polls, 1 day | 518,720 | 166.0 | 21.6 | 11.79 | 11.62 |
| 60 doubles with 1% noise, new about once a minute, 1 day | 86,365 | 157.5 | 24.7 | 13.47 | 12.28 |
| 4 bools, a string and an integer, new each second, 1 day | 518,400 | 148.0 | 10.2 | 3.22 | 3.05 |
| health of 5 devices, 7 days | 201,600 | 212.0 | 41.2 | 16.38 | 14.36 |
| health of 5 devices with all 17 metrics, 7 days | 201,600 | 596.8 | 163.7 | 54.92 | 52.91 |
| health of a provider, 7 days | 40,320 | 373.8 | 112.2 | 36.37 | 28.44 |
| health of automation, 7 days | 40,320 | 232.8 | 93.0 | 36.37 | 28.44 |
| 3 noisy doubles, 4 in sixteenths, and health, 1 day | 1,249,920 | 159.8 | 9.0 | 6.89 | 6.82 |

- **The estimator** takes the data figures: 4.1 to 12.3 bytes for a signal row, the
  least and the most a double took, and for health rows 14.4 for a device, 53.0 for
  one with all 17 metrics, and 28.5 for a provider and for automation.
- **A shard group takes 46 to 102 kB besides its data**, most of it index: the least
  for one signal, the most for 60. The estimator adds 103 kB for each. At a group a
  day that is little, at one an hour it is 2.5 MB a day.
- **Regular changes are cheap, rare ones are not.** Each row keeps its time twice, for
  the value and for the quality, and a time compresses by how regular the steps are.
  A signal that changes once a minute costs more a row than one that changes at
  every poll, though far less in all.
- **Observed error:** the last workload took 0.8% more than the figures of the others
  predict. That checks that they add up. It says nothing about values unlike these.
- **Rounding** the noisy readings to 2 decimals did not change a row's data, as 0.01
  has no exact binary form. It saved 6% of the rows, those where the rounded reading
  had not changed.

The measurement writes whole days of rows with past timestamps, then waits until
InfluxDB has compacted each shard into one file. It needs two settings an install does
not have: InfluxDB flushed its cache after 10 s without a write instead of 10 minutes,
and compacted a shard fully after 10 s without one instead of 4 hours.

### The newest rows take more

"Just written" is right after a day or a week of rows was written in one go, most of
them still in the write-ahead log: 1.2 to 3.2 times the compacted size. That was 7 to
16% of the line protocol for signal rows, and 19 to 40% for health rows.

**An install that writes few rows at a time takes more than that in the log**, because
each write names its series again. The runtime writes once a second, or at 100 rows.
Computed from how InfluxDB encodes its log, and not measured, a signal row takes
about 17 bytes there in writes of 100 rows, 36 in writes of 12, 61 in writes of 6 and
176 in writes of one. The simulator at rest writes 12 rows a second, so about 4 times
the compacted size. The log is emptied each time InfluxDB writes its cache to a data
file, by default at 25 MiB or after 10 minutes without a write.

On an install, a shard is compacted fully only once nothing has been written to it for
4 hours. With groups of a day, which start at midnight UTC, that is today's group
and, until about 04:00 UTC, yesterday's. With groups of 7 days it is up to a week.

### A worked example

The simulator at rest: 6 of its doubles change at every poll of 500 ms, and it has
5 devices, one provider and automation, with health every 15 s. Nothing calls a device.

```bash
python3 tools/telemetry-storage/telemetry_storage.py \
  --signals 6 --devices 5 --automation --calls-per-second 0 --change 1 --retention 30d
```

| Expected | |
| --- | --- |
| Rows a day | 1,077,120, of which 40,320 health |
| Line protocol a day | 170 MB |
| On disk a day | 5.1 to 13.6 MB |
| On disk, 30 days kept | 158 to 422 MB |

Its values have 1% noise and change regularly, for which the measured figure is 9.4
bytes a row: about 10.6 MB a day, and 330 MB for 30 days.

### What the figures do not say

- **They are not bytes per sample.** Compression depends on the values and on when
  they change. Steps such as 1/16 or 0.25 take less than decimal ones. A constant or
  repeating value takes almost nothing beyond its time.
- **The high end is not a bound for every signal.** It is the most these doubles took.
  Long strings that keep changing take more. So does a row of a signal that changes less
  often than once a minute, or of one with noise around zero that changes that rarely,
  about 14 bytes by computation. Such signals write few rows.
- **They are after compaction.** Compacting also writes the new file before it
  deletes the old ones, so for a moment it needs room for both.
- **They are for few series.** Many more signals, devices or runtimes in one
  bucket make the index larger.
- **They are for one filesystem.** An SD card's block size differs, and nothing
  here says how much compaction wears it.

## Plan the disk

With a retention period, storage grows until the first groups expire and then
levels off. Plan for:

```text
held on disk (high end) + one shard group's line protocol + room for the rest of the host
```

Take the first from the high-activity case with the right call rate, or from a
measured rate at the busiest the machine gets. For a machine whose strings are long and
change often, measure the size too, as below.

The middle term covers the newest group while it is not compacted, and the room that
compacting needs. A row in the write-ahead log stays under its line protocol, by the
same computation, except where a write holds only a row or two. There it can be about a
third more, on a machine that writes very little. Then leave free space on top: a fifth
of the disk is a rule of thumb, not a measurement.

`install.sh --with-observability` keeps 30 days in groups of one day. The Docker
Compose stack keeps everything, in groups of 7 days.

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
on another host, gate a tree's commands so that
they are sent only when they change, or have the provider report a noisy reading in the
steps the sensor resolves. Raising `polling.interval_ms` writes less too, but polls are
also what keeps a device's command watchdog fed and what the freshness checks
expect ([Safety](safety.md)), so I would not change it for storage alone.
