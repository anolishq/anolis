# Command line

```text
anolis-runtime [--config PATH] [--check-config PATH] [--dump-node-model] [--version] [--help]
```

| Option | Effect |
| --- | --- |
| `--config PATH`, `--config=PATH` | Run with this config file. Default: `anolis-runtime.yaml` in the current directory. |
| `--check-config PATH` | Load and validate the config file, and with automation enabled its behaviour tree, then exit without starting anything. |
| `--dump-node-model` | Print the [node model](contracts/node-model-baseline.md), the XML a behaviour tree editor reads, to stdout, and exit. It reads no config. |
| `--version`, `-V` | Print `anolis-runtime <version>` on the first line and the commit, `(dirty)` for a build of changed files, and the build id on the second, and exit. |
| `--help`, `-h` | Print the options and exit. |

Any other argument is an error: the runtime prints `Unknown argument: <arg>`
and exits with code 1.

A relative path in the config, such as a provider's `command`, is resolved
against the current directory, not the config file's directory. Two are
resolved against the config file's directory instead: `runtime.data_dir`, and
`automation.behavior_tree`. A behaviour tree not found there is then looked up
from the current directory, as provider paths are, and logged as information.
One that exists in both places loads from beside the config file, with a
warning naming both.

## Checking a config

```bash
anolis-runtime --check-config anolis-runtime.yaml
```

On success it prints a summary line, starting `Config valid:`, and exits 0.
On failure it prints `ERROR:` with the reason and exits 1.

With `automation.enabled: true` it also loads `automation.behavior_tree` with
the node set the runtime registers, so a missing file, a file that is not XML,
an unregistered node or malformed `CallDevice` args fail the check with
BehaviorTree.CPP's reason. A node carrying an underscore attribute the
runtime does not run fails it naming the node and the attribute, and so does
a script or condition that reads a blackboard name nothing in the tree sets,
naming the node and the name.

The loaded tree is then checked against the config. A `GetParameter`,
`GetParameterBool` or `GetParameterInt64` whose `param` names a parameter
`automation.parameters` does not declare, or one of a type the node does not
read, fails the check, as does a `CallDevice`, `ReadSignal` or
`CheckQuality` whose `device_handle` names a provider not in `providers[]`,
or is not `provider_id/device_id`.
A port that takes its value from the blackboard (`{key}`) is not checked,
and the output says how many were not. That includes a port inside a
`SubTree` that a literal on the `SubTree` element feeds: the literal is not
followed through the port. The runtime refuses to start on the same
findings, before it starts any provider.

A runtime built without automation prints `Behavior tree not checked: this
runtime is built without automation`.

It does not start providers, so it cannot catch a provider's own config
errors; check those with the provider's `--check-config`. Nor does it check
that the devices, functions and signals a tree names exist: those come from the
providers at start. The runtime checks them then, logs what is missing and
lists it in `preflight` of `GET /v0/automation/status`
([automation.md](automation.md#names-checked-against-the-machine)).

## Printing the node model

```bash
anolis-runtime --dump-node-model > node-model.xml
```

This prints the nodes the runtime registers, with their ports, and nothing else
on stdout. On Linux, every run of one version prints the same bytes, and each
release carries them as `schemas/automation/node-model.xml` in
`anolis-<version>-node-model-schema.tar.gz`. A Windows build has another name for
the 64-bit integer type. A runtime built without automation
has no nodes: it prints an error to stderr and nothing to stdout, and exits 1.

## Environment variables

| Variable | Used when |
| --- | --- |
| `ANOLIS_API_TOKEN` | `http.auth_enabled` is true and the config sets no `http.auth_token` |
| `INFLUXDB_TOKEN` | `telemetry.enabled` is true and the config sets no InfluxDB token |

`install.sh` writes `ANOLIS_API_TOKEN` into `/etc/anolis/runtime.env` for the
systemd unit, and with `--with-observability` also `INFLUXDB_TOKEN`.

## Stopping

`SIGINT` (Ctrl+C) and `SIGTERM` stop the runtime: it stops the HTTP server and
shuts down each provider, waiting up to `runtime.shutdown_timeout_ms`. A software stop
or an observed emergency stop that is still making its calls finishes them first, which
can take longer ([safety.md](safety.md#a-stop-that-the-runtime-observes)).

During startup they do the same. The wait for a provider's `Hello` or
`WaitReady` ends at once; any other step in progress, such as driving the
outputs to their safe state, finishes first. The providers started so far are
then shut down, and the runtime exits 0.

## Exit codes

| Code | Meaning |
| --- | --- |
| 0 | Normal shutdown, a stop during startup included, or `--check-config`, `--dump-node-model`, `--version` or `--help` succeeded |
| 1 | Unknown argument, `--dump-node-model` without automation, missing or invalid config, or a startup failure |
