# Changelog

All notable changes to the `anolis` runtime are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project follows [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

Historical note: this changelog was written retrospectively from git history at the
time of the first tagged release (`v0.1.0`). Earlier development was tracked in
commit messages only.

---

## [Unreleased]

### Added

- The runtime sends a heartbeat to a provider that supports it, only while its main
  loop and, in `AUTO`, its behavior tree make progress (#987). When a stalled
  runtime sends none, the provider reports the loss of its controller with the next
  heartbeat it gets, and the runtime logs it. The polls go on when the tree hangs,
  so nothing noticed that before. No output changes. It is on for every provider
  that supports it; `providers[].controller_loss.policy: disabled` turns it off, and
  `heartbeat_timeout_ms` and `progress_timeout_ms` beside it set the times.

### Changed

- **Breaking:** `POST /v0/estop` calls a device held as lost only after `FAULT` and the reply
  (#1221). Until now it made no safe-state call to one at all, so an output stayed on when
  only the reads of its device failed. And when a `FAULT` hook does something there that
  the safe state does not, it made both calls before `FAULT`: with boards that
  answer "no ack" after 1 s a press took 3 s for one board and 9 s for three. An observed
  emergency stop does the same now. What to know:
  - The reply names these devices in the new field `called_later`, and lists their calls in
    `actions` and `failed_actions` as not called yet. `safe_state_achieved` is `false` if the
    safe state names one of them, also where it was `true` because a hook's call and the
    repeat after it worked.
  - Whether the calls worked is in `estop.background_calls` of `GET /v0/runtime/status`, not in
    the reply. A device that came back before its turn is there in `left_to_reassert`, also
    new: its return has sent it the safe state.
  - **An output on a lost device can go off later than before**, as the devices get their calls
    one after the other: behind three boards that answer after 1 s after 6 s instead of 3 s.
  - **It does not go off at all when a clear or a shutdown comes before its turn.**
  - A device is given up at its first call that is not answered, so its other outputs can stay
    on. Until now all of a hook's calls were tried. While somebody goes on pressing, it may
    get no further try, also when it works again.
  - **A second press and a clear wait until the device being called has had all its calls.** The
    press calls no other device before that, also none with power: behind nine calls of 0.4 s
    a pump went off after 3.5 s instead of at once. Devices that answer slowly can make it
    much longer, and so can several presses in quick succession.
  - Do not press until `safe_state_achieved` is `true`: with such a device in the safe state it
    is not, until the device is back or the emergency stop is released. Look at
    `estop.background_calls`.
  - Slow calls on the provider that reads the emergency stop's signal can make its status
    `unknown`, also after a press alone.
  - A client that validates replies against an older copy of the OpenAPI file refuses one with
    `called_later`, and a status with `left_to_reassert`.

  [safety.md](docs/safety.md#devices-that-may-not-answer) has the rest.
- **Breaking:** `POST /v0/estop` while the emergency stop is in force calls the devices in
  `safety.stop_chain.devices` only after `FAULT` and the reply (#1231). The emergency stop
  may have cut their power, and the press waited for each: with two boards that answer "no
  ack" after 1 s and three calls each, 6 s. **So `safe_state_achieved` is `false`
  in that reply when the safe state has one of them, also where it was `true` because they
  had power.** `called_later` names them, and `estop.background_calls` has their outcome.
  A clear sent before their turn cancels their calls. With the status `unknown` they are
  called at once, as before.

### Fixed

- An emergency stop that the runtime observes (`safety.stop_chain`) now turns off the
  devices that still have power (#1197). It only held the latch and entered `FAULT`, so
  a pump on another supply kept running. It now also makes the calls of a
  `POST /v0/estop`, in the background. While the stop is in force, the devices in
  `safety.stop_chain.devices` get none. **Check that `devices` lists only what the stop
  makes safe. And as soon as the stop's signal cannot be read, every output that the
  safe state or a hook turns off now goes off, those in `devices` too.** One bad poll is
  enough: a read that fails, a reading whose quality is not `OK`, or a provider that
  crashes. What a `FAULT` hook switches on, a fan for example, now goes on too. A call
  that fails is not tried again: press the stop when the provider is back.
  [safety.md](docs/safety.md#a-stop-that-the-runtime-observes) has the rest, such as
  what happens at startup and at a shutdown. `estop.background_calls` in
  `GET /v0/runtime/status` is new and tells how far the calls are, which devices were
  left out and which calls failed. A client that validates responses against an older
  copy of the OpenAPI file refuses it.
- `GET /v0/runtime/status` answers while a software stop makes its calls, and says that
  the latch holds (#1197). It waited until the last call was made, up to one
  `timeout_ms` for each provider that did not answer. An emergency stop observed
  meanwhile now enters `FAULT` at once, and the runtime goes on watching its providers
  and the signal to shut down. It still ends only after the presses. A clear still waits
  until every stop has made its calls. When several presses are waiting, a clear sent
  after the last one now releases the latch once they are done. It got a `409`, as if
  they had come after it. It is the same when the emergency stop was pressed and
  released again while a press was making its calls: a clear sent after that releases
  both stops, as it already did when no press was running. If an emergency stop is
  observed during a press and someone then changes the mode, the next press can also
  make the hooks for leaving the mode in which the emergency stop was observed. One with
  `from: MANUAL` or `from: IDLE` and no `to: FAULT` may switch something on.
- A provider that hangs no longer holds up `GET /v0/providers/health`, or the health
  written to InfluxDB, for its whole `timeout_ms` (#454). Every provider was asked in
  turn. They are now asked together, and the reply waits a second for them, or twice as
  long as the slowest of a provider's last five answers took when that is longer. For one
  that has not answered by then `reported` is `null`. A provider that needs longer than a
  second can therefore have none on the first request, on the first after one it did not answer,
  and when it answers much slower than before. When a provider is given up does not
  change.
- A large call to a provider that hangs no longer blocks for good (#1232). One with more
  than about 64 KB of arguments waited without end for the provider to read it. From then
  on a software stop did not answer, the providers after that one did not get its calls,
  and the runtime did not shut down. Such a call now fails with a `503` after the
  provider's `timeout_ms`, with `may_have_run: false`, and the provider is given up at
  once. **So is a provider that works but needs longer than its `timeout_ms` to take in a
  large call.** Before, such a call could still succeed. And a software stop pressed
  meanwhile reached that provider, where now its calls to it fail. If you send calls that
  large, set `timeout_ms` with room for them.
- `install.sh --with-observability` no longer takes a fresh InfluxDB for one that is
  already set up when its question about that fails (#1241). It then created no bucket
  and no tokens, so no telemetry was stored and Grafana was not provisioned. It now asks
  up to ten times, for at most 68 s, and only a clear yes or no counts. Without one it
  says so and changes nothing in InfluxDB. The install still goes on and exits 0, and
  running it again with the flag once InfluxDB answers finishes the step. Each request
  of the `/health` check after InfluxDB's start now has a limit of 5 s, 103 s in all. One
  that hung held up the install for good. So did the check that follows a failed setup
  request, which has the same limit now. The summary has its `InfluxDB:` line, with the
  org and bucket, only when the install got that far.
- `install.sh --with-observability` no longer waits for good for an InfluxDB that does
  not start, or for an `influx` CLI call or a request to Grafana's health page that hangs
  (#1246). It waits up to 10 minutes for InfluxDB to start, then shows what InfluxDB last
  wrote and goes on without the step. InfluxDB itself goes on starting. Each CLI call now
  has a limit of 30 s and each request to Grafana one of 5 s.
- `install.sh --with-observability` no longer restarts an InfluxDB that already has the
  installer's loopback bind, unless the run installed packages (#1246). One that needs
  longer than the limit to start would begin again with every install. **After a change
  to `/etc/default/influxdb2`, or an apt upgrade of influxdb2 outside the install, restart
  it yourself:** `sudo systemctl restart influxdb`.
- When InfluxDB carries out a setup request that was cut off, its admin credentials are no
  longer lost (#1246). `install.sh --with-observability` now saves the admin credentials in
  `/etc/anolis/influxdb-setup.env` (mode 0600, root), on the disk, before it sends the
  setup request, and the next install with the flag goes on with them. It removes the file once they are
  in `observability.env`. The request now has a limit of 60 s, and none is sent after two
  minutes. When InfluxDB says that it is set up after a failed request, the install waits
  until it accepts the admin token, for 115 s at most. If it does not, the install keeps
  the file and says what to do.
- Setting a new InfluxDB up no longer loses what `observability.env` held (#1246). It is
  kept in `observability.env.replaced-<UTC time>`, and the recorded Grafana password stays
  in use as long as Grafana's database exists, which would not take a new one. An install
  that is stopped before the runtime and Grafana have the new tokens is finished by the
  next one.
- `install.sh` says so when it could not check the startup safe state (#1244). It asked
  the runtime once and said nothing when that failed, so an install that has to fail
  because its safe state cannot run on the machine's devices passed. It now asks up to
  five times, for 33 s at most, and then warns and says how to read it. Without `jq` and
  `python3`, which the offline route does not need, it warns at once. The exit status
  stays 0 in both cases. A run registry that did not answer is no longer
  reported as one that does not record runs.
- A provider that hangs no longer holds up the restart of another, or a shutdown
  meanwhile, for two or three times its `timeout_ms` (#1234). After a restart the runtime
  asked every provider for its health, two or three times and one after the other, to
  check the config again and to know how long the gaps between polls may be. It now asks
  only the provider that restarted, and once. For the others it goes by what each said at
  its own last start. So a software stop pressed just after a restart no longer waits
  behind such a question to another provider. A provider whose report failed or took
  longer than `timeout_ms` is not asked again for these checks until it restarts itself:
  until then nothing warns that its watchdog can trip between two polls, and a device it
  lacks is reported as unknown, not as missing. Startup asks as before, and waits for
  every report in full.
- `install.sh --rollback` fails when the version it put back does not work (#1250): when
  the health check got no status from the runtime within 30 s, or the safe state cannot
  run on the machine's devices. It ended with "rollback complete" and exit status 0. It
  now names the reason, says when only the binaries went back, and exits 1, as an install
  does. The files stay as the rollback left them. A startup safe state that could not be
  read is still only a warning, and without `curl` the rollback ends with "health NOT
  checked"; both exit 0, unless the runtime crashes after the restart, as below.
  `--no-start` never kept a rollback from restarting the runtime, but it did keep it from
  checking. It now says that the flag does not apply, and checks.
- An install or a rollback on a machine with `http.enabled: false` no longer waits 30 s and
  fails because nothing answers (#1250). It says that the health was not checked because
  the API is off, and exits 0 unless the restart itself failed or the runtime crashes
  after it, as below.
- An install or a rollback that cannot ask the runtime over HTTP, without `curl` or with
  `http.enabled: false`, fails when the runtime crashes after the restart (#1254). It
  exited 0. It now watches the runtime's process for 15 s, so it takes that much longer.
  When the process lasts, it ends as before, with "health NOT checked" and exit status 0.
  Providers start one after another: one that does not answer ends the runtime after the
  start of all before it, its `hello_timeout_ms` and up to 3 s to stop it. With slow ones
  before it that can still come after the 15 s.
- When `install.sh --with-observability` sets a new InfluxDB up, `anolis-telemetry-export`
  no longer keeps the read token of an earlier one (#1255). The install replaces a token
  that an install recorded before, and restarts the service if it runs. One set by hand is
  left alone, with a warning. When InfluxDB refuses the recorded credentials, a blank
  token is no longer filled from them.

## [0.21.0] - 2026-12-30

0.21.0 is a minor release because it has breaking changes (`docs/dependencies.md`:
before 1.0, that bumps MINOR). Some change what a running machine does with the config
it has. Read these notes before upgrading; the entries below have the detail.

**Breaking, in short.** Each is explained below.

With the config you have, the machine behaves differently:

- A provider is given up after three unanswered requests in a row, not after one (#986).
- A software stop also makes the calls of the `FAULT` hooks (#1195, #1198).
- A `CallDevice` node that fails three times in a row ends in `FAULT` (#1177).

Something is refused, or reads differently:

- YAML merge keys in a runtime config (#1096), `now_ms` in a behavior tree (#817) and
  run data nested deeper than 64 levels (#1182) are refused.
- `install.sh` stops on a `runtime_profiles` entry it cannot use (#1047), and on an
  uninstall that would delete recorded data (#1155).
- `execution_reason` is `engine_fault` where it was `terminal_failure` (#575).
- A run's record no longer has `experiment_label`, the old name of `label`
  (anolishq/.github#205).

**Upgrading.** `install.sh` checks the config the machine will run. If 0.21.0 refuses
it, the install fails, says what to fix and puts the previous version back. It does not
check the project's other variants. For those, and for an upgrade made any other way,
run the new runtime's check on the machine first, with the installed API token in its
environment:

```bash
sudo sh -c 'set -a; . /etc/anolis/runtime.env; <new anolis-runtime> --check-config <file>'
```

The check loads the behavior tree too. To go back, run `install.sh --rollback`.

**Before you upgrade, look at three things in your config:**

1. **Calls that take long**, such as a dose that one call carries out. See the next
   paragraph.
2. **`FAULT` hooks against `safety.safe_state`.** A stop now does what either of them
   does. If a hook switches off something your safe state leaves running on purpose,
   take it out of the hook.
3. **Hooks without a `to`**, or with `"*"`. They run on a change to `FAULT` as well. One
   that switches something on when leaving `MANUAL` needs `to: AUTO`.

**A call can be carried out more than once after a timeout.** The runtime gave a
provider up after one reply that did not come within `timeout_ms`. It now does so after
three in a row (#986). A tree sends a failed call again, so a call that takes longer
than `timeout_ms` can be carried out up to three times. In a test, a call that took 3 s
with a `timeout_ms` of 2 s was carried out three times, where 0.20.0 carried it out
once. For a call that is not safe to repeat, set the provider's `timeout_ms` longer than
the call takes, or `controller_loss.executor_failures: 1` to have the old rule back. A
pump that one call starts and another stops is not affected in this way.

**A provider that hangs is noticed later.** At the default `timeout_ms` of 5 s, the
runtime gives it up after 15 s, where it took 5 s. A tree that calls the provider all
the time reaches `FAULT` then. If the tree has nothing to send meanwhile, the runtime
restarts the provider and can stay in `AUTO`. Until then the outputs of that provider
stay as they are, a heater included, unless the board has a watchdog of its own that
switches them off. The tree waits on each of its calls to it.

**`FAULT` does not reach a provider that hangs**, and nothing is sent again when it is
back: its outputs stay as the restarted provider leaves them, as in 0.20.0. Send a
software stop once it is `AVAILABLE`, and look at the outputs.

A lower `timeout_ms` shortens that time. `executor_failures: 1` does too, but then one
slow reply is enough: in a test with a `timeout_ms` of 2 s, a single reply that took 2.6
s ended in `FAULT`, and with the default the machine stayed in `AUTO`.

**What a software stop does differently:**

- **Its calls go first.** They no longer wait behind the polls and the calls of the tree
  and other clients (#986). With a simulated provider that takes 100 ms for each request
  and six clients that read without a pause, a stop of three calls took 1.1 s, and 4.8 s
  in 0.20.0. A request in progress is still finished first. During a stop, one
  unanswered request is enough to give a provider up, as in 0.20.0, so that the others
  get their calls.
- **With automation on, it also makes the calls of your `FAULT` hooks**, for each device
  where they do something that the safe state does not, and then the safe state's calls
  for that device again (#1198). In 0.20.0 an output that only a hook turns off stayed
  on, and the reply could still say `safe_state_achieved: true`. What a hook switches
  on, a stop now switches on too. If the safe state makes every call of the hooks, in
  the same order for each device, a stop sends what it sent before.
- **Without a safe state, it makes the hooks' calls on every press**, in `IDLE` and
  `FAULT` too (#1195). They have to be safe to repeat.
- **A press can take longer** if a board is gone and a hook does something on it that
  the safe state does not: 3 s for one such board and 9 s for three, with boards that
  take 1 s to answer "no ack". A lost device that the safe state covers is still not
  called, and costs no time.
- **What was asked for before a stop no longer acts after the clear** (#1196). A waiting
  call, a change to `AUTO`, one from `FAULT` or `IDLE` to `MANUAL`, or a parameter is
  refused with `409`. Send it again if it is still wanted.
- **A clear is refused with `409` if another stop came after it** (#910, #1196). Check
  why that stop came, make the machine safe, then clear again.

A software stop still does not replace a wired one. If a provider goes down during a
stop, send the stop again once it is back. A device whose readings fail is taken for
lost and not called, even if its commands would still work, as in 0.20.0. The reply
names it as "not called": check it on the machine. With `safety.stop_chain`, an
emergency stop that the runtime observes still does not turn off devices that keep their
power: it makes no calls, and holds back those of the `FAULT` hooks (#1197).

**`FAULT` and leaving `AUTO`:**

- From `IDLE`, a change to `FAULT` now makes the calls of `before_transition` hooks
  (#1207). An output that was on in `IDLE` stayed on.
- Where a provider sets `min_interval_ms`, hooks into `FAULT` and out of `AUTO` are no
  longer refused for it (#1201, #1212). The call that turns an output off was refused
  right after the tree had written it, and `AUTO -> MANUAL` could be refused as well.
- `AUTO` is refused with `409` while a device that came back after a loss is getting its
  safe state again (#1165). Ask again a moment later.
- **A `CallDevice` node that fails three times in a row now ends in `FAULT`**, even if
  another node's calls to the same function work (#1177). Correct or remove the call, or
  raise `automation.max_consecutive_call_failures`.

**Refused now:**

- A YAML merge key (`<<`) in a runtime config (#1096). 0.20.0 loaded such a config and
  left the merged settings at their defaults, in `safety` too. Write the keys out.
- `now_ms` on `PeriodicPulseWindow`, `RequestedPulseWindow` or `EmitOnChangeOrInterval`
  in a behavior tree, also `now_ms=""` (#817). Groot2 can have written it. Remove the
  attribute.
- Run `params` and marker payloads nested deeper than 64 levels (#1182).
- `install.sh --project` and `--stage` now put every file that `runtime_profiles` names
  into the bundle, and check it (#1047). So they can stop on a variant that 0.20.0 left
  out without a word. They also stop on an entry that names no file in `config/`, is
  there twice, cannot be read as a plain `<key>: config/<file>` line, or names a file
  that differs from the one with the same name in `config/`.
- `install.sh --uninstall` stops when it finds recorded data under the prefix but
  outside `<prefix>/anolis-data` (#1155). 0.20.0 deleted it. Move it away first. That is
  a run or a latched stop anywhere, and any file at all in a `runtime.data_dir` of your
  own there. It also stops when it cannot read `runtime.data_dir` in `runtime.yaml`, or
  finds it empty or null: write the line plainly, or move that file out of the prefix.

**Clients, dashboards and trees:**

- `execution_reason` in `GET /v0/automation/status` is `engine_fault` when a tick throws
  or calls keep failing (#575). It was `terminal_failure`, which now means only that the
  tree itself ended in failure.
- New keys in replies: `results` and `may_have_run` in `POST /v0/call`, `failed_actions`
  in `POST /v0/mode` and `POST /v0/estop`, `preflight` and `tick_lateness` in the
  automation status, `stale_after_ms` and `poll_hint_hz` in the capabilities. A client
  that validates replies against an older OpenAPI file refuses them.
- **Read `failed_actions` after a stop or a change to `FAULT`.** It names the hook calls
  that did not work. An empty list does not show that the outputs are off.
- **When a call fails, look at `may_have_run` before you send it again.** `true` means
  that it may have been carried out.
- A whole number that is wrong is refused with `400` (#1178). `true` as a `function_id`
  ran function 1.
- In InfluxDB, a name that ends in a backslash is now stored, with an `_` after it, and
  other backslashes are stored once, not twice (#1029).
- With telemetry on, there is a new InfluxDB measurement, `anolis_automation_health`
  (#1106).

**Exports of runs.** A run's record has only `label` now (anolishq/.github#205).
anolis-telemetry-export 0.2.0 and its `scripts/fetch-run-manifest.py` read only the
old name, `experiment_label`. With either of them, an export has no label, and its
Grafana annotation shows the run id. Nothing fails, and the run itself keeps its
label. Use 0.3.0 of both. `install.sh` keeps an exporter that is there already, even
if your profile pins 0.3.0, so look at the version, and change it if it is older. The
next commands are for a machine that was installed with `--with-telemetry-export`. The
second one needs access to PyPI, or give it the wheel from the 0.3.0 release instead.

```bash
sudo /opt/anolis/telemetry-export/venv/bin/pip show anolis-telemetry-export
sudo /opt/anolis/telemetry-export/venv/bin/pip install 'anolis-telemetry-export==0.3.0'
sudo chown -R anolis:anolis /opt/anolis/telemetry-export
sudo systemctl try-restart anolis-telemetry-export
```

The script is not part of the install: take it from the 0.3.0 tag of its repository.
0.3.0 also calls the field `label` in the exports it writes, where 0.2.0 wrote
`experiment_label`: a script or notebook of yours that reads saved exports has to look
for both.

**At startup:** a config that sets `runtime.startup_timeout_ms` below the sum of its
providers' `hello_timeout_ms` and `ready_timeout_ms` now logs a warning, and the wait
for a slow provider ends when that time is up (#754). Leave the key out, and the runtime
allows for all of them. Stopping the runtime no longer waits out `polling.interval_ms`
(#1168).

### Added

- `tools/telemetry-storage/telemetry_storage.py` estimates how much telemetry a
  runtime writes in a day, and what InfluxDB keeps of it for a retention period,
  from a runtime config, the machine's signals and how often devices are called
  (#442). It prints what it assumed, and takes a measured rate in place of its
  assumption. It is in the repository only. [Telemetry
  storage](docs/telemetry-storage.md) has the formula, what a real InfluxDB kept
  on disk, and how to plan for it.
- `examples/automation/`: a provider config, a runtime config and a behavior tree
  that run on the simulator (#820). The tree brings the temperature to a parameter
  you can change. Each release carries them as
  `anolis-<version>-simulator-automation.tar.gz`, and the simulator quickstart
  uses them to end in `AUTO`.
- `schemas/automation/node-model.xml` lists the behaviour tree nodes the runtime
  registers, with their ports, in the XML that tree editors such as Groot2 read
  (#817). `anolis-runtime --dump-node-model` prints it, each release carries it in
  `anolis-<version>-node-model-schema.tar.gz`, and `docs/automation-nodes.md` is
  made from it. Renaming or removing a node or a port is from now on a breaking
  change.
- `GET /v0/devices/{provider_id}/{device_id}/capabilities` gives each signal's
  `stale_after_ms` and `poll_hint_hz` when its provider declares them (#498), so
  a client can tell when a value is past the age its provider allows.
- `ANOLIS_CHECK_INVENTORY`, a CMake option for test builds (#1131). The stop's
  plan, the AUTO gate, the fault-hook coverage in status and the poll targets
  are worked out once per published inventory; with the option on, every read
  that finds one kept also works it out again and aborts on a difference. The
  ThreadSanitizer and compatibility presets turn it on.
- The `200` response of `POST /v0/call` has `results`, the values the provider
  returned for the call, keyed by name and encoded as in `GET /v0/state`; `{}`
  when it returned none (#722). They were dropped. A client that validates
  responses against an older copy of the OpenAPI file refuses the new key.
- An error reply of `POST /v0/call` has `may_have_run`: `false` when the call
  did not reach the provider, `true` when it may have run (#1170). The status
  code does not tell: a `503` can mean either, and a client that called again
  could dose or move twice. When it is `true`, read the device's state before
  calling again. It speaks for that request only, not for an earlier try. A
  client that validates responses against an older copy of the OpenAPI file
  refuses the new key.
- The `200` response of `POST /v0/mode` has `failed_actions`, the mode-transition
  hook calls of that change that did not succeed, each with `device_handle`,
  `function`, `error`, `cause` and `may_have_run` (#1184). A change to `FAULT`
  answered `200` with nothing else when the calls that turn the outputs off had
  failed, so only the log said that an output may still be on. A call the e-stop
  latch holds is listed too, with `may_have_run: false`. A client that validates
  responses against an older copy of the OpenAPI file refuses the new key.
- The reply of `POST /v0/estop` has `failed_actions`, the calls of the `FAULT`
  hooks that the stop made and that did not succeed (#1193). On a machine
  whose safe state drives no output, those hooks are all that turns the outputs
  off, and the reply was the same whether they worked or not. A call that the safe
  state makes too is in `actions` only. A client that validates responses against an
  older copy of the OpenAPI file refuses the new key.
- A failed action of `POST /v0/estop`, and of `startup_safe_state` in
  `GET /v0/runtime/status`, has `may_have_run`, with the meaning it has in an
  error reply of `POST /v0/call` (#1179). It is `false` when no call was made. A
  client that validates responses against an older copy of the OpenAPI file
  refuses the new key.
- At startup, and after it restarts a provider, the runtime checks the devices,
  functions and signals the behavior tree names, and the literal `args` of its
  calls, against what the providers reported (#824). It also finds a call to a
  function whose `allowed_modes` leaves out `AUTO`. It logs each finding and
  lists it in the new `preflight` of
  `GET /v0/automation/status`, which also counts what was not checked. Nothing
  is refused: such a tree still enters `AUTO`. A client that validates this
  response against a copy of the OpenAPI schema needs the new schema, which
  allows and requires the field.
- The startup check of a behavior tree's names (#824) also finds a signal the
  runtime does not poll, as its provider gives it no `poll_hint_hz` (#1173). It
  logs a WARN and lists the signal in `preflight` with the cause
  `signal_not_polled`.
- `GET /v0/automation/status` gives `tick_lateness`, how late the behaviour
  tree's ticks started (#1106): the median, 99th percentile and largest over the
  last 60 s' worth of ticks, the ticks, missed ticks and largest of the current
  run, and how long the oldest tick not started is overdue now. A tick is missed
  if it had not started when the next was due: one a stall held up still runs,
  late, and one due while a refused transition out of AUTO waited for its hooks
  never does. If AUTO is left while a tick hangs, that shows only in
  `overdue_ms`, while it lasts. A client that validates this response against a
  copy of the OpenAPI schema needs the new schema, which allows and requires the
  field.
- With telemetry on, each health snapshot also writes the same numbers to
  InfluxDB as `anolis_automation_health`, with `execution_status`, which says
  whether they are current or the last run's (#1106).

### Changed

- An operator's `MANUAL -> AUTO` is refused while a device that came back from a
  transport loss is having its safe state re-asserted, until those calls have
  finished, whether or not they succeeded (kernel RFC D9, #1165). The refusal
  names the devices. It is judged when AUTO is asked for and again when it
  commits, and the re-arm after the commit releases no device whose re-assert is
  still due or running: that device stays latched until AUTO is entered again. A
  device lost at the transport again does not hold AUTO back; it stays latched.
- **Breaking:** a provider that does not answer one request in time keeps its session
  (#986). That request fails as `DEADLINE_EXCEEDED`, and the next ones are sent. Only
  when 3 reads and calls in a row go without an answer, or 3 reads or 3 calls in a row
  for one device, is the provider marked unavailable, and restarted if its
  `restart_policy` says so. One was enough, and a provider without a restart policy then
  stayed down until the runtime was restarted.
  `providers[].controller_loss.executor_failures` sets the number; 1 gives the old
  behaviour. A late reply is discarded.
- A call that timed out may have been carried out, and the calls after it are no
  longer refused (#986). A tree sends a failed call again, so one whose replies do
  not come in time can be carried out up to 3 times before the provider is given
  up. For a call that is not safe to repeat, such as a dose, set `timeout_ms`
  longer than the call takes, or `executor_failures: 1`.
- A provider that hangs is noticed after 15 s at the default `timeout_ms`, not 5 s
  (#986). In `AUTO`, a tree that calls it fails, and the machine enters `FAULT` and
  makes the calls of its `FAULT` hooks, that much later. Until then each of the tree's
  calls to it can hold up the tree, and its calls to other providers, for a timeout or
  two. Stopping the runtime can take that much longer too. Choose `timeout_ms` for how
  long the machine can wait.
- While a software stop, a re-assert of the safe state or a mode change's hooks
  send their calls, and until startup has run its safe state, one request
  without an answer still ends the provider's session, so the other providers'
  calls wait no longer for a provider that stops answering than they did (#986).
  One that had stopped answering before, and was already unavailable by then, can
  now hold them up for one timeout.
- A software stop's calls go ahead of every other request that waits for the
  same provider (#986). They waited behind the polls, the tree's calls and other
  clients' calls that had come before them. A request in progress is still
  finished first. The same goes for the calls of the `FAULT` hooks that a stop makes
  (#1195, #1198). The startup safe state, and the one sent again when a device returns,
  wait their turn as before.
- **Breaking:** a software stop on an automation machine without a declared safe state
  makes the calls that it cuts short (#1195). When it came while another change to
  `FAULT` was still sending its hooks, its latch refused the rest of those calls and the
  stop made none itself, so an output could stay on. The stop now makes the calls of the
  `-> FAULT` hooks on every press, in `FAULT` and `IDLE` too, and enters `FAULT` after
  them. It makes those of a hook with `to: FAULT` whatever its `from`. For a hook
  without a `to` and with `from: IDLE` or `from: MANUAL`, see `docs/safety.md`. They
  pass `allowed_modes` and `min_interval_ms`, as a declared safe state's calls do. These
  hooks have to be safe to repeat, and a press in `FAULT` now takes as long as its
  calls. An observed emergency stop still cuts such hooks short (#1197).
- **Breaking:** a software stop turns off what a `FAULT` hook turns off, also on a
  machine whose `safety.safe_state` leaves that output out (#1198). A change to `FAULT`
  turned it off, and the stop left it on and could still report
  `safe_state_achieved: true`. After the safe state's calls, the stop now makes the
  hooks' calls for each device where they do something else, or the same in another
  order, and the safe state's calls for that device again, so that the safe state has
  the last word. **An output that your safe state leaves running on purpose now goes off
  if a `FAULT` hook turns it off**, and what such a hook switches on, a stop switches on
  too. A hook must not leave a device worse off than the safe state at any point of its
  sequence, by a value or by a mode: if its next call is not answered, the device stays
  so, and the reply says `safe_state_achieved: false`. The calls of such a safe state
  have to be safe to repeat, and hook calls that failed are in `failed_actions`. A press
  takes longer if such a device is really gone. A safe state that makes every call of
  the hooks, in their order for each device, sends what it sent before, without the hook
  calls that only read. The startup log names a function that both call with different
  arguments, and a device whose same calls stand in a different order. A lost device
  that the safe state covers is still not called (#679).
- What was asked for before a stop, or while its latch held, and still waits
  when the stop is cleared no longer acts after the clear (#1196). An actuating
  call that waited for its provider through both could be sent, and turn on what
  the stop had turned off. It is refused with `409`, "this call is from before a
  stop, or from while it held; it was not sent", and so are the calls of a
  tree's tick that began before. A request can also wait for a free HTTP thread:
  a change to `AUTO`, or from `FAULT` or `IDLE` to `MANUAL`, and a parameter are
  then refused with `409`. Send each again if it is still wanted. A clear does
  not release a stop that came after it was sent: check why that stop came, make
  the machine safe, then clear again. It is the same for a stop observed through
  `safety.stop_chain`. Safe-state calls, and the hooks of a change to `FAULT`,
  out of `AUTO` or into `IDLE`, are sent as before.
- A call of the behavior tree that the latch of a stop refuses, pressed or observed, is
  not counted as a failed call (#1195). When a provider did not answer the stop in
  `AUTO`, the tree could reach the limit while the stop was still making its calls, and
  `GET /v0/automation/status` then gave `engine_fault` as if the tree had failed.
- A device whose read got no answer from its provider is unavailable until the
  next good read, and is not taken for a lost device (#986). The device that
  carries `safety.stop_chain.status` is the exception it was: without a reading
  the stop chain is `unknown`, which holds the software stop.
- A provider is withdrawn for a restart before its old process stops, and
  published again with its new session and devices in one step (#1131). A call
  that arrives while it is withdrawn is refused with `Provider not available`,
  as during a restart before. A call checked against the old provider and
  served on its session after the withdraw is refused as `UNAVAILABLE`,
  "Provider <id> was withdrawn for a restart while this call waited; nothing
  was sent", with no call record, where it failed as "Provider call failed:
  Provider process not running"; under supervision that is a call whose
  provider crashed while it waited. The tree still counts it as a failed call.
- A call that makes outputs safe (the stop's calls, the startup safe state, a
  re-assert, a hook on an entry to FAULT) that fails with nothing of it written
  is sent once more if its provider was published again while it waited,
  worked out from the new inventory: a zero is built from the new device's
  function, and a function the new inventory lacks is a config failure (#1131).
  A provider still down when the call fails is not retried, so 0.20.0's advice
  stands: send the stop again once the provider is back.
- **Breaking:** `GET /v0/automation/status` gives `execution_reason:
  engine_fault` when a tick throws, or when the calls to one device and function, or
  those of one `CallDevice` node, have failed
  `automation.max_consecutive_call_failures` times in a row (#575, #1177). Both gave
  `terminal_failure`, which now means only that the tree itself ended in
  `FAILURE` under `automation.on_terminal: stop`. A client that takes
  `terminal_failure` for a fault must look for `engine_fault`.
  `execution_status` is still `failed` for all of them.
- **Breaking:** `PeriodicPulseWindow`, `RequestedPulseWindow` and
  `EmitOnChangeOrInterval` no longer have a `now_ms` port (#817). It overrode the clock
  for tests. A tree that sets it on a node it runs, `now_ms=""` included, is refused at
  load and by `--check-config`: remove the attribute. Groot2 with its default
  preferences wrote `now_ms=""` when it saved with a node model that had the port.
- `CallDevice`'s `args` defaults to an empty string, not `{}` (#817), so Groot2
  does not draw a new node as invalid. Either sends a call with no arguments.
- `GET /v0/runtime/status` and `GET /v0/providers/health` list providers in
  order of provider id (#1131). The order was that of a hash map, and not
  specified.
- The runtime builds against anolis-protocol v1.11.0, pinned in
  `core/CMakeLists.txt`. It was v1.10.0. The new version adds controller-loss
  messages, which the runtime does not send yet. Providers built with an older
  version need no change.
- **Breaking:** a run's record no longer has `experiment_label`, the deprecated second
  name of `label` (anolishq/.github#205). It is gone from every reply that carries a run,
  the OpenAPI file and the run log: read `label`. A stored record that has only the old
  name is still read. anolis-telemetry-export 0.2.0 and its
  `scripts/fetch-run-manifest.py` read only the old name. With either of them an export
  has no label, and its Grafana annotation shows the run id. Nothing fails, and the run
  keeps its label. Use 0.3.0 of both. `install.sh` keeps an exporter that is installed
  already, also when the profile pins a newer one.
- **Breaking:** a runtime config with a YAML merge key (`<<`) is refused, naming
  its place (#1096). It loaded with a warning, and every key the merge should
  have brought in was left at its default, in `safety` and `polling` too. Write
  the keys out where they are used. The runtime still accepts anchors and
  aliases; `install.sh` refuses an alias, as before.
- A device with a signal whose quality its provider left unset reads
  `UNAVAILABLE` in `GET /v0/state` and `GET /v0/state/{provider_id}/{device_id}`,
  and its health `STALE` (#524). The device read `OK` in both while the signal
  read `UNAVAILABLE`. The provider protocol does not allow an unset quality, and
  the provider SDKs set `OK` unless told otherwise.
- **Breaking:** `install.sh` puts every file that `runtime_profiles` names into
  the bundle, whatever it is called, and checks it like the files that match the
  pattern `config/anolis-runtime.*.yaml` (#1047). A file with another name was
  left out without a word, so `--variant` could not select it, and with such a
  `manual` file a bundle could not be installed by default. `--stage` and
  `--project` now stop, naming the file or the entry, on a profile that staged
  before when an entry:
  - names a file that is not in `config/`, or no file. Put it there, or correct or
    remove the entry.
  - names a file outside `config/` that differs from the `config/` file of the
    same name, which is the one the install would use, or cannot be read to
    compare them. Name the one in `config/`, or move the other there under a name
    of its own.
  - is one the install cannot read, or is given twice, as is a second
    `runtime_profiles`. The install reads only plain `<key>: config/<file>`
    lines, two spaces in, with LF line ends. A map on one line, an anchor or alias
    as the value, an entry from a merge key, a quoted key, a space in the key or
    the path, or a quote in the file name is refused, and so are CRLF line ends.
    Write the entry as such a line, once, and rename a file whose name has a space
    or a quote.
  - names a file outside the pattern that fails a check. It holds a token, a
    provider command that `components.providers` does not pin, or a path to a file
    the project does not have; its `http` settings are ones the install would
    refuse, conflict with `network: loopback`, or cannot be opened to the network
    as written; or it is not a YAML mapping in UTF-8. Correct the file, or remove
    the entry if the variant is not in use.
- **Breaking:** `install.sh --uninstall` stops when the prefix holds recorded data
  outside `<prefix>/anolis-data`, the one directory it keeps (#1155). It deleted
  a run journal and a latched stop there and said only that it had removed the
  prefix. It names each directory. Stop `anolis-runtime` first and leave it
  stopped, move the directories out of the prefix or delete them, and run the
  uninstall again. What counts is a run journal or a latched stop anywhere under
  the prefix, and any file in the directory `runtime.data_dir` names. An empty
  `.anolis-store` there does not count, and where that is a directory the install
  itself fills, such as `<prefix>/config`, only files in its `runs/` or `estop/`
  do. It also stops on a `runtime.yaml` the installer cannot read, such as one
  with an alias, a quoted key or its `runtime` block on one line, and names the
  part: write it more plainly, or move the file out of the prefix.
- **Breaking:** a run's `params` and a marker's `payload` nested deeper than 64
  levels are refused with `400` (#1182). The object itself is the first level. A
  release build crashed on a depth of about 65,000 to 75,000, without running a
  hook or a safe state, so an output could stay on. A value just below that was
  stored, and could then crash the runtime at each start. A record that an older
  release stored deeper than 64 levels is now skipped. A run with no record left
  to read is not listed, and an event is left out of its run's events. The log
  names the run, and the record stays in its file.
- **Breaking:** a `CallDevice` node whose calls are refused or fail
  `automation.max_consecutive_call_failures` times in a row, 3 by default, puts
  the runtime in `FAULT`, whatever other nodes do (#1177). Failures were counted
  only by device and function. When one function drives several outputs, such as
  the simulator's `set_relay`, a call that worked for one relay set the count back
  for another that never answered, and the machine stayed in `AUTO` and said
  `running`. That count stays, and either one is enough. A tree that lives with a
  node that always fails now goes to `FAULT`: correct or remove the call, or raise
  the limit. The log line and the `FAULT` reason name the node and the arguments.
  `docs/providers.md` now asks for one function per output.

### Fixed

- A hook call on `AUTO -> MANUAL` is no longer refused by its function's
  `min_interval_ms` (#1212). When the tree had just written the output, the call that
  turns it off was refused. A `before_transition` hook with the default `fail_on_error`
  then refused the change to `MANUAL` too, and the tree kept running until the interval
  was over. A hook that switches something on in that change now does so within the
  interval as well. Hooks on `MANUAL -> IDLE` and those toward actuation, such as on
  `FAULT -> MANUAL`, are refused as before.
- A `before_transition` hook on a change from `IDLE` to `FAULT` makes its calls (#1207).
  The `IDLE` gate refused them, so an output that was on in `IDLE` stayed on, unless an
  `after_transition` hook turned it off. A hook with `from: IDLE` and without
  `to: FAULT` may switch something on when leaving `IDLE`, so its calls are still
  refused there. Such a change now takes as long as its calls: until they are done the
  mode reads `IDLE` and a change to `MANUAL` is refused. A hook without a `from` that
  switches something on now does so from `IDLE` too. A software stop does both as well
  (#1195). When someone goes to `MANUAL` and `IDLE` while the `after_transition` hooks
  of a change to `FAULT` still run, the rest of their calls are now sent as well.
- A hook call on a change to `FAULT` is no longer refused by its function's
  `min_interval_ms` (#1201). When the output had been written shortly before, by the
  tree or by hand, the call that turns it off was refused and the output stayed on in
  `FAULT`. Such a call now passes `allowed_modes` too, unless its hook has `from: IDLE`
  or `from: MANUAL` and does not name `to: FAULT`. A software stop follows the same rule
  (#1195). A call of the tree or a client within the interval is refused as before, also
  right after the hook. So is one of a hook on `FAULT -> MANUAL`, which can veto the
  recovery until the interval is over. A hook that switches something on when leaving
  `MANUAL` and has no `to` now does so on a change to `FAULT` within the interval as
  well: give it `to: AUTO`.
- The software stop's latch keeps a config directory whose path is not valid UTF-8
  (#748). Its file named the directory with the bad bytes replaced, so the runtime did
  not take it for its own. The machine did start latched, but without the time of the
  stop. Another project that shares the `data_dir` started latched too, although the
  stopped project was still there. And a project with such a path could not lastingly
  clear the stop of one that is gone: its every start latched again. The file now has
  the exact path as well, in `config_dir_bytes`. Files written by an earlier version
  read as before. Any error while the latch is saved is now logged with its reason, and
  no `.tmp` file stays behind.
- An internal error during one call of a software stop no longer keeps the calls after
  it from being made (#1195). With a declared safe state the press also got a `500`, and
  the stop did not enter `FAULT`. The call is now listed as failed with
  `may_have_run: true`, and the stop goes on. It is the same when a device returns and
  its safe state is sent again, and for the safe state at startup (`safety.on_startup`).
  There such an error ended the runtime. Now it starts, logs an `ERROR` and reports the
  call as failed in `startup_safe_state`. As with any call that fails there, `AUTO` is
  not held back.
- The `warning` in the reply of `POST /v0/estop` no longer calls the hardware e-stop the
  only path to a safe state when the stop has made the calls of the `FAULT` hooks
  (#1195).
- A device that comes back from a transport loss has its safe state re-asserted
  (#1164). When a read the device answered with an error followed its return,
  and the poll thread and a call's own read handled the three, the re-assert
  could be skipped, and `MANUAL -> AUTO` then released a device that might still
  be running its last command. Each device's loss is now kept in one place, told
  of each read in the order the reads were decided (#1165).
- Telemetry with a device, signal, provider, parameter or runtime name that ends
  in a backslash is stored (#1029). InfluxDB refused the whole batch it was in.
  In InfluxDB a backslash at the end of a name, or just before a comma, an equals
  sign or a space, gets an `_` after it: `dev\` is `dev\_`. Any other backslash
  is stored once, as the API gives it, not twice. Rows already written keep the
  doubled name, so a query over both needs both names.
- A device that stays unreachable, or fails every other read, no longer fills the log
  (#1144). Each failed read logged `ReadSignals failed` at ERROR, 3,600 lines an hour at
  one poll a second. Now a failure is logged at once if its message is new or not seen
  for a minute, and repeats become one ERROR line a minute. Either line gives the number
  of failed reads it stands for when there is more than one. The first good read after a
  logged failure, or after 10 s or more of failures, logs how long the device was gone
  and how many reads failed. At most four different messages from a device count as new
  within a minute, so messages that carry a changing value are limited too. The failed
  reads of an outage under 10 s that had no line of its own are counted by the next
  failure that is logged, and by no line if none follows. The return is logged at INFO,
  so with `logging.level` at `warn` or `error` neither it nor its count shows.
- A slow disk no longer holds up the runtime when it observes an emergency stop
  (#910). It wrote the software stop's latch, and with a run open the change to
  `FAULT`, to disk on its main loop. Until the disk had answered it raised no
  "Stop not reaching" alarm for a device the stop had not reached, restarted no
  provider that had crashed, entered `FAULT` late and did not act on `SIGTERM`.
  Actuating calls were refused throughout. The latch still engages at once, and
  both are now written in the background. After a crash before the latch is
  written, the runtime starts latched only if the stop chain still holds, as
  before. `POST /v0/estop` still waits for the disk before it drives the safe
  state, and a stop observed during that wait is still held up by it.
- `POST /v0/estop/clear` is refused with `409` when another stop was engaged
  after the clear arrived (#910). A clear that was waiting its turn could release
  a stop that came after it.
- A mode change or an engine fault that was still queued when its run was closed
  is written to that run (#910). It could be dropped.
- A run's events list mode changes in the order they happened (#910). A change to
  `AUTO` whose hooks were still running when the runtime entered `FAULT` was
  recorded after the `FAULT`.
- A provider that is ready within its own `hello_timeout_ms` and
  `ready_timeout_ms` is no longer refused at startup for being slow (#754).
  `runtime.startup_timeout_ms` defaulted to 30 s, less than the 65 s one provider
  is allowed by default, so a slower one came up and was then shut down. Unset,
  it now covers every provider's timeouts plus 30 s. Set, it ends the wait for a
  provider when it runs out, where it was only checked once all of them had
  started; a value the providers' timeouts exceed gets a warning.
- `GET /v0/events` holds to its limit of 32 clients when they connect at the same
  moment (#581). With telemetry off, one more could get in. Each stream also has
  its own `sse-N` name in the log; a name could repeat.
- A behaviour tree is built from the same read of its file that gives its
  digest and `GET /v0/automation/tree` (#571). The file was read again to build
  the tree, so an edit between the two reads ran a tree that neither described,
  and a run recorded the wrong digest. An `<include>` still resolves against the
  directory of the file that names it.
- `SIGINT` or `SIGTERM` during startup shuts the runtime down in order and exits
  0 (#559). It ended the process at once, so a provider that does not exit when
  its stdin closes was left running and kept its hardware.
- With `automation.enabled: false`, a device that was lost leaves
  `device_loss_latched` when it next reads successfully (#565). It stayed listed
  until the runtime restarted, and the log asked for a `MANUAL -> AUTO` that
  such a machine does not have. Its safe state is still re-asserted on return.
- `install.sh --uninstall` removes the prefix of a machine that never recorded a
  run (#1147). Since 0.20.0 it left `<prefix>/anolis-data` behind, reported as a
  kept run journal, for the `.anolis-store` marker the install had put there. A
  journal that holds any other file is still kept, with its marker.
- `BuildArgsJson` refuses a NaN for an argument of type `int64` (#817), as it does
  infinity and a fraction. It wrote a wrong number (-9223372036854775808 on
  x86-64) and succeeded, so the call was made with it. The refusal fails the node
  and is not a counted call failure: a `Sequence` stops there, and the runtime
  stays in `AUTO`.
- A wrong whole number in a request is refused with `400`, and the message names the
  field (#1178). It was changed to another number and used, and the reply was `200`. In
  `POST /v0/call`, a `function_id` of 4294967303 ran function 7 and `true` ran function
  1; a `uint64` of -1 was sent as 18446744073709551615, an `int64` of 2^63 as
  -9223372036854775808, and 10.9 for an argument limited to 10 as 10. An `int64`
  parameter in `POST /v0/parameters` took a number above 2^63 - 1 as a negative one.
  Refused are a value that is not a number, has a fraction or does not fit. The OpenAPI
  file's `integer`, and the minimum of 0 for a `uint64`, already ruled out some of
  these; the rest ran something other than what was sent, which is unsafe. That file now
  gives the ranges too. A `function_id` of 0 was refused before, as a missing one. `7.0`
  is still a whole number, and an `int64` parameter now takes it as a call does; it was
  refused there.
- `CallDevice` no longer sends a whole number from 2^63 to 2^64 - 1 in its `args`
  as a negative one (#1183). For an `int64` or `double` argument 2^64 - 1 went out
  as -1, inside limits of -10 to 10 too. Such a call is now refused and counts as
  a failed one, and the message has the number from the tree. A `uint64` argument
  takes every value up to 2^64 - 1; those from 2^63 were refused as negative. The
  check at start that compares a tree with the machine reports the same literals.
- Stopping the runtime no longer waits for the rest of `polling.interval_ms` (#1168).
  In `AUTO` the behavior tree went on calling devices for that time, on readings that
  were no longer taken; it now ends at once. With an interval longer than the service's
  stop timeout, the runtime could be killed before it had stopped its providers in
  order. A poll in progress is still finished first.

## [0.20.0] - 2026-12-28

0.20.0 is a minor release because it refuses configs and requests that 0.19.0
accepted, and an upgrade can change how a machine starts
(`docs/dependencies.md`: before 1.0, that bumps MINOR). Read these notes before
upgrading; the entries below have the detail.

**Upgrading.** `install.sh` checks the config the machine will run. If 0.20.0
refuses it, the install fails, says what to fix and puts the previous version
back. It does not check the project's other variants for the changes below. For
those, and for an upgrade made any other way, run the new runtime's check on the
machine first, with the installed API token in its environment:

```bash
sudo sh -c 'set -a; . /etc/anolis/runtime.env; <new anolis-runtime> --check-config <file>'
```

**A machine whose data disk is missing starts stopped.** An upgrade sets
`runtime.data_dir_must_exist: true` in the kept config where it can tell that
the data store is there (#1077). If that disk is not mounted at a later start,
the runtime starts with its stop latched, refuses to clear it and keeps no runs.
Mount the disk and restart the runtime.

**A software stop can take many seconds on a busy provider.** Each call a stop
sends waits its turn behind the exchanges already queued for that provider, the
runtime's own polls included, in the order they arrived (#1117); a stop has no
priority yet (#986). The time grows with the number of stop calls, with the
provider's reply time and with the number of clients calling it. In a test with
a simulated provider that takes 200 ms to reply, three clients calling it and a
stop of three calls, the last one reached the provider after a median of 4.7 s
when the clients called a read function and 2.3 s when they called an actuating
one, which a stop refuses. 0.19.0 took 10.7 s and 2.4 s.

If a provider goes down during a stop, that call and the stop's later calls to
it fail, as in 0.19.0. The reply to `POST /v0/estop` is still 200, with
`safe_state_achieved: false`, and the latch holds. Do not rely on the calls
being sent again: the runtime does that only for a device it saw become
unreachable. Send the stop again once the provider is back. A software stop does
not replace a wired one.

**Configs the runtime no longer loads:**

- A flat telemetry key such as `telemetry.influx_url`. Move it under
  `telemetry.influxdb`, without the `influx_` prefix.
- `automation.behavior_tree_path`. Rename it to `automation.behavior_tree`.
- For both of those: if the new key is already there, delete the old one
  instead. 0.19.0 ignored it, and of two keys with one name the runtime takes
  the first. The exception is an empty `telemetry.influxdb.token`: 0.19.0 used
  `influx_token` then, so put its value there.
- A handle on a provider that is not in `providers[]`, in a safe-state call, a
  mode-transition call with automation enabled (#1061), a `safety.stop_chain`
  status signal or device, or `health.excluded_signals` (#1079). Correct the
  handle or declare the provider.
- With telemetry enabled, a `telemetry.influxdb.url` the runtime cannot use
  (#1123). Give `http://host[:port]` or `https://host[:port]`, and a token
  rather than a user name. 0.19.0 crashed on some of these, and ran with no
  telemetry written on others, such as an empty one.

**Clients, dashboards and profiles:**

- `POST /v0/runs` refuses `experiment_label`. Send `label`.
- The machine-profile schema refuses `operator.experiment`. Rename it to `run`.
- A reading with no value is `null` in `/v0/state` and `state_update`, where it
  was a zero or an "unknown" placeholder, and its telemetry row has only
  `quality` (#1063, #1098). One that declares a type and holds nothing now
  sends an event, and writes a row, at every poll.
- A value has the type the provider sent, not the type it declared (#1098). They
  differ only for a provider that breaks the protocol.
- `/v0/providers/health` leaves out a busy provider's `reported` block more
  often (#1117). A client must allow for it being absent.
- A call that a third-party provider answers with an `operation_id` is now a
  failed call, though the device may be acting on it (#1059).
- A call refused for `min_interval_ms` is told so only once its turn comes
  (#1117).

**Installs:**

- `OBSERVABILITY_RETENTION` takes whole units of a second or more, or `0` to
  keep everything. Write `1.5h` as `1h30m` (#96). With any other value, or with
  `/root/.influxdbv2/configs` left from another InfluxDB, a first setup warns
  and skips InfluxDB and Grafana, and the rest of the install carries on.
- A first `--with-telemetry-export` install with no version pinned gets 0.3.0,
  which writes a run's label as `label`, not `experiment_label`.

### Added

- `runtime.data_dir_must_exist: true` makes a `data_dir` that is missing, or
  has no `.anolis-store` file, count as a disk that is not there (#1077). The
  runtime then starts latched, with `estop.restored_reason` saying why, refuses
  `POST /v0/estop/clear`, keeps no run journal (`/v0/runs` answers `503` with
  the reason) and writes nothing under `data_dir`. Before, a stop engaged on a
  disk that was not mounted at the next start was lost: the runtime started
  unlatched and wrote its journal onto the disk underneath. The key is off by
  default, so a config without it behaves as before. `/v0/runs` now also gives
  the reason when the journal could not be opened.
- `install.sh` writes `<data_dir>/.anolis-store` and sets
  `runtime.data_dir_must_exist: true` where it can vouch for the store: the
  prefix default, unless fstab mounts a disk there that is not mounted; a
  mounted disk; or a directory holding a latch or a non-empty run index
  (#1077). It warns, and changes nothing, for any other `data_dir`, including
  an empty mount point or one holding only `runs/`, so an upgrade never latches
  a machine whose store is there. It keeps a value the config already sets,
  `false` included, and never writes the marker through a symbolic link.
- The runtime-config schema gives every property a `title` and a
  `description`, and a `default` wherever the runtime applies a fixed value
  for an absent key (#293), so a client can explain a config without keeping
  its own copy. A unit test fails when a schema default differs from what
  `load_config` applies, and the contract validator fails on a property with
  no title or description. The accepted configs are unchanged.

### Changed

- The call router no longer holds a lock of its own for a provider across a
  call and the read that follows it (#1117). A call waits only for the
  provider's turn, so another call, as well as a poll, can come between a call
  and its read; the router still reads the device before the call returns. A
  function's `min_interval_ms` is asked once the call has its turn, with the
  other checks made then: a call whose turn comes after the interval has passed
  is sent, one refused is told once its turn comes, and one during whose wait
  the mode left AUTO is refused for that. A call inside its interval that finds
  the provider's session no longer healthy is told `UNAVAILABLE` ("Provider
  session not healthy") where it was told to retry in so many milliseconds.

- One provider's exchanges take turns in the order they arrive (#1117), in
  place of the provider handle's own lock. A health read that waits at most
  250 ms for its turn, as `/v0/providers/health` does, now waits behind every
  exchange queued before it, so it leaves out a busy provider's reported block
  more often. A provider's old and new handles share its turn across a
  restart. A call on a session that is no longer healthy fails before it waits,
  with the same `UNAVAILABLE` error and call record as before, and no longer
  counts toward the function's `min_interval_ms`.

- A call reply with `CODE_OK` and `operation_id` set, which says the provider
  accepted the call and is still running it, is a failed call (#1059). It read
  as a finished one. The call fails with `UNIMPLEMENTED`, which HTTP answers as
  `INTERNAL` with 500, and its message names the provider and the operation id
  and says the call was sent and may still be running: the device acts on it,
  and the runtime does not wait for it. No provider sets `operation_id`;
  asynchronous calls are not supported.

- A device that a provider describes with more than 32 tags shows the first 32
  by key in `/v0/providers/health`'s `descriptor_tags` (#1098). Which 32 it
  showed followed the order of the provider protocol's map, which is
  unspecified.

- A signal value in REST, SSE and telemetry shows the type the provider's value
  holds, not the type it declares (#1098). `value.proto` says the two agree, so
  for a provider that keeps to it nothing changes. For one that declares one
  type and holds another, such as `int64` holding `2.5`, the value now reads
  `{"type": "double", "double": 2.5}` where it read
  `{"type": "int64", "int64": 0}`, and whether a reading counts as a change
  follows the held value too. A reading that declares a type and holds nothing
  reads `null`, and counts as a change at every poll, as a reading of no
  declared type always has; it read as a zero of the declared type, changed
  once. The router, the stop chain and the behaviour tree already read the held
  value.

- CI's compatibility lane, the soak test and the release's checks use
  anolis-provider-sim v0.5.0, pinned in `.ci/dependency-pins.yml`. It was
  v0.4.0. The docs snippet check validates against v0.5.0's config schema,
  and the simulator quickstart downloads v0.5.0.
- **Breaking:** `POST /v0/runs` no longer accepts `experiment_label`, the name
  a request could still use for `label`. It was due to go after 0.9.x. A
  request that sends it is refused with `400 INVALID_ARGUMENT`, and no run
  opens. This is a breaking change for a client that names runs with
  `experiment_label`: send `label`. A run record still carries `experiment_label` beside `label` until
  0.21.0, for anolis-telemetry-export 0.2.0 and earlier, which read only that
  name, and a stored record that has only `experiment_label` is still read
  (anolishq/.github#205).
- **Breaking:** the machine-profile schema no longer accepts
  `operator.experiment`, the name of `operator.run` in 0.7.0 and 0.8.0. It was
  due to go after 0.9.x. A profile that still uses it fails schema validation
  at `operator`, naming `experiment`. This is a breaking change for such a
  profile: rename the key to `run`; its shape is the same. No project in
  anolis-projects uses it (anolishq/.github#205).
- `install.sh` installs anolis-telemetry-export 0.3.0 when neither the machine
  profile nor `TELEMETRY_EXPORT_VERSION` names a version. It was 0.2.0. 0.3.0
  writes a run's label as `label` in run manifests and export output, where
  0.2.0 wrote `experiment_label`, and still reads a manifest written before.
  A profile that pins 0.2.0 keeps it, and a machine whose export venv exists
  keeps the version it has. The runtime can stop sending `experiment_label` in
  run records only once 0.3.0 is what installs get (anolishq/.github#205).
  Renovate does not track this default (#1058).
- **Breaking:** the runtime no longer loads a config with a flat telemetry
  key: `telemetry.influx_url`, `influx_org`, `influx_bucket`, `influx_token`,
  `batch_size` or `flush_interval_ms`. They were deprecated in favour of
  `telemetry.influxdb.*` and still applied, with a warning. `--check-config`
  and startup now fail, naming the key to use, and the runtime-config schema
  refuses them. This is a breaking change for such a config: move each key
  under `telemetry.influxdb`, dropping the `influx_` prefix. No project in
  anolis-projects uses them (anolishq/.github#205).
- A relative `automation.behavior_tree` found only from the start directory
  is logged as information, no longer as a deprecated fallback. That lookup,
  after the one beside the config file, is a documented rule now, as for
  provider paths. It serves paths written for where the runtime starts: the
  project path token (`../anolis-projects/projects/<project>/...`) in a
  source run, anolis-projects' `config-release/` configs launched from the
  checkout's root, and workbench packages from 0.33.4 and earlier
  (anolishq/.github#205).
- **Breaking:** the runtime no longer loads a config with
  `automation.behavior_tree_path`, the old name of `automation.behavior_tree`.
  It was still read, with a warning, where `behavior_tree` was absent, and
  ignored where both were set. `--check-config` and startup now fail, naming
  the key to use, and the runtime-config schema refuses it. Rename the key to
  `automation.behavior_tree`. Nothing in anolis-projects, the workbench's
  workspaces or the installed configs checked uses it (anolishq/.github#205).
  An install that keeps a `runtime.yaml` with the old key now stops, saying
  to fix that file.
- **Breaking:** the runtime no longer loads a config whose safety safe-state
  call or, with automation enabled, mode-transition call has a `device_handle`
  naming a provider not in `providers[]` (#1061); `polling.min_rates` already
  required it. Such a call passed `--check-config`. Startup logged that it could
  not be dispatched, and it failed when it ran: at startup, at a stop or at a
  mode change. Correct the handle, declare the provider, or remove the call.
- **Breaking:** the runtime no longer loads a config with a
  `safety.stop_chain` status signal or device, or a `health.excluded_signals`
  entry, on a provider not in `providers[]` (#1079). Such a status signal read
  `unknown`, so the machine started with its stop latch held; such a device or
  exclusion had no effect. This is a breaking change for a config that misspells
  a provider or still names one it no longer declares: correct the handle,
  declare the provider, or remove the entry. Without a status signal the runtime
  observes no stop, so remove that one only if none is wired. The behaviour tree
  check now words this refusal the same way: `names no provider in providers[]`.
- CI runs less on narrow pull requests. A change only to `justfile` runs no
  lane; nothing in CI runs it. A change only to `.ci/dependency-pins.yml`
  runs the compatibility lane and the TLA+ model, which read it, and not the
  build matrix. The TLA+ job runs the model only when `tla/`, the pins or
  `ci.yml` change, and on every push to main; a Markdown-only pull request
  gets just its wording check (`tla/check.py --wording-only`). The
  clang-tidy job builds only the generated headers it reads
  (`ci-linux-release-strict-generated`), not the whole preset.
- Extended Checks (ASan, UBSan, coverage) and Hardening (valgrind, fuzz) no
  longer run on pull requests. They run on each push to `main`, nightly at
  01:30 UTC and on demand, and a nightly failure opens or updates the
  `ci-main` issue as a push failure does. The release workflow now builds and
  publishes nothing until both have passed at the tagged commit; its first
  job names each one that is missing, failed or still running. A commit
  whose push changed only ignored paths has no run: dispatch both on the tag,
  then re-run the release (`docs/dependencies.md`).
- CI and the release now fail when a Linux runtime binary lacks the hardening its
  compiler adds by default: a position-independent executable, read-only
  relocations with immediate binding, a non-executable stack, the stack
  protector and fortified libc calls (#97). The published binaries already have
  all of these, from the defaults of Ubuntu's GCC, and nothing checked that they
  stay.
- **Breaking:** `install.sh --with-observability` no longer takes a fraction,
  such as `1.5h`, or a unit below a second in `OBSERVABILITY_RETENTION` (#96).
  It takes whole weeks, days, hours, minutes and seconds, as in `720h` or
  `1d12h`, or `0` to keep everything. Write `1.5h` as `1h30m`. Anything else
  stops the InfluxDB setup before it changes anything. Only a first setup reads
  the value; an InfluxDB already set up keeps its retention.

### Fixed

- A `telemetry.influxdb.url` the runtime cannot use no longer crashes it
  (#1123). A port that is not a number, a user name with a password, or a
  scheme other than `http` and `https` passed `--check-config`, and the runtime
  died at the first telemetry write. With telemetry enabled, `--check-config`
  and startup now refuse such a URL. The error names the key and does not
  repeat the URL, which can hold a password. A user name without a password is
  refused too; no write to such a URL could reach its host.
- A signal reading with no value is `"value": null` in `/v0/state` and in
  `state_update`, and is written to telemetry with its quality and no value
  field (#1063). REST sent `{"type": "unknown"}`, outside the OpenAPI
  `ValueType` enum, and `state_update` and telemetry sent the string
  `"<unknown>"`, which a client could not tell from a real string reading. A
  client that read either form must now handle null.
- `install.sh` no longer puts secrets in command arguments, where any local user
  could read them with `ps` while the command ran (#96): InfluxDB's admin
  password and admin token, its read token, and the operator's `GITHUB_TOKEN`.
  InfluxDB is now set up through its HTTP API, since `influx setup` takes the
  password only as an argument.

## [0.19.0] - 2026-12-26

0.19.0 is a minor release because existing installs and configs behave
differently (`docs/dependencies.md`: before 1.0, that bumps MINOR). Read these
entries under Fixed before upgrading: `install.sh --rollback` now restores the
project and `runtime.yaml` with the binaries (#225); `install.sh` opens every
spelling of a loopback `http.bind` to the network unless the machine profile
sets `network: loopback` (#525); `--project` and `--stage` refuse a project when
any of its runtime configs, used or not, would fail the install preflight
(#525); a bind such as `127.1` or `127.example.net` is refused with
authentication off (#539); and the runtime-config schema refuses `http` values
it used to accept (#521, #552). `install.sh` also installs
anolis-telemetry-export 0.2.0 by default, which refuses keys 0.1.1 ignored.

### Added

- The runtime says which build it is (#577): `build`, with `version`, `git_sha`,
  `build_id` and `dirty`, in `GET /v0/runtime/status`, `GET /v0/automation/status`
  and each run record, and on a second line of `--version`. A run recorded
  before has `build: null`.
- `polling.min_rates` declares the slowest rate a project accepts for a signal
  (#981). The runtime refuses to start when `polling.interval_ms` is slower
  than a declared rate, which `--check-config` reports too, or when the signal
  does not exist or is not polled. A device its provider reports missing is a
  warning. A config without it behaves as before.
- `network: loopback` in `machine-profile.yaml` keeps an installed runtime's API
  on the machine (#525). Without it `install.sh` opens a loopback `http.bind` to
  the network with auth on, as before. The install summary says which applies.

### Changed

- CI's compatibility lane, the soak test and the release's checks use
  anolis-provider-sim v0.4.0, pinned in `.ci/dependency-pins.yml`. It was v0.2.8.
- The runtime builds against anolis-protocol v1.10.0, pinned in
  `core/CMakeLists.txt`. It was v1.2.0; providers on the SDK already speak
  v1.10.0.
- `install.sh` installs anolis-telemetry-export 0.2.0 when neither the machine
  profile nor `TELEMETRY_EXPORT_VERSION` names a version. It was 0.1.1. 0.2.0
  refuses `runs:export` keys it does not read, such as a timezone, and a run
  manifest version it does not read. A profile that pins 0.1.1 keeps it, and
  a machine whose export venv exists keeps the version it has.

### Fixed

- A call in `safety.safe_state.hooks`, `safety.safe_state.setpoints` or
  `automation.mode_transition_hooks` must name its device as
  `provider_id/device_id`, as `health.excluded_signals` and `polling.min_rates`
  already require (#1061). A handle such as `p/d/x` or `d` was checked only for
  being empty: it passed `--check-config` and the schema, and failed at startup
  or at the stop as a missing device.
- `Shutdown complete` is logged after the shutdown has run: after the HTTP
  server and the providers have stopped (#1060). It was logged when the main
  loop returned, before any of the shutdown steps.
- `docs/configuration.md` and `docs/configuration-schema.md` no longer say the
  deprecated flat telemetry keys are ignored (#1062). They have been applied
  since 0.10.0 (#548), with a nested `telemetry.influxdb.*` key winning.
- When a provider's health cannot be read, the startup checks say so instead of
  blaming the config (#995). A declared rate on a device the inventory lacks is
  still refused, now with `<provider>'s health could not be read (...), so
  whether it is missing is unknown`; a declared call to such a device is a
  warning that it may be missing or misspelt, not an error, also after a
  restart while that provider is down.
- A declared call whose value is outside what its argument's type can hold, such
  as `duty: -1` for a uint64, is refused at startup with a hint that says so
  (#927). It carried the hint for a type mismatch, that a quoted value is a
  string. The startup error for both now reads `declared call argument has a
  value its function cannot take`.
- A provider whose file exists but cannot be run fails to start at once, and the
  log says why, such as `Cannot run <path>: Permission denied` (#597). The
  forked child logged the failure itself and could hang on the logger's lock,
  so each start waited out the hello timeout with no reason given.
- The history panels of the bundled dashboards and of the generated process
  dashboard no longer draw a stopped runtime's last value and quality to the
  end of the range (#497). A window is drawn only while the runtime writes
  provider health, up to 1 minute after its last row, so a stop shows as a gap.
  With health snapshots off these panels are now empty.
- The OpenAPI and HTTP example validators check all 23 operations (#583). They
  knew 14, so the document could lose the runs, emergency stop and telemetry
  operations, or their examples, and still pass.
- Telemetry no longer writes the value of a `bytes` signal (#500). It went out as
  text with some bytes dropped and others left as invalid UTF-8, so it could not
  be read back. The row still has the signal's quality. No published provider
  declares such a signal.
- The OpenAPI document no longer names a `quality_change` event (#564). No release
  sent it: a quality change arrives as a `state_update`, as `docs/http-api.md`
  says.
- The validators in the runtime-config and runtime-http schema bundles run from
  an extracted bundle (#899). They needed files that only the repository has. The
  release now runs them from an extract, and CI runs the same steps.
- The machine-profile validator refuses a profile with `components` whose runtime
  configs run a provider binary that is not pinned there, or by a path that
  `install.sh` cannot stage (#592). Such a profile passed, and then
  `install.sh --stage` refused it.
- The runtime-config and machine-profile validators check their `manifest.yaml`,
  which the release publishes, against the fixtures (#589). Nothing read it.
- The docs name the oldest system the release binaries run on: Debian 13 or
  Ubuntu 24.04, for glibc 2.38 (#836). CI and the release now fail when a binary
  needs a newer one.
- `install.sh --stage` gives the same bytes for the same project and pins (#928).
  The archive recorded the name of the user who made it, file times and modes, so
  its digest changed at every run.
- An install stops, and puts the previous one back, when the new runtime cannot
  load the machine's `runtime.yaml` (#743). The installer's own reader passed
  some files with YAML errors, and the service then did not come up. The host
  preflight now runs the runtime's `--check-config` and prints its error.
- A provider, device or signal id that is empty, or has nothing left after
  escaping, no longer costs the whole telemetry batch it is in (#578). Its tag
  is written as `(invalid)`. An identity string with nothing left is omitted.
- A firmware or product label longer than 128 bytes is cut between characters in
  telemetry, not inside one, which sent invalid UTF-8 (#574).
- `install.sh --rollback` restores the installed project and `runtime.yaml` with
  the binaries (#225). It restored only binaries, so an older runtime could be
  left with the newer project and config. This is a breaking change for anyone
  who relied on a rollback leaving the config alone. The project and
  `runtime.yaml` it replaces are moved aside. It keeps the `runtime.data_dir` in
  use, where the run history and a latched stop are. An install that changes only
  the project or the config can be rolled back too. From a backup that an older
  `install.sh` wrote to, a rollback still restores binaries only.
- `install.sh` warns when a kept `runtime.yaml` still runs the behaviour tree of a
  project that was installed under another name (#1003). Later installs do not
  update that tree. The warning, and the one for provider configs, now say how to
  switch in place, and that `--replace-config` can turn automation and telemetry
  off.
- `install.sh --rollback` no longer brings back a provider that the restored
  version never had (#543). The backup in `.prev` collected files from every
  earlier version. It now holds what `bin/` held, and a rollback moves a runtime
  or provider binary that was not there then to `.prev/meta/removed/`. That takes
  a backup made by this version: one an older `install.sh` wrote to is restored
  as before. An install names the binaries in `bin/` that its bundle no longer
  ships, and leaves them.
- A project whose folder was moved or renamed after a software stop started
  unlatched, without a word (#1013). It now starts latched until
  `POST /v0/estop/clear`, and `estop.restored_reason` names the stop it found.
  That text now also gives the reason stored with the stop, after any restart.
  Other projects that share its `data_dir` ask for one clear each too, since the
  stop could be theirs. No clear removes another project's stop. A stop that is
  found and not applied is logged.
- `install.sh` opens every spelling of a loopback `http.bind` to the network, not
  only an unquoted `127.0.0.1` (#525). This is a breaking change for a project
  that stayed on loopback by quoting the address, writing `localhost` or adding
  a comment: set `network: loopback` in its `machine-profile.yaml`. Machines
  already installed keep their `runtime.yaml` unless `--replace-config` is used.
- `install.sh` no longer opens a bind with auth off. Where it opens a loopback
  bind, it also turns on auth that the config had off, and says so. A bind to
  another address, and auth turned off for it with `allow_insecure_bind: true`,
  ship as written, and the install summary warns that no token is needed (#525).
- `--project` and `--stage` refuse to make a bundle when any of the project's
  runtime configs, not only the one in use, would be refused by the install
  preflight (#525, #531). A project with such an unused variant has to fix or
  remove it.
- Every entry to AUTO starts a new run, as documented (#752). An operator who
  left AUTO and came back within one tick, or before the runtime had finished
  with a behaviour tree exception, got the last run's tree and status.
- The runtime and `install.sh` refuse a hostname that only starts with `127.`,
  such as `127.example.net`, as `http.bind` with authentication off (#539). The
  bind is looked up as a name, so it could have served the API without a token
  on a routable address. Loopback is now a full address in `127.0.0.0/8`,
  `::1`, or `localhost`. This is a breaking change for a config that binds,
  with authentication off, a safe address written another way: `127.1`, or a
  part with a leading zero or in hex (`127.0.0.01`). Write it as four plain
  decimal numbers. A port belongs in `http.port`, not in the bind
  (`127.0.0.1:8080`, which never started).
- A call that waited behind a poll could reach its provider after the stop
  chain had latched, or after the machine had left AUTO (#1004). The latch, the
  mode and the device-loss checks now run again once the call has the provider
  session, immediately before it is sent.
- The runtime-config schema now describes the `http` auth and TLS keys and
  applies the `http` checks to a block that omits `enabled` (#521, #552). This
  tightens what the published schema accepts. Many configs it newly refuses
  already failed `anolis-runtime --check-config`. The others hold values the
  runtime converts and the schema does not, such as `auth_token: 12345`,
  `auth_enabled: "yes"` or a null TLS path: quote the token, write booleans as
  `true` or `false`, and leave out a TLS path that is not used. `auth_enabled`,
  `auth_exempt_loopback` and `allow_insecure_bind` must be booleans;
  `auth_token` a string or `null`; `tls_cert_path` and `tls_key_path` strings,
  both set or neither, where an empty path counts as unset. An `http` block
  without `enabled` now gets the port, `thread_pool_size`,
  wildcard-origin-with-credentials and TLS pair checks, as the runtime applies
  them; `enabled: false` skips them. An empty `cors_allowed_origins` string is
  no longer refused, since the runtime loads it.

## [0.18.0] - 2026-12-01

0.18.0 is a minor release because an existing tree behaves differently
(`docs/dependencies.md`: before 1.0, that bumps MINOR). Each entry to AUTO now
starts a fresh run of the behaviour tree (#811): read the upgrade note under
Changed. `EmitOnChangeOrInterval` gains `sent`, which sends a failed gated call
again (#812); a gate without it behaves as before.

### Added

- `EmitOnChangeOrInterval` takes `sent`, the `success` output of the call
  an emit drives. A call that fails is sent again, `min_spacing_ms` after
  the last emit (1000 ms when that is 0), until one succeeds, so a call
  that keeps failing reaches FAULT under
  `automation.max_consecutive_call_failures` (#812). Only a write since
  the emit counts, so a call that did not run is sent again too, and a
  `sent` no node's output writes refuses the tree. Before, the gate took
  a key as sent when it emitted: a failed call waited for the keepalive, or
  with `keepalive_s` 0 was never sent again and never reached FAULT. A gate
  without `sent` behaves as before; wire it to get the resend.

### Changed

- Each entry to AUTO starts a new run of the behaviour tree, built afresh
  from the loaded definition (#811). Before, the tree resumed where the last
  run left it: a `Sleep` ran out in MANUAL and the step after it fired on
  re-entry, `RunOnce` did not run again, and a change gate did not emit
  again until its keepalive, or never with none. Now no node is left
  `RUNNING`, timers and `RunOnce` start over, change gates emit on their
  first tick, pulse windows restart their startup delay, and entries the
  last run wrote to the blackboard are gone. Upgrade note: every entry to
  AUTO now re-sends the tree's gated commands and restarts its schedules.

## [0.17.0] - 2026-11-29

0.17.0 is a minor release because a config or tree that loaded on 0.16.0 can
now be refused, and an existing config can behave differently
(`docs/dependencies.md`: before 1.0, either bumps MINOR). Startup refuses
safe-state and mode-transition calls whose argument types cannot dispatch,
and `--check-config` now loads the behaviour tree. A config that leaves out a
provider its tree calls now fails at start, where it used to fail at tick in
AUTO (#808). A software stop no longer waits on devices the device-loss latch
holds for a transport loss (#679), and `ReadSignal` reports quality under the
names HTTP and events use. Read the upgrade notes below before upgrading.

Upgrade notes:

- A quoted argument in a `safety.safe_state` hook or setpoint, or in
  `automation.mode_transition_hooks`, is now a string (#637). Startup now
  refuses a call the safe-state plan or a mode transition will make when an
  argument's type is not the function's, naming the call and the argument,
  and both types where the runtime knows them: that call could never
  dispatch, and the safe state needing it would have failed when it fired.
  Beyond the widening a call already gets (int64 and uint64 either way,
  int64 to double), that is:
  - text for a number or bool argument: a quoted value such as `pwm: "0"`,
    or a plain word the loader reads as text, such as `True`, `yes`, `on`,
    `1e3`, `0x10` or `.inf`;
  - a number with a decimal point, such as `1.5` or `1.0`, for an int64 or
    uint64 argument;
  - an unquoted `true` or `false` for a number argument;
  - an unquoted number or bool for a string argument;
  - a number, such as `0` or `1`, for a bool argument;
  - any value for a bytes argument, which no config value is;
  - any value for an argument whose type the runtime does not know;
  - a value the widening cannot carry: a negative number for a uint64
    argument, one above the int64 range for an int64 argument, or an integer
    beyond 2^53 for a double argument.
  A setpoint the plan does not use, because declared hooks are the whole
  plan, is warned about instead. Write numbers and bools unquoted, and quote
  a string that looks like one.
- A provider function that declares two arguments with one name is left out
  of the registry, logged at ERROR, and a call to it is refused as an unknown
  function. The device and its other functions register as usual. Such a
  function used to be listed with only the last of the two arguments while a
  call was checked against both (#741).
- `anolis-runtime --check-config` now loads the behaviour tree when
  automation is enabled, so a config whose tree is missing, is not XML or
  names an unregistered node fails the check (exit 1) where it used to pass.
  Before 1.0 a new refusal is a MINOR change.
- A relative `automation.behavior_tree` is resolved against the config file's
  directory, as `runtime.data_dir` is. A tree found only relative to the
  working directory, as configs written for the old rule have it, still
  loads, with a `[Config]` warning naming the path to use. Move such paths
  to config-relative ones: the fallback will be removed in a later MINOR.
  A tree that exists in both places loads from beside the config file. With
  automation enabled and the two files different, a `[Config]` warning names
  both, so check which one a config meant. Only a file counts as a tree
  beside the config: a directory of that name does not hide one under the
  start directory.
- An int64 automation parameter whose `min` or `max` a double cannot hold
  exactly, such as `9007199254740993`, is refused at load. It used to load
  rounded to the nearest double (#755).
- `POST /v0/runs/{run_id}/close` refuses `close_reason: "abandoned"` with
  `400 INVALID_ARGUMENT` and leaves the run open. Only restart recovery
  records `abandoned`; runs persisted with it still load (#555).
- A double parameter value is printed in its shortest round-trip form
  (`1e-08`, `3.14`, `25`) in the log, `parameter_change` events, the InfluxDB
  fields and the run journal. It was `%f` with six decimals, so `1e-8` and
  `2e-8` both printed `0.000000` (#756).
- `ReadSignal`'s `quality` output uses the names HTTP and events use: a
  quality the provider did not set, or an unknown one, is `UNAVAILABLE`, not
  `UNSPECIFIED` or `UNKNOWN`. A tree that compares `quality` with
  `UNSPECIFIED` or `UNKNOWN` no longer matches; compare with `UNAVAILABLE`.
  `CheckQuality` compares the same names: `expected_quality` `UNAVAILABLE`
  or `UNKNOWN` matches a reading whose quality is unset or unknown. At
  v0.16.0 `UNAVAILABLE`, a name it did not know, matched only an unset
  quality, and `UNKNOWN` did not match one. Every `ReadSignal` failure writes
  `quality`, `UNAVAILABLE` when there is no reading at all, so the port never
  keeps the previous tick's.
- `POST /v0/runs` answers `500 INTERNAL` when the run cannot be written to the
  run log, and `409` only while another run is open; both were `409`.
  `POST /v0/runs/{run_id}/close` answers `500 INTERNAL` when the run exists
  but its close cannot be written, and the run stays open; it answered `404`.
  The OpenAPI document declares both (#852, #554).
- `install.sh` fails, with exit 1, when `systemctl restart anolis-runtime`
  fails, even when something still answers on the runtime's port; it used to
  report success (#744). It names the answering runtime as the one from
  before the install only when its systemd main pid has not changed, and
  offers `--rollback` only when there is a previous install.
- `install.sh` refuses `--stage` with `--dry-run`. The dry run downloaded
  every component and wrote the bundle (#532).
- A behaviour tree is refused when it loads, and `--check-config` fails,
  for a `CheckQuality` `expected_quality` that is not a quality name (#797)
  and for `CallDevice` literal args that are not a JSON object (#806).
  `CallDevice` args that cannot be read at tick fail the node and count as
  a failed call; they sent a call with no arguments and logged success.
- An automation parameter whose `default`, `min` or `max` is NaN is refused
  at load. A NaN default passed any bound, and a NaN bound turned its check
  off (#755).
- `ReadSignal` on a string, bytes or unset signal fails, with the reason
  logged. It returned SUCCESS with `value` 0.0, so a tree reading a text
  signal, such as the simulator's `control_mode`, got a plausible number and
  no error (#816).
- A device that declares a signal with no value type, or one the runtime does
  not know, is not registered; an ERROR names the signal, and the provider's
  other devices register as usual. Such a signal used to register, and HTTP
  reported its type as `unknown`, which is not one of the API's value types
  (#499).
- `CheckBool` and `CheckQuality` are Conditions, not Actions, so editors
  such as Groot2 list and draw them as such. Every tree loads as before,
  including one that names the old kind explicitly (`<Action ID="CheckBool">`)
  (#822).
- A behaviour tree whose node carries an underscore attribute the runtime
  does not run is refused when it loads, and `--check-config` fails, naming
  the node and the attribute (#805). BehaviorTree.CPP stored such an
  attribute and ignored it, so a misspelt `_skipif` or a newer version's
  `_onlyIf` never stopped the node. Allowed are the linked BehaviorTree.CPP's
  pre and post conditions, `_description`, `_uid`, `_fullpath` and
  `_autoremap`, which acts only on a `SubTree`; `docs/automation.md` lists
  them for 4.9.0.
- A behaviour tree is checked against its config once it loads, by
  `--check-config` and at start (#808): a literal `param` on
  `GetParameter`, `GetParameterBool` or `GetParameterInt64` must name a
  parameter `automation.parameters` declares, of a type the node reads
  (double or int64, bool, int64); a literal `device_handle` on `CallDevice`,
  `ReadSignal` or `CheckQuality` must be `provider_id/device_id` and name a
  provider in `providers[]`.
  Each failed only at tick, in AUTO. A port read from the blackboard is not
  checked; `--check-config` says how many were not.
- A node input given as a blackboard reference fails the node, naming the
  port, when the entry is unwritten or cannot be converted to the port's
  type (#941). The window, check and emit nodes took the port's default
  instead: a `PeriodicPulseWindow` whose `enabled` entry was never written
  ran its default schedule, `CheckBool` took an unwritten `expected` as true and
  `CheckQuality` an unwritten `expected_quality` as `OK`, and
  `BuildArgsJson` passed over an unwritten source for another one in the
  same slot. An input left out of the tree still takes its default. When
  they fail, `EmitOnChangeOrInterval` writes `emit=false` and
  `BuildArgsJson` an empty `json`; both left the last tick's value. A
  `CallDevice` whose `args` reads an empty value fails as a counted call;
  it sent the call with no arguments.
- A tree whose script or condition reads a blackboard name nothing in the
  tree sets is refused when it loads and at `--check-config`, naming the
  node and the name (#809). It loaded, and its first tick in AUTO threw,
  which the runtime turns into FAULT. A name counts as set when an output
  port writes it, a literal `SetBlackboard` `output_key` names it, a literal
  on a `SubTree` port or a port's model default gives it a value, or a
  script creates it with `:=`;
  the order nodes run in is not followed.
- An empty attribute on an Anolis node's port with no default, or an empty
  default, is read as the port left out, so a tree saved by Groot2 with its default
  preferences loads (#818). Groot2 writes every port its model declares as
  `attr=""`; `now_ms=""` failed the load, and `arg1_str=""` beside
  `arg1_num` was two value sources. An empty attribute on a port with a
  non-empty default is refused, naming the node and the port. An empty
  input the node needs with no fallback (`device_handle`, `function_name`,
  `signal_id`, `param`, `CheckBool` `value`, `RequestedPulseWindow`
  `request`, `EmitOnChangeOrInterval` `key`), `CallDevice`'s `args=""`, and
  BehaviorTree.CPP's own nodes are left as written. A lone
  `argN_str=""` on `BuildArgsJson` gave the argument as `""`; it is now a
  slot with no value, which fails the node.

### Fixed

- A software stop does not call a device the device-loss latch holds for a
  transport loss (#679). On a bus that was down, each safe-state call waited
  out its timeout: seven of them held `POST /v0/estop` out of `FAULT` for
  33 s, and the request for as long. Such a device is reported not driven, so
  `safe_state_achieved` stays `false`, and its next successful read
  re-asserts the safe state. Every other device is still called, and the
  startup run calls every device.
- A failed device call or signal read reports its own error and status code
  (#950). Both were read from the provider's last exchange after the call had
  released the session, so a poll in between could replace them: a DCMT read
  logged an RLHT `set_mode` error, and a failed call was reported with
  `CODE_OK`. Outcomes were right; the messages and codes were not.
- `PeriodicPulseWindow` writes `active=false`, `pulse_index=-1` and
  `elapsed_ms=0` before it fails on a schedule it refuses (`interval_s` 0 or
  less, `pulse_s` longer than `interval_s`, and the like). It left `active`
  as it was, so a window refused mid-pulse still said active (#810). The
  schedule keeps its start, so once the inputs are valid again it carries
  on where it would have been. It still fails, so a tree that should
  command the output off must catch the failure, as bioreactor-v1's spare
  disabled window does; that spare could now be an `<AlwaysSuccess/>`.
- Anolis nodes in a `SubTree` without `_autoremap` find the runtime's
  services. They read them from their own blackboard, and a SubTree's own
  blackboard did not hold them, so `GetParameter`, `GetParameterBool`,
  `GetParameterInt64`, `ReadSignal`, `CheckQuality` and `CallDevice` there
  loaded and then failed every tick with "Missing key
  [anolis.bt_service_context]" (#807).
- With automation disabled, startup preflight checks mode-transition hooks
  as unused: one that cannot be dispatched is warned about, naming the hook,
  where it was skipped. It never refuses startup.
- `install.sh` refuses a telemetry-export pin or a project directory name
  with a non-ASCII letter in any locale. Under a UTF-8 locale its checks'
  `[A-Za-z]` ranges also took letters such as `é`.
- The OpenAPI contract declares `400` and `503` for `openRun` and
  `closeRun`, which the runtime already answers for a malformed body and
  when the run registry is not enabled.
- The bearer-token check compares SHA-256 digests of the presented and the
  configured token with OpenSSL's constant-time compare. It returned early
  when the two lengths differed, so how fast a token was refused showed
  whether its length was right (#522).
- An int64 automation parameter is held to its bounds exactly. A value above
  2^53 was compared as a double, so `2^53 + 1` passed `max: 2^53` (#755).
- The ADPP `Hello` sends the runtime's version as `client_version`. It always
  sent `0.1.0` (#545).
- `install.sh` reads the telemetry-export pin from `manifest.json` as JSON,
  or, on a target without python3, by the layout `--stage` writes, warning
  when a manifest in another layout leaves it unread. The line
  scan took a provider named `telemetry_export` listed after one named
  `optional` as the pin (#538).
- The OpenAPI contract declares `409 FAILED_PRECONDITION` for `openRun` when
  a run is already open, which is what the runtime answers. It declared
  `412` (#541).
- `anolis-runtime --check-config` checks the behaviour tree. It returned
  before anything read `automation.behavior_tree`, so a missing tree, a file
  that is not XML or an unregistered node passed the check and was found at
  start. A bare tree file name, which failed at start with `cannot make
  absolute path`, loads (#804).
- A quoted hook argument in `safety.safe_state` or
  `automation.mode_transition_hooks` is a string, whatever its text. A quoted
  `"1"` or `"true"` used to reach the call as an int64 or a bool, so a
  function with a string argument refused it as a type mismatch and nothing
  in YAML could pass such a string. A plain `1`, `true` or `1.5` keeps its
  type (#637).
- The runtime-config schema accepts unknown keys under `safety.stop_chain`,
  its `status` and a `devices` mapping entry, as it does everywhere else and
  as the loader does (it warns and ignores them). A config could pass
  `anolis-runtime --check-config` and still fail schema validation. A contract
  fixture now checks that the two agree (#550).
- The `Bearer` scheme in `Authorization` matches in any case, and one or
  more spaces may follow it, as RFC 7235 allows. `bearer <token>` was refused
  with the right token (#523).
- A device a provider lists twice is registered once, so it is polled,
  listed and visited by the safe state once (#558).
- `polling` and `logging` warn about an unknown key, as every other config
  section does. A typo such as `polling.interval` was dropped silently and
  the default used (#546).
- `HttpServer::start()` returns once the listen loop runs, so a `stop()`
  soon after it no longer hangs (#870).
- `install.sh`'s health poll gives up on a runtime that accepts a connection
  and never answers, rather than hanging the install (#745).
- `install.sh` on a target without curl says `curl not found` where it
  blamed the network (#746).
- `install.sh --stage` prints verify and install commands that work on the
  target the bundle is carried to (#533).
- Preflight no longer says "the rest are dispatchable" when every declared
  call targets an absent device (#465).
- The startup "Routes configured" log lists the six `/v0/runs` routes, which
  it left out (#561).
- The telemetry and machine-profile schema bundles ship the fixture files
  their validators read, and the release checks each bundle from an
  extracted copy. The bundled validators failed every fixture with a missing
  file (#595, #593).

## [0.16.0] - 2026-11-15

0.16.0 is a minor release because an existing config now polls differently
(`docs/dependencies.md`: before 1.0, a change that makes an existing config
behave differently bumps MINOR). Each provider is polled on its own thread and
schedule, so a provider whose own poll fits `polling.interval_ms` is now read
every interval, even while another provider is slow.

Upgrade notes:

- **Polls come at the configured interval, per provider.** Before, one poll
  of every provider in turn ran as long as its slowest part, and every provider
  waited for it. On the reference rig, at `polling.interval_ms` 2500, bread
  and adafruit went from about 3.2 s between reads to 2.5 s: about 28 % more
  reads and bus transactions. (#831)
- **The overrun warning names the provider.** "Poll took longer than interval
  (N ms)" is now "Poll of provider X took longer than interval (N ms)", logged
  for each provider whose own poll overruns. A log filter on the old text
  needs updating. (#831)
- **A new warning, "provider/device went N ms between successful reads, over
  M ms".** At most once every 30 s per provider. A device that warns is close
  to tripping its command watchdog. (#831)
- **Parameter reads leave the INFO log.** A successful `GetParameter` read
  logs at DEBUG. A filter or count on "Read parameter" lines at INFO now finds
  none. (#612)

### Added

- **A warning when a device goes too long between reads.** Polling is what
  feeds a device's command watchdog, and `polling.interval_ms` is only the
  shortest gap between two reads. At startup and after a provider restart, the
  runtime takes the shortest `watchdog_timeout_ms` each provider's devices
  report. From then on it logs "provider/device went N ms between successful
  reads, over M ms" when two successful polls of a device are more than three
  quarters of that apart, at most once every 30 s per provider. A failed read
  ends the measurement. At #599's margin, a 5000 ms watchdog polled every
  2500 ms, it warns from 3750 ms. (#831)

### Fixed

- **A slow call on one provider no longer delays another's polls.** One thread
  polled every provider in turn, and a provider takes one request at a time, so
  a provider busy with a slow call held up the reads of every provider polled
  after it. On the reference rig, the ezo compensation calls at run start
  stretched a poll to 4.7 s, and both DCMT command watchdogs (5000 ms) tripped.
  Each provider is now polled on its own thread and schedule. The overrun
  warning names the provider: "Poll of provider X took longer than interval".
  (#831)
- **A tree's parameter reads no longer fill the log.** `GetParameter` logged
  every successful read at INFO, and a `ReactiveSequence` re-ticks it every
  engine tick. On the reference rig, 960 of the 975 runtime log lines in 80 s
  of AUTO were the bioreactor tree's six reads, twice a second. A successful
  read now logs at DEBUG, like `GetParameterBool` and `GetParameterInt64`,
  which log nothing. A failed read still logs at ERROR. (#612)

## [0.15.0] - 2026-11-13

0.15.0 is a minor release because calls that used to be made can now be
refused (`docs/dependencies.md`: before 1.0, a new failure bumps MINOR): a
device a provider restart drops is now latched, and the behavior tree's
actuating calls to it are refused until it is read successfully and AUTO is
re-entered.

Upgrade notes:

- **A device a provider restart drops is latched.** It appears in
  `device_loss_latched`, every MANUAL -> AUTO logs that it stays latched, and
  an actuating tree call to it is refused with "Device was unreachable and has
  not been re-armed; once a read succeeds, re-enter AUTO to resume
  automation". That
  includes a device removed from the provider's own configuration: it stays
  latched until it is registered again and reads successfully, or until the
  runtime restarts. (#801)
- **The startup watchdog check can skip a device.** An actuating device whose
  provider reports a `watchdog_status_age_ms` over 30 s, or one that does not
  parse, is not checked, and the runtime logs that at INFO instead of judging
  `watchdog_armed`. Providers that send no age are checked as before. (#732)
- **The health timeseries gains a field.** `anolis_device_health` carries
  `watchdog_status_age_ms` as an integer when the provider reports it. The
  `io-health` dashboard does not use it yet (#814).

### Changed

- **A cached watchdog reading is checked only while it is recent.** A
  provider may now report the `watchdog_*` health keys from a cached reading,
  with its age in `watchdog_status_age_ms`, and keep reporting its last good
  reading after later reads fail (anolis-provider-sdk `docs/metrics.md`). The
  startup check that warns about an actuating device whose `watchdog_armed` is
  `false` skips a reading older than 30 s, or whose age does not parse, and logs
  at INFO that it did not check that device's watchdog. A reading with no age
  is checked as before. The health timeseries carries `watchdog_status_age_ms`
  as an integer field. (#732)

### Fixed

- **A device a provider restart drops now latches.** Provider loss does not
  latch its devices; the first failed read after the restart does. A device
  the restarted provider no longer lists is never read again, so on a bus that
  was still dark it was never latched. The runtime then stayed in AUTO with no
  latch, and nothing would re-assert the device's safe state if it came back.
  Such a device now takes a transport loss edge when it is dropped, and its
  first successful read after it is registered again re-asserts its safe
  state. The restart marks the provider's devices unavailable first, so this
  holds even when the restart finishes before any poll has seen the provider
  die. A device removed from the provider's configuration latches the same
  way. It stays in `device_loss_latched` until it is registered again, reads
  successfully and AUTO is re-entered, or until the runtime restarts. (#801)

## [0.14.0] - 2026-11-10

0.14.0 is a minor release because requests that used to succeed can now be
refused (`docs/dependencies.md`: before 1.0, a new failure bumps MINOR). A
refused mode change below is answered with HTTP 409 on `POST /v0/mode`. A
refused hook call is logged.

Upgrade notes:

- **`MANUAL -> IDLE` can be refused while a transition out of AUTO finishes.**
  "Refused: a transition out of AUTO is still running its after-hooks". The
  refusal covers all of the runtime's work after a transition out of AUTO, so
  it can happen even when no after-hooks are declared. It is seen only when
  something else left AUTO, such as the runtime's own FAULT, an e-stop,
  another client or an earlier request of the client's own that it stopped
  waiting for. Retry once that transition's work is done. (#776)
- **A recovery from FAULT can be refused.** "Refused: a FAULT was requested
  during this recovery", when a FAULT is requested between the recovery's
  request and its commit. In FAULT such a request changes nothing visible: it
  comes from a FAULT on `POST /v0/mode`, an e-stop press, latched or not, a
  change in a held stop chain's status, a tick exception or an inventory gate
  refusal. A stop chain whose status keeps changing can keep refusing a slow
  recovery. The machine stays in FAULT, unless another recovery committed
  meanwhile; retry. (#774)
- **A transition into AUTO, or `IDLE -> MANUAL`, can be refused at its
  commit.** "Refused: a FAULT was requested during this transition", when a
  FAULT is requested between the transition's request and its commit. If that
  FAULT has not committed yet, the refusal is 0.13.0's "Refused: a transition
  to FAULT is in progress" instead. When a FAULT commits entirely during the
  before-hooks of `MANUAL -> AUTO` or `IDLE -> MANUAL`, the refusal used to read
  "Concurrent mode change detected while processing transition callbacks" and
  now gives the new reason. (#775)
- **Hook calls of those transitions, and of a recovery from FAULT, can be
  refused.** "Refused: a FAULT was requested during this transition", once a
  FAULT has been requested since the transition was requested, before or after
  its commit. A refused before-hook call means the transition is refused
  too. With `fail_on_error: true`, the default, the 409 then reads
  "Before-transition hook failed (`<from>` -> `<to>`): `<device>` `<function>` -
  Refused: a FAULT was requested during this transition"; with `false`, it
  gives the commit's reason, as in the two notes above. Hooks of a transition
  that leaves AUTO or enters IDLE are never refused for this reason. (#775)
- **`install.sh` refuses to build a bundle from a project that sets the
  InfluxDB token.** `telemetry.influxdb.token` or the flat
  `telemetry.influx_token`, unless it is `""`, and any other line that names
  `influx_token`. This applies to `install.sh --project` as well as to
  `--stage`. A bundle already built is not checked: `--local` installs it,
  token included. Remove the key. `--with-observability` writes each device's
  token as `INFLUXDB_TOKEN` into `/etc/anolis/runtime.env`; for an InfluxDB of
  your own, add that line to the file after the install and run
  `sudo systemctl restart anolis-runtime`. (#742)

### Fixed

- **`install.sh` no longer ships a literal InfluxDB token in a bundle.** The
  bundle step refused a literal `http.auth_token` (#529) but not
  `telemetry.influxdb.token` or the flat `telemetry.influx_token`. The runtime
  prefers a configured token over `INFLUXDB_TOKEN` in
  `/etc/anolis/runtime.env`, so one shipped in a bundle reached every device
  and replaced each device's own. The bundle step now stops on either key,
  naming the file and never the token, unless it is the quoted empty string;
  a null value is refused too. A line that names `influx_token` anywhere, in a
  comment included, stops it as `auth_token` does. `install.sh --project`
  builds a bundle too, so an install that used to succeed can now be refused.
  See the upgrade note. (#742)
- **A hook that moves toward actuation can no longer act after FAULT's hooks.**
  A before-hook of `MANUAL -> AUTO` already running when a FAULT started could
  actuate after FAULT's safe-state hooks: #763 refuses the transition at its
  commit, but not a hook call already under way. A hook of a transition into
  AUTO, `FAULT -> MANUAL` or `IDLE -> MANUAL` is now refused once a FAULT has
  been requested since its transition began, checked again after the provider
  lock, and a transition not yet committed is refused at its commit, so it
  cannot enter AUTO with its before-hooks refused. Two refusals that used to
  read "Concurrent mode change detected" now give this reason instead. Hooks of
  a transition that leaves AUTO or enters IDLE are never refused for this
  reason. See the upgrade notes. (#775)
- **A FAULT requested during a recovery from FAULT is no longer lost.** In FAULT,
  a request for FAULT returned at once, so one made while `FAULT -> MANUAL` ran
  its before-hooks did nothing, and the recovery then committed: the caller was
  told FAULT and the runtime ended in MANUAL. Every FAULT request, in any mode,
  is now counted, and a recovery from FAULT is refused at its commit if one was
  made since its own request, so the runtime stays in FAULT. That also covers a
  FAULT that commits from MANUAL after a second recovery commits, while the
  first is still running its before-hooks. Hooks the recovery already ran are not
  undone. See the upgrade note. (#774)
- **An after-hook leaving AUTO can no longer be refused by an IDLE committed
  first.** An `after_transition` hook on `AUTO -> MANUAL` or `AUTO -> FAULT` runs
  after its transition commits. Another caller could commit `MANUAL -> IDLE` in
  between, directly or through a recovery from FAULT, and the IDLE gate then
  refused the hook's call, so the output it should have made safe stayed as the
  tree left it. `MANUAL -> IDLE` is now refused until the runtime has finished
  its work on a transition out of AUTO, those hooks included, checked at the
  request and again at the commit. A client meets the refusal only when
  something else left AUTO, such as the runtime's own FAULT, an e-stop, another
  client or an earlier request it stopped waiting for. Once that work is done,
  a retry is no longer refused for this reason. See the upgrade note. (#776)

## [0.13.0] - 2026-11-10

0.13.0 is a minor release because a request that used to succeed can now be
refused (`docs/dependencies.md`: before 1.0, a new failure bumps MINOR).

Upgrade notes:

- **A mode change can be refused while a FAULT is pending.** A client that gets
  "Refused: a transition to FAULT is in progress" can retry once the FAULT has
  committed.
- **A device that is still unreachable stays latched through MANUAL -> AUTO.**
  AUTO is still allowed. The device stays on the device-loss latch until it
  answers and AUTO is entered again, and the runtime log names it.

### Fixed

- **A tree command can no longer land after the machine has left AUTO.** Mode
  gates ran only before a call waited for its provider, and the tick checked the
  mode once, so a command could reach the provider after a FAULT or an AUTO ->
  MANUAL hook had made the output safe. Tree calls are now refused from the moment
  a transition out of AUTO starts, the tick pauses during it, and every mode gate
  is re-checked after the provider lock. A call refused this way does not count
  toward `max_consecutive_call_failures`. (#762)
- **An ordinary mode change can no longer commit during a pending FAULT.** A
  transition that committed while FAULT's before-hooks ran moved FAULT to a mode
  those hooks were not chosen for, so a before-only AUTO -> FAULT hook could be
  skipped. The other request is now refused until the FAULT commits. FAULT
  itself is never delayed or refused. (#763)
- **A re-arm no longer releases a device that is still unreachable.** Re-entering
  AUTO used to clear every device-loss latch, so a device still dark lost its
  protection and came back with no safe-state re-assert. It now stays latched,
  is re-asserted when it answers again, and is released by a later re-entry into
  AUTO. The runtime log names each device kept latched. (#765)
- **An outage that starts with INTERNAL can now engage the device-loss latch.**
  The first failed read used to decide the whole outage, so a decode error
  followed by silence never latched and the device's return re-asserted nothing.
  UNAVAILABLE or DEADLINE_EXCEEDED later in the same outage now latches. A
  transient INTERNAL alone still does not. (#764)

## [0.12.0] - 2026-11-09

0.12.0 is a minor release because a config that used to start can now be
refused (`docs/dependencies.md`: before 1.0, a new failure bumps MINOR).

Upgrade notes:

- **A null token value no longer counts as a token.** With
  `http.auth_enabled` true, a config whose `http.auth_token` is null (no
  value, `~`, `null`) now uses `ANOLIS_API_TOKEN`. If that is not set either,
  the runtime refuses the config. Set a token in one of the two places. A
  client that was using a token from such a config needs the real token.

### Fixed

- **A null token value is treated as unset.** `http.auth_token`,
  `telemetry.influxdb.token` and `telemetry.influx_token` written with no
  value, `~` or `null` now leave the token unset, so the `ANOLIS_API_TOKEN` or
  `INFLUXDB_TOKEN` environment fallback applies. A quoted `"null"` is still a
  string. With `http.auth_enabled` true and no token from either place, the
  runtime refuses the config, as it does for an unset token.

## [0.11.0] - 2026-11-08

0.11.0 is a minor release because several changes make an existing install
behave differently (`docs/dependencies.md`: before 1.0, such a change bumps
MINOR). A config with an invalid automation parameter now refuses to start,
`restart_policy.timeout_ms` now bounds the whole restart attempt, the
software stop plans each output on its own, and a `bytes` value on the event
stream is base64. Read the upgrade notes before upgrading.

Upgrade notes:

- **A `bytes` value on the event stream is base64** (#594). A `state_update`
  for a `bytes` signal now carries `{"type":"bytes","base64":"..."}`, as the
  REST API does. Earlier releases sent `{"type":"string","string":...}` with
  the raw bytes (and aborted when they were not valid UTF-8), so a client
  reading such a signal from `GET /v0/events` must now decode `base64`. No
  shipped provider declares a `bytes` signal.
- **Capability args carry `position`** (#731). A client that validates
  `GET /v0/devices/{provider_id}/{device_id}/capabilities` responses against a
  copy of `schemas/http/runtime-http.openapi.v0.yaml` from before this release
  rejects them: `ArgSpec` there has `additionalProperties: false`. Update the
  copy. A new failure for an existing client makes this release MINOR
  (`docs/dependencies.md`).
- **`software_safe_state` can be `mixed`** (#640), in `GET /v0/runtime/status`
  (`estop`, `startup_safe_state`) and the `POST /v0/estop` response: some
  outputs get their setpoint and others their zero. A client that validates
  against an earlier `schemas/http/runtime-http.openapi.v0.yaml` rejects the
  response. The released anolis-workbench does not reject it: Operate maps a
  value it does not know to `none` and tells the operator that no software
  safe state is declared, that the stop drives nothing, and to use the
  hardware emergency stop. That is false for a `mixed` stop, which drives
  outputs. Update anolis-workbench to 0.33.2 or later, which knows
  `mixed`, before or with this one. A config
  that declares a safe state no longer plans `none`. `actions` can now hold
  an output the stop could not drive, with `cause: config` and nothing sent,
  and that fails an install (see Fixed). A new failure for an existing
  client or install makes this release MINOR (`docs/dependencies.md`).
- **A config with an automation parameter the runtime cannot define no
  longer starts** (#567). Such a config used to pass `--check-config` and
  start, without that parameter. With `automation.enabled: true`,
  `--check-config` now exits 1, and startup fails, when a parameter's
  `default` breaks its own `min`, `max` or `allowed_values`, or two
  parameters share a `name`. An omitted `default` is the type's zero and is
  checked too, so a numeric parameter whose range excludes zero, or a string
  one whose non-empty `allowed_values` leaves out `""`, needs a default. Run
  `anolis-runtime --check-config` on each config before upgrading; the error
  names the parameter and the constraint. Every config shipped in this
  repository and in anolishq/anolis-projects passes. A new failure for an
  existing install makes this release MINOR (`docs/dependencies.md`).
- **`restart_policy.timeout_ms` bounds the whole restart attempt** (#556).
  It used to be compared with the elapsed time only once the replacement had
  answered `Hello` and `WaitReady`, each of which waited its own timeout. Now
  the two share it: each waits for the smaller of its own timeout and what is
  left, so an attempt that cannot be ready in time is refused while it
  starts. Unset, it was 30000 ms; it is now
  `hello_timeout_ms + ready_timeout_ms` (65000 ms with their defaults).
  Starting the process and rediscovering its devices spend the same budget,
  and discovery is checked only once it is done, so a provider whose `Hello`
  and `WaitReady` together use nearly all of both timeouts can still come up
  and be refused after discovery; give such a provider a `timeout_ms` with
  room for discovery. With an explicit value, an attempt the old check
  refused is still refused, and sooner: the replacement is stopped part way
  instead of being brought fully up first. A value below
  `hello_timeout_ms + ready_timeout_ms` now loads with a warning that names
  both numbers. The runtime-config schema no longer requires `timeout_ms` in
  an enabled `restart_policy`.

### Security

- **`install.sh` no longer bakes a literal API token into a bundle** (#529).
  Staging, and the online `--project` install, copied a project's
  `http.auth_token` into the bundle's `config/runtime.yaml` and
  `projects/<name>/config/`. The runtime prefers that token to
  `ANOLIS_API_TOKEN`, so every device installed from the bundle accepted the
  same token, and the per-device one in `/etc/anolis/runtime.env` was ignored.
  The bundle step now stops, naming the file and never the token, when any
  config it renders (the runtime configs, the `manual` variant, the provider
  configs) or `machine-profile.yaml` sets `http.auth_token` to anything but a
  quoted empty string, or is not valid YAML or UTF-8. A null value counts: the
  runtime reads `auth_token:`, `~` and `null` as the token `null`. The check
  reads the files as the runtime's YAML parser does: the first of duplicate
  keys and of duplicate `http` blocks, merge keys followed, and a tag such as
  `!!null` does not hide the value. It runs on each file again after the
  bundle step's rewrites, which is the text that ships. No token's text ships
  either: a line naming `auth_token` (any case, in a comment or string too) in
  any config, behaviour or the machine profile stops the bundle step, unless
  the whole line is `auth_token: ""` or `auth_token: ''` in block style with
  nothing after it; a longer name such as `auth_token_file` is not the token.
  Configs are read as UTF-8 whatever the locale. A project directory name
  outside letters, digits, `.`, `_` and `-` is refused, since the name is
  written into the configs. An install whose `runtime.yaml` already carries a
  token warns, and the summary names it as the token in use.

### Added

- **Function arguments carry their declared position** (#731). In
  `GET /v0/devices/{provider_id}/{device_id}/capabilities`, a function's
  `args` is an object keyed by name, and its keys arrive sorted by name
  (bytewise), not in the order the provider declared. A consumer that listed them as
  they came, as Operate did for anolis-provider-bread's `set_pid_x10`
  (declared `kp1, ki1, kd1, kp2, ki2, kd2`, shown `kd1, kd2, ki1, ...`), put
  gains in the wrong fields. Each arg now carries `position`, its 0-based
  index in the declared order, and `ArgSpec` in
  `schemas/http/runtime-http.openapi.v0.yaml` declares it. The runtime always
  sends it; it is not in the schema's `required`, so recorded responses
  without it still validate against the new schema. Not additive for a
  client that validates against an earlier copy of the schema; see the
  upgrade note. The capabilities response does not carry a function's
  declared results, so there is nothing to order there. The live conformance
  smoke now fails a runtime whose args lack an integer `position`.

### Fixed

- **A provider slow to become ready can be restarted** (#556), when its
  `Hello` and `WaitReady` leave room in the budget for discovery. With the
  defaults, `restart_policy.timeout_ms` (30000 ms) was shorter than
  `ready_timeout_ms` (60000 ms), and it was checked only after `WaitReady`
  had answered, so every restart of a provider that took more than 30 s to
  be ready brought it fully up and then threw it away. Each such attempt
  counted as a failure, the circuit opened, and the half-open probe failed
  the same way, leaving the provider down until the runtime was restarted.
  Now the budget caps `Hello` and `WaitReady` as they run and defaults to
  their sum (see Upgrade notes).

- **A browser on an allowed origin can call an authenticated runtime**
  (#460). With `http.auth_enabled: true`, the CORS preflight a browser sends
  before a request carrying `Authorization` was refused with `401`, since it
  carries no token, and `Access-Control-Allow-Headers` named only
  `Content-Type`, so the browser would not send `Authorization` cross-origin
  even past the gate. Origins listed in `http.cors_allowed_origins` were
  usable only with auth off. Now a preflight from a listed origin (an
  `OPTIONS` to `/v0/` carrying `Origin` and `Access-Control-Request-Method`)
  is answered `204` with no body before the token check, and reaches no
  handler. Any other `OPTIONS`, and a preflight from an origin not listed,
  still needs the token; nothing else about authentication changes.
  `Access-Control-Allow-Headers` is `Authorization, Content-Type`. Each CORS
  header is sent once: the `OPTIONS` routes and the CORS hook both set
  `Access-Control-Allow-Headers` and `-Methods`, so a preflight carried each
  twice. The routes set those two on every `OPTIONS` reply, whatever the
  `Origin` and whether or not any origins were listed. Now an `OPTIONS` from
  an origin not listed, or without `Origin`, gets neither. That includes the
  default config: with no origins listed, an `OPTIONS` used to get
  `Access-Control-Allow-Headers: Content-Type` and
  `Access-Control-Allow-Methods: GET, POST, OPTIONS`, and now gets no CORS
  header at all. Those replies never carried `Access-Control-Allow-Origin`,
  so a browser could not act on them. With origins listed, every reply
  carries `Vary: Origin`, merged into the `Vary: Accept-Encoding` line of a
  compressed reply. Replies other than `OPTIONS` are unchanged when no
  origins are listed.
- **Config validation refuses an automation parameter that startup cannot
  define** (#567). `--check-config` checked a parameter's default for its
  type only, and did not look for duplicate names. At startup
  `ParameterManager` refused a default outside its own `min`/`max` or
  `allowed_values`, and the second of two parameters with one name. The
  runtime logged a WARN and ran without the parameter: `GET /v0/parameters`
  did not list it, `POST /v0/parameters` answered 404, and a tree node that
  reads it failed on every tick in AUTO. Config validation and
  `ParameterManager::define` now call one function for a definition's rules,
  so the two cannot disagree. Validation also refuses a duplicate name,
  naming both entries. A failed define at startup fails initialization
  (see the upgrade note). Invalid-config contract fixtures cover the
  out-of-range default, the default outside `allowed_values` and the
  duplicate name; unit tests cover the omitted-default cases, which the
  schema already refuses for lacking `default`. A parameter's range error,
  in `--check-config` and in a refused `POST /v0/parameters`, now prints an
  int64 as an integer and a double in its shortest round-trip form
  (`Value 150 exceeds maximum 100`, not `150.000000`), so `1e-09` and
  `1e-08` no longer both read `0.000000`.
- **The software stop plans each output on its own** (#640). It chose one
  rung for the whole machine: setpoints when they named every actuating
  function, without checking that they could be sent, else the zero rung for
  every output, else nothing. A setpoint refused before its provider (an
  argument out of range, of the wrong type or missing) left its output
  undriven even with `zero_is_safe: true`; status reported
  `software_safe_state: "setpoints"` with an uncovered function; and
  setpoints that named only some outputs dropped the whole plan to the zero
  rung, or to `none`. Without declared hooks, each actuating function now
  gets its setpoint if one passes validation, else its zero if
  `zero_is_safe` is set and the zero passes validation, else it is reported
  in `actions` as not driven, with `cause: config` and the reason, and
  nothing is sent for it. A setpoint that fails validation is never sent. A
  declared safe state therefore never plans `none`. Consequences:
  - A setpoint that fails validation is logged at ERROR by the startup
    preflight in every case. What the stop reports for it depends on its
    function:
    - another setpoint for that function (another index, say) dispatches:
      it is a not-driven action with `cause: config`;
    - no setpoint for it dispatches and its zero does: nothing is reported,
      and the zero drives the function;
    - nothing drives the function: the function is a not-driven action.
  - Any not-driven action makes `safe_state_achieved` false. With
    `safety.on_startup: safe_state` (the default), it is a config failure of
    the startup run, so `install.sh` fails the install (#634). Under
    `leave` the startup run does not run, and nothing fails at install.
  - In the second case (the issue's own: a bad setpoint whose zero
    dispatches) the install passes; the preflight ERROR is the only report.
  - An output that nothing at all was declared for, beside setpoints for
    others, used to plan `none` and pass; it now fails the install (with
    `on_startup: safe_state`).
  - A setpoint for a function that is not ACTUATE (a CONFIG function, or a
    device that is not present) is now also sent alongside a zero plan; the
    zero rung never sent it.
  - When the plan drives no actuating output, the e-stop's own entry into
    FAULT runs the matching `-> FAULT` mode-transition hooks (#251), as it
    did under `none`. That now also covers a zero rung that can zero none of
    the outputs (for example only boolean arguments), where those hooks were
    refused before. Hooks declared in `safety.safe_state` are unchanged.
  - **Known regression against 0.10.2, for one configuration:** setpoints
    for some outputs, no `zero_is_safe`, and a `-> FAULT` mode-transition
    hook that drives another output. That config used to plan `none`, so
    the e-stop's FAULT entry ran the hook and drove that output. Now the
    plan drives the setpoint outputs, the latch refuses the hook, and that
    output is left as it was and reported not driven (which fails the
    install with `on_startup: safe_state`). Workaround: declare a setpoint
    for that output too. A follow-up will let `-> FAULT` hooks run for the
    outputs the plan leaves undriven.
  - The startup preflight logs every setpoint that cannot be dispatched at
    ERROR and counts it unless hooks are declared (then WARN, unused), names
    each actuating function the plan leaves undriven at ERROR, and logs
    `preflight: e-stop plan '<kind>'` (was `... would run rung '<kind>'`).
  - The refuse-hookless AUTO gate's verdict is unchanged; its note that the
    e-stop would drive nothing now fires whenever the plan drives no output.
  Validation reads the device inventory, so a provider restart that
  republishes narrower argument ranges can change the plan.
- **A failed host preflight no longer leaves an upgrade half-installed**
  (#535). The preflight runs the binaries and configs the install has just put
  in the prefix, and a failure exited with them in place, so the next restart
  or reboot started binaries the preflight had refused, and `manifest.json` no
  longer described `bin/`. The install now copies `bin/`, `config/`,
  `projects/` and `.prev/` aside before replacing them. A reported error, a
  command that fails, or SIGINT, SIGTERM or SIGHUP before the preflight passes
  puts them back and says so. The copy is taken under a temporary name and
  renamed only once complete. If one is left behind (a restore that failed, a
  SIGKILL), the next install refuses to start before it changes anything: an
  incomplete copy it says not to restore from, and a complete one it names
  the directories of and says how to put back or remove. Once the preflight
  passes, the copy is set aside under another name before it is deleted, so
  a signal then keeps the new install whole; a copy left under that name is
  removed by the next install. A symlinked `bin/`, `config/`, `projects/` or
  `.prev/` is refused before anything changes, since the copy would hold
  only the link.
- **`install.sh`'s runtime-config preflight agrees with the runtime** (#530).
  It read the `http` block line by line and compared booleans to the literal
  `true`, so it passed a flow-style `http: {bind: 0.0.0.0}` the runtime
  refuses, and refused configs the runtime starts with: a quoted
  `bind: "127.0.0.1"`, `auth_enabled: True`, `allow_insecure_bind: yes`, and
  any bind under `http.enabled: false`. The refusal killed upgrades over
  working configs. The reader now takes a block-style `http` with plain or
  quoted values and a comment after a value, and sequences written at their
  key's column, as PyYAML (and so the workbench) writes them; booleans are
  read as yaml-cpp reads them; the bind is checked only with the HTTP server
  enabled, and `bind: ""` as the non-loopback address it is; and an
  `enabled`, `auth_enabled` or `allow_insecure_bind` that is present but not
  a boolean the runtime accepts, empty included, fails the preflight. The
  reader accepts only a strict, documented subset of YAML
  (docs/decoupling.md); for any config outside it (a flow-style `http`, which
  must be rewritten in block style, a directive, a second document, an
  indented or quoted key, a quote or bracket left open across lines, an
  anchor, alias, tag or merge key, a byte-order mark, CR line endings, a NUL
  byte, and more), the preflight refuses with "cannot verify" instead of
  guessing. The health check's reads of `http.port`, `http.bind` and
  `http.auth_token`, and the install's read of `runtime.data_dir`, use the
  same reader, and no longer strip a second layer of quotes from its value.
- **A project copied under a new name installs with paths to its own
  directory** (#694). The bundle step rewrote
  `../anolis-projects/projects/<name>/...` with the name written in the path,
  so a copy of `bioreactor-v1` named `my-reactor` installed under
  `projects/my-reactor/` with every provider `--config` pointing into
  `projects/bioreactor-v1/`, and exited 0. Such paths now point at the
  directory the project installs to, and one that names a file the bundle does
  not ship stops the bundle step (a path in a YAML comment is rewritten but
  not checked).
- **`install.sh` no longer fails a healthy install on a target without
  `curl`** (#536). The offline `--local` route does not need `curl`, but the
  health check is made of `curl` calls, so it used to poll for the full 30 s,
  print `health: runtime not responding`, point at the runtime's logs and exit
  1 while the runtime was answering. It now warns at once that `curl` was not
  found, names the four checks it skipped, and does not fail the install,
  unless `systemctl restart anolis-runtime` failed. The summary's headline
  says the health check was not run, so an unplannable safe state (#616) or a
  runtime that did not come up is not reported as a complete install.

- **The example runtime configs start provider-sim where its presets build
  it** (#586): `examples/anolis-runtime.yaml` and
  `examples/anolis-runtime-telemetry.yaml` run
  `../anolis-provider-sim/build/dev-release/anolis-provider-sim`, and their
  comments give each preset's path. Both used to fail at startup with
  "Executable not found".
- **The runtime HTTP fixtures match provider-sim v0.2.8** (#582): `motorctl0`'s
  function is `1` / `set_motor_duty`, with its label and argument bounds, in
  the capabilities, call and e-stop examples.
- **Invalid UTF-8 in events, request paths and run records no longer
  aborts the runtime** (#594). The `GET /v0/events` stream, the HTTP error
  responses and the run journal serialized JSON with a `dump()` that throws
  on text that is not valid UTF-8, in places where nothing caught the
  exception, so it reached `std::terminate`. Any of these aborted the
  runtime:
  - a `bytes` signal value with a byte of 0x80 or above, while a client
    watched the event stream;
  - an `automation_fault` whose message is not valid UTF-8, on the event
    stream or, while a run is open, in the run journal;
  - a request path holding a byte that is not valid UTF-8.

  All of them now replace invalid UTF-8 sequences with U+FFFD, as
  `send_json` already did, and a run record written for a tree file whose
  name is not valid UTF-8 no longer fails `POST /v0/runs`. An exception
  inside the event stream now ends that client's stream with an ERROR log
  line instead of the process, and one in the run journal's writer drops
  that event with an ERROR log line and keeps writing. A `bytes` value on
  the event stream is now `{"type":"bytes","base64":"..."}`, as the REST API
  and the OpenAPI `Value` encode it (see Upgrade notes). The InfluxDB sink
  still writes a `bytes` value as the same lossy `value_string` as before;
  changing it is #500.
- **`GET /v0/automation/tree` serves the tree that is running** (#584). It
  read the behavior tree file again on every request, so after the file was
  edited it returned XML that was not running and did not hash to
  `automation_version.digest`, and after the file was moved or deleted it
  returned `500` while the tree kept running. It now returns the bytes the
  engine loaded and digested, without touching the file, and `404` "No
  behavior tree loaded" when there is none. The response shape is unchanged.
  JSON carries only UTF-8, so for a tree file that is not valid UTF-8 the
  served text has U+FFFD in place of the invalid sequences and no longer
  hashes to the digest, as before.

## [0.10.2] - 2026-11-01

0.10.2 is a patch release with one security fix in `install.sh`. No config,
contract or runtime behaviour changes.

### Security

- **`install.sh` no longer sends the API token to `http://localhost`**
  (#534). Its health probes now go to the address the runtime listens on:
  `127.0.0.1` for the default and for a rendered `0.0.0.0` bind, `[::1]` for
  `::1` or `::`, the address itself otherwise, and for `localhost` wherever
  the runtime binds it first. `localhost` resolves to `::1` first on Debian,
  so with the runtime bound to IPv4, any local user listening on
  `[::1]:<port>` received the root-only token, and could make the install
  report a runtime that was down as healthy.

## [0.10.1] - 2026-11-01

0.10.1 is a patch release: one additive machine-profile block. Nothing an
existing config, install or client does changes.

### Added

- **`operator.trip_recovery` in the machine profile**
  (anolishq/anolis-workbench#750): the steps an operator panel offers after
  clearing a device's watchdog trip, such as releasing the brakes the trip
  engaged. The clear itself is the provider SDK's reserved
  `clear_watchdog_trip`. Each step names a function on the device, its
  arguments as plain values, and whether it takes a second click. Additive:
  existing profiles stay valid.

## [0.10.0] - 2026-11-01

0.10.0 is a minor release because a runtime config that sets the deprecated
flat telemetry keys now writes telemetry differently (`docs/dependencies.md`:
before 1.0, a change that makes an existing install behave differently bumps
MINOR).

Upgrade notes:

- **The flat telemetry keys are applied** (#548). A config that sets
  `telemetry.influx_url`, `influx_org`, `influx_bucket`, `influx_token`,
  `batch_size` or `flush_interval_ms` now uses those values; before, each was
  warned about and dropped, and the defaults were used. A flat
  `influx_token` now wins over `INFLUXDB_TOKEN` from the environment, so a
  stale token left there is rejected by InfluxDB (logged as a rejected write
  with a token hint). The nested `telemetry.influxdb` keys still win over the
  flat ones; the bioreactor-v1 project's configs set only nested keys.

### Added

- **Conditions checked before an action press** (#707):
  `operator.actions[].require` in the machine profile, with the same entries
  as `run.start.require` (`signal`, `equals`, `message`, optional `when`). A
  consumer refuses a press, increasing nothing, while any does not hold.
  Both lists now share the schema's `operatorRequirement` definition.
  Additive: existing profiles stay valid.

### Changed

- **The deprecated flat telemetry keys are mapped into the telemetry
  config** (#548), as `docs/contracts/runtime-config-baseline.md` already
  documented, after their deprecation warnings and before the nested
  `telemetry.influxdb` block. See the upgrade note.

### Docs

- **Upgrading a running machine** (#711) in `docs/deploy/install-sh.md`:
  leave the runtime running, since the install restarts it once near the
  end. Stopping it first leaves every board's hardware watchdog unserviced
  for the whole install, so each trips and the startup safe state fails. The
  section says how to clear the boards if they did.

## [0.9.2] - 2026-10-31

0.9.2 is a patch release: Grafana dashboard display names, nothing in the
runtime. An install with `--with-observability` refreshes the dashboards
from the release asset.

### Fixed

- **Grafana panels name what they show** (#712). Stat tiles on Device
  Health and System Overview read "_value" above their number (the Flux
  column's name); they now show the value alone, as the title names it.
  I/O & Watchdog Health named each device's series and tiles
  `bread0/dcmt0 {device_id="dcmt0", provider_id="bread0", runtime_name=…}`;
  they now read `bread0/dcmt0`, and Provider Degraded / Failed Devices
  reads "bread0 degraded" and "bread0 failed devices". Its status table and
  Signal History's String table head their columns Provider, Device,
  I/O OK, Trips and so on, not `provider_id`, `io_ok`, `watchdog_trip_count`.

## [0.9.1] - 2026-10-31

0.9.1 is a patch release: the Grafana dashboards' queries, nothing in the
runtime. An install with `--with-observability` refreshes the dashboards
from the release asset.

### Fixed

- **Grafana's dashboards no longer time out on a Raspberry Pi** (#708).
  Twelve panels on Signal History, Device Health and System Overview seed
  each series with its last value from the 30 days before the range, and
  filtered that read by the live runtimes before `last()`. That filter can't
  be pushed down to storage, so InfluxDB read the whole 30 days into Flux on
  every refresh: 22-36 s per query on the reference rig, past Grafana's 30 s
  timeout. The filter now follows `last()`, and the same queries take
  0.13-1.1 s there with the same results (Quality Distribution Over Time,
  6.1 s, is slow for another reason).

## [0.9.0] - 2026-10-31

0.9.0 is a minor release because an existing profile's operator panel
behaves differently (`docs/dependencies.md`: before 1.0, a change that makes
an existing install behave differently bumps MINOR). The operator block's
`experiment` is now `run`, and `run.start.enable` now lists the groups' on
switches, which Start no longer turns on. Runs take a `label` in place of
`experiment_label`.

New in 0.9.0, all additive: `require.when` on Start conditions (#701),
`operator.actions` and the `RequestedPulseWindow` node with `max_queued`
(#697), and `estop.uncovered_functions` and `fault_uncovered_functions` in
the runtime status (#698). Each is under Added.

Upgrade notes for operators:

- **`operator.experiment` is now `operator.run`** (#696). A profile that
  still says `experiment` validates through 0.9.x, as a deprecated alias; one
  with both is refused. Rename the key to `run` before 0.10. `run` may also
  carry a `label`, the heading of the panel's run section.
- **Start leaves the On switches as they are** (#701). `run.start.enable` now
  lists the groups' on switches. With a workbench that reads 0.9.0's
  schema, Start run runs only the groups an operator ticked On, and refuses
  while none is; it used to set every `start.enable` parameter true. Stop
  still sets `stop.disable` false. A profile that relied on Start to switch
  everything on now needs the groups ticked first.
- **Runs take a `label`** (#696). `experiment_label` still works through
  0.9.x and is returned with the same value; a request that sends both with
  different values is refused with 400. Send `label`.

### Added

- **Start conditions that apply only when a group is on** (#701). A
  `run.start.require` entry (and one under the deprecated `experiment`)
  takes an optional `when`: the name of a bool parameter, normally one of
  `start.enable`. The condition then applies only while that parameter reads
  true at Start. Without `when` it applies always, as before, so 0.8.0
  profiles stay valid. The runtime does not read the operator block; the
  workbench evaluates `when`.
- **The runtime status names what a stop or a fault leaves running** (#698).
  `estop.uncovered_functions` lists the functions `uncovered_actuating_functions`
  counts, as `provider/device/function`: what a software stop leaves as it was.
  With automation enabled, `fault_uncovered_functions` lists the actuating
  functions no `AUTO -> FAULT` hook drives, which a fault in AUTO leaves as
  they were; it was only the startup preflight's warning before. Both are
  additive; the count stays.
- **One pulse per operator request** (#697). The `RequestedPulseWindow`
  behaviour-tree node runs one pulse, `delay_s` after a request and `pulse_s`
  long, each time its `request` counter parameter increases. Requests that
  arrive while one runs wait their turn (`queued`), up to `max_queued`
  outstanding, the running one included (default 1); presses beyond it add
  nothing. The counter's value when the tree starts is the baseline, so a
  start runs nothing, and a counter that drops only moves the baseline. A tree
  cannot write parameters, so a counter, not a bool, is what an operator's
  request can be. The machine profile's `operator.actions` declares buttons
  that increase such a counter, each with a `label` ("Sample now"); the
  workbench shows them. Neither names a device.

### Changed

- **`run.start.enable` lists the groups' on switches** (#701). A consumer's
  Start runs only if at least one is on, and no longer sets them true, so the
  operator's On switches decide what a run drives; `stop.disable` still sets
  its parameters false. The shape is unchanged: only the schema's description
  and the contract doc say so.
- **The operator block's `experiment` is now `run`** (#696). A filament
  extruder or a centrifuge does a run, not an experiment.
  `operator.run` has the same shape as `operator.experiment` (`start` with
  `enable`, `mode`, `require`; `stop` with `disable`, `mode`) and an optional
  `label`, the heading the workbench gives the section (default "Run").
  `operator.experiment` is accepted as a deprecated alias through 0.9.x; a
  profile with both is refused.
- **Runs take a `label`** (#696). `POST /v0/runs` accepts `label`, and every
  run record carries it. `experiment_label` is its deprecated alias through
  0.9.x: a request may still send it, and records and responses carry it with
  the same value as `label`. A request that sends both with different values is
  refused with `INVALID_ARGUMENT` (400). Journals written before this read the
  old `experiment_label` as the label.

### Docs

- The install-route pages say what the install does to the runtime's bind
  and auth (it rewrites a loopback bind to `0.0.0.0` with auth on), show the
  health check with its token, and say how to apply a safe-state fix after a
  failed install (#692).
- The HTTP API reference documents the runs and telemetry endpoints, the
  provider pages point at the SDK and its conformance harness, and the
  safety anchors work on the docs site as well as on GitHub (#693).

### CI

- The install walk runs against runtime 0.8.0 (#691).

## [0.8.0] - 2026-10-30

0.8.0 is a minor release because a running machine behaves differently:
automation whose device calls keep failing now enters FAULT
(`docs/dependencies.md`: before 1.0, a change that makes an existing install
behave differently bumps MINOR). The machine-profile schema gains
`operator.experiment.start.require`, and the runtime-http contract gains an
event and a status field.

Upgrade notes for operators:

- **A repeatedly failing automation call faults the runtime** (#687, Fixes
  #678). When the same device call automation makes is refused or fails three
  times in a row, the runtime enters FAULT, which runs the `AUTO -> FAULT`
  hooks, and the fault names the call and its last error. Before, the tree was
  ticked again for as long as AUTO lasted, and nothing said the calls were
  failing: on the reference rig, dosing ran 60 s in AUTO with every pulse
  refused. A success resets the count, and so does entering AUTO. Calls the
  device-loss latch refuses count too: a tree that keeps calling a device the
  latch holds now enters FAULT after three refusals, where it used to run on
  until MANUAL -> AUTO re-armed the device. Set
  `automation.max_consecutive_call_failures` (default 3, at least 1) higher to
  allow more failures in a row.

### Added

- **`operator.experiment.start.require` in the machine-profile schema** (#689,
  Fixes #686): optional conditions on signals that must hold before an
  operator panel's Start runs, each `{signal, equals, message}`, where
  `equals` is a bool, number or string and `message` is the fix the operator
  sees. Profiles without it, 0.7.0's included, stay valid.
- **`automation.max_consecutive_call_failures`** (#687), default 3, at least 1.
- **`automation_call_failed` SSE event** (#687), one per refused or failed
  automation device call: `device_handle`, `function`, `error`,
  `consecutive_failures`.
- **`call_failures` in `GET /v0/automation/status`** (#687): each device call
  that failed this run, with its failures in a row, last error and when.

### Changed

- **A repeatedly failing automation call faults the runtime** (#687): see the
  upgrade note.

### CI

- The install walk runs against runtime 0.7.0 (#685).
- The runtime-http OpenAPI check fails when the `/v0/events` description
  leaves out an event the SSE serializer sends (#687).
- pytest moves to `>=9.2.0,<9.3.0` for the Python checks (#688).

## [0.7.0] - 2026-10-30

0.7.0 is a minor release because existing installs behave differently: run
records and events are synced to storage before the API answers, a write
InfluxDB rejects is dropped instead of retried, and providers no longer
inherit each other's pipes (`docs/dependencies.md`: before 1.0, a change that
makes an existing install behave differently bumps MINOR). The machine-profile
schema gains an optional `operator` block.

Upgrade notes for operators:

- **Each run-journal append is synced to storage before it returns** (#673,
  Fixes #551). `POST /v0/runs`, `POST /v0/runs/{id}/close` and run events used
  to report success once the bytes reached the page cache, so a power cut soon
  after could lose a confirmed record. Each append to `runs/index.jsonl` or a
  run's events file is now fsynced, and `runs/` is synced after a new file is
  created. A failed sync is the call's error: open and close report no success,
  and an event append returns `ok == false`. Events are appended off the tick
  thread.
- **A write InfluxDB rejects is dropped, not retried** (#671, Fixes #572). A
  4xx other than 429 (400, 401, 403, 404, 413, 422) used to go back into the
  retry buffer and be sent ahead of every new batch; once the buffer filled,
  each new batch was dropped instead, until a restart. Now the rejected request
  is dropped, counted in `total_failed`, and logged as an ERROR with the status,
  the server's error and the rows dropped, for example
  `[InfluxSink] Write rejected (HTTP 400): …; dropped 2 rows, not retried (2 rejected in all)`.
  401 and 403 add "(check the InfluxDB token and bucket)": the token is read
  only at start, so fix it and restart. 429, 5xx and connection errors are
  retried as before.
- **Provider pipes are created close-on-exec** (#676, Fixes #570). On Linux,
  each provider inherited the runtime's ends of every pipe made before it,
  including earlier providers' stdin. Stopping a provider closes its stdin and
  waits for EOF, which never came while a later provider held a copy, so the
  stop waited out `shutdown_timeout_ms` and killed it, and the SDK's
  `on_shutdown` never ran. Providers now hold only their own fds 0, 1 and 2,
  shut down when asked, and run `on_shutdown`. Windows was unaffected.
- **A provider that closes its stdin no longer ends the runtime** (#675, Fixes
  #549). The runtime now ignores `SIGPIPE` from the start, so such a write fails
  with "Broken pipe (provider terminated)" and that provider is marked
  unavailable, where the runtime used to exit 141 with no log. That was
  possible during provider startup and whenever `http.enabled` was false; the
  installed service was already covered by systemd's `IgnoreSIGPIPE=yes`.
  Providers start with the disposition the runtime inherited, as before.
- **`value_double` is written so it reads back exactly** (#674, Fixes #573).
  It used to be rounded to 6 significant digits on its way to InfluxDB:
  `123456.789` was stored as `123457`. New points carry the full value; points
  already written keep their rounding.

### Added

- **An optional `operator` block in the machine-profile schema** (#682, Fixes
  #680): the readings an operator watches, the experiment's settings in
  groups, and what Start and Stop set. Stop's `mode` takes `IDLE` or `MANUAL`
  only. `docs/contracts/machine-profile-baseline.md` describes it, and the
  release's machine-profile schema bundle carries the schema and its new
  fixtures.
- **`InfluxSink::total_rejected()`** (#671), and the OpenAPI `total_failed`
  description says rejected writes count in it.

### Changed

- **Run-journal appends are synced to storage** (#673), as the upgrade notes
  describe; the header, `docs/system-surfaces.md` and the automation-platform
  RFC now say so.
- **A 4xx other than 429 from InfluxDB is dropped and logged** (#671).

### Fixed

- **Providers shut down cleanly when there is more than one** (#676).
- **A write to a closed provider fails that call instead of ending the
  runtime** (#675).
- **`value_double` round-trips exactly** (#674).
- **A torn last journal line no longer swallows the next record** (#672, Fixes
  #639): an append starts a new line when the file doesn't end in one, so an
  abandoned run's recovery record, or a newly opened run, is kept.
- **install.sh's observability step retries a failed `apt-get update`** (#670,
  Fixes #669), up to 3 times over about a minute, and names apt's first `E:`
  line when it gives up.

### CI

- The install walk runs against runtime 0.6.0 (#667), and its workbench
  scenario keeps install.sh's output in the artifact (#668).
- The docs check runs when `doc-schemas.json` or a schema changes (#683).

## [0.6.0] - 2026-10-29

0.6.0 is a minor release because existing installs behave differently: when
an observed stop enters FAULT, which provider-declared function policies are
enforced, and how a behaviour tree's terminal result is logged
(`docs/dependencies.md`: before 1.0, a change that makes an existing install
behave differently bumps MINOR). The runtime-config schema gains
`automation.on_terminal`, and the runtime-http capabilities gain three
function fields.

Upgrade notes for operators:

- **An observed stop enters FAULT even when the latch is already held** (#662,
  Fixes #547). With `safety.stop_chain` on an automation machine, a status
  going `in_force` or `unknown` used to latch and enter FAULT only if the latch
  was not already engaged: after a software stop and FAULT -> MANUAL, or with a
  latch restored from file, the runtime stayed in MANUAL or IDLE. It now enters
  FAULT either way, leaving an existing latch's time and file as they are, and
  logs `E-stop latch already held: <reason>`. A stop status that holds at
  startup also ends in FAULT once automation starts, where the runtime used to
  come up IDLE and latched.
- **With `http.enabled: false`, a software stop on an automation machine enters
  FAULT** (#662). The safe-state controller got its mode manager only when the
  HTTP server was on, so with it off a stop latched and drove the ladder but
  stayed out of FAULT.
- **A provider's `FunctionPolicy` `allowed_modes` and `min_interval_ms` are
  enforced** (#663, Fixes #566), as the protocol requires of the runtime.
  - A call in a mode outside a non-empty `allowed_modes` is refused with
    `FAILED_PRECONDITION`, as in
    `calibrate is allowed only in MANUAL; the runtime is in AUTO`, whether it is
    manual, from the behaviour tree or from a mode-transition hook. A runtime
    without automation judges calls as MANUAL.
  - A call sooner than `min_interval_ms` after the last one dispatched to that
    function is refused with the time remaining, not deferred.
  - Software-stop and startup safe-state calls are exempt from both.
  - `requires_lease` is not enforced: discovery logs a WARN naming each
    function that sets it.
  - `GET /v0/devices/{provider}/{device}/capabilities` carries all three
    fields.

  No shipped provider sets these fields yet, so nothing changes until one
  does.
- **`automation.on_terminal: repeat | stop`** (#665, Fixes #596). `repeat`, the
  default, keeps today's behaviour: a root that returned `SUCCESS` or
  `FAILURE` is ticked again from the root. `stop` ends the run instead: no more
  ticks or calls, and `execution_status` reports `completed` or `failed` until
  AUTO is entered again or a definition is loaded. Under either, the terminal
  result is logged once per change, where a tree returning `SUCCESS` every tick
  logged "BT completed successfully" on every tick.

### Added

- **`automation.on_terminal`** (#665, Fixes #596), as the upgrade notes
  describe, in the runtime-config schema, the OpenAPI `execution_status` text
  and D9 of `docs/rfcs/automation-platform.md`.
- **The `allowed_modes`, `min_interval_ms` and `requires_lease` function
  fields** in the capabilities JSON and the OpenAPI `FunctionSpec` (#663).

### Changed

- **`allowed_modes` and `min_interval_ms` are enforced in `CallRouter`** (#663,
  Fixes #566), as the upgrade notes describe; `docs/automation.md` has a
  section on them.
- **A terminal behaviour-tree result is logged once per change** (#665).

### Fixed

- **An observed stop enters FAULT when the latch is held, and at startup**
  (#662, Fixes #547), and `hold()`'s doc comment says so.
- **A software stop enters FAULT with the HTTP server off** (#662).

### CI

- The install walk runs against runtime 0.5.0 (#664).

## [0.5.0] - 2026-10-29

0.5.0 is a minor release because existing installs behave differently: what a
software stop logs, and how Grafana and its Signal History dashboard behave
(`docs/dependencies.md`: before 1.0, a change that makes an existing install
behave differently bumps MINOR). It is the first release since 0.2.0 whose
runtime code changed.

Upgrade notes for operators:

- **A software stop on a variant with FAULT-entry hooks logs one INFO line
  where it logged ERRORs** (#657, Fixes #648). Under a safe-state rung the
  e-stop latch refuses a FAULT entry's actuating hook calls, by design. The
  runtime no longer makes those calls, and logs per transition:

  ```text
  [Runtime] 4 before-transition hook call(s) (MANUAL -> FAULT) not made: the e-stop latch holds actuation (POST /v0/estop/clear releases it)
  ```

  Before, each call logged a `[CallRouter]` WARN and a `[Runtime]` ERROR
  ("Before-transition hook failed ... Actuation latched by e-stop"). Nothing
  actuates differently: those calls never reached a provider. READ-only hook
  calls still run, and under rung `none` the hooks run as before. An alert or
  log filter keyed on those ERRORs stops seeing them.
- **Grafana no longer updates its preinstalled plugins at startup** (#660,
  Fixes #659). Its `preinstall_auto_update` setting defaults to on, and while the InfluxDB
  datasource is replaced, dashboard queries fail ("Data source became
  unavailable", then "Plugin not registered"). `install.sh --with-observability`
  writes `GF_PLUGINS_PREINSTALL_AUTO_UPDATE=false` into Grafana's systemd
  drop-in, and the Docker Compose stack sets it too. An existing host picks it
  up when install.sh runs again with `--with-observability`, which rewrites
  the drop-in and restarts Grafana. Plugin versions then change only with the
  `grafana` package or the Grafana image.
- **Signal History refreshes every 30 s by default, not every 5 s** (#658,
  Fixes #647). On a Raspberry Pi its Double panel never drew at 5 s: each
  refresh cancelled the load before it. A viewer can still pick a shorter
  refresh in Grafana.

### Changed

- **FAULT-entry hook calls the e-stop latch would refuse are not made** (#657,
  Fixes #648), as the upgrade notes describe. `CallRouter::latch_refuses`
  answers the latch check without dispatching.
- **Signal History's default refresh is 30 s** (#658, Fixes #647).

### Fixed

- **The observability stack keeps the plugins its Grafana shipped with**
  (#660, Fixes #659), so the dashboard query suite no longer fails when a
  plugin update lands mid-run.

### CI

- The install walk runs against runtime 0.4.0 (#656).

## [0.4.0] - 2026-10-29

0.4.0 is a minor release because `install.sh --uninstall` behaves differently
on an existing host (`docs/dependencies.md`: before 1.0, a change that makes an
existing install behave differently bumps MINOR).

Upgrade notes for operators:

- **`--uninstall` refuses a prefix its units don't run from, and changes
  nothing** (#654, Fixes #544). It used to stop and delete every `anolis-*`
  unit and the secrets in `/etc/anolis` whatever the prefix. So
  `--prefix /opt/anolsi`, a typo for a live `/opt/anolis`, took that install's
  units and API token and reported success. It now reads which prefix
  `anolis-runtime.service` and `anolis-telemetry-export.service` run from, by
  their `WorkingDirectory` or the binary in `ExecStart`, and exits 1 when that
  isn't the prefix given, naming it:

  ```text
  uninstall: anolis-runtime.service runs the install at /opt/anolis, not /opt/anolsi; nothing was changed (to remove that install: --uninstall --prefix /opt/anolis)
  ```

  A prefix that no longer exists but that its units run from is still
  uninstalled.
- **It also refuses when it can't tell which prefix one of those units runs
  from**, again with nothing changed.
- **It removes only the units install.sh writes.** Another `anolis-*.service`,
  such as the workbench's `anolis-workbench.service`, is kept, and the
  uninstall prints the commands that remove it:

  ```text
  systemctl disable --now anolis-workbench.service && rm /etc/systemd/system/anolis-workbench.service && systemctl daemon-reload
  ```

  Earlier releases deleted it with the runtime's units.

### Changed

- **`--uninstall` acts only on the install at its prefix** (#654, Fixes #544),
  as the upgrade notes describe.

### Docs

- **`docs/safety.md` gives a runtime without automation its own startup
  sequence** (#653, Fixes #569). With `automation.enabled: false`, the default,
  there is no IDLE gate: `/v0/mode` answers 503 and a manual `POST /v0/call` is
  dispatched from the first request. The sequence says to engage the software
  stop if nothing may move until an operator is ready. A `CallRouter` test pins
  that behaviour.

## [0.3.0] - 2026-10-28

0.3.0 is a minor release because one kind of kept config resolves its data
directory somewhere else (`docs/dependencies.md`: before 1.0, a change that
makes an existing config behave differently bumps MINOR).

Upgrade notes for operators:

- **`install.sh` resolves a relative `runtime.data_dir` against the config's
  directory**, as the runtime does (#649). It used to write `<prefix>/<x>`.
  The case that changes: an upgrade keeps a `runtime.yaml` naming a relative
  `data_dir`, and neither place holds a latch file (`estop/*.json`) or a
  non-empty `runs/index.jsonl`, or both do. That config now gets
  `<prefix>/config/<x>`, where it used to get `<prefix>/<x>`. A kept config
  whose latch or run journal is only at `<prefix>/<x>` keeps it there. A variant
  installed fresh or with `--replace-config` also resolves against the config's
  directory, so `data_dir: ../anolis-data` gives `<prefix>/anolis-data`; before
  this release no anolis-projects variant named a relative `data_dir`. An absent
  key still becomes `<prefix>/anolis-data`, and an absolute one is left alone.
- **A failed install's banner reads "Anolis installed, but NOT ready — see the
  end of this summary"** (#651), where it read "Anolis installation complete".
  A script that greps install output for "Anolis installation complete" now
  matches only installs that exit 0. The exit code and the last line, which
  says why the install did NOT succeed, are unchanged.

### Changed

- **A relative `runtime.data_dir` keeps its place through a hand copy of a
  variant** (#649, part of #643). A project variant can name
  `data_dir: ../anolis-data`, which is `<prefix>/anolis-data` installed and
  stays so when the variant is copied over `runtime.yaml`, as bioreactor-v1's
  quickstart does to activate automation.
- **An install that exits 1 says it is not ready** (#651, Fixes #616), above
  the summary, which keeps the prefix, profile, port and token path.

### Docs

- Command-line and telemetry references, `docs/cli.md` and
  `docs/observability.md` (#630).
- The concept page, three RFCs and the observability README rewritten to the
  docs style guide (#638). `docs/configuration-schema.md` now says any stop-chain
  reading whose quality is not `OK` is `unknown`, as it has been since #604.
- Stale workbench version notes dropped, and the simulator quickstart says to
  start the runtime from inside `anolis-try` (#644).
- The pins row in `docs/system-surfaces.md` names no version numbers (#642).
- The YAML and JSON examples in the docs are validated against their schemas
  (#645).

### CI

- The install walk runs against runtime 0.2.0, upgrading from 0.1.57, and
  covers an install whose safe state fails at run time and one that cannot be
  planned (#641).
- The install walk's `handcopy` scenario copies a variant over `runtime.yaml`,
  restarts, and requires the same data directory and a latched e-stop that
  still holds (#649).
- anolishq/.github's shared workflows move to v2.6 (#650).

## [0.2.0] - 2026-10-27

0.2.0 is a minor release because existing configs and installs behave
differently: the CORS default, where a default data directory lives, and an
install over a safe state that cannot be planned.

Upgrade notes for operators:

- **Browser origins are refused unless listed** (#627). A browser UI that
  calls the runtime directly from another origin must list that origin in
  `http.cors_allowed_origins`; with no list, or `[]`, no browser origin may
  call it, where it used to mean `*`. Configs that set an explicit list, like
  bioreactor-v1's `http://localhost:3000` entries, keep working. A `POST` with
  a non-JSON body, such as `curl -d` without `-H 'Content-Type:
  application/json'`, now gets 415, and with auth off, a request whose `Host`
  names something other than this machine gets 403.
- **A default or relative `runtime.data_dir` is beside the config file**
  (#631). A config run by hand or from a script without `data_dir` now keeps
  its e-stop latch and run journal beside the config file, not in the working
  directory; data a previous run left in `<cwd>/anolis-data` stays there, so
  set `runtime.data_dir` to that path to keep using it. Installed hosts need
  nothing: the upgrade names the directory they already use.
- **An install over a config whose safe state cannot be planned now fails;
  fix the config, then re-run** (#634). "Cannot be planned" means the runtime
  refuses the call before it reaches the devices: the zero rung cannot build a
  call's arguments, the call names a device or function that does not exist,
  or an argument is out of range. It would fail the same way on every e-stop.
  A safe state that ran and did not take stays a warning, and against a
  runtime before 0.2.0, which gives no cause, every failure stays a warning.
- **`EstopAction` gains `cause`** (#633), on each failed call in
  `startup_safe_state.failed_actions[]` and the `POST /v0/estop` `actions[]`.
  The OpenAPI object declares `additionalProperties: false`, so a client
  validating responses against an older copy of the contract rejects the new
  field.
- **Providers run in their own process group** (a job object on Windows,
  #632). Stopping or restarting a provider also ends any process it started,
  such as a wrapper script's worker. A provider no longer receives terminal
  signals such as Ctrl+C from the runtime's terminal; the runtime catches them
  and stops each provider by closing its stdin, as before.

### Changed

- **A browser page's requests are refused before routing** (#627, Fixes
  #540): a `POST` to `/v0/` from an origin not in `cors_allowed_origins`
  (403), a `POST` with a body that is not JSON (415), and, with auth off, a
  foreign `Host` (403). `cors_allowed_origins` defaults to none.
- **A default or relative `runtime.data_dir` resolves against the config
  file's directory** (#631, Fixes #562), and the resolved path is logged at
  startup as `[Config] Data dir:`. `install.sh` writes `<prefix>/anolis-data`
  into the installed config, and adds it on upgrade to a kept config that has
  none.
- **An install whose safe state cannot be planned exits 1** (#634, part of
  #616), naming `safety.safe_state` and the first refused call.
- **A provider restart runs beside the main loop** (#628, Fixes #557). The
  stop chain, the other providers' supervision and a shutdown signal are
  handled while a provider comes back up, which can take a minute at the
  default timeouts. Restarts still run one at a time.

### Added

- **Every call a provider receives is logged at INFO** (#625, Fixes #623),
  with its arguments, its source (`HTTP`, `behavior tree`, `hook` or
  `safe-state`) and its result. A behaviour tree's repeated call is logged
  only when it changes.
- **A failed safe-state call says whether the config was the cause** (#633,
  part of #616): `cause` is `config` or `run`.

### Fixed

- **A stopped provider takes everything it started with it** (#632, Fixes
  #563), and a restart does not start the replacement while any of the old
  one is still running: that attempt fails, and supervision retries.
- **A data race on a provider's pid** between a provider being stopped and
  another thread asking whether it was running (HTTP, polling), which #628
  made reachable from the main loop too.

### Docs

- A quickstart that runs the released runtime with the simulator (#629).
- `docs/safety.md` says a supervised restart of anolis-provider-bread 0.10.0
  turns its outputs off unless its config sets
  `provider.outputs_on_startup: leave` (#635).
- The automation RFC names its review without linking it (#626).

### CI

- The install walk runs against runtime 0.1.57, upgrading from 0.1.56 (#624).

## [0.1.57] - 2026-10-27

Upgrade notes for operators:

- **The bundled Grafana dashboards are fixed.** `install.sh
  --with-observability` provisions them from the release asset of the
  installed runtime's version on every run, so the next install of 0.1.57
  with observability replaces the broken copies. A host that stays on 0.1.55
  or 0.1.56 keeps them. `install.sh`, the runtime and the schemas are
  unchanged since 0.1.56.

### Fixed

- **Signal History's value panels and Device Health's Quality Distribution
  Over Time no longer fail with "range found duplicate table with key"**
  (#620, #621). Each unions a series' last value before the range with its
  changes inside it, then called `range()` before grouping by series. A
  series with rows on both sides of the range start had one table in each
  stream, differing only in `_start` and `_stop`; `range()` gave both the
  same bounds, and Flux refused the result. That is every series once
  telemetry has run longer than the range, so the panels drew nothing. The
  union is now grouped by series before `range()`, and the held value
  (step-and-hold) is unchanged. The prototype process dashboard generator
  (`tools/process-dashboard/`) builds the same query and is fixed the same
  way.

### CI

- The install walk runs against runtime 0.1.56, upgrading from 0.1.55
  (#619).

## [0.1.56] - 2026-10-27

Upgrade notes for operators:

- **The stop chain's status signal is judged only with `QUALITY_OK`.** A
  status reading with any other quality, including one whose provider never
  sets quality, now reads `unknown`, and `unknown` holds the stop, where a
  fresh `false` used to read `clear`. A provider that leaves quality unset on
  its stop-chain status signal now keeps the stop held. provider-sim's and
  bread's signal helpers set `QUALITY_OK` by default.
- **`install.sh` no longer writes `config/providers/`.** Provider configs ship
  once, under `projects/<profile>/config/`, where the rendered runtime
  configs point. Nothing on a machine is deleted: an existing
  `<prefix>/config/providers/` stays, and a `runtime.yaml` kept from before
  #144 that still points into it keeps working.
- **`--replace-config` replaces an existing `runtime.yaml`.** It is moved to
  `runtime.yaml.replaced-<UTC time>` beside it first, and the variant must
  still be inert. Without the flag, an existing `runtime.yaml` is preserved,
  as before.
- **A bundle's `install.sh` is verified against the release's `SHA256SUMS`.**
  A mismatch stops the stage, as a mismatched tarball does.

### Added

- **`install.sh --replace-config`** (#470, #610). It is the supported way to
  put a project's config onto a machine that already has one, which before
  meant deleting `runtime.yaml` and re-running. The log names the file and
  where the previous one went.
- **A startup warning for a device watchdog under twice the poll
  interval** (#599, #602). Polling is what feeds each device's firmware
  watchdog once the runtime runs, so a watchdog shorter than two poll
  intervals can trip on one late poll and leave every SET refused. The
  runtime now logs, per device, `preflight: <device> reports
  watchdog_timeout_ms=<n>, under twice polling.interval_ms=<m>, …` with
  the values that would fix it. It stays a warning: a trip is the safe
  direction.

### Fixed

- **A stripped host's InfluxDB tokens are minted by `install.sh` itself**
  (#514, #517). On a host whose credentials an uninstall before 0.1.54
  deleted, while it kept the InfluxDB instance, `--with-observability`
  refused and printed root commands to run. It now mints the write and read
  tokens with the influx CLI config the uninstall keeps, records them in
  `observability.env` (0600 root), and logs `observability: minted new
  write and read tokens`. Without that config it refuses and names it.
- **The bundled `install.sh` is verified against `SHA256SUMS`** (#508,
  #510). Stage checked only the tarballs, so the `install.sh` a bundle
  carries for a later `--local` was used unverified. A mismatch is now
  fatal, and so is a `SHA256SUMS` that can't be fetched for a reason other
  than a 404. A release before 0.1.50, whose `SHA256SUMS` has no
  `install.sh` line, warns and keeps it.
- **Every FAULT before-hook call is issued when one fails** (#542, #601). A
  failed call with `fail_on_error` (the default) stopped that hook and every
  later matching hook, though FAULT commits whatever the hooks return. On a
  transition into FAULT, a failed call is now logged at error level and the
  rest are still issued. Other target modes keep the veto.
- **A FAULT request always ends in FAULT** (#528, #603). A transition that
  committed while FAULT's before-callbacks ran made the request fail with
  "Concurrent mode change detected", so the runtime could stay in MANUAL or
  AUTO with the FAULT hooks, event and journal entry skipped. FAULT now
  commits from whatever mode it finds.
- **The stop chain reads `unknown` unless the reading is `QUALITY_OK`**
  (#526, #604). Its status signal was judged by age alone, so a fresh
  `false` with unset or unrecognised quality read `clear`, the only state
  that lets `POST /v0/estop/clear` through. Now any other quality reads
  `unknown`, and the reason names it. A `reports_estop` device's `estop` is
  trusted the same way. A `power_loss` device still counts as answering
  with any fresh reading, whatever its quality.
- **`install.sh`'s output and leftovers** (#515, #613):
  - it no longer writes `config/providers/`, which nothing read;
  - apt runs with `DEBIAN_FRONTEND=noninteractive`, so
    `--with-observability` no longer prints debconf's `unable to initialize
    frontend`;
  - a service user kept from an earlier install is named with its groups,
    which `install.sh` neither grants nor revokes, with the command to drop
    one.
- **The Grafana password note after a failed reset** reads
  `(admin password: unknown, its reset failed; see the warnings above)`,
  without nested parentheses (#611).

### Changed

- The observability dev stack's Grafana image is 13.3.0 (#609).
- Docs: statements the source contradicted are corrected across the
  site-published docs and the README (#600); references to non-public
  material are removed (#598); the HTTP doc links the OpenAPI spec and
  example manifest by URL (#615); the e-stop latch's comment says it
  refuses CONFIG calls too (#608).

### CI

- **The install walk** (#516, #614): `tests/e2e/install-walk.sh` runs this
  checkout's `install.sh` as root on fresh x86_64 and arm64 runners against
  a simulator project, for a fresh install with a variant switch, restart,
  uninstall and reinstall; recovery after v0.1.53's uninstall; an upgrade
  from the previous release; and the workbench's `anolis-provision
  install`. It runs on pull requests that touch `install.sh` or the walk,
  and on release tags.
- The release lanes' runtime builds are uploaded as artifacts (#607); the
  flaky stop-chain expectation tests are fixed (#605, #606); routine
  dependency maintenance.

## [0.1.55] - 2026-10-26

Upgrade notes for operators:

- **`safety.stop_chain.devices` entries can declare what a device does when
  the stop is in force.** An entry is a bare handle, as before, or
  `{handle, expect}` with `expect` `power_loss` (the stop cuts power to the
  device's controller, so it goes silent) or `reports_estop` (it stays on the
  bus and reports its `estop` signal true). Existing configs load unchanged.
- **A handle listed twice in `safety.stop_chain.devices` now fails config
  load**, in either form, naming both positions. Before, it loaded, and with
  two mappings the last `expect` won silently.
- **`GET /v0/runtime/status`'s `stop_chain` gains two required fields,
  `expectations` and `mismatches`, and `/v0/events` a `stop_chain_mismatch`
  event.** An older workbench keeps working: it reads `stop_chain` loosely
  and does not validate runtime responses against the OpenAPI file. Only a
  client that does needs the new file.

The config schema accepts the new `devices` entry form. `install.sh` is
unchanged since 0.1.54.

### Added

- **Per-device stop expectations and the "Stop not reaching *device*"
  alarm** (#484, #503), increment 4 of
  [rfcs/stop-chain.md](docs/rfcs/stop-chain.md). Once the stop has been in
  force for the status signal's stale bound, max(1000 ms, 3 x
  `polling.interval_ms`), a `power_loss` device that still has a fresh
  reading, or a `reports_estop` device whose `estop` reads a fresh `false`,
  raises it:
  - a WARN, `Stop not reaching <device> (expect <expect>): <reason>`;
  - an entry in `stop_chain.mismatches` (`device`, `expect`, `reason`,
    `since_epoch_ms`);
  - a `stop_chain_mismatch` event with `raised: true`.

  It is resolved, with an event with `raised: false`, when the device
  behaves as expected or the stop leaves `in_force`. The hold is the same
  either way. A `reports_estop` device with no fresh `estop` reading does
  not raise it, and a device with no `expect` never does.
  `stop_chain.expectations` lists each declared `expect` by handle. At
  startup the runtime warns about a `reports_estop` device with no polled
  bool `estop` signal, or a `power_loss` device with no polled signal.

### Changed

- CI (#501): the TSan lane's vcpkg packages get their own cache key, the
  compatibility lane downloads the pinned anolis-provider-sim release and
  checks it against its `SHA256SUMS` instead of building it, and changes
  only to `tools/`, `tests/shell/`, `observability/` or
  `tests/observability/` skip the build lanes. The provider-sim pin must
  name a release tag (`docs/dependencies.md`).
- `docs/configuration-schema.md` names a handle listed twice among the
  `safety.stop_chain` config-load failures (#505).

## [0.1.54] - 2026-10-26

Upgrade notes for operators:

- **`--uninstall` now keeps the InfluxDB credentials while observability is
  provisioned.** `/etc/anolis/observability.env` and
  `/etc/anolis/observability-grafana.env` stay on disk with the InfluxDB
  instance they belong to. The uninstall reports them as kept and adds them
  to the `rm -f` purge line it prints. Without observability they are
  removed as before. A later `--with-observability` install reuses them.
- **A host uninstalled by an earlier `install.sh` is refused with a recovery
  step.** If InfluxDB is already set up but neither file is there,
  observability is not provisioned, and the install prints the
  `sudo -H influx` commands that mint the two tokens and where to write
  them.
- **The latest-state dashboard panels show only a runtime that reports
  health in the range.** Signal tables, quality counts and the quality pie,
  and the seeds of the history charts, keep a runtime's signals only if it
  wrote an `anolis_provider_health` row in the range. They are empty with
  `telemetry.health_interval_ms: 0` or before 0.1.37, and can be for a range
  shorter than the health interval (15 s by default).

No config schema, provider protocol or HTTP API change. `install.sh`
changed, so `SHA256SUMS` lists a new hash for it.

### Added

- **`runtime_name` on `mode_change` and `parameter_change` telemetry rows**
  (#478, #493), so the dashboards' annotations filter by runtime. These
  measurements are outside the locked telemetry contract. Rows written by
  older runtimes have no `runtime_name`, and the annotations show them under
  every runtime.
- **A query suite for the bundled Grafana dashboards** (#478, #493). It runs
  every panel, annotation and variable query through Grafana against
  InfluxDB loaded with fixture telemetry: `just test-observability` (needs
  Docker), and CI's `observability` job.

### Fixed

- **The bundled Grafana dashboards** (#478, #493). Each read the
  datasource's bucket and filters by runtime. Variable filters are anchored,
  so selecting signal `int` no longer also matches `uint`. Device Health
  counts the contract's qualities (OK, STALE, UNAVAILABLE, FAULT), its
  staleness gauge reads `staleness_ms`, and both quality-distribution panels
  run instead of failing. Latest-state panels look back 30 days for a
  signal's last change. History panels plot the last value per window, held
  between changes. System Overview counts providers, devices and signals seen
  in range by full identity. Signal History shows unsigned and string values.
  The mode and parameter annotations show their fields. IO Health counts a
  missing or excluded device per runtime.
- **A reinstall after `--uninstall` left Grafana and the runtime without an
  InfluxDB token** (#469, #495). The uninstall deleted the credentials of
  the instance it kept, so the reinstall found InfluxDB set up and could not
  mint new ones. It now reuses the kept tokens: the Grafana env file is
  restored, and a missing or blank `INFLUXDB_TOKEN` in `runtime.env` gets
  the write token. A token the operator set is left alone. A Grafana
  password the recovery path generates is written to `observability.env`,
  after that file is set to `0600 root:root`.

`tools/process-dashboard/` (#477, #496), a prototype dashboard generator, is
not in any release.

## [0.1.53] - 2026-10-25

Upgrade notes for operators:

- **The software stop's latch survives a restart.** A latch engaged by
  `POST /v0/estop` is now written to `<data_dir>/estop/` and restored at
  startup, so a redeploy or reboot comes back latched instead of accepting
  actuating calls. Clear it with `POST /v0/estop/clear` once the machine is
  safe. `GET /v0/runtime/status` says why a runtime started latched in
  `estop.restored_reason`. `data_dir` must be on persistent storage; installs
  already keep it under the install prefix.
- **AUTO is refused while the latch is engaged.** After a software stop,
  `FAULT -> MANUAL` still works, but `MANUAL -> AUTO` is refused with the
  reason until the latch is cleared.
- **A string argument outside a provider's `allowed_values` is refused.**
  `POST /v0/call`, safe-state hooks, mode-transition hooks and behaviour-tree
  calls get `INVALID_ARGUMENT`. Startup preflight reports a declared call
  that would be refused. Nothing changes until a provider sets the field;
  anolis-provider-bread 0.9.1 sets it for `set_mode`.

The config schema gains `safety.stop_chain`, which is optional. The OpenAPI
changes are additive except one: `POST /v0/estop/clear` can now answer `409`,
but only when `safety.stop_chain` is configured. anolis-workbench vendors this
OpenAPI file and needs a repin to pick them up.

### Added

- **`safety.stop_chain`: observing the emergency stop** (#283, #284, #483,
  #490), specified in
  [rfcs/stop-chain.md](docs/rfcs/stop-chain.md) (#480). It names a bool
  signal any provider publishes, `provider/device/signal`, such as a
  contactor's mirror contact, and the devices the stop removes power from.
  The runtime only observes it.
  - The status reads `in_force`, `clear` or `unknown`. A reading that is
    stale, missing or not a bool is `unknown`, never `clear`.
  - On `in_force` or `unknown` the latch is held without running the ladder,
    and an automation machine enters `FAULT`. No safe-state calls are sent.
  - The clear is refused, with `409` and the reason, until the stop reads
    `clear`. Releasing the stop never clears the latch.
  - A device in scope that goes unreachable while the stop is in force is
    reported as the stop, not as a device fault.
  - `safety.on_startup: safe_state` with the stop in force at boot skips the
    devices in scope, reported as `stop chain in force`, and still drives the
    rest.
  - `GET /v0/runtime/status` carries `stop_chain`, and a move is a
    `stop_chain_change` event on `/v0/events`.
  - Startup warns when the status device is in its own scope, is not
    registered, has actuating functions, or its signal has no poll hint and
    is never polled.
- **The software stop's latch is kept across restarts** (#482, #489), one
  file per machine under `data_dir`, keyed by the config file's directory, so
  a project's variants share it and separate projects do not. A present but
  unreadable or corrupt file starts the runtime latched.
- **`allowed_values` on string function arguments** (#467, #479). The
  capabilities response carries a provider's `ArgSpec.allowed_values`, the
  OpenAPI `ArgSpec` describes it, and a call outside it is refused with
  `INVALID_ARGUMENT` before it reaches the provider.

### Fixed

- **AUTO could be entered with the software stop still latched** (#481,
  #488). It is refused, with the reason, both before the transition's hooks
  run and again as AUTO commits, so a stop pressed mid-transition is caught.
- **The refuse-hookless gate could be passed by a provider restart during
  MANUAL -> AUTO** (#239, #486). The gate is checked again under the mode lock
  as AUTO commits, so a hookless actuating inventory committed while the
  transition's hooks run cannot land the runtime in AUTO.

## [0.1.52] - 2026-10-25

No runtime, config schema, provider protocol or HTTP API change. This
release changes `tools/install.sh` and the docs.

### Added

- **The install health check reports the startup safe state** (#471,
  #473). Every install restarts the runtime, and the restart runs
  `safety.on_startup` again, but `phase_health` printed only the
  version, the run registry and provider liveness. A deploy whose
  startup safe state failed on every call still read as healthy.
  `phase_health` now reads `startup_safe_state` from the runtime status
  it already fetches, and prints one line after the run-registry line:

  - `✓ health: startup safe state achieved (<software_safe_state>)`,
    for example `(hooks)`;
  - `⚠ health: startup safe state NOT achieved`, then one indented line
    per failed call (`<device> <function>: <error>`) and per skipped
    call (`<device> <function>: skipped, <reason>`);
  - `→ health: startup safe state not run (on_startup: leave)`, or
    `(no software safe state declared)`;
  - nothing, for a runtime before 0.1.45, which does not report it.

  Not achieved is a warning, not a failed install. The line is parsed
  with jq, or python3 when jq is absent, and left out when neither is
  installed.

### Changed

- `docs/safety.md` puts the advice on when to set `leave` back with
  the `on_startup` options, and says a run where every call was
  skipped for an absent device logs a WARN, not an ERROR (#464).

## [0.1.51] - 2026-10-23

No config schema or provider protocol change. `GET /v0/runtime/status`
gains an optional field, `startup_safe_state.skipped_actions` (#461).

### Fixed

- **The runtime starts with a provider that lists no devices** (#461,
  #462). A provider that answered and listed no devices failed
  discovery with `No devices could be registered from provider <id>`,
  and the runtime exited. Under systemd it restarted about every 8 s,
  for as long as the bus stayed unpowered. That provider is now up with
  no devices registered, and logs a WARN. A listing where no device
  describes is treated the same way. Discovery fails only when
  `ListDevices` itself fails, and a supervised restart that lists
  nothing replaces the old inventory with none.
- **The startup safe state skips a device that is absent, rather than
  failing it** (#461, #462). A call is skipped when its provider
  reports the device `UNREACHABLE` and the device is not registered.
  It is listed in the new `startup_safe_state.skipped_actions`
  (`device_handle`, `function`, `reason`) and logged at WARN, and
  preflight warns `absent at startup` for it. Any other call that
  cannot be resolved still fails, at ERROR. `safe_state_achieved` is
  `true` only when at least one call ran and every call that ran
  succeeded, so a boot with every device absent reports `false` with no
  failed actions, logged at WARN. A device that appears later is not
  driven.

### Changed

- `docs/http-api.md` describes bearer authentication, and says the
  device-loss latch engages on a device the provider reports
  unreachable, not on a provider that hangs, crashes or restarts (#457,
  #459).
- The device-loss integration check waits 1 s after the first
  re-assert before counting them, so a late second one fails it. With
  a provider-sim too old to inject a device loss, it now says that it
  needs v0.2.8, the pinned version. `.ci/compatibility-matrix.yml`,
  which nothing read, is removed; `.ci/dependency-pins.yml` is the one
  record of the pins (#433, #458).

## [0.1.50] - 2026-10-22

No config schema or provider protocol change. The HTTP API changes in
description text only (#453).

### Security

- **The release's `SHA256SUMS` covers `install.sh` and the manifest
  JSON files** (#446, #449). Until now it listed only the `.tar.gz`
  assets, so a downloaded `install.sh`, which runs as root, had nothing
  to be checked against. The release job writes `SHA256SUMS` with
  `tools/release-sha256sums.sh` and fails unless the published file has
  a line for `install.sh` and for every other asset it covers.
  `docs/deploy/install-sh.md` shows how to check `install.sh` before
  running it:
  `sha256sum -c --ignore-missing SHA256SUMS && sudo bash install.sh`.
  anolis-workbench's next release checks it before running it
  (anolishq/anolis-workbench#530).
- **`install.sh` refuses a release tarball with no `SHA256SUMS` entry**
  (#408, #445). A release with no `SHA256SUMS`, or no line for the
  tarball, used to warn and install it unverified. It now stops, as it
  already did on a mismatch. The observability phase skips in those
  cases and keeps the previous dashboards. Every release the current
  pins name publishes complete sums.
- **`install.sh` brings pip and certifi current in the telemetry-export
  venv** (#451). The venv is created once and kept on later installs,
  so it kept the certifi it was created with. certifi before 2026.10.19
  trusts emSign roots whose intermediate CA keys are compromised (the
  eMudhra incident), and pip before 26.2.2 always loads its own copy of
  that bundle. Each install now runs
  `pip install --upgrade 'pip>=26.2.2' 'certifi>=2026.10.19'` in the
  venv, and warns rather than failing when that can't run, offline for
  instance. An existing install picks the fix up on its next
  `install.sh` run.

### Fixed

- **A device that returns after a provider restart dropped it gets its
  safe-state re-assert** (#424, #447). A device latched by the
  device-loss latch, then left out of a provider's smaller inventory on
  restart, then registered again under the same id came back without a
  return edge, and kept running whatever it was last commanded. The
  state cache now keeps the device's loss record across that rebuild,
  so its first good read is a return and the re-assert runs. The latch
  entry is kept meanwhile: the device stays blocked to automation until
  MANUAL → AUTO, as any device latched after a loss is.
- **`/v0/providers/health` no longer waits out a stuck provider call**
  (#411, #455). One request is in flight per provider session, and
  health queued behind a stuck one for up to the provider's
  `timeout_ms` (5 s by default). It now waits at most 250 ms for the
  session. When another call still holds it, that provider's `reported`
  is `null`, and its state and device rows still come from availability
  and the state cache. The InfluxDB health rows take the same path. A
  provider that hangs while its session is idle still holds health for
  up to `timeout_ms` (#454).
- **The OpenAPI descriptions of a parameter's `source` and of
  `execution_status` say what the runtime does** (#387, #453). `source`
  reads `operator` from the first change on, even after a later POST
  sets the value back to its default. A tick exception reports
  `failed` (`execution_reason` `terminal_failure`), moves the runtime
  to FAULT and emits `automation_fault`.

### Changed

- CI, the extended checks and the soak run on ubuntu-26.04 (#444). The
  coverage job's `lcov` calls continue past lcov 2.4's `inconsistent`
  records (#448, #452). Release builds stay on ubuntu-24.04, so the
  binaries need the same glibc as before.
- certifi 2026.10.19 in `uv.lock` (#450). It serves the Python test and
  tooling environment; the runtime doesn't use it.

## [0.1.49] - 2026-10-19

No config schema, HTTP API or provider protocol change.

### Fixed

- **`install.sh` warns when the `runtime.yaml` it keeps points a
  provider at another project's config** (#439, #440). Reinstalling
  with a different project keeps the existing `runtime.yaml`, so its
  providers went on reading `--config` files from the old project's
  directory under `projects/`. That directory stays on disk, so they
  started without an error and on the old configs. For each such
  provider the install now prints a `⚠` line naming the provider, the
  file it reads, its project, and the path in the new project. The
  kept file is not changed. anolis-workbench's `anolis-provision`
  shows these lines in its install summary
  (anolishq/anolis-workbench#521).

## [0.1.48] - 2026-10-18

Upgrade notes for operators:

- **With `http.auth_enabled: true`, requests from the device itself now
  need the API token.** `http.auth_exempt_loopback` defaults to `false`.
  After upgrading, a local script or service that calls the API without
  the token gets `401`. Send `Authorization: Bearer <token>` (the token
  `install.sh` generated is in `/etc/anolis/runtime.env`), or set
  `http.auth_exempt_loopback: true` knowingly: it trusts every local
  process and every local service that forwards requests from the
  network (see `docs/security.md`). A config that already sets it to
  `true` behaves as before, and the runtime now logs a warning at
  startup for it. With auth off, nothing changes.
- **Upgrade anolis-workbench first, to anolis-workbench 0.18.0 or
  later.** On a device with auth on, a workbench that does not send
  the token gets `401` from this runtime: its Operate proxy on the
  device, and a workbench session that reaches the runtime over an ssh
  tunnel. anolis-workbench 0.18.0 or later sends the token, and works
  against this runtime and earlier ones.

### Security

- `http.auth_exempt_loopback` defaults to `false`. With it on, any
  request from the runtime's host skipped the token, including one a
  local proxy forwarded for a remote client, so a service on the same
  host that proxies to the runtime exposed the whole API to its own
  clients without the token. The exemption is now opt-in, and the
  runtime logs a WARN at startup when it is on with auth enabled.
  `install.sh`'s health checks send the token from `runtime.env` (or
  `http.auth_token`), passed to curl on stdin rather than in its
  arguments. `docs/security.md` states what the exemption trusts.

### Fixed

- `install.sh` reads `runtime.env` the way systemd does when it looks for
  the token: the last `ANOLIS_API_TOKEN=` line wins, and surrounding
  double quotes and a trailing CR are dropped.
- `install.sh --uninstall` also removes `/etc/anolis/workbench-runtime-token`,
  the copy of the API token anolis-workbench 0.18.0's service keeps, so
  `/etc/anolis` no longer outlives the uninstall because of it.

### Changed

- The integration suite and the compatibility lane pin anolis-provider-sim
  v0.2.8, up from v0.1.6. v0.2.8 adds the `inject_device_unreachable` chaos
  function, which a Runtime-level test of the device-loss latch needs (#429).

## [0.1.47] - 2026-10-17

Upgrade notes for operators:

- **A call to a device that was latched after a loss no longer hangs
  the runtime.** On 0.1.45 and 0.1.46, when a call's post-call read was
  a latched device's first good read since a transport loss, the
  safe-state re-assert ran on the calling thread and blocked on the
  provider lock that thread held. That call never returned, and every
  later call to the provider blocked behind it, e-stop ladder calls
  included (#427, #428). Manual `POST /v0/call`, the e-stop ladder,
  mode-transition hooks and non-actuating tree calls could all trigger
  it. The latch is always on, so this applies to every machine.
- **A transport loss that reaches the latch late now latches the
  device and re-asserts its safe state** (#403, #426). Before, a loss
  edge overtaken by the device's return could latch a device the cache
  said had answered, with no re-assert to follow. Actuating tree calls
  to that device stay refused until MANUAL -> AUTO, as for any latched
  device.

No config schema or provider protocol change. `GET /v0/events` gains
`device_removed`; the OpenAPI change is to a description string only.

### Added

- **`device_removed` events** (#402, #421). When a supervised restart
  republishes a provider's inventory without a device, the state cache
  emits `{provider_id, device_id, timestamp_ms}` for it. The
  `provider_id` and `device_id` filters on `GET /v0/events` apply.

### Fixed

- The safe-state re-assert after a device returns runs on its own
  worker thread and never while a provider lock is held (#427, #428).
  See the upgrade notes.
- Reachability edges carry a sequence number, and the device-loss latch
  applies them in the order the state cache decided them (#403, #426).
  A stale return is dropped; a stale transport loss still latches.
- A mode change made on the automation tick thread is journalled after
  the fault that caused it, and the tick thread no longer writes the
  run journal itself (#282, #422).
- `install.sh --uninstall` removes a run journal that holds only empty
  directories with the prefix, and keeps it if the emptiness check
  fails. The printed full purge names `influxdata-archive-keyring` and
  `/var/log/grafana` (#328, #423).

### Removed

- `provider_health_change` from the `GET /v0/events` documentation and
  the event types (#400, #419). Nothing ever emitted it, so the stream
  is unchanged. Provider health is read from `GET /v0/providers/health`.

## [0.1.46] - 2026-10-17

Upgrade notes for operators:

- **An e-stop with no software safe state now runs the `-> FAULT`
  hooks.** On a machine with no `safety.safe_state`, `POST /v0/estop`
  used to leave every output as it was, because the latch refused the
  FAULT-entry hooks. Those hooks now run on the e-stop's own entry into
  FAULT, so outputs they drive will move when the stop is pressed (#251,
  #401). With any safe-state rung declared, nothing changes.
- **`install.sh` checks release tarballs against the release's
  `SHA256SUMS`** (#408). A hash mismatch stops the install. A failure to
  fetch `SHA256SUMS` other than a 404 (a dropped connection, DNS, a
  timeout, a 5xx) also stops it, where it used to continue. A release
  with no `SHA256SUMS`, or with no line for the tarball, still installs
  with a warning.

No OpenAPI, config schema or provider protocol change.

### Added

- **`install.sh --keep-hostname`** (#327, #396) skips the host rename to
  `anolis-<serial>` and leaves `/etc/hosts` alone. The default is
  unchanged.
- **`device_availability` events** (#300, #399). `GET /v0/events`
  documented the event but nothing emitted it. The state cache now emits
  `available: false` when a read fails or a provider goes unavailable,
  and `available: true` on the first successful read after a loss.

### Changed

- **`POST /v0/estop` with rung `none` runs the FAULT-entry hooks**
  (#251, #401). See the upgrade notes. `safe_state_achieved` stays
  `false` and `actions` stays `[]`, since the ladder itself ran nothing.
  In IDLE, `before_transition` hooks are still refused by the IDLE gate
  and `after_transition` hooks run.
- **`install.sh` verifies downloaded tarballs** (#408): the runtime and
  provider tarballs (#415) and the observability tarball (#416) against
  the release's `SHA256SUMS`, failing closed on any fetch failure but a
  404 (#417). A failed observability check leaves the installed
  dashboards as they were and the install goes on.
- `install.sh --arch` accepts `aarch64` as `arm64` and rejects anything
  but `arm64` and `x86_64` before downloading (#407, #413).

### Fixed

- `GET /v0/providers/health` reads a provider's availability and the
  clock after `get_health()` returns, so a provider lost while the call
  waited is reported `UNAVAILABLE`, not `AVAILABLE` with its devices
  `OK` (part of #411, #414). The endpoint can still wait behind a stuck
  provider call.
- A tick exception halts the behaviour tree, so FAULT -> MANUAL -> AUTO
  no longer rethrows at the child that threw, and a new run starts with
  a clean stall count and last error (part of #387, #405).
- `install.sh --local` on a bundle with no `manifest.json` names the
  path and exits 1, instead of exiting 2 with no message (#385, #397).
- The health phase skips providers with an empty id, and tells an
  endpoint that did not answer from one that answered with an unreadable
  body (#388, #398).
- HTTP unit tests bind port 0, so `ctest -j` no longer collides on ports
  (#393, #404).

### Docs and CI

- What a provider release must provide for `install.sh` (part of #242,
  #406); the pinned clang-tidy 18.1.8 in CONTRIBUTING (#410, #412).
- The docs check gates `ok` (#390, #394); every enabled clang-tidy
  check is an error (#372, #409).

## [0.1.45] - 2026-10-16

Upgrade notes for operators:

- **Grafana and InfluxDB now bind to loopback.** After an upgrade with
  `--with-observability`, Grafana (:3000) is no longer reachable from the
  LAN. Pass `--with-grafana-network` on every observability run to keep LAN
  access, or reach it through the ssh tunnel the install summary prints.
  InfluxDB (:8086) always binds `127.0.0.1`.
- **The runtime drives its safe state at boot.** `safety.on_startup`
  defaults to `safe_state`: on every runtime start, the declared
  `safety.safe_state` runs once before automation and the HTTP server
  start, so an output left on (a heater in open loop) is stopped. Set
  `safety.on_startup: leave` where a restart must not interrupt a running
  process.
- `install.sh` now refuses to install an older runtime over a newer one;
  pass `--allow-downgrade` to do it on purpose.
- Grafana is restarted on every `--with-observability` run (#340), so its
  settings take effect without a manual restart.

The OpenAPI contract changes are additive (new optional properties).
anolis-workbench vendors this OpenAPI file and needs a repin to pick them
up.

### Added

- **Breaking: `safety.on_startup` (`safe_state` | `leave`, default
  `safe_state`)** (#362, #392). The runtime started in IDLE, which refuses
  new control calls but does not stop an output that is already on.
  `safe_state` runs the `POST /v0/estop` ladder once, after provider
  discovery and the first state poll and before automation and the HTTP
  server start, without engaging the latch or driving FAULT. The rung, call
  count and `safe_state_achieved` are logged, at ERROR (with one line per
  failed call) when the safe state is not achieved; the runtime still
  starts. `leave` changes nothing and logs a WARN. `GET /v0/runtime/status`
  gains an additive `startup_safe_state` object (`on_startup`, `ran`,
  `software_safe_state`, `safe_state_achieved`, `failed_actions`). Any
  other value fails config load. A supervised provider restart runs
  nothing, as before; `docs/safety.md` now says so.
- **`POST /v0/estop` reports `safe_state_achieved`** (#256, #368): `true`
  only when a rung ran, issued at least one call, and every call
  succeeded. The e-stop summary log line is at WARN when it is `false`, and
  the per-device re-assert log lines carry it too. It covers only the calls
  the rung issued, and a successful call means the provider accepted the
  command.
- **`health.excluded_signals`** (#325, #377) leaves listed signals of a
  device (`device_handle: provider_id/device_id`, `signals: [...]`) out of
  that device's health rollup, so an unused output or an empty input
  channel no longer marks it STALE or FAULT. Excluded signals are still
  polled, served and sent to telemetry. Malformed entries fail the load;
  a handle or signal id that matches nothing is logged as a WARN after
  discovery.
- **Signal `unit` and `description` in capabilities** (#352, #365).
  `GET /v0/devices/{provider_id}/{device_id}/capabilities` now carries the
  unit and description a provider declares on each signal, omitting either
  when empty. The OpenAPI `SignalSpec` gains both as optional properties.
  InfluxDB tags are unchanged.
- **`install.sh` reports provider liveness** (#344, #355). After the
  runtime answers, the health phase polls `GET /v0/providers/health` until
  every provider is RUNNING or RECOVERING, or the health timeout elapses,
  and logs `providers: N of M running` with one warning per provider that
  is not. A shortfall is a warning, not an install failure. The response is
  parsed as JSON with `jq`, or `python3` when `jq` is absent; with neither,
  the check warns that providers were not checked (#363, #383).
- **`install.sh --with-grafana-network`** (#351, #359) opens Grafana, and
  only Grafana, to the network. See Changed.
- **`install.sh --allow-downgrade`** (#366, #382). See Changed.
- `GET /v0/parameters` carries a `source` field, `default` until a POST
  changes the value and `operator` after, and startup logs each parameter
  at its config default (#273, #374). Operator changes are still not
  persisted across a restart.
- Startup warnings, all report-only:
  - a device whose signal `poll_hint_hz` is more than 2x away from
    `polling.interval_ms` (#269, #375); the hint stays advisory;
  - each ACTUATE function no dispatchable `AUTO -> FAULT` hook call drives
    (#246, #370); the refuse-hookless gate's verdict is unchanged;
  - each device with ACTUATE functions whose provider reports
    `watchdog_armed=false` (#297, #371). An absent key is silent, so no
    warning is not evidence of an armed watchdog.

### Changed

- **Breaking: `install.sh --with-observability` binds Grafana and InfluxDB
  to `127.0.0.1`** (#351, #359). Both used to listen on every interface,
  and Grafana serves dashboards to anonymous viewers. InfluxDB always binds
  `127.0.0.1:8086` through a new systemd drop-in and is restarted on every
  observability run. Grafana binds `127.0.0.1` unless
  `--with-grafana-network` is given; the drop-in is rewritten on each run,
  so a re-run without the flag puts it back on loopback. The summary prints
  the ssh tunnel by default, or the network address with the flag.
  `docs/security.md` gains an Observability section. The separate-host
  compose stack is unchanged.
- **Breaking: `install.sh` refuses to downgrade the runtime** (#366,
  #382). When the bundle's runtime is older than the installed
  `bin/anolis-runtime --version` (compared as X.Y.Z, so `0.1.44-rc1` equals
  `0.1.44`), the install stops with nothing changed and points to
  `--rollback` and `--allow-downgrade`. If either version cannot be read,
  it warns and carries on. `--dry-run --local` reports the comparison. Only
  this release's `install.sh` and later carry the check; an older one
  still installs over a newer runtime.
- **Breaking: the zero rung never sends a guessed boolean** (#255, #367).
  With `zero_is_safe: true`, an ACTUATE function with a required boolean
  argument was called with `false`, which can release a brake. It is now
  skipped and reported as not driven. Numeric arguments are zeroed as
  before. The e-stop now logs one WARN per action it did not drive.
- `estop.uncovered_actuating_functions` in `GET /v0/runtime/status` counts
  what the active rung can actually drive (#253, #369): a function is
  covered only by a call of that rung that targets it and passes the
  dispatch dry run. A machine whose hooks drive every output no longer
  reports a gap, and an undispatchable call no longer counts as coverage.
  What the e-stop runs is unchanged.
- Automation `error_count`, in the health view and engine diagnostics, is
  per run: it is cleared on a definition load and on entering AUTO (#378,
  #386).
- `just test` and `just test-py` take an optional anolis-provider-sim path
  and fail before pytest starts, with download and build instructions,
  when none resolves (#346, #356).
- Docs: the build is C++20 with GCC 13+, Clang 17+ or Visual Studio 2026
  (CMake 4.2+ on Windows) (#338, #341); the vcpkg baseline is the lock
  (#361); core, docs and contracts describe providers in protocol and SDK
  terms (#348, #358); `AGENTS.md` states the logging rule (#347, #357).

- The separate-host observability compose stack pins `grafana/grafana`
  13.2.4 (#308).

### Fixed

- **An open provider circuit is probed every 60 s** (#326, #376). Once the
  restart budget was spent, nothing closed the circuit and the provider
  stayed down until the runtime restarted. A successful probe closes it; a
  provider whose restart policy is disabled is never probed. A restart now
  stops the old process before starting the new one, so a wedged provider
  no longer runs beside its replacement, and `restart_policy.timeout_ms`
  is counted from when the old process has stopped, so it bounds the new
  process coming up (#379, #391).
- `GET /v0/automation/status` reports `execution_status` `idle` outside
  AUTO instead of `running` (#270, #373), and `failed` no longer outlives
  its run: it is cleared by loading a definition or entering AUTO again
  (#378, #386).
- A clean stop no longer logs `[ERROR] [StateCache] ReadSignals failed`
  for each provider systemd signalled with the runtime (#350, #381). Once
  shutdown is requested, a failed read logs at DEBUG and reports no device
  loss.
- **`install.sh --rollback` restores `manifest.json`** (#345, #354) from
  `.prev/meta/`, so it no longer describes the newer install after a
  rollback. A backup records the manifest only when its version matches
  the binary being saved.
- `install.sh --with-observability` restarts `grafana-server` on every
  run (#340, #343), so a changed drop-in, env file or datasource takes
  effect without a manual restart.
- Grafana's InfluxDB datasource debug lines no longer flood the journal
  while a dashboard is open (#349, #360). The Grafana drop-in sets
  `LogFilterPatterns=~.@level.:.debug.`; on systemd older than 253, which
  ignores the key, `install.sh` warns instead.
- `install.sh --uninstall` refuses an empty, relative, top-level, `$HOME`
  or symlinked `--prefix` before anything is stopped (#339, #342).

### Removed

- `core/automation/bt_nodes_sanity.cpp` and its executable target, which
  no test or CI job ran; its port checks moved into
  `BTNodesTest.NodesRegisterAndDeclareTheirPorts` (#347, #357).

## [0.1.44] - 2026-10-13

### Added

- **`install.sh --rollback` names the version it restores** (#315). The
  backup step records the replaced runtime's `--version` and a copy of
  `manifest.json` under `<prefix>/.prev/meta/`. `--rollback` and
  `--rollback --dry-run` print `rollback target: <version>` and the path of
  that manifest before restoring. A backup taken by an older `install.sh` has
  no record, and the target is reported as unknown. Rollback still restores
  binaries only.

### Fixed

- **`install.sh` refuses an unsafe `--prefix` on install and rollback**
  (#335). An empty, relative or symlinked prefix, `/` or a top-level
  directory, or a path that is or holds `$HOME`, is refused before anything
  runs, and so is such a prefix recorded in a staged bundle. Before, an empty
  prefix or `/` would have had the install chown every file in `/bin` to the
  service user. `--uninstall` keeps its stricter guard.
- **A behaviour tree that fails to take the service context now fails its
  load** (#281). A tree that remapped a port onto the runtime's
  service-context key built, then made `load()` throw after it had replaced
  the active definition. The context is now written to the candidate before
  it is published, so the load fails and the previous definition stays
  active.
- **`--with-observability` sets Grafana's log level to `warn`** (#248).
  Grafana logged every request at `info`, so an open dashboard's auto-refresh
  flooded the journal and evicted runtime logs. On a host where Grafana is
  already running, re-running `install.sh --with-observability` writes the
  setting but does not restart Grafana; run
  `systemctl restart grafana-server` once.

### Changed

- `docs/http-api.md` defines `mode` in `GET /v0/runtime/status` when
  automation is disabled: always `MANUAL`, with `GET /v0/mode` returning 503
  as the way to tell (#250).
- `AGENTS.md` describes CI's clang-tidy gate as diff-based (#317).

## [0.1.43] - 2026-10-09

The runtime and `install.sh` stop knowing about one transport and one platform
(#318, #319). Ships together with anolis-provider-bread 0.5.0 and
anolis-provider-ezo 0.4.0, which publish claims and answer `--check-host`.

### Changed

- **Ownership is checked over opaque claims.** A device's `anolis.claim` tag
  lists the resources it needs exclusively, space-separated; the runtime
  requires every key to have one owner, at startup and on provider restart, as
  before. It compares exact strings and parses nothing (providers spell an I2C
  key with the provider SDK's `i2c::claim_key`). The `hw.bus_path` /
  `hw.i2c_address` tags are no longer read: there is no fallback. A provider
  that still publishes only those is logged once at startup as unchecked; with
  an older bread or ezo, the ownership check covers nothing until they are
  upgraded. The startup line is now `Ownership validation passed`.
- **`install.sh` no longer sets up hardware.** Removed: the I2C phase (the
  Pi `dtparam=i2c_arm=on` edit and its reboot notice), the `i2c-tools`
  install, adding `anolis` to `i2c,gpio,dialout`, and the unit's
  `SupplementaryGroups=`. The unit's user keeps its own groups, so access the
  host already granted to `anolis` is unchanged. Enabling buses and granting
  device access belong to the project's host prep for its platform, run before
  `install.sh`.

### Added

- **Host preflight in `install.sh`.** Before starting anything it runs, as
  `anolis` from the prefix, every binary's `--version` (a binary the host's
  glibc/libstdc++ cannot load fails with the loader's message) and each
  provider's `--check-host <its config>`, printing each unmet requirement with
  the provider's fix. Unmet requirements stop the install unless
  `--allow-unmet-host`; a provider that gives no answer is reported and
  skipped. See `docs/deploy/install-sh.md`, Host requirements.
- **Provider host-check readiness keys are logged.** When a provider's
  WaitReady reports `host_check=unmet`, the runtime logs its `host_unmet` text
  (executable profile v1 §3).

## [0.1.42] - 2026-10-05

### Fixed

- **Releasing an emergency stop no longer lets automation restart a device by
  itself** (#285, #299). Reproduced on hardware on 2026-08-20: with the machine
  in AUTO, a Category 0 stop and its release restarted the impeller about 1.4 s
  later with no human action. The runtime survives the power cut, the boards
  reboot to motors-off, and the behaviour tree's keepalive re-issued its
  command on the next tick.

  A device whose read fails with `UNAVAILABLE` or `DEADLINE_EXCEEDED` is now
  latched: behaviour-tree calls that actuate it are refused with
  `FAILED_PRECONDITION` until the next `MANUAL -> AUTO`. Mode-transition hooks
  and safe-state calls are not blocked, so the latch cannot veto the transition
  that clears it. `INTERNAL` (a reply that arrived but did not decode) does not
  latch, and neither does a provider restart: provider loss is not device loss.
  When a latched device answers again, its declared `safety.safe_state` calls
  are re-issued in any mode, since a device that came back without rebooting is
  still running its last command. Latched handles are listed as
  `device_loss_latched` on `GET /v0/runtime/status`.

  Not covered: whether sustained device loss should stop the whole machine
  (#301), and the `device_availability` SSE event, which is still never emitted
  (#300).

- **The run registry comes up on installed machines** (#302, #303). The
  runtime unit set `User=anolis` but no `WorkingDirectory`, so the default
  relative data directory resolved to `/anolis-data`, creating it failed, and
  every `/v0/runs` endpoint answered 503 for the life of the process while
  `/v0/runtime/status` stayed green and the install reported success. The unit
  now sets `WorkingDirectory=<prefix>` and the install creates
  `<prefix>/anolis-data`. The install's health phase probes `GET /v0/runs` and
  warns when it does not answer 200. The unit is re-rendered on every install,
  so existing machines pick this up at their next upgrade.

- **`install.sh --uninstall` keeps the run journal** (#304, #305). With the
  run registry working (#303), recorded runs live in `<prefix>/anolis-data`,
  and `--uninstall` removed them with the rest of the prefix. A non-empty
  journal is now kept, the way observability data already is, and the
  uninstall prints the `rm -rf` that would purge it. Before anything is
  stopped, the prefix must be an absolute path to an anolis install
  (`bin/anolis-runtime`), not a symlink, not `/` or a top-level directory,
  not `$HOME` or a directory holding it, and with nothing mounted at or below
  it; a refusal changes nothing. The prefix is then removed as one canonical
  path with `rm -rf --one-file-system`.

## [0.1.41] - 2026-09-10

### Added

- **Startup preflight for declared hook and safe-state calls** (#252). Once
  providers have reported their capabilities, every call declared in
  `safety.safe_state` and `automation.mode_transition_hooks` is dry-run against
  the live registry, and the ones that cannot resolve or type-check are logged.
  These calls otherwise only execute during a mode transition or an e-stop, so a
  broken one stayed invisible until the moment it was needed. `--check-config`
  cannot cover this: it exits before any provider starts, so no `ArgSpec` exists.
  The log names which ladder rung `POST /v0/estop` would actually run, warns when
  a machine declares no software safe state at all, and re-runs after a provider
  restart republishes its inventory. It reports; it never refuses to start.
  Passing means *dispatchable*, not *will run* — runtime gating (IDLE/AUTO mode,
  the actuation latch) lives in `execute_call` and is deliberately not simulated.

- **The startup preflight now names the specific hazard behind #251.** A machine
  can declare its safe state twice over, for two different triggers:
  `safety.safe_state` is what `POST /v0/estop` runs, while a `-> FAULT` entry in
  `automation.mode_transition_hooks` is what an autonomous fault runs. The
  refuse-hookless gate only ever asks for the second, so following its refusal
  message produces a machine whose e-stop reads nothing.

  Pressing the e-stop there is worse than not pressing it: the latch engages
  before FAULT is entered, so it also **suppresses** the `-> FAULT` hooks that
  reaching FAULT by any other route would have run. The preflight previously said
  only "no software safe-state is declared"; on this shape it now says that the
  hooks exist, that the e-stop will not run them, and that it will prevent them
  from running. `has_fault_safe_state_hook` is shared with the gate rather than
  reimplemented, so the two cannot disagree about what a fault safe-state hook is.

  Diagnostic only — no behaviour change. Two attempts to fix this in the runtime
  were closed after review (#259, #260): the runtime cannot know whether a
  machine's FAULT hooks constitute a safe state for that machine in its current
  state, and on DCMT hardware sending them can clear a watchdog trip and release
  a brake (#261).

- **Device identity is no longer discarded on arrival** (anolishq/anolis-provider-bread#126).
  The runtime read exactly two descriptor tags — `hw.bus_path` and
  `hw.i2c_address`, for I2C ownership validation — and dropped the rest of
  `Device.tags` along with `Device.type_version`. A provider that published its
  device's firmware revision therefore had it thrown away at the registry
  boundary, and a bench result could not be attributed to a firmware build at
  all: on the reference machine the DCMT/RLHT revision existed only in a
  provider log line, lost on journal rotation.

  `GET /v0/providers/health` now carries `type_version` and the full
  `descriptor_tags` map per device, and `anolis_device_health` carries
  `type_version` as a field. Both are passed through verbatim — the runtime
  interprets no key, so this holds no provider-specific knowledge and works for
  any provider that declares identity. Registry-derived, so it is present even
  when the provider is unavailable and its live health cannot be fetched, which
  is when knowing what is installed matters most. Bounded on ingest at 32 tags
  and 128 **bytes** per string — truncated on a UTF-8 character boundary, since
  cutting mid-codepoint emits invalid UTF-8 and would fail the whole response —
  because the only limit upstream is the 1 MiB provider frame.

  Note what `type_version` is: the device **type schema** version the protocol
  defines, which identifies the type contract and is not required to track the
  firmware build. It is not a firmware revision, and should not be read as one.

- **Allowlisted device identity strings reach the timeseries** (anolishq/anolis-provider-bread#126).
  The health line-protocol writer had integer and boolean allowlists and **no
  string category at all**, so a provider reporting its firmware through health
  metrics had it reach the HTTP surface and never the timeseries.
  `startup_firmware`, `startup_product_code` and `firmware_version` are now
  written as fields (truncated to 128 bytes, omitted when empty). Note these
  keys are not in the SDK's reserved vocabulary yet — the first two are what
  ezo already emits, the third is what bread#126 proposes for itself.

  Fields rather than tags throughout: as tags they would fork the series on
  every firmware change, orphaning the history they exist to connect. The
  descriptor tag map is still not written to line protocol, whose keys must
  stay bounded.

  **What this does and does not buy today.** ezo's firmware now lands in the
  timeseries with no provider change. bread's does not: it publishes
  `module_version` and `crumbs_version` as descriptor *tags*, so they reach
  `GET /v0/providers/health` but not InfluxDB, and its `type_version` is the
  module major alone — a constant `"1"`. Making a bread device attributable in
  the timeseries needs a change in bread. And a device whose reported version
  never moves when its behaviour does (feastorg/Slice_DCMT#13) stays
  unattributable regardless.

### Changed

- **`POST /v0/estop` is documented as what it is: a software stop, not an
  emergency stop.** Most confusion about this system's safety behaviour came
  from using one word for three unrelated mechanisms — the physical button and
  contactor, the `safety.safe_state` ladder, and the firmware command watchdog —
  and then comparing them as alternatives.

  `docs/safety.md` now opens with the stop categories from IEC 60204-1:2005
  §9.2.2, and states plainly that a bus command to a powered device is at best a
  Category 2 stop: it removes no power, has no determined performance level, is
  not necessarily a *controlled* stop in the standard's sense, and does not
  execute at all if the runtime, a provider, or the bus has failed. ISO
  13850:2015 §4.1.3 permits only Category 0 or 1 as an emergency stop, so no
  amount of runtime work makes this endpoint one. The endpoint's OpenAPI
  description says the same. The path keeps its name for wire compatibility.

  `Emergency Response` previously listed the software stop **first** and the
  hardware e-stop **third**, which teaches an operator to reach for a control
  that cannot remove power while a person is at risk. Hardware is now first for
  any physical hazard, with an explicit rule for when the operator cannot tell
  which case applies.

  Also records two consequences that keep surprising people: under a Category 0
  stop every device disappears at once and that is the *success* signal rather
  than a fault, and under Category 0 a motor coasts by construction because an
  unpowered H-bridge cannot brake.

  Documentation and one endpoint description only — no behaviour change.

- **The refuse-hookless gate no longer steers operators into a machine with no
  e-stop** (#258). A machine declares its safe state twice over, for two
  different triggers: `safety.safe_state` is what `POST /v0/estop` runs, and a
  `-> FAULT` entry in `automation.mode_transition_hooks` is what an autonomous
  fault runs. The gate only ever asked for the second, so an operator who
  followed its refusal message to the letter got AUTO permitted *and* a machine
  whose e-stop drove nothing — and whose latch then suppressed the very hooks
  they had just added (#251). That is not hypothetical: it is the state
  `bioreactor-v1` shipped in until anolishq/anolis-projects#58, and why its
  E-stop was latch-only on the reference machine for weeks.

  When the e-stop ladder would drive nothing, the refusal now says that the hook
  it is asking for is not what the e-stop runs, and names `safety.safe_state`.
  When a working ladder exists the message is unchanged — an operator who
  already did this does not need telling.

  "Would drive nothing" is `control::planned_safe_state_kind`, extracted from
  `SafeStateController` so the gate and the controller cannot disagree. Asking
  the config directly would have been wrong: the setpoints rung counts only when
  it covers *every* actuating output, so setpoints that cover nothing declare a
  safe state that plans `None` — and the gate would have stayed quiet for
  exactly the machine it exists to warn about.

  `docs/getting-started.md`, `docs/automation.md` and `docs/safety.md` also
  described the gate without mentioning `safety.safe_state`. An operator who
  follows those adds the hook proactively and never sees the refusal at all, so
  the runtime message alone would not have reached them.

  **No behaviour change.** `safety.safe_state` still does not satisfy the gate,
  and correctly so: it fires only on operator request, never on an autonomous
  transition, so it is not a fault-safe path. Requiring it would refuse configs
  that are legal today, which on a running culture is its own incident. This is
  the companion to #262, which named the same hazard at startup.

### Fixed

- **A behaviour-tree tick exception no longer leaves the runtime actuating**
  (anolishq/anolis#279). A tick that threw was caught, logged, counted, and
  emitted as an `AutomationFaultEvent` — and then the loop ticked again. The
  runtime stayed in AUTO and every actuator held whatever the tree last
  commanded, indefinitely.

  Nothing else caught it. The DCMT firmware command watchdog is a *bus*-liveness
  watchdog, not a control-liveness one: it is fed by every reply builder,
  including the routine state poll, and the poller runs on a separate thread that
  a tick exception does not touch. So the watchdog stayed fed while the
  controller was dead, the `*->FAULT` hooks never ran because nothing drove
  FAULT, and `safety.safe_state` has exactly one trigger in the whole runtime
  (`POST /v0/estop`).

  The engine now drives FAULT from the exception handler, which stops further
  ticking via the loop's own AUTO gate and fires the declared `*->FAULT` hooks.
  This path is more reachable than it looks: BT nodes guard their inputs but not
  their outputs, and a precondition script referencing an undefined blackboard
  entry throws on the first tick of a tree that loaded cleanly — so an edited
  tree can fault the engine on reload.

  `GET /v0/automation/status` now reports `execution_reason: terminal_failure`
  rather than `mode_gate` for this case, so the cause is not hidden behind its
  own effect.

- **A `uint64` provider parameter could not be driven from any config-declared
  hook** (#252). Call arguments in `safety.safe_state` and
  `automation.mode_transition_hooks` are parsed into `ParameterValue`, which has
  no unsigned alternative — every YAML integer became `int64` and `CallRouter`
  rejected it as a type mismatch. On the reference bioreactor this left the
  heater (`set_open_duty_pct`, uint64 args) with **no expressible software safe
  state**: the e-stop ladder ran and that call failed. `CallRouter` now
  reconciles argument types against the target's declared `ArgSpec` before
  validating — `int64 <-> uint64`, and integer to `double` (so `setpoint_c: 0`
  works alongside `duty_pct: 0` on the same device). Widening only, and never
  silent: a negative into a `uint64`, a value above `INT64_MAX` into an `int64`,
  or an integer past 2^53 into a `double` is **refused, not wrapped or rounded**.
  Declared min/max bounds still apply to the converted value, and `double` is
  never narrowed to an integer. Applies to every caller, so `POST /v0/call` also
  now accepts an in-range `int64` for an unsigned parameter where it previously
  returned 400.

- **A provider-supplied string could forge an InfluxDB row.** `escape_field_string`
  escaped only `"` and `\`, but line protocol is newline-delimited and a field
  string has no encoding for a literal newline. A raw `\n` in a provider value
  therefore did not corrupt one row — it ended it and started another, so a
  value crafted to close the row and open a well-formed second one injected a
  whole measurement with attacker-chosen `runtime_name` / `provider_id` /
  `device_id` tags. The likely outcome was worse than the forgery: the
  surrounding malformed lines get the entire batch rejected, silently and
  repeatedly, losing all telemetry.

  Newline, carriage return and tab are now rewritten to their two-character
  escapes and any other C0/DEL byte is dropped. This affected every
  provider-controlled string field, `anolis_signal`'s `value_string` included,
  so it predates the health-identity fields that prompted the audit.

- **`install.sh` never enabled I2C on a Pi with a display** (#249). `phase_i2c`
  decided the bus was already up by globbing `/dev/i2c-*`, which matches the
  HDMI DDC adapters (`i2c-20`, `i2c-21` — `fef04500.i2c`) that the VC4 driver
  publishes regardless of `dtparam=i2c_arm=on`. The guard was therefore
  effectively always true and the enablement below it unreachable on exactly the
  hardware it was written for: the install reported `i2c: already enabled`, never
  appended the dtparam, never set `REBOOT_NEEDED`, and then failed 30 s later
  with `health: runtime not responding` while the real cause —
  `failed to open I2C bus '/dev/i2c-1': No such file or directory` — appeared
  only in the journal.

  Detection now looks for the GPIO-header bus specifically: `/dev/i2c-1`, or an
  adapter whose name identifies the ARM/BSC controller if the number differs.
  The "configured but not live" warning now says a reboot is required *before
  providers can open /dev/i2c-1*, rather than referring to a glob.

  The bug survived because nothing could exercise it without real hardware, so
  the two filesystem roots are overridable and four bats cases pin the
  behaviour — including a DDC-only adapter set, which is what a desktop Pi with
  no dtparam actually looks like.

- **The uninstall's data-purge instruction named a directory that does not
  exist** (#247). It told the operator their recorded telemetry lived in
  `/var/lib/influxdb2`; the Debian `influxdb2` package stores under
  `/var/lib/influxdb`. Following the printed "Full purge (DESTROYS recorded
  data)" block verbatim therefore left **every byte on disk** while reporting
  success — a data-handling instruction failing in the direction that
  under-deletes, so the mistake stays invisible until someone goes looking for
  data they believed was gone, or hands on a device assuming it was wiped.

  The guidance is now derived from what is actually present on the host rather
  than hardcoded, so it cannot drift from the package layout again. The purge
  block also now covers `influxdata.list.ucf-dist` (left by dpkg when the vendor
  list was modified, and enough to resurrect the repo on a later reinstall) and
  the non-empty `/etc/influxdb` and `/etc/grafana` that dpkg declines to remove.

- **The staged bundle's `.sha256` sidecar could not be checked with
  `sha256sum -c`** (#268). `--stage` piped the digest through `awk '{print $1}'`,
  so the sidecar held a bare 64-character hash with no filename. The air-gap
  operator's obvious command — the single most important thing they do after
  carrying a tarball across a trust boundary on removable media — failed with
  `no properly formatted checksum lines found`, which reads like a corrupt
  download rather than a misformatted checksum file. The digest itself was
  always correct.

  The sidecar is now standard `sha256sum` output, generated from within the
  staging directory so the recorded filename is bare; an absolute path would
  name a file that does not exist on the target machine after the handoff. This
  also aligns `--stage` with the release workflow's `SHA256SUMS`, which already
  used the two-field convention. The bundle-internal `checksums.sha256` was
  already correct and is unchanged.

  `--stage` now also prints the verify command above the install hint, so the
  order shown is the order the operator should follow.

## [0.1.40] - 2026-08-02

### Changed

- The refuse-hookless `AUTO` gate now requires a safe-state hook that actually
  covers the `AUTO -> FAULT` transition, not merely any declared hook. A config
  declaring only a non-FAULT hook (e.g. `AUTO -> MANUAL`) previously satisfied
  the gate while having no autonomous safe-state path on a fault, so a
  behavior-tree fault could leave actuators at their last-commanded values. The
  predicate now mirrors the runtime's own two-filter hook dispatch: `from` must
  match `AUTO` (`AUTO`/`"*"`/omitted) **and** `to` must match `FAULT`
  (`FAULT`/`"*"`/omitted), in either the before- or after-transition list. No
  behavior change for a config whose hook already covers `AUTO -> FAULT`,
  including the canonical `bioreactor-v1` automation and full variants (#232).

### Fixed

- The refuse-hookless gate is re-checked when a provider restarts while the
  runtime is already in `AUTO`. A restart publishes a replacement inventory, so
  a provider returning with a **new** actuating function and no `AUTO -> FAULT`
  safe-state hook could be driven by the behavior tree with no autonomous
  safe-state path until the next mode change — a narrow but real fail-open. The
  gate now runs after `restart_provider`; when it refuses against the live
  registry it logs an error and forces `FAULT`, halting autonomous actuation.
  The restart itself still succeeds (#233).
- `install.sh --local` refuses a differing explicit `--prefix`. A staged bundle
  bakes the prefix into its systemd unit and rendered config paths, so
  installing it under another prefix silently produced a broken unit. The
  staged prefix is now recorded in `manifest.json`, adopted when `--prefix` is
  omitted, and a conflicting explicit value fails with re-stage guidance (#222).
- Staging cross-validates configured providers against pinned ones. A config
  referencing an unpinned provider previously produced a bundle that passed its
  checksums and then crash-looped on the target. Config rendering now fails
  staging if any provider command in any runtime-config variant does not
  resolve to a pinned, bundled provider binary; a pinned but unreferenced
  provider warns (#226).
- `components.optional.telemetry_export` is consumed instead of ignored. The
  pin is baked into `manifest.json` so the offline `--local` path (which has no
  profile) still receives it, with precedence profile pin > environment >
  fallback, warning when a pin overrides an explicit environment value (#223).

## [0.1.39] - 2026-07-30

### Added

- Device-health liveness staleness is now **cadence-derived** instead of a fixed
  2s/5s wall clock (D7 phase 1). The `WARNING`/`STALE` thresholds scale with the
  poll interval and the provider's device count
  (`warn = max(3 x poll_interval_ms x device_count, 2000)`,
  `stale = max(8 x ..., 5000)`), so a healthy but *serialized* bus (e.g. an EZO
  chain whose per-cycle dwell exceeds 2s) no longer false-flaps `STALE`. At the
  default 500ms interval with a single device the bounds are exactly the historic
  2000/5000 — no change for fast buses. A new optional `health.staleness`
  config section (`warn_after_ms` / `stale_after_ms`, `0` = derive) provides
  absolute overrides for buses the heuristic does not fit. Pure liveness change:
  the `/v0/providers/health` and `anolis_device_health` health strings and
  fields are unchanged (anolishq/anolis#220).

- Device health now folds in **per-signal quality and freshness** (D7 phase 2,
  closes anolishq/anolis#220). A device serving a cached `QUALITY_FAULT` sample
  reads the new health state **`FAULT`**, and a signal of degraded quality
  (`QUALITY_STALE`/`QUALITY_UNKNOWN`) reads `STALE`, even when the poll is fresh
  (the false-green the old liveness-only check missed). The per-signal *age*
  check uses `max(declared stale_after_ms, <liveness stale bound>)`, so it never
  fires before the cadence-derived liveness bound (cannot re-introduce the
  false-STALE storm) and only flags a genuinely stuck/old cached sample. New
  per-device fields `stale_signal_count` / `fault_signal_count` on
  `/v0/providers/health` and `anolis_device_health` explain the result;
  per-device precedence is `UNAVAILABLE > FAULT > STALE > WARNING > OK`.
  Provider-declared `stale_after_ms` is now carried through registry ingestion.
  Additive wire change: the device `health` enum gains `FAULT` and the two count
  fields (required on the HTTP surface).

- Refuse-hookless safety gate: the runtime now refuses the transition into
  `AUTO` when automation is enabled with actuating outputs but no safe-state
  `mode_transition_hooks` declared. Enforced at `set_mode` (the single choke
  point into AUTO) and re-evaluated against the live device inventory on each
  `MANUAL -> AUTO` attempt. Manual control and `POST /v0/estop` stay available,
  and `FAULT` is never blocked. Actuating outputs are enumerated fail-closed
  (any function not explicitly tagged read-only counts), and a startup ERROR log
  names them. Automation configs with actuating outputs must now declare
  `mode_transition_hooks` (e.g. a `*->FAULT` hook that drives actuators to a safe
  state) to run autonomously; a config whose functions are all read-only is
  unaffected. Interim: the gate checks that hooks are *declared*, not yet that a
  hook targets `FAULT` specifically (anolishq/anolis-workbench#237).

- `install.sh --variant <key>` (alias `--runtime-profile`) selects the active
  runtime config by a machine-profile `runtime_profiles` map **key** instead of
  the previous `.manual.` filename grep, so a mislabeled config can no longer be
  boot-selected as inert. install.sh now **verifies the selected variant is
  actually inert** (`automation.enabled=false` and no `mode_transition_hooks` —
  a variant declaring hooks is one flag-flip from actuation, so it is not a
  clean inert baseline) and refuses a non-inert config on a fresh
  install; a deployment must declare a `runtime_profiles` map (fail-closed).
  An operator-activated config preserved across an upgrade is kept with a
  warning rather than blocking the upgrade. Automation is activated from Operate
  after install, never at install time (anolishq/anolis-workbench#225).
- Software safe-state e-stop: `POST /v0/estop` engages a latching safe-state
  that works regardless of `automation.enabled`, and `POST /v0/estop/clear`
  releases it. The safe-state ladder runs the profile's declared safe-state
  hooks; else drives per-actuator safe setpoints (only when they cover every
  actuating output); else zeroes all actuating outputs, but only when the
  profile asserts `safety.safe_state.zero_is_safe`; else honestly reports no
  software safe-state rather than a false zero. While latched, actuating
  `POST /v0/call` requests are refused with `409` (fail-closed on unclassified
  functions); read-only calls are unaffected. On an automation machine an
  e-stop also drives `FAULT`. `GET /v0/runtime/status` gains an `estop` block
  (`latched`, `software_safe_state`, `latched_at_epoch_ms`,
  `uncovered_actuating_functions`). A software stop is not a substitute for the
  hardware backplane cut (#219).
- New top-level `safety.safe_state` runtime-config section (`hooks`,
  `setpoints`, `zero_is_safe`), parsed independently of `automation` so a
  pure-manual machine can declare a software safe-state (#219).
- `GET /v0/devices/{provider}/{device}/capabilities` now surfaces each
  function's actuation classification: a `category` field
  (`UNSPECIFIED`/`READ`/`CONFIG`/`ACTUATE`, read from the provider's
  `FunctionPolicy`) and a fail-closed `actuating` flag — true unless the
  function explicitly declares `READ`, so an untagged (`UNSPECIFIED`) or
  `CONFIG` function counts as actuating. Both fields are required in the v0
  capabilities schema. This lets clients enumerate a device's actuating
  outputs and is the shared dependency for the runtime software safe-state
  command and the refuse-hookless install gate (#218).

## [0.1.38] - 2026-07-22

### Fixed

- `install.sh --with-observability`: `influx setup` could fail on a cold data
  dir (first boot). InfluxDB 2.x reports `/health` OK before its KV/onboarding
  store is ready to service setup, so the single-shot setup call raced that
  window; a `>/dev/null` on the call then masked the error — the operator saw
  only "influx setup failed" while Grafana provisioning was skipped and the
  runtime/read tokens were left unwired. The setup is now retried with a
  bounded backoff that absorbs the readiness window, its output is captured so
  a genuine failure is diagnosable (with the generated admin secrets scrubbed),
  and an idempotency guard treats a server-side onboard that still returns a
  non-zero CLI exit as success — safe because the admin token is pinned before
  the loop, so downstream scoped-token creation still authenticates. Verified
  from zero on a Pi: fresh influxd first-boot now provisions turnkey (setup,
  tokens, Grafana datasource, dashboards, end-to-end telemetry) (#213).

## [0.1.37] - 2026-07-21

### Added

- New Grafana dashboard `I/O & Watchdog Health` (`anolis-io-health`) in the
  observability asset (#162): per-device io counters and watchdog state, I/O
  failure rate and retried-attempts slope (the bus-degradation leading
  indicator), watchdog-trip annotations derived from `watchdog_trip_count`
  steps, device staleness, and provider degraded/failed-device panels — all
  over the `anolis_*_health` measurements added in #203.
- Observability asset: the Grafana datasource is now provisioned from
  environment variables (`INFLUX_URL`/`INFLUX_ORG`/`INFLUX_BUCKET`/
  `INFLUX_TOKEN`) instead of a hardcoded Docker-DNS URL and `dev-token`,
  so the same provisioning files serve the compose stack and the native
  install path (#162). The compose file supplies the values from `.env`
  with the previous defaults, so existing docker workflows are unchanged.
  The observability README gained a data-retention section (30 d native
  default, override command, and the trade-offs of raising it).
- `install.sh --with-observability` is implemented (#162): provisions the
  co-located observability stack natively — influxdb2 + grafana from the
  vendor apt repos as systemd services (no Docker on the device), a
  non-interactive InfluxDB bootstrap (org/bucket `anolis`, **30 d bucket
  retention**, generated admin credentials in a 0600 root env file), and
  **scoped tokens**: a write-only token wired into the runtime's env file
  and a read-only token for Grafana (via a systemd drop-in) and
  telemetry-export. Dashboards/datasource provisioning come from the
  release observability asset at the installed runtime version. Online-only
  (warn-skips offline, preserving the `--local` guarantee); services start
  even under `--no-start` (that flag gates only the runtime); uninstall
  disables the services and removes provisioning but deliberately keeps the
  apt packages and recorded data, with purge steps printed. The compose
  stack remains the separate-host topology.

- Provider/device health metrics are now ingested into InfluxDB (#203): when
  telemetry is enabled, a snapshot task writes `anolis_provider_health` and
  `anolis_device_health` rows every `telemetry.health_interval_ms` (default
  15000, `0` disables). Device rows carry the typed reserved-key metrics
  (`io_*`, `watchdog_*`, `sample_*`/`call_*`, `missing`/`excluded`) parsed
  from provider health reports via a strict allowlist; provider rows carry
  availability, lifecycle, `degraded`/`failed_device_count`, supervision, and
  startup counters. New contract
  `schemas/telemetry/telemetry-health-timeseries.schema.v1.json` ships in the
  telemetry schema release artifact (the `anolis_signal` v1 file is
  unchanged). `GET /v0/providers/health` and the ingestion path now share one
  snapshot collector, so the HTTP and timeseries views cannot drift.

## [0.1.36] - 2026-07-20

### Added

- `CallDeviceNode` gained an optional `reason` input, logged as
  `(reason=first|force|changed|keepalive)` on success when wired from
  `EmitOnChangeOrInterval`'s existing reason output (#196). Makes real
  command changes journal-distinguishable from liveness re-emissions;
  trees that don't wire the port are unchanged.
- Machine profiles may declare `safety.estop_topology: power_cut | signal`
  (#197) — an optional, purely informational record of how the physical
  e-stop is wired, with both wirings' software signatures documented in
  the machine-profile baseline. Nothing branches runtime behavior on it;
  absence is valid. Additive schema change (downstream: anolis-projects
  `schema-source.json` pin, workbench schema re-lock).

### Changed

- Release-asset download failures now say what to do next (#138 matrix row
  13): the error names the asset and points at the release page, suggests
  `GITHUB_TOKEN` for rate-limited unauthenticated downloads, and reminds that
  `--stage`/`--local` covers fully-offline installs.

## [0.1.35] - 2026-07-15

### Added

- Mode-transition hook executions are now logged on success (#188), one INFO
  line per call (`Before/After-transition hook (AUTO -> MANUAL):
  bread0/dcmt0 set_open_loop OK`). The safe-state hooks that zero actuators
  on AUTO exit were running silently — failures logged, successes left no
  evidence, which is both an operator-confidence problem during supervised
  actuation sessions and how the hooks were mistaken for missing in the
  first place.

### Fixed

- `install.sh` no longer overwrites `.prev` on a same-version re-run (#184).
  The backup phase previously snapshotted the running binaries on every
  install, so an idempotent re-run after an upgrade silently replaced the
  real rollback point with a copy of the current binaries — `--rollback`
  then "succeeded" as a no-op. The backup is now skipped when the incoming
  `bin/` payload is byte-identical to what is installed.

## [0.1.34] - 2026-07-14

### Added

- `/v0/providers/health` now carries the provider's own health report (#185).
  The runtime fetches ADPP `GetHealth` from each available provider on demand
  and merges it into the response: a per-provider `reported` block (state,
  message, metrics) plus `degraded` and `failed_device_count`; per-device
  `reported` blocks (state, message, metrics, `last_seen_epoch_ms`) alongside
  the runtime's own freshness view; and devices the provider reports but the
  registry does not carry — e.g. expected devices that failed their startup
  probe — appended with `registered: false`. Previously a provider could sit
  at `AVAILABLE` with a silently missing configured device, and
  provider-reported metrics (such as bread 0.3.3's `io_*` counters and real
  `last_seen`) were invisible over HTTP.

## [0.1.33] - 2026-07-14

### Fixed

- `install.sh` no longer fails with `Text file busy` when installing over a
  running service (#181). Re-install, upgrade, and `--rollback` all wrote the
  new binaries onto the executing ELFs in place; binaries are now staged to a
  temp name and renamed over the destination, so the running process keeps its
  old inode until the restart both flows already perform. Found on the #138
  bench — every prior hardware install had followed an `--uninstall`, so the
  in-place path had never run against a live service.
- `install.sh` repairs `/etc/hosts` even when the device already carries its
  `anolis-<serial>` hostname (#180). The early-return in `phase_hostname`
  skipped the hosts fix from #173 on exactly the devices that needed it,
  leaving `sudo: unable to resolve host` warnings on re-installs.

## [0.1.32] - 2026-07-13

### Security

- `install.sh` now provisions the runtime with authentication enabled whenever it
  exposes the HTTP API on a non-loopback address. The bundle renderer emits
  `http.auth_enabled: true` alongside the `0.0.0.0` bind, and a new install phase
  generates a per-device 256-bit API token into `/etc/anolis/runtime.env`
  (`0600 root:root`), injected into the service via systemd `EnvironmentFile=`.
  The secret never enters `runtime.yaml` and is never baked into a bundle, which
  is a redistributable artifact. The token is reused across upgrades, so an
  upgrade does not invalidate tokens already issued to clients. Requests from the
  device itself remain exempt (`auth_exempt_loopback`), so on-device access and
  the health probe are unaffected. (#172)

### Fixed

- `install.sh` rewrote the runtime's `bind` to `0.0.0.0` without enabling
  authentication, producing a config the runtime is **guaranteed** to reject at
  startup ("non-loopback but authentication is disabled"). The online `--project`
  path therefore installed a runtime that could never start; it crash-looped while
  the installer reported success. Found on real hardware during the #138
  acceptance run. (#172)
- `install.sh` now preflights the runtime config against the constraint the
  runtime enforces at startup and refuses to install one that cannot start,
  instead of shipping a boot loop. This also covers operator-edited configs
  preserved across upgrades. (#172)
- `install.sh` no longer prints "installation complete" and exits `0` when the
  runtime failed to come up. A failed health check is now a failed install, so
  `curl … | sudo bash` and workbench's `deploy.py` see a non-zero exit. The
  I2C-just-enabled/reboot-pending case is still reported as advisory, not a
  failure. (#172)
- `install.sh` set the device hostname without updating `/etc/hosts`, leaving the
  machine unable to resolve its own name (`sudo: unable to resolve host
  anolis-<serial>`) and undermining the `http://anolis-<serial>.local:8080` access
  URL it prints. (#172)

## [0.1.31] - 2026-07-04

### Added

- `install.sh` gained `--with-telemetry-export`, which provisions the
  telemetry-export service (a venv built from the pinned PyPI package)
  alongside the runtime. It is installed inert and only starts once the
  export/InfluxDB tokens are supplied. (#163)

### Fixed

- `install.sh`: the runtime systemd unit's `ExecStart` now honors `--prefix`
  instead of hardcoding `/opt/anolis`; the post-install health check and
  summary read the HTTP port from the installed `runtime.yaml` rather than
  assuming `8080`; and bundle verification uses `sha256sum -c`, naming any
  file that fails. (#168)

### Changed

- The OpenAPI contract now represents the auth/TLS surface. (#160)
- Added `docs/system-surfaces.md`, a component boundary & ownership map. (#159)

## [0.1.30] - 2026-07-03

### Changed

- machine-profile schema: `runtime_profiles` now allows arbitrary additional
  variant names (`manual` remains required); richer field descriptions ported
  from the anolis-projects fork; consumer list documented in the baseline.
  (#156, #147)
- `install.sh` sets umask 022 and creates the prefix tree with explicit 755
  modes; `--with-telemetry`/`--with-observability` warn that they are not
  implemented yet instead of silently no-oping. (#155)

## [0.1.29] - 2026-07-03

### Fixed

- `install.sh` no longer copies `/etc/skel` into the install prefix when
  creating the `anolis` system user on first install (found by the workbench
  deploy-parity gate). (#152)

## [0.1.28] - 2026-07-03

### Added

- `install.sh --rollback`: restore the previous binaries from
  `<prefix>/.prev` (backed up on every install), restart the runtime
  service, and health-check — the restore verb the workbench rollback
  delegation routes through. (#136)

## [0.1.27] - 2026-07-03

### Added

- `install.sh --stage`: build an offline install bundle from a project config
  (machine-profile + configs + behaviors) on a dev machine, generic over the
  providers the profile declares. (#143)
- `install.sh --project <dir>`: config-driven online install — assemble the
  bundle from the config at install time and install it in one step. (#145)
- The machine-profile schema now declares the optional `components:` section
  (pinned runtime/provider/optional artifact versions) that `install.sh` reads
  and Renovate auto-bumps in project configs, with contract fixtures. (#147)

### Removed

- `install.sh --profile`/`--version` bundle-download mode (replaced by
  `--project`; the bundle a deployment needs is derived from its config, not
  published per example project). (#145)

### Fixed

- `install.sh` derived the bundle download URL from the requested version
  rather than the resolved release tag, breaking `--version` pinning. (#135)

## [0.1.26] - 2026-06-28

### Removed

- The deprecated behaviour-tree mirror fields on `GET /v0/automation/status`
  (`enabled`, `active`, `bt_status`, `last_tick_ms`, `ticks_since_progress`,
  `total_ticks`, `error_count`, `current_tree`) and the deprecated `bt_error`
  SSE alias frame are removed (Phase 4 of the automation-platform epic). The
  forward contract is the neutral set (`execution_status`, `execution_reason`,
  `automation_version`, `last_evaluation_at_epoch_ms`, `engine_diagnostics`,
  `run_id`, `last_error`) and the neutral `automation_fault` SSE event. The sole
  remaining consumer (Workbench) migrated and re-pinned in v0.1.25's one-release
  compatibility window; operator-ui is archived. (anolishq/anolis#117)

## [0.1.25] - 2026-06-28

### Added

- Neutral run event/marker stream (Phase 3 of the automation-platform epic). Each
  run now has an append-only event stream persisted as `runs/{run_id}.events.jsonl`,
  keyed by `run_id` + a per-run monotonic `sequence`. A closed neutral lifecycle
  taxonomy (`run_opened`, `run_closed`, `mode_change`, `parameter_change`,
  `automation_fault`, `annotation`) carries runtime-owned events; operator markers
  ride as `annotation` with an open `{type, payload}` so no domain vocabulary is
  baked into core. New endpoints: `POST /v0/runs/{id}/events` (append an operator
  marker; rejected on a closed run) and `GET /v0/runs/{id}/events` (paginated,
  oldest-first, for exporters). Mode and parameter changes are folded into the
  stream. (anolishq/anolis#116)

### Changed

- The automation engine's abnormal-condition event is now the engine-neutral
  `automation_fault` (a generic `locus`, never a behaviour-tree node). The SSE
  stream renders both a neutral `automation_fault` frame and the **deprecated
  `bt_error`** alias frame for one release. An ordinary behaviour-tree `FAILURE`
  is no longer published as a fault — it is unsuccessful execution and surfaces
  only through `execution_status`; faults are reserved for tick exceptions and
  other engine-abnormal conditions. Faults are persisted to the open run's event
  stream off the tick thread via a bounded async queue (overflow-counted), never
  blocking or fsyncing on the 0.5 Hz tick thread. (anolishq/anolis#116)

## [0.1.24] - 2026-06-28

### Added

- Run / experiment registry (Phase 2 of the automation-platform epic): a `run` is
  an explicit operator primitive, decoupled from AUTO mode, with **at most one
  open run per runtime**. New endpoints: `POST /v0/runs` (open — pins the loaded
  automation version digest + build/timing provenance + operator-supplied
  `tag_scope`; rejected while a run is open), `POST /v0/runs/{id}/close`
  (idempotent), `GET /v0/runs` (paginated, newest-first), `GET /v0/runs/{id}`.
  Persisted as append-only JSONL under `runtime.data_dir` (new config key) via a
  single-writer journal that flushes open/close before the call returns, tolerates
  a torn final line, and closes any run left open by a prior process as
  `abandoned` on restart. `GET /v0/automation/status` now reports the open
  `run_id`. Telemetry is correlated to runs by time window — `run_id` is never a
  series tag. (anolishq/anolis#115)

- `GET /v0/automation/status` now also returns engine-neutral fields
  (Phase 1 of the automation-platform epic): `execution_status`
  (`idle|running|blocked|failed|completed|unknown`), optional `execution_reason`,
  `automation_version{engine_kind,id,digest,digest_scope}` (the immutable content
  digest of the loaded definition), `last_evaluation_at_epoch_ms`,
  `engine_diagnostics` (unstable/non-contractual), and `run_id` (null until the
  run registry lands). Additive: the behaviour-tree fields (`bt_status`,
  `ticks_since_progress`, `total_ticks`, `current_tree`, …) are retained as
  **deprecated mirrors** for one release. (anolishq/anolis#114)

### Changed

- Telemetry contract: pin the `anolis_signal` tag key-set to exactly
  `{runtime_name, provider_id, device_id, signal_id}` by setting
  `tags.additionalProperties: false` in `telemetry-timeseries.schema.v1.json`
  (fields stay forward-compatible). Machine-enforces the documented cardinality
  guard — a stray tag such as `run_id` is now a contract failure rather than a
  silently-accepted high-cardinality series. Conformant producers (the runtime
  sink only ever emits the 4 tags) are unaffected. Downstream:
  `anolis-telemetry-export` re-pins its vendored schema mirror on the next
  release that carries this change. (anolishq/anolis#113)

## [0.1.23] - 2026-06-16

### Changed

- Bump the vcpkg baseline to the vcpkg `2026.06.01` release: protobuf
  `5.29.5` → `6.33.4`, with abseil and the rest of the C++ dependency set
  refreshed. No source changes required.
- Centralize the vcpkg pin: the shared `setup-vcpkg` action now derives the
  vcpkg commit from `vcpkg-configuration.json`, so the per-workflow
  `VCPKG_COMMIT` env was removed.

### CI

- Migrate Windows build to Visual Studio 2026. The hosted `windows-2025` /
  `windows-latest` runner image moved from VS 2022 to VS 2026; update the
  `base-windows-msvc` preset generator `Visual Studio 17 2022` →
  `Visual Studio 18 2026` and move both Windows CI lanes from `windows-2022` to
  `windows-2025`. The plain `x64-windows` triplet inherits the image's default
  toolset (`v145`), so no triplet/toolset changes are required.
- Add CI OK aggregator gate: removed `paths-ignore`, added `dorny/paths-filter`
  to detect code-vs-docs changes, gated all jobs behind the filter, and added a
  final `ok` job as the sole required status check for `main` branch protection.

## [0.1.20] - 2026-04-25

### Fixed

- F7: `EventEmitter` was created with `max_subscribers = 32`, matching
  `HttpServer::MAX_SSE_CLIENTS`. When telemetry is enabled, `InfluxSink`
  subscribes to the same emitter during `init_telemetry`, consuming one slot
  and reducing effective SSE capacity to 31. The 32nd SSE client passed the
  HTTP-layer gate but received `nullptr` from `subscribe()`, resulting in a
  503 response. Fixed by raising the emitter cap to 33 (32 SSE + 1 internal
  subscriber) with an explicit budget comment.

## [0.1.19] - 2026-04-25

### Fixed

- F6: `SignalHandler::install()` now resets `shutdown_requested_` to `false`
  before registering OS signal handlers. Previously the static latch was never
  cleared, so any re-invocation of `install()` after a signal had fired (e.g.
  in-process re-initialization or unit tests) would leave a stale `true` and
  cause `Runtime::run()` to exit immediately on its first shutdown check.

## [0.1.18] - 2026-04-25

### Fixed

- F5: `HttpServer::handle_get_runtime_status` used a `static` local
  `start_time` that was initialised on the first call to the handler, not at
  server construction or start. `uptime_seconds` in `GET /v0/runtime/status`
  therefore reported time-since-first-request rather than time-since-start.
  Fixed by adding a `start_time_` member to `HttpServer`, set at the top of
  `HttpServer::start()` (when the socket binds), and using it in the handler.

## [0.1.17] - 2026-04-25

### Fixed

- F4: `ProviderSupervisor::record_crash` now clamps `attempt_index` to the last
  valid entry in `backoff_ms` when the vector is shorter than `max_attempts`,
  preventing an out-of-bounds vector access. `get_backoff_ms` is updated to use
  the same clamping logic for consistency (previously returned 0 on OOB).
  The YAML config path already rejects mismatched configs; this adds a second
  layer of defence for direct class construction.

## [0.1.16] - 2026-04-25

### Fixed

- F3: `EventEmitter::~EventEmitter()` now closes all subscriber queues before
  destruction. Surviving `Subscription` objects detect the closed queue and
  skip the raw-`this` unsubscribe callback in their destructors, preventing a
  use-after-free when a subscription outlives its emitter.
- `Subscription::unsubscribe()` guards the raw-`this` lambda call with
  `!queue_->is_closed()`, making the emitter-destroyed-first path safe without
  requiring shared ownership of the emitter.

## [0.1.15] - 2026-04-25

### Fixed

- F2: `base64_decode` in `core/http/json.cpp` now returns `std::nullopt` on
  illegal characters rather than silently returning a partial decoded string.
  `decode_value` propagates the error as HTTP 400 INVALID_ARGUMENT.
  Previously, any non-Base64 character (e.g. `#`, `!`, space) was treated as
  end-of-input and the truncated bytes were accepted as valid.
- Fixed signed integer overflow (UBSan) in `base64_encode` and `base64_decode`
  by changing the accumulator `val` from `int` to `unsigned int`.

## [0.1.14] - 2026-04-24

### Fixed

- F1: Argument range validation bugs in `CallRouter::validate_argument_range` and
  `encode_function_spec` (HTTP capabilities response).
  - Copy-paste error: `has_min` and `has_max` were identical `||` expressions,
    causing one-sided bounds to silently become two-sided (a spec declaring only
    `min=5.0` would phantom-enforce `max=0.0`).
  - Structural: zero-valued bounds were inexpressible under proto3 implicit presence.
  - Fix: `anolis-protocol` bumped to v1.2.0, which adds `optional` to the six
    `ArgSpec` bounds fields, generating `has_*()` presence methods used in both
    `call_router.cpp` and `json.cpp`.

## [0.1.13] - 2026-04-24

### CI

- Fixed `Windows Release (Core, strict)` build: suppressed MSVC C4702
  (unreachable code) from BT.CPP's `safe_any.hpp` `if constexpr` template
  instantiations. C4702 is emitted during the code-generation phase, so
  `/external:I` and `/external:anglebrackets` have no effect on it. The fix
  is `/wd4702` added to the MSVC branch of `anolis_apply_warnings()` in
  `cmake/Warnings.cmake`, covering all targets uniformly.

## [0.1.12] - 2026-04-24

### CI

- Fixed `validate-artifact` job: replaced `gh release download --latest` with
  `gh release view` to resolve the latest tag first, then pass it explicitly.
  The `--latest` flag is not available in the `gh` CLI version on the ubuntu-24.04
  runner image.

## [0.1.11] - 2026-04-23

### Dependencies

- Upgraded `behaviortree-cpp` from 4.6.2 to 4.8.4 (latest at vcpkg commit `66c0373`). The
  4.6.2 vcpkg portfile predated static library support and ignored `VCPKG_LIBRARY_LINKAGE`,
  always producing a shared `.so`. The 4.8.4 portfile correctly passes `BTCPP_SHARED_LIBS=OFF`
  when the triplet requests static linkage. Removed the `overrides` pin from `vcpkg.json`.
  No C++ API changes required — all APIs in use are unchanged across this version range.

## [0.1.10] - 2026-04-23

### CI

- Fixed `x64-linux-static` triplet: added missing `VCPKG_CMAKE_SYSTEM_NAME=Linux`.
  Without this line vcpkg on Linux falls back to Windows host detection and aborts configure
  with "Use of Visual Studio's Developer Prompt is unsupported on non-Windows hosts."

## [0.1.9] - 2026-04-23

### CI

- Fixed binary portability: added custom `triplets/x64-linux-static.cmake` vcpkg triplet
  (`VCPKG_LIBRARY_LINKAGE=static`, `VCPKG_CRT_LINKAGE=dynamic`) and applied it to the
  `ci-linux-release` configure preset via `VCPKG_OVERLAY_TRIPLETS`. All vcpkg dependencies
  (protobuf, yaml-cpp, openssl, behaviortree-cpp) are now statically linked into the released
  binary. glibc remains dynamic. The tarball contains a single self-contained executable.

## [0.1.8] - 2026-04-23

### CI

- Fixed `validate-artifact` job: switch release build to `x64-linux-static` vcpkg triplet so
  the published binary is fully statically linked against vcpkg dependencies (including
  `libbehaviortree_cpp`). The `x64-linux` triplet produces dynamic `.so` libraries that are
  not bundled in the tarball and are not available on a stock Ubuntu runner.

## [0.1.7] - 2026-04-23

### CI

- Added `validate-artifact` job to release workflow: downloads the published binary
  tarball, verifies SHA256, runs `--help` smoke, then starts the runtime with a
  provider-sim config and asserts `/v0/runtime/status`, `/v0/devices`, and
  `/v0/state` all respond correctly before graceful shutdown.

## [0.1.6] - 2026-04-23

### Changed

- `config/bioreactor/` and `behaviors/` removed from platform repo; all machine
  realizations now live in `anolis-projects`. Platform repo retains only
  `config/conformance/` (sim-based self-compliance fixture).
- `config/anolis-runtime*.yaml` moved to `examples/`.
- `behaviors/demo.xml`, `test_noop.xml` moved to `tests/integration/fixtures/behaviors/`.
- README and index documentation reorganised; README is now the human-facing landing page.

### CI

- Version-sync check wired: `version-locations.txt` added tracking `CMakeLists.txt`
  and `vcpkg.json`; CI calls reusable `version-sync` workflow from `anolishq/.github`.
- `vcpkg.json` version aligned to `v0.1.5` (was stale at `0.1.0`).
- `.anpkg` added to `.gitignore`.

## [0.1.5] - 2026-04-21

### Changed

- Bump `anolis-protocol` FetchContent reference from `v1.0.0` to `v1.1.3`.
- Consolidate OpenAPI schema README.

### CI

- Pin org reusable workflow refs from `@main` to `@v1`.
- Add metrics collection to release workflow; `metrics.json` uploaded as release asset on each `v*` tag.

## [0.1.4] - 2026-04-21

### Fixed

- Schema `$id` URIs corrected to `https://anolishq.github.io/schemas/anolis/...` in
  `runtime-config.schema.json` and `machine-profile.schema.json`. The v0.1.3 release
  bundles incorrectly contained `schemas.anolishq.dev` URIs.

## [0.1.3] - 2026-04-21

### Added

- Release workflow: three new schema bundles published as release assets on every `v*` tag:
  `runtime-config-schema`, `machine-profile-schema`, and `runtime-http-schema`. Each bundle
  includes the canonical schema file, baseline doc, fixture manifest, fixture tree, and
  validator script.
- Contract fixtures: added `manifest.yaml` to `tests/contracts/runtime-config/` and
  `tests/contracts/machine-profile/` listing all fixtures with expected outcomes, mirroring
  the telemetry-timeseries pattern.

## [0.1.2] - 2026-04-20

### Changed

- Release workflow: contract artifact publishing split into a dedicated `release-contracts` job,
  independent of the binary build job; schema lane made dependent on build success.
- Schema layout: `machine-profile.schema.json` and `runtime-config.schema.json` moved into
  domain subdirectories (`schemas/machine/` and `schemas/runtime/` respectively).
- Contract validators migrated from `tools/contracts/` into co-located
  `tests/contracts/<domain>/` directories alongside their fixture trees.
- `validate-doc-links.py` relocated from `tools/contracts/` to `tools/`.

## [0.1.1] - 2026-04-20

### Added

- Release workflow: packages telemetry schema bundle (`anolis-{VERSION}-telemetry-schema.tar.gz`)
  and `telemetry-schema-manifest.json` as release assets on every `v*` tag.

## [0.1.0] - 2026-04-20

First tagged release. The runtime was developed in full before tagging; this entry
summarizes the meaningful work that landed prior to `v0.1.0`.

### Added

- Runtime core: ADPP v1 proxy layer routing calls between the workbench and
  connected device providers over gRPC.
- Automation engine: behavior-tree (BT) execution with generic provider-agnostic
  nodes (`GetParameterInt64`, `CheckBool`, `PulseWindow`, `EmitGating`,
  `BuildArgsJson`). Monotonic BT timing and stage-transition hooks.
- Bioreactor Stage 1 automation wiring: stir/feed behavior tree, multi-channel
  DCMT/RLHT mapping to lab wiring (impeller, feed, base dosing, acid dosing).
- Telemetry export service: streamed NDJSON, CSV, and JSON export via HTTP;
  per-runtime scoping with `selector.runtime_names`; bounded CSV spooling with
  deterministic memory limit; manifest endpoint.
- `anolis_signal` tagged with `runtime_name` for multi-runtime Influx
  disambiguation.
- HTTP API v0 (Composer control): project lifecycle, provider attach/detach,
  machine-profile load, automation start/stop. OpenAPI baseline locked with
  conformance gates.
- Machine-profile contract: YAML schema, canonical bioreactor manifest, validation
  gate wired into CI and local verification.
- Runtime config JSON schema with validation gate in CI; pytest fixtures for
  config-schema edge cases.
- System Composer→Workbench extraction: `tools/system-composer` and
  `tools/workbench` removed from this repo; control contract migrated to
  `anolis-workbench`.
- Editable Python package layout (`core/` as an installable package); removed
  `sys.path` surgery from test and tool entry points.
- Package validator and contract script for the workbench handoff boundary.
- `ANOLIS_DATA_DIR` env var for data directory configuration; `REPO_ROOT` decoupled
  from assumptions about working directory.
- Release workflow: on `v*` tag, builds `ci-linux-release-strict`, packages
  `anolis-runtime` binary + source tarball + `manifest.json` + `SHA256SUMS`.
- Compatibility lane CI: validates runtime against a pinned `anolis-provider-sim`
  release tag; `dependency-pins.yml` locked to `v0.1.0` at first release.

### Changed

- Protocol submodule URL migrated from `FEASTorg/anolis` to
  `anolishq/anolis-protocol` after protocol extraction.
- Org renamed from `FEASTorg` to `anolishq` throughout.
- Operator UI extracted to separate `anolishq/anolis-operator-ui` repository.
- Telemetry export formats hardened: type-safe downsampling, timezone contract
  enforcement, env-based token overrides.
- DCMT PWM bounds aligned to `[-255, 255]` to match Nano hardware limits;
  bioreactor automation defaults updated.

### Fixed

- Multi-line CSV parsing bug in JSON export path; regression test added.
- `GetParameterInt64`→`GetParameter` fix for dual-dosing bioreactor automation
  tree load.
- Export e2e: module-mode startup, streamed format cleanup, response body surfaced
  on first-query failures.
- Composer runtime ownership: logs scoped to project; detached runtime
  status/stop reconciliation; restart conflict and project-switch safety guards.

[Unreleased]: https://github.com/anolishq/anolis/compare/v0.1.39...HEAD
[0.1.39]: https://github.com/anolishq/anolis/compare/v0.1.38...v0.1.39
[0.1.32]: https://github.com/anolishq/anolis/compare/v0.1.31...v0.1.32
[0.1.31]: https://github.com/anolishq/anolis/compare/v0.1.30...v0.1.31
[0.1.30]: https://github.com/anolishq/anolis/compare/v0.1.29...v0.1.30
[0.1.29]: https://github.com/anolishq/anolis/compare/v0.1.28...v0.1.29
[0.1.28]: https://github.com/anolishq/anolis/compare/v0.1.27...v0.1.28
[0.1.27]: https://github.com/anolishq/anolis/compare/v0.1.26...v0.1.27
[0.1.26]: https://github.com/anolishq/anolis/compare/v0.1.25...v0.1.26
[0.1.25]: https://github.com/anolishq/anolis/compare/v0.1.24...v0.1.25
[0.1.24]: https://github.com/anolishq/anolis/compare/v0.1.23...v0.1.24
[0.1.23]: https://github.com/anolishq/anolis/compare/v0.1.20...v0.1.23
[0.1.20]: https://github.com/anolishq/anolis/compare/v0.1.19...v0.1.20
[0.1.19]: https://github.com/anolishq/anolis/compare/v0.1.18...v0.1.19
[0.1.18]: https://github.com/anolishq/anolis/compare/v0.1.17...v0.1.18
[0.1.17]: https://github.com/anolishq/anolis/compare/v0.1.16...v0.1.17
[0.1.16]: https://github.com/anolishq/anolis/compare/v0.1.15...v0.1.16
[0.1.15]: https://github.com/anolishq/anolis/compare/v0.1.14...v0.1.15
[0.1.14]: https://github.com/anolishq/anolis/compare/v0.1.13...v0.1.14
[0.1.13]: https://github.com/anolishq/anolis/compare/v0.1.12...v0.1.13
[0.1.12]: https://github.com/anolishq/anolis/compare/v0.1.11...v0.1.12
[0.1.11]: https://github.com/anolishq/anolis/compare/v0.1.10...v0.1.11
[0.1.10]: https://github.com/anolishq/anolis/compare/v0.1.9...v0.1.10
[0.1.9]: https://github.com/anolishq/anolis/compare/v0.1.8...v0.1.9
[0.1.8]: https://github.com/anolishq/anolis/compare/v0.1.7...v0.1.8
[0.1.7]: https://github.com/anolishq/anolis/compare/v0.1.6...v0.1.7
[0.1.6]: https://github.com/anolishq/anolis/compare/v0.1.5...v0.1.6
[0.1.5]: https://github.com/anolishq/anolis/compare/v0.1.4...v0.1.5
[0.1.4]: https://github.com/anolishq/anolis/compare/v0.1.3...v0.1.4
[0.1.3]: https://github.com/anolishq/anolis/compare/v0.1.2...v0.1.3
[0.1.2]: https://github.com/anolishq/anolis/compare/v0.1.1...v0.1.2
[0.1.1]: https://github.com/anolishq/anolis/compare/v0.1.0...v0.1.1
[0.1.0]: https://github.com/anolishq/anolis/releases/tag/v0.1.0
