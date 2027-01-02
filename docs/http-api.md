# Runtime HTTP API (v0)

Human-oriented runtime API guide.

Machine contract authority:

1. OpenAPI:
   [`schemas/http/runtime-http.openapi.v0.yaml`](https://github.com/anolishq/anolis/blob/main/schemas/http/runtime-http.openapi.v0.yaml),
   also rendered on the docs site as the
   [Runtime HTTP API reference](https://anolishq.github.io/reference/runtime-http-api)
2. Contract examples:
   [`tests/contracts/runtime-http/examples/`](https://github.com/anolishq/anolis/tree/main/tests/contracts/runtime-http/examples)
3. Baseline: [runtime-http-baseline.md](contracts/runtime-http-baseline.md)

Use this file for operational semantics and practical examples.

## Transport

1. Base URL default: `http://127.0.0.1:8080`
2. JSON content type: `application/json`
3. API prefix: `/v0`
4. Authentication: bearer token, off by default (`http.auth_enabled`), but
   `install.sh` turns it on unless the project config sets `auth_enabled`
   itself. With it on, every request needs `Authorization: Bearer <token>`,
   including one from this host unless `http.auth_exempt_loopback` is set. The
   scheme matches in any case (`bearer`, `BEARER`) and may be followed by more
   than one space; the token must match exactly. The one exception is a
   CORS preflight from an allowed origin (item 6). The check runs before
   routing, so it covers every endpoint and the `/v0/events` stream. Without a
   valid token the reply is `401` with
   `WWW-Authenticate: Bearer` and the body `{"error":"unauthorized"}`, not the
   envelope below. `install.sh` generates the token into
   `/etc/anolis/runtime.env`. See [security.md](security.md).

5. Request checks, before routing and before authentication (#540):
   - with auth off, the `Host` header must name this machine (`localhost`,
     `127.0.0.1`, `::1` or the bind address), or the reply is `403`
     `{"error":"host not allowed"}`. `http.allow_insecure_bind` turns this
     check off;
   - a `POST` to `/v0/` that carries an `Origin` header must come from an
     origin in `http.cors_allowed_origins`, or the reply is `403`
     `{"error":"origin not allowed"}`. Tools such as `curl` send no `Origin`;
   - a `POST` with a body must send `Content-Type: application/json`, or the
     reply is `415`. A bodyless `POST`, such as `/v0/estop`, needs none.

6. CORS, from `http.cors_allowed_origins` and `http.cors_allow_credentials`
   (#460). With no origins listed (the default) the runtime sends no CORS
   headers. With origins listed:
   - every reply carries `Vary: Origin`;
   - a request whose `Origin` is listed gets `Access-Control-Allow-Origin`
     (that origin, or `*` for a `*` entry),
     `Access-Control-Allow-Methods: GET, POST, OPTIONS`,
     `Access-Control-Allow-Headers: Authorization, Content-Type`, and
     `Access-Control-Allow-Credentials: true` when
     `http.cors_allow_credentials` is set. Each is sent once, on every reply
     to that origin, the `401`, `403` and `415` refusals included, so a page
     can read why it was refused. (A request cpp-httplib rejects as malformed
     before routing, which a browser does not send, gets none.) A request
     from any other origin gets none of them;
   - a CORS preflight from a listed origin, an `OPTIONS` to `/v0/` with
     `Origin` and `Access-Control-Request-Method`, is answered `204` with no
     body before authentication: a browser sends it without the token. It
     reaches no handler. Any other `OPTIONS`, and a preflight from an origin
     not listed, needs the token like any other request.

   A browser on another origin can therefore call an authenticated runtime
   with `fetch` or `XMLHttpRequest`: the page sends
   `Authorization: Bearer <token>` on its requests, and the browser's
   preflight is allowed. `EventSource` cannot send that header, so with auth
   on it gets `401` from `/v0/events`; read the stream with `fetch` instead.

## Common Response Envelope

All JSON responses include `status`:

<!-- validate: none -->

```json
{
  "status": {
    "code": "OK",
    "message": "ok"
  }
}
```

Common status-code mapping:

| Code                  | HTTP |
| --------------------- | ---- |
| `OK`                  | 200  |
| `INVALID_ARGUMENT`    | 400  |
| `NOT_FOUND`           | 404  |
| `FAILED_PRECONDITION` | 409  |
| `UNAVAILABLE`         | 503  |
| `DEADLINE_EXCEEDED`   | 504  |
| `INTERNAL`            | 500  |

## Endpoint Map

### Runtime and provider status

1. `GET /v0/runtime/status` - high-level runtime/provider summary.
2. `GET /v0/providers/health` - per-provider lifecycle/supervision and device health.

Notes:

1. `build` in `GET /v0/runtime/status`, `GET /v0/automation/status` and each
   run record says which build of the runtime it is: `version`, `git_sha`,
   `build_id` (the tag for a release) and `dirty`. Two binaries of one version
   can have different sources. A run recorded by an earlier version has `build: null`.
2. `mode` in `GET /v0/runtime/status` is the control regime in effect, not a
   probe for the mode machine. With automation enabled it is the mode
   machine's current mode. With `automation.enabled: false` there is no mode
   machine and `mode` is always `MANUAL`, which is accurate: manual
   `POST /v0/call` is permitted and no behaviour tree or mode machine drives
   outputs. The runtime still issues safe-state calls on its own: once at
   startup (`safety.on_startup: safe_state`, the default), and when a latched
   device returns, to re-assert its safe state.
3. To tell whether a mode machine exists, call `GET /v0/mode`. On an
   automation-disabled runtime it returns `503 UNAVAILABLE`
   (`Automation layer not enabled`), as do `POST /v0/mode`,
   `GET /v0/automation/tree` and `GET /v0/automation/status`.
   `GET /v0/parameters` and `POST /v0/parameters` return `503` too, with
   `Parameter system not enabled`: parameters are declared under
   `automation`. A `MANUAL` from `/v0/runtime/status` alone does not
   distinguish the two cases.
4. In `GET /v0/providers/health`, a device's `health` is the runtime's own
   view, from its polls of the device. A device the provider reports but the
   registry does not carry (`registered: false`, such as one that failed its
   startup probe) is never polled, so its `health` is always `UNKNOWN`. Its
   provider's view is in `reported.state`, for example `STATE_UNREACHABLE`.
5. `GET /v0/providers/health` asks the available providers together for their own
   reports. It waits a second for each, or twice as long as the slowest of that
   provider's last five answers took when that is longer. A provider's `reported` is
   `null` when it has not answered by then, is busy with another request, or answers with
   an error. One that needs longer than a second can therefore have none on the first request, on
   the first after one it did not answer, and when it answers much slower than before.

### Discovery and capabilities

1. `GET /v0/devices`
2. `GET /v0/devices/{provider_id}/{device_id}/capabilities`

Notes:

1. A function's `args` is an object keyed by argument name, so it does not
   hold the order the provider declared the arguments in: key order on the
   wire is sorted by name (bytewise), not declared. Each arg carries
   `position`, its 0-based index in the declared order; sort by it to list or
   prompt for arguments in that order. A call still names each argument, so
   order never changes what a call sends. A function that declares two
   arguments with one name is left out: the runtime logs the function and the
   argument at ERROR, the function never appears here, and a call to it is
   refused as an unknown function. The device and its other functions are
   registered as usual.

### State reads

1. `GET /v0/state`
2. `GET /v0/state/{provider_id}/{device_id}` (supports repeated `signal_id` filters)

### Control

1. `POST /v0/call`

Notes:

1. Request currently requires `function_id`.
2. Args use typed ADPP value encoding.
3. A `200` carries `results`: the values the provider returned for the call, by
   name, in the same encoding, for example
   `{"offset": {"type": "double", "double": -1.25}}`. It is `{}` when the
   provider returned none. As in `GET /v0/state`, a value the provider left
   unset is `null`, and a NaN or infinite double is
   `{"type": "double", "double": null}`. The names and types are passed on as
   the provider sent them, not checked against what it declared. A failed call
   has no `results`.
4. An error reply carries `may_have_run` beside `status`: whether the provider
   may have run the call. The status code does not tell: a `503` is sent both
   when the provider was not available and when it was lost during the call.
   - `false`: the runtime knows that the call did not reach the provider, so
     calling again cannot run it twice. Every refusal by the runtime is
     `false`: a bad request, an unknown function, the mode, the latch,
     `min_interval_ms`, a provider that is not available.
   - `true`: the call was sent, or the runtime cannot rule it out. The provider
     did not answer in time, was lost, sent an answer the runtime could not
     use, or answered with an error, which does not say how much of the call it
     had done. Read the device's state before you call again: a second call that
     doses or moves by an amount does so twice. After a `504` the provider may
     still run the call, so a reading that shows no change does not prove that
     it will not.

   The field speaks for this request only. When a call has failed with `true`
   and the next try gives `false`, the first one may still have run.

   Take an error reply without the field, or no reply at all, as `true`. The
   `401`, `403` and `415` refusals do not have it; they come before the call is
   read, and nothing was sent.

### Safe-state (software stop)

1. `POST /v0/estop` - engage the latching software safe-state.
2. `POST /v0/estop/clear` - release the latch.

Notes:

1. `/v0/estop` runs the declared safe state and works whether or not
   automation is enabled. Declared hooks are run alone. Otherwise each
   actuating function gets its setpoint if one passes validation, else its
   zero if `safety.safe_state.zero_is_safe` is set and the zero passes
   validation, else it is reported in `actions` as not driven, with
   `cause: "config"` and the reason, and nothing is sent for it. A setpoint
   that fails validation is never sent; it is also reported not driven when
   another setpoint for the same function (another index) is sent, but not
   when the function's zero drives it instead
   ([configuration-schema.md](configuration-schema.md#safety)).
   `software_safe_state` says how the outputs are driven: `hooks`,
   `setpoints`, `zero`, `mixed` (some outputs get their setpoint, others
   their zero), or `none` when nothing is declared
   ([configuration-schema.md](configuration-schema.md#safety) has the exact
   rule). An entry in `actions` with `cause: "config"` may be an output for
   which no call was sent. An entry that did not succeed has `may_have_run`, as
   an [error reply of `POST /v0/call`](#control) does: `false` when the call did
   not reach the provider or none was made (#1179). On an automation machine
   it also drives `FAULT`. After its own plan it makes the calls of the `FAULT` hooks
   that the plan does not make, on every press and in `FAULT` too (#1195, #1198), and
   `failed_actions` lists those that did not succeed, as in the reply of
   `POST /v0/mode` (#1193). A call that the plan makes too is in `actions` only. For
   a device that both drive, the plan's calls are sent again after the hooks'. Each
   still has one entry in `actions`, which says how the output was left: it did not
   succeed if the second call did not, with `after the calls of a FAULT hook` in
   `error`. `failed_actions` is empty too when no hook matched. So an
   empty list does not show that the outputs are off
   ([safety.md](safety.md#a-safe-state-and-fault-hooks)). The response
   carries `safe_state_achieved`: `true` only when there is at least one
   action and every action succeeded, `false` when any call failed, when an
   output is reported not driven, when nothing was issued, or under `none`.
   Under `hooks` it covers only the calls of `safe_state.hooks`, so it can be `true`
   while actuating functions that none of them drives remain
   (`uncovered_actuating_functions` in
   `GET /v0/runtime/status`, and `uncovered_functions` names them). A `FAULT` hook may
   drive those, which is no part of it. A call succeeds when its provider reports it
   OK; that confirms the command was accepted, not that the device was seen
   in the commanded state. The same verdict is logged when a returning
   device's safe state is re-asserted.

   A device that may not answer is called only after the reply: one that is held as lost
   (#1221), and one in `safety.stop_chain.devices` while the emergency stop is in force
   (#1231), which may have no power then. `called_later`
   lists those devices, and is absent when there are none. Their calls are in `actions` as
   not made, with `may_have_run: false`, so `safe_state_achieved` is `false`. It stays so
   when they succeed later. Calls that only a `FAULT` hook makes are in `failed_actions`, in the
   same way, and leave `safe_state_achieved` as it is.
   `estop.background_calls` in `GET /v0/runtime/status` has the outcome (note 4), and is
   there when the reply comes. So do not press until `safe_state_achieved` is `true`. Another
   press and a `POST /v0/estop/clear` wait for all calls to the device being called, which can
   take many times `timeout_ms`, and the clear cancels those to the others
   ([safety.md](safety.md#devices-that-may-not-answer)).
2. While latched, actuating `POST /v0/call` requests are refused with `409`
   (fail-closed: a function without an explicit read-only category counts as
   actuating). Read-only calls are unaffected. A request that arrived before the
   stop, or while its latch held, and is still waiting when the stop is cleared,
   does not act after the clear (#1196). These are refused with `409`; send one
   again if it is still wanted:
   - an actuating `POST /v0/call` that waits for its provider, with
     `may_have_run: false`;
   - a `POST /v0/mode` to `AUTO`, or from `FAULT` or `IDLE` to `MANUAL`;
   - a `POST /v0/parameters`.

   A `POST /v0/estop/clear` that was sent before another stop is refused with
   `409` too. Do not just send it again: check why that stop came and make the
   machine safe first.

   A request can wait for a free HTTP thread too (`http.thread_pool_size`). It
   then counts from when its connection was opened. So a connection that was
   opened before the stop and gets its thread after the clear can have its first
   request refused, although the request was sent after the clear. The next one
   passes.

   Wait for each reply before sending the next request on the same connection. A
   request sent behind one that is still unanswered (HTTP pipelining) is read only
   once that one is answered, and counts from then. If a stop and a clear came in
   between, it acts.
3. Latch and planned safe-state are surfaced under `estop` in
   `GET /v0/runtime/status`. With automation enabled, the status also carries
   `fault_uncovered_functions`: the actuating functions no `AUTO -> FAULT`
   hook drives, which a fault in AUTO leaves as they were.
4. The latch survives a restart: it is a file under `runtime.data_dir`, kept
   for the directory the config file is in. A project moved or renamed while
   stopped still starts latched, because its file names a directory that no
   longer exists. The runtime cannot tell its own stop from before a move from
   the stop of another project in the same `data_dir` that moved, was deleted or
   is on a disk that is not mounted, so it starts latched for those too.
   `estop.restored_reason` names the file and the directory. A clear covers this
   project only: the other project's file stays, so that project still starts
   latched. Every project that uses the `data_dir` asks for one clear of its
   own for such a file, new projects included. A project that is latched only for
   another's stop does not latch further projects. Delete the file only if the
   project it names was deleted. If that project was moved or renamed, or its
   disk is not mounted, the file is what keeps it stopped.

   The same goes for a file that is not a latch record, or whose directory
   cannot be checked or is this one under another name. A stop found and not
   applied is logged: one whose directory exists and is not this one, which is
   taken for another project's, one already cleared here, and one that another
   project wrote only for someone else's stop and whose directory is gone.

   A copy of a project put at its old path, with the same `data_dir`, takes the
   stop for its own. Clearing the copy then clears the stop for the project that
   moved as well, if that project moves again or has not started since it moved.

   `POST /v0/estop` writes the file before it runs the safe state, and
   `POST /v0/estop/clear` answers once the file is removed; a write that fails
   is logged. A stop observed through `safety.stop_chain` latches at once and
   writes the file in the background, so that a slow disk does not hold up the
   runtime (#910). `estop.latched` is then `true` before the file is on disk.
   After a crash or a loss of power before the write has finished, the runtime
   starts latched only if the stop chain still holds. A clear sent meanwhile
   waits for that write, and the latch holds until then. A stop observed while
   `POST /v0/estop` waits for its own write does not wait for it.

   Such a stop makes its calls in the background
   ([safety.md](safety.md#a-stop-that-the-runtime-observes)). So does a
   `POST /v0/estop` those to the devices in its `called_later`.
   `estop.background_calls` in `GET /v0/runtime/status` tells of them (#1197, #1221):
   `of`, whose calls they are, `observed_stop` or `pressed_stop`; `state`, which is
   `running`, `done`, `taken_over`, or `dropped` when not all were made, because of a
   clear, a shutdown or an internal error; `started_epoch_ms`; `skipped_devices`, those
   not called because the emergency stop cuts them off; and `failed_actions`,
   in the shape of the `/v0/estop` actions, for the safe state and the `FAULT`
   hooks alike. `failed_actions` fills in when the devices outside
   `safety.stop_chain.devices` are done, again at the end, and after each device that is
   called last; `skipped_devices` only at the end. A call to such a device that was not
   made is in `failed_actions` too, with the reason in `error`. Its `may_have_run` is `false`, or
   `true` when an earlier call to the same function went out in the same stop.
   `left_to_reassert` is there when a device came back before its turn: its return has sent
   the safe state's calls, and only the log says whether they worked. An output that nothing in the config
   drives is not a failed call: `uncovered_functions` names it. `taken_over`
   means that a `POST /v0/estop` has come since, during these calls or after
   them: look at its reply. Both lists are empty then. `done` with an empty
   `failed_actions` does not show that the outputs are off. The object stays
   until the next such calls, also after a clear, and is absent when there
   have been none since the runtime started. Treat a value of `of` or `state`
   that you do not know as calls you cannot describe.
5. What `safety.on_startup` did at startup is surfaced under
   `startup_safe_state` in `GET /v0/runtime/status`: `on_startup`, `ran`,
   `software_safe_state`, `safe_state_achieved` (the same verdict) and
   `failed_actions` (same shape as the `/v0/estop` actions; a failed one
   carries `may_have_run` and `cause`, `config` or `run`, see
   [safety.md](safety.md#outputs-at-startup)), and
   `skipped_actions`: calls not issued, each with `device_handle`,
   `function` and `reason`. A call is skipped when its provider reported the
   device `UNREACHABLE` and it is not registered (`reason` is the provider's
   message, or `reported unreachable by its provider` when it gives none), or
   when the device is in `safety.stop_chain.devices` and the stop chain was
   `in_force` at startup (`reason`: `stop chain in force`). A device that meets
   both conditions carries the provider-derived `reason`. `ran` is
   `false` for `leave` and when no safe state is declared. Runtimes before
   0.1.51 do not send `skipped_actions`.
6. This is a software stop, not a substitute for the hardware emergency stop.
7. With `safety.stop_chain` (see [configuration-schema.md](configuration-schema.md)),
   `GET /v0/runtime/status` carries `stop_chain`: `state` (`in_force`, `clear`
   or `unknown`), `reason`, `signal`, `devices`, `expectations` (each
   device's declared `expect`, by handle), `expected_losses`, `mismatches`
   and `since_epoch_ms`. A move of the state is a `stop_chain_change` event on
   `/v0/events`. A `mismatches` entry (`device`, `expect`, `reason`,
   `since_epoch_ms`) is "Stop not reaching *device*": a declared `expect`
   contradicted while the stop is in force. Each one raised or resolved is a
   `stop_chain_mismatch` event (`device`, `expect`, `raised`, `reason`,
   `timestamp_ms`). While the state is `in_force` or `unknown`,
   `POST /v0/estop/clear` answers `409` FAILED_PRECONDITION with the reason in
   `status.message`, and the latch stays engaged. That is judged when the clear
   arrives and again when it takes effect, so releasing the stop never performs
   a clear sent before. It also answers `409` when another stop, observed or
   from `POST /v0/estop`, was engaged after the clear arrived: check why, then
   clear again (#910). It answers the same while
   `runtime.data_dir_must_exist` finds no data store, since a clear could not
   be recorded (#1077); `estop.restored_reason` then says why.

### Device-loss latch

`GET /v0/runtime/status` carries `device_loss_latched`: an array of device
handles that have not been re-armed since either their provider answered a
read and reported the device itself unreachable (`UNAVAILABLE` or
`DEADLINE_EXCEEDED` for that device), or a supervised restart of their provider
came back without them.

A provider that hangs, crashes or is restarted does not latch its devices:
provider loss is not device loss (see [safety.md](safety.md)). Its devices go
unavailable, with `device_availability` events, and come back without a latch.
Once the provider is back, a read it reports failed for a device latches that
device as usual. A device the restarted provider no longer lists latches when
it is dropped, since no read can report it any more (anolishq/anolis#801). That
includes a device removed from the provider's own configuration: it stays in
`device_loss_latched` until it is registered again and reads successfully, and
then re-entering AUTO releases it once its safe state has been re-asserted, or
until the runtime restarts.

Notes:

1. While a device is latched, behaviour-tree calls that actuate it are refused
   with `FAILED_PRECONDITION`. Manual `POST /v0/call`, mode-transition hooks and
   safe-state calls are unaffected — an operator commanding a device they can
   see is the deliberate action that "permit restarting" means.
2. With automation, latches clear on a `MANUAL -> AUTO` transition, for devices with a
   successful read since their loss whose safe state has been re-asserted since,
   and on nothing else while the runtime runs. While a device that came back is
   having its safe state re-asserted, `POST /v0/mode` to `AUTO` is refused with
   `409`, naming the device; send it again once those calls have finished,
   whether or not they succeeded (kernel RFC D9). A device lost at the transport
   again does not hold AUTO back; it stays latched.
   A device that never reads successfully again, including one removed from the inventory,
   stays latched until the runtime restarts. They are held in memory, so a restarted runtime starts
   with none, in `IDLE`, and automation still needs a deliberate
   `MANUAL -> AUTO`. Releasing
   an emergency stop must not restart the machine (ISO 13850 §4.1.4).
3. Without automation (`automation.enabled: false`) there is no `AUTO` to enter
   and no behaviour tree to hold, so a latch clears when the device next reads
   successfully. Its safe state is re-asserted then, as with automation. The
   array lists the devices that have not come back.
4. The array is always present and always an array, empty when nothing is
   latched.

### Automation and parameters

1. `GET /v0/mode`
2. `POST /v0/mode` - the reply lists the hook calls that did not succeed in
   `failed_actions` (see [automation.md](automation.md)). `200` does not say
   that a hook's calls worked.
3. `GET /v0/parameters`
4. `POST /v0/parameters`
5. `GET /v0/automation/tree` - the definition the runtime loaded, not a
   fresh read of the file. Editing or removing the file changes nothing here
   until the tree is loaded again; `404` when no tree is loaded. For a tree
   file that is valid UTF-8 this is the exact text `automation_version.digest`
   hashes. JSON carries only UTF-8, so other files are served with U+FFFD in
   place of the invalid sequences and do not hash to the digest.
6. `GET /v0/automation/status`. `preflight` lists what in the automation
   definition does not fit the machine: devices, functions, signals and call
   arguments. It also counts what was not checked
   ([automation.md](automation.md#names-checked-against-the-machine)).
   `tick_lateness` says how late automation's ticks started
   ([tick lateness](automation.md#tick-lateness)).

### Runs

A run is a recorded span of operation: an experiment, a batch. At most one is
open at a time, and its id is `<runtime.name>-<ULID>`. The runtime records its
own lifecycle events in it (`run_opened`, `run_closed`, `mode_change`,
`parameter_change`, `automation_fault`); operators add markers. Telemetry is
tied to a run by its time window.

1. `POST /v0/runs` - open a run. Optional body: `label`, `params` (any
   object), `tag_scope`. Returns `409` while another run is open, and `500`
   when the run cannot be written to the run log (no run opens). A request that
   sends `experiment_label`, the old name of `label`, is refused with `400`: send
   `label`.
2. `GET /v0/runs` - list runs, newest first (`limit`, `offset`).
3. `GET /v0/runs/{run_id}` - one run.
4. `POST /v0/runs/{run_id}/close` - close a run; idempotent. Optional
   `close_reason`: `operator_stop`, `completed`, `failed` or `superseded`.
5. `GET /v0/runs/{run_id}/events` - the run's events and markers, oldest first
   (`limit`, `offset`).
6. `POST /v0/runs/{run_id}/events` - add an operator marker: `type` (required,
   your own vocabulary, such as `feed` or `sample`), optional `payload` object
   and `occurred_at_epoch_ms`. Returns `409` on a closed run.

A run's `params` and a marker's `payload` may be nested 64 levels deep. The
object itself is the first level, and each object or array inside another adds
one. A deeper one is refused with `400`. An older release may have stored one:
that record is skipped. A run with no record left to read is not listed, and an
event is left out of its run's events, which shows as a gap in `sequence`. The log
names the run, and the record stays in its file.

Without a run journal, every `/v0/runs` route answers `503` UNAVAILABLE.
`status.message` is `Run registry unavailable: <reason>` when the runtime knows
why, such as a data store that is not there (#1077) or a run log it could not
open, and `Run registry not enabled` otherwise.

Runs need a writable `runtime.data_dir`; without one every run endpoint
returns `503`.

### Telemetry

1. `GET /v0/telemetry/status` - the InfluxDB sink's health and throughput
   counters. See [Telemetry](observability.md).

### Streaming

1. `GET /v0/events` (SSE)

Optional query filters:

1. `provider_id`
2. `device_id`
3. `signal_id`

Current event names:

1. `state_update` (sent when a signal's value or quality changes; carries
   `quality`)
2. `device_availability`
3. `mode_change`
4. `parameter_change`
5. `automation_fault`
6. `automation_call_failed` (each device call automation made that was refused
   or failed: `device_handle`, `function`, `error`, `consecutive_failures`; not
   narrowed by the filters above)
7. `device_removed`
8. `stop_chain_change`
9. `stop_chain_mismatch`

Up to 0.18.0 the OpenAPI document also named `quality_change`. No release sent
it: a quality change without a new value is a `state_update` too.

`state_update`'s `value` uses the [typed value encoding](#typed-value-encoding)
of the REST API, so a `bytes` value is `{"type":"bytes","base64":"..."}`.
Earlier releases sent it as `{"type":"string","string":...}` with the raw
bytes. In strings in a frame (a fault message, say), invalid UTF-8 sequences
are replaced with U+FFFD. If the runtime cannot send an event, it ends that
client's stream and logs why: a failed write at WARN, any other error at
ERROR. Other clients and later connections are unaffected.

Provider health is not streamed. Read `GET /v0/providers/health` for it.

`device_availability` carries `provider_id`, `device_id`, `available` and
`timestamp_ms`. It reports edges, not state:

- `available: false` when a device becomes unreachable: a read of it fails,
  or its provider is found unavailable or missing (a crashed provider awaiting
  its supervised restart).
- `available: true` on the first successful read after that, sent before
  that read's `state_update` events.
- One event per transition. Repeated failed polls send nothing more.
- Nothing at startup or on the first poll: a device starts out available.
- No loss is sent once the runtime is shutting down, so a stop does not
  report its providers exiting as device losses.
- No replay. A subscriber that connects during an outage sees only the
  `available: true`. For the current state, read `GET /v0/state`, where an
  unavailable device has `quality: "UNAVAILABLE"`.

`device_removed` carries `provider_id`, `device_id` and `timestamp_ms`. It is
sent when a provider restart republishes an inventory without a device the
runtime was tracking, whether that device was available or not. The device has
no state after it and no `device_availability` follows, including for a device
last reported `available: false`. The `provider_id` and `device_id` filters
apply to it.

## Typed Value Encoding

ADPP value payload format:

| Type | Example |
| --- | --- |
| `double` | `{"type":"double","double":1.23}` |
| `int64` | `{"type":"int64","int64":-42}` |
| `uint64` | `{"type":"uint64","uint64":42}` |
| `bool` | `{"type":"bool","bool":true}` |
| `string` | `{"type":"string","string":"AUTO"}` |
| `bytes` | `{"type":"bytes","base64":"AAECAw=="}` |

In `POST /v0/call` and `POST /v0/parameters`, a whole number is refused with
`400` when it is not a number, has a fraction or does not fit. `status.message`
names the field, the range and what was sent (of a string, array or object only
the type). The ranges are:

- `function_id`: 1 to 4294967295.
- `int64`, here and as the value of an `int64` parameter: -2^63 to 2^63 - 1.
- `uint64`: 0 to 2^64 - 1.

`7.0` and `1e3` are whole numbers. A number written with a fraction or an
exponent is read as a double, so one with more than 15 digits can be rounded
before the runtime sees it, and lose its fraction: write a large one in digits
alone. Written the other way, -2^63 is refused, and so is JavaScript's spelling
of it, `-9223372036854776000`.

A signal reading that arrives with no value has `"value": null`, in `/v0/state`
and in `state_update` alike, whether or not it sets the value's type. Releases
up to 0.19.0 sent the type's zero for one that sets a type (#1087). For one that
does not, they sent `{"type":"unknown"}` in `/v0/state` and
`{"type":"string","string":"<unknown>"}` in `state_update` (#1063).

## Quality Semantics

Signal quality values:

1. `OK`
2. `STALE`
3. `UNAVAILABLE`
4. `FAULT`

Device-level quality is computed as worst signal quality, from `OK` through
`STALE` and `FAULT` to `UNAVAILABLE`, the worst. A signal is `UNAVAILABLE` when
its provider cannot tell its quality, or did not set one, which the provider
protocol does not allow.

## Practical Examples

### Runtime status

```bash
curl -s http://127.0.0.1:8080/v0/runtime/status | jq
```

### Providers health

```bash
curl -s http://127.0.0.1:8080/v0/providers/health | jq
```

### Devices + capabilities

```bash
curl -s http://127.0.0.1:8080/v0/devices | jq
curl -s http://127.0.0.1:8080/v0/devices/sim0/motorctl0/capabilities | jq
```

### State

```bash
curl -s http://127.0.0.1:8080/v0/state | jq
curl -s "http://127.0.0.1:8080/v0/state/sim0/motorctl0?signal_id=motor1_duty" | jq
```

### Call device function

```bash
curl -s -X POST http://127.0.0.1:8080/v0/call \
  -H "Content-Type: application/json" \
  -d '{
    "provider_id": "sim0",
    "device_id": "motorctl0",
    "function_id": 1,
    "args": {
      "motor_index": {"type": "int64", "int64": 1},
      "duty": {"type": "double", "double": 0.75}
    }
  }' | jq
```

### Mode and parameters

These need `automation.enabled: true`; see [Automation](automation.md).

```bash
curl -s http://127.0.0.1:8080/v0/mode | jq
curl -s -X POST http://127.0.0.1:8080/v0/mode \
  -H "Content-Type: application/json" \
  -d '{"mode":"MANUAL"}' | jq

curl -s http://127.0.0.1:8080/v0/parameters | jq
curl -s -X POST http://127.0.0.1:8080/v0/parameters \
  -H "Content-Type: application/json" \
  -d '{"name":"temp_setpoint","value":30.0}' | jq
```

### Software safe-state (software stop)

```bash
# Engage: runs the safe-state ladder and latches actuation.
curl -s -X POST http://127.0.0.1:8080/v0/estop | jq
# While latched, actuating /v0/call returns 409. Release the latch:
curl -s -X POST http://127.0.0.1:8080/v0/estop/clear | jq
```

### SSE stream

```bash
curl -N http://127.0.0.1:8080/v0/events
```

## Error Payload

Example:

<!-- validate: none -->

```json
{
  "status": {
    "code": "NOT_FOUND",
    "message": "Device not found: sim0/nonexistent"
  }
}
```

An error reply to `POST /v0/call` also has [`may_have_run`](#control).

## Related

1. [`docs/http/README.md`](https://github.com/anolishq/anolis/blob/main/docs/http/README.md) -
   HTTP contract validation workflow.
2. [`tests/contracts/runtime-http/examples/manifest.yaml`](https://github.com/anolishq/anolis/blob/main/tests/contracts/runtime-http/examples/manifest.yaml) -
   fixture inventory.
