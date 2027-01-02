# Deploy with `install.sh`

The canonical path. The script lives at **`tools/install.sh`** in this repository
and is published as a release asset — `install.sh` is not at the repo root, and a
staged bundle carries its own copy inside it.

`install.sh` needs root, except `--stage`, which builds a bundle and installs
nothing.

**The target must run Debian 13, Raspberry Pi OS based on it, Ubuntu 24.04, or a
newer release of these.** The release binaries, on x86_64 and arm64, need glibc
2.38 and a libstdc++ with `GLIBCXX_3.4.32` (GCC 13.2). On an older system, Debian 12 for
one, the install stops at the host preflight and restores what was there.

## Online: install from a config

```bash
sudo tools/install.sh --project /path/to/bioreactor-dual-dosing
```

The config directory holds `machine-profile.yaml` with `config/` and `behaviors/`
beside it. `install.sh` reads the component pins from the profile, downloads those
versions, assembles a bundle, and installs it.
[bioreactor-dual-dosing](https://github.com/anolishq/anolis-projects/tree/main/projects/bioreactor-dual-dosing)
is a complete example, and the workbench writes projects in the same layout.
`install.sh` relies on that layout:

- The profile must have a `components:` block naming the runtime and provider
  versions.
- What is installed: the runtime configs, `config/provider-*.yaml`, the files
  directly in `behaviors/` and `machine-profile.yaml`, under
  `<prefix>/projects/<name>/`, and the file `runtime_profiles.manual` names,
  rendered as `<prefix>/config/runtime.yaml`. The runtime configs are
  `config/anolis-runtime.*.yaml` and every file `runtime_profiles` names,
  whatever it is called. The files are copied as written,
  apart from the provider command and project path rewrites and the bind and
  auth change described under [Security](../security.md#defaults); a comment
  ships as it is, unless it holds a token (below).
- Every `runtime_profiles` entry must name a file in `config/`. The install looks
  a variant up as `config/<file name>`, whatever directory the entry gives, so
  the bundle step stops and names the entry when that file is missing, or when
  the entry's own path holds a different file of the same name. The install has no
  YAML parser, so an entry must be a plain `<key>: config/<file>` line, two
  spaces in, with LF line ends, and given once: a map on one line, an anchor or
  alias, an entry from a merge key, a quoted key, a space in the key or the path,
  or a quote in the file name stops the bundle step too. Each named file gets the
  same checks as the others, so one with a token, or with a provider that
  `components.providers` does not pin, stops the bundle step, even when it is not
  the variant you install (#1047).
- The directory's name is the installed project's name. A path written as
  `../anolis-projects/projects/<name>/config/<file>` or
  `.../behaviors/<file>`, where `<name>` is lower case letters, digits and `-`,
  is installed as `<prefix>/projects/<directory's name>/...`, whatever `<name>`
  it was written with, so a project copied under a new name needs no edits.
  That holds for a path naming another project too: it is pointed at this
  project's file of the same name. The bundle step prints a `note:` for each
  other name it rewrote (#694). Such a path must name one of the installed
  files, or the bundle step stops and names it; a path inside a YAML comment is
  rewritten but not checked. Any other path, such as one under another
  directory of the project or with upper case letters or `_` in `<name>`, is
  left as it is and not checked.
- No config may set `http.auth_token` to anything but `""`. Each install
  generates the device's own token into `/etc/anolis/runtime.env`, and a token
  in the config would replace it on every device. A null value (`auth_token:`,
  `~`, `null`) is refused too. The bundle step checks every file it renders,
  before and after its rewrites, and
  `machine-profile.yaml`, reads them as the runtime's YAML parser does (the
  first of duplicate keys, a tag does not hide the value), stops and names the
  file, and never prints the token. The bundle carries no token's text either:
  a line that names `auth_token`, in any case and in a comment or string too,
  stops the bundle step, unless the whole line is the key set to an empty
  quoted string, `auth_token: ""` or `auth_token: ''`, indented, with nothing
  after it, not even a comment. That holds in every config, behaviour (scanned
  byte by byte, so a behaviour need not be text) and the machine profile. Write
  an empty token in block style: the flow form `http: {auth_token: ""}` is
  refused. A longer name that holds `auth_token`, such as `mqtt_auth_token` or
  `auth_token_file`, is not the token. A config that is not valid YAML or not
  UTF-8 stops the bundle step too, since it cannot be checked, and so does a
  merge key (`<<`) that brings in its own mapping (#529).
- No config may set the InfluxDB token, `telemetry.influxdb.token`, to
  anything but `""`, a null value included. The runtime prefers it over
  `INFLUXDB_TOKEN` in `/etc/anolis/runtime.env`, so a token in the config would
  replace each device's own. The flat `telemetry.influx_token` gets the same
  scan, since its value would still be a token's text in the bundle, and the
  runtime refuses a config that has it at all, `""` included.
  `--with-observability` writes `INFLUXDB_TOKEN` into `runtime.env`. For an
  InfluxDB of your own, add the line after the install, which creates the file,
  and then
  `sudo systemctl restart anolis-runtime`. A file without the API token is
  replaced by the next install, but one that holds it is kept, the line
  included. Uninstalling removes the file, so add the line again after a
  reinstall. The checks are those for `http.auth_token` above,
  and a line that names `influx_token` stops the bundle step in the same way.
  `token` alone is too common a word to scan for, so `influxdb.token` is
  checked as a key only (#742).
- The directory name must be letters, digits, `.`, `_` and `-`: the bundle step
  writes it into the configs as it is, and stops on any other name. A directory
  name may hold upper case letters, `.` or `_`, but a path's `<name>` may not:
  in a project directory named `my_reactor`, a path written with
  `projects/my_reactor/` is left as it is, relative, and will not resolve on
  the device. Write such a path with a `<name>` of lower case letters, digits
  and `-` (`projects/my-reactor/`, say), and it is installed under
  `projects/my_reactor/`.

**This machine needs internet**, plus `curl`, `tar`, `sha256sum`, and `python3`
with `pyyaml` (`sudo apt install python3-yaml`) to resolve the profile. Set
`GITHUB_TOKEN` if you hit release rate-limiting — that is the usual cause of a
failed download.

### Using `install.sh` from a release

Without a checkout, take `install.sh` from the release whose runtime you
install, and check it against that release's `SHA256SUMS` before running it as
root:

```bash
tag=v<version>   # the runtime version machine-profile.yaml pins
curl -fsSLO "https://github.com/anolishq/anolis/releases/download/${tag}/install.sh"
curl -fsSLO "https://github.com/anolishq/anolis/releases/download/${tag}/SHA256SUMS"
sha256sum -c --ignore-missing SHA256SUMS && sudo bash install.sh --project /path/to/bioreactor-dual-dosing
```

`sha256sum -c` prints `install.sh: OK`. `--ignore-missing` skips the lines for
assets you did not download. A `SHA256SUMS` with no line for `install.sh`
verifies nothing, and `sha256sum` then reports `no file was verified` and exits
1, so the `&&` stops before `sudo`. Releases up to v0.1.49 have no such line.

## Offline: stage, carry, install

Build the bundle somewhere with internet. No root needed:

```bash
tools/install.sh --stage ./out --arch arm64 --project /path/to/bioreactor-dual-dosing
```

That writes `anolis-<profile>-<version>-<arch>.tar.gz` and a `.sha256` beside it,
and prints the commands below for the target. Carry both files to the target,
then, from the directory that holds them:

```bash
sha256sum -c anolis-bioreactor-dual-dosing-0.1.41-arm64.tar.gz.sha256
tar xzf anolis-bioreactor-dual-dosing-0.1.41-arm64.tar.gz
sudo anolis-bioreactor-dual-dosing-0.1.41-arm64/install.sh --local anolis-bioreactor-dual-dosing-0.1.41-arm64.tar.gz
```

Staging the same project with the same pins gives the same bytes, so two people
can compare digests. The archive holds no user name, and its files are dated
1980-01-01 UTC, or `SOURCE_DATE_EPOCH` when that is set. Staging needs GNU tar
and `gzip`. Another version of either can pack differently; compare the
`checksums.sha256` inside then.

Verify before installing — the sidecar is standard `sha256sum` output, so `-c`
works directly.

**The bundle carries its own `install.sh`.** You do not need this repository on
the target: unpack the tarball and use the copy inside it, as above. This route
needs no internet and no `python3` on the target. It does not need `curl`
either, but the install's health check does: without `curl` the install skips
the check, says so, and only watches that the runtime keeps running (see
[After installing](#after-installing)). `--stage` checks that
copy against the runtime release's `SHA256SUMS`, as it does each tarball, and
stops on a mismatch. A release before 0.1.50, whose `SHA256SUMS` has no line for
`install.sh`, is staged with a warning that names it.

**A staged bundle bakes its install prefix.** `--local` refuses an *explicit*
`--prefix` that differs from the one it was staged with; pass none and the baked
prefix is adopted.

## Choosing a runtime variant

`--variant <key>` selects a `runtime_profiles` entry from the machine profile
(default: `manual`). `--runtime-profile` is an accepted alias.

On a **fresh** install the variant must be **inert** — automation off, no
mode-transition hooks — and a non-inert one is refused outright, so a first
install cannot bring a machine up already actuating.

> **On upgrade, an existing `runtime.yaml` is preserved and `--variant` is not
> applied.** This protects a config an operator has edited or activated, but it
> has two consequences worth knowing:
>
> - Passing `--variant full` to an upgrade does nothing except log a warning.
> - The inert check drops to **warn-only** on upgrade. If automation was activated
>   from Operate, upgrading restarts the runtime with automation still enabled,
>   announced by one yellow line in a long log. It comes back in IDLE and runs no
>   behaviours until an operator selects AUTO again.
>
> To switch variants, re-run with **`--replace-config`**, or edit
> **`/opt/anolis/config/runtime.yaml`** in place. (Under `--prefix`, that is
> `<prefix>/config/runtime.yaml`.) `--replace-config` moves the existing file to
> `runtime.yaml.replaced-<UTC time>` beside it, then installs the bundle's. The
> variant must still be inert, and the check runs before anything moves. Both
> paths are logged, and `--dry-run --replace-config` says what it would
> replace. Provider configs need no flag: they live in
> `<prefix>/projects/<project>/config/`, which every install replaces, and the
> runtime config points there.

## Upgrading a running machine

**Leave the runtime running.** The install replaces files under the running
runtime and restarts it once, near the end (`systemctl restart`), so the boards
go unserviced only for that restart. If you stop it first, every board with a
hardware watchdog goes unserviced for the whole install. That is longer than a 5 s watchdog, so
each board trips. Its trip holds it safe, but the startup safe state then fails:
every hook call is refused with `WATCHDOG_TRIP`, and the install warns `health:
startup safe state NOT achieved`. On the reference rig on 2026-10-31, an install
after a stop tripped all three boards; the installs before and after it, with
the runtime left running, tripped none (#711).

If the boards did trip, clear each one with its provider's clear-trip function,
then release any brake the trip set. For the bread provider that is
`clear_watchdog_trip` on each board, then `set_brake` with both channels false on
each DCMT. Restart the runtime (`sudo systemctl restart anolis-runtime`) to
re-apply the startup safe state. Until then, the status still reports the
failed attempt from the last start.

## Optional components

| flag | effect |
| --- | --- |
| `--with-telemetry-export` | Installs `anolis-telemetry-export.service`, inert until secrets are provided. Online only. |
| `--with-observability` | Installs InfluxDB 2.x and Grafana as native apt packages with their own units, 30-day bucket retention and scoped tokens. Online only. |
| `--with-grafana-network` | With `--with-observability`, opens Grafana (:3000) to the network. Without it Grafana binds `127.0.0.1` and the summary prints the ssh tunnel to reach it; InfluxDB always binds `127.0.0.1`. See [Observability](../security.md#observability) in the security notes. |

Two things about observability that surprise people. Its services **start
immediately** — `--no-start` does not gate them. And if the vendor apt repos
are unreachable it **warns and skips** rather than failing: the runtime install
still succeeds, and you can re-run with the flag later once online. The same
holds when a repo is reachable but its index is mid-publish ("Mirror sync in
progress?"): `apt-get update` is tried 3 times, 15 s and then 45 s apart, and
the warning then names the failing step and apt's first error.

It waits up to 10 minutes for InfluxDB to start, which with a large database on
a slow card can take longer. After that it skips the rest of the step as above,
and shows what InfluxDB last wrote. If it stopped there, fix that, and then run
`sudo systemctl restart influxdb`: the unit stays `activating` for good, also when
InfluxDB has ended. If not, it goes on starting. Once
`systemctl is-active influxdb` says `active`, re-run with the flag. A re-run does
not restart an InfluxDB that already has the installer's loopback bind, unless the
run installed packages (#1246). After a change to `/etc/default/influxdb2`, or an
apt upgrade of influxdb2 outside the install, restart it yourself.

Before it sets a new InfluxDB up, it saves the admin credentials in
`/etc/anolis/influxdb-setup.env` (mode 0600, root). If the setup does not finish,
re-run with the flag after a few minutes: it goes on with them, and removes the
file once they are in `observability.env`.

When InfluxDB is set up but refuses them, the install says so, keeps the file and
uses what was recorded before. It cannot tell why, so look yourself:

- If InfluxDB works with other credentials, someone else set it up: delete
  `/etc/anolis/influxdb-setup.env`. Until then each run checks it again.
- If it was set up just now, the setup can still be under way: wait some minutes,
  and re-run with the flag.
- If the token stays refused, the setup has probably stopped halfway. Only if this
  InfluxDB is new and has no data to keep, run `sudo systemctl stop influxdb`, move
  `/var/lib/influxdb` away, and re-run with the flag. The data of an InfluxDB 1.x
  is in that directory too.

When a new InfluxDB is set up and `observability.env` still has earlier
credentials, they are kept beside it in `observability.env.replaced-<UTC time>`,
with the same mode. The recorded Grafana password stays in use as long as
Grafana's database exists. An uninstall treats the copies like the file itself.

telemetry-export gets the new read token when its own is blank, or is one that an
install recorded before, and is restarted if it runs. Any other token was set by
hand: it is left alone, with a warning, because the new InfluxDB does not know it
(#1255).

The admin password that it sends is hex digits, so an InfluxDB with
`INFLUXD_STRONG_PASSWORDS` set refuses the setup.

Raise retention with `OBSERVABILITY_RETENTION`, but read `observability/README.md`
("Data Retention") on the trade-offs first.

## Other flags

| flag | effect |
| --- | --- |
| `--no-start` | Install without starting the runtime. Does not gate observability, and does not apply to `--rollback`, which always restarts the runtime. |
| `--dry-run` | Print what would happen, change nothing. Ignored by `--stage`, which builds the bundle anyway. |
| `--allow-unmet-host` | Install even when a provider reports unmet host requirements. See [Host requirements](#host-requirements). |
| `--allow-downgrade` | Install even when the bundle's runtime is older than the installed one, which `bin/anolis-runtime --version` reports. Without it the install is refused before anything changes; `--rollback` is the way back to the previous install. `--dry-run --local` reports the comparison. |
| `--replace-config` | Replace an existing runtime config instead of preserving it. It moves to `runtime.yaml.replaced-<UTC time>` beside it first, and the variant must be inert. See the upgrade note above. |
| `--keep-hostname` | Keep the host's name. By default an arm64 host with a device-tree serial is renamed `anolis-<last 8 of serial>`, and `127.0.1.1` in `/etc/hosts` is pointed at the new name. With this flag neither happens, and the printed access URL and the mDNS name (`<host>.local`) use the existing name. |
| `--prefix <path>` | Override the install prefix (default `/opt/anolis`). Install and rollback refuse, before changing anything, a prefix that is empty, relative or a symlink, resolves to `/` or a top-level directory, or is or holds `$HOME`; so does an install that adopts a staged bundle's prefix. |
| `--rollback` | Restore the previous install from `<prefix>/.prev`, and restart: binaries, the project and `config/runtime.yaml`. |
| `--uninstall` | See the warning below. |

`--rollback` restores the binaries, the installed project under `projects/`,
`config/runtime.yaml` and `manifest.json` together, as they were before the last
install that changed something. The project it replaces goes to
`<prefix>/.prev/meta/removed/projects/`, and the `runtime.yaml` to
`config/runtime.yaml.replaced-<time>`, edits included. Other projects, run
history and other recorded data, the systemd units and the tokens in
`/etc/anolis` are not touched.

The run history and a latched software stop are in `runtime.data_dir`. If it has
changed since the backup, the restored `runtime.yaml` gets the one in use now. If
only the earlier directory holds data that can be read, that one is used, with a
warning that names both: a disk that is not mounted looks the same as an empty
directory.

A `runtime.yaml` with its `runtime` block on one line stops the rollback before
it changes anything, because the installer cannot read `data_dir` from it.

After the restart a rollback makes the same health check as an install, and exits
1 in the same cases: the runtime gave no status within 30 s, or its safe state
cannot run on this machine's devices. The last line says which, and the files stay
as the rollback left them. A runtime whose providers need longer may still be
starting, so look again before you do more. Another `--rollback` restores the same
version; if that one does not come up, install a version that works.

Without `curl`, or with `http.enabled: false`, it only watches whether the runtime
keeps running for 15 s, and exits 1 when it does not (#1254). When it does, the
rollback ends with `health NOT checked` and exits 0. It also exits 0 after
the warning that the startup safe state was not checked, or not achieved (see
[After installing](#after-installing)) (#1250).

If a rollback is stopped half way, run it again. An install refuses until then.

The backup is taken on each install that changes a binary, the project, or
`runtime.yaml` through `--replace-config`. An install that changes none of them
keeps the earlier backup, and so does one that changes only `runtime.data_dir`.
So after an install that changed only the project or the config, `--rollback`
undoes that, and does not go back to the runtime version before it. A file added
by hand under the installed project counts as a change, since an install removes
it.

The project and `runtime.yaml` go back only with the binaries they were saved
with. When the backup holds binaries only, or does not match the record made
with it, such as after an older `install.sh` has written to it, `--rollback`
restores the binaries, leaves the rest of the newer install in place, and says
so. If no manifest was saved, it warns that `manifest.json` still describes the
newer install.

The backup holds the files that were in `bin/`, and replaces the one before it.
A rollback moves a runtime or provider binary that was not in `bin/` then to
`<prefix>/.prev/meta/removed/`, where it stays until you delete it. It leaves
any other file alone. It moves nothing, and says so, when the backup does not
match the record made with it, such as after an older `install.sh` has added
files to it.

An install never removes a binary. It names those in `bin/` that its bundle
does not ship, such as a dropped provider, so that you can delete them.

> **`--uninstall` is destructive beyond the binaries.** It stops, disables and
> removes the units install.sh writes, `anolis-runtime` and
> `anolis-telemetry-export`, then removes the prefix — which includes
> `<prefix>/projects/<profile>`, your installed config and behaviours — and deletes
> the environment files holding the runtime's API token, including the
> workbench service's copy at `/etc/anolis/workbench-runtime-token`. Recorded data is kept:
> the run journal in `<prefix>/anolis-data` (when it holds any file but the
> install's own `.anolis-store` marker), observability data, packages and the
> system user. With observability installed, the InfluxDB credentials in
> `/etc/anolis/observability.env` and
> `/etc/anolis/observability-grafana.env` are kept with the instance they
> unlock, and a later `--with-observability` install reuses them. It also
> keeps `/etc/anolis/influxdb-setup.env`, if a setup did not finish, and the copies
> of earlier credentials, `/etc/anolis/observability.env.replaced-<UTC time>`. On a host an
> uninstall before 0.1.54 stripped of them, that install mints new tokens with
> the admin token in root's influx CLI config (`/root/.influxdbv2/configs`,
> also kept) and records them; with no CLI config it stops and names it. A
> Grafana admin password it makes then is also set in the kept `grafana.db`. The
> uninstall prints the purge command for what it kept. Back up your config directory first if it is not also held
> elsewhere.
>
> Before it stops anything, the uninstall checks the prefix and refuses one that
> is not an absolute path, is a symlink, resolves to `/` or a top-level directory,
> or is or holds `$HOME`. A prefix that exists must also be an anolis install (it
> must hold `bin/anolis-runtime`) and have nothing mounted at or below it. The
> uninstall also refuses when one of those units runs from another prefix, and
> names it: `--prefix /opt/anolsi`, a typo for a live `/opt/anolis`, stops
> nothing and deletes nothing. A prefix that does not exist but that its units
> run from is still uninstalled, units and environment files included. A refusal
> changes nothing, but for the second look below, which comes when the services
> have been stopped. If the run journal is on its own mount, unmount it first.
>
> Only `<prefix>/anolis-data` is kept, so the uninstall also stops when there is
> recorded data elsewhere under the prefix, and names each directory. It looks
> before it changes anything, and once more when it has stopped the services and
> removed nothing, for what the runtime recorded until then. If a service will
> not stop, the uninstall goes on when it finds no data, and what the runtime
> first writes after that is deleted. Before you move anything, stop the runtime
> with `systemctl stop anolis-runtime`, and leave it stopped: without its data
> it cannot record the open run, and it can start without a latched stop. Then
> move the directories out of the prefix, or delete them, and run the uninstall
> again.
>
> It looks at the directory that `runtime.data_dir` in
> `<prefix>/config/runtime.yaml` names, where any file counts but an empty
> `.anolis-store` at its top, and everywhere under the prefix for a run journal
> (`runs/index.jsonl`, `runs/*.events.jsonl`) or a latched stop
> (`estop/*.json`), such as those of an earlier `data_dir`. A `data_dir` that is
> a directory the install itself fills, such as `<prefix>/config`, counts only
> with a file in its `runs/` or `estop/`.
>
> A `runtime.yaml` the installer cannot read stops the uninstall too, and it says
> which part, with the line where one line is at fault: the installer has no YAML parser, so an alias, a quoted
> key, a `runtime` block on one line, or a `data_dir` that is null, holds an
> escape sequence or runs over two lines is refused. Write that part more
> plainly, or move the file out of the prefix: with no `runtime.yaml`, only the
> search is made.
>
> Another `anolis-*` unit, such as the workbench's `anolis-workbench.service`,
> is kept, and the uninstall prints the commands that remove it.

## After installing

```bash
systemctl status anolis-runtime
journalctl -u anolis-runtime -f
```

A config that sets a loopback `bind` is installed open to the network with auth
on, unless the project sets `network: loopback` (see
[Security](../security.md#defaults)). With auth on, an HTTP request needs the
API token, even on the device itself. This reads it from the root-only
`runtime.env` and passes it to curl on stdin, so it does not appear on the
command line:

```bash
sudo sed -n 's/^ANOLIS_API_TOKEN=/Authorization: Bearer /p' /etc/anolis/runtime.env \
  | curl -s -H @- http://127.0.0.1:8080/v0/providers/health | jq
```

The commands here pipe through `jq`; install it with `sudo apt install jq`, or
drop the pipe.

There is one unit. Providers are **forked child processes** of the runtime, so
there is no `anolis-provider-*` service to check.

The install's own health check sends the token the same way. It confirms that `/v0/runtime/status` answers and
that `/v0/runs` answers 200, then reports provider liveness. The second matters because the run registry
fails soft — if its data directory cannot be created, the runtime logs one
warning at boot and then serves 503 on every run endpoint for as long as it
runs, while status stays green. The installed config sets
`runtime.data_dir: <prefix>/anolis-data`, somewhere the service user can write;
an install that warns `run registry NOT available` is one where that did not
hold. `run registry not checked` means that `/v0/runs` did not answer, so the
install does not know.

Where it can vouch for that store, it also writes `<data_dir>/.anolis-store` and
sets `runtime.data_dir_must_exist: true`, so a runtime whose disk is not mounted
at a later start holds its stop and writes nothing there (#1077). It vouches for
the prefix default, unless fstab mounts a disk there that is not mounted during
the install; for a directory with a disk mounted on it; and for one that already
holds a latch file or a non-empty run index. A bare `runs/` does not count: a
runtime leaves one wherever it starts. Anywhere else, and for a `data_dir` that
is missing, it creates nothing, leaves the key as it is, and warns. Once the
right disk is mounted, `touch <data_dir>/.anolis-store` and set the key. A value
the config already sets, `false` included, is kept, and a marker that is a
symbolic link is not written through. A directory where a runtime has already
recorded a stop or a run counts as holding data, even if it is on the wrong
disk: check where such a store is before upgrading. The service unit has no
mount dependency; a stop is held by the marker check, not by the unit.

For providers it reads `/v0/providers/health` until every provider is
`RUNNING` or `RECOVERING` or the health timeout elapses, then logs
`providers: N of M running` and one warning per provider that is not running,
with its id and lifecycle state. Like the run registry, a shortfall is a
warning and does not fail the install. It counts providers, not devices.

It also reports what `safety.on_startup` did at the runtime's restart. A safe
state that ran and did not take, such as on a board that came up tripped, is a
warning: `health: startup safe state NOT achieved`, then each failed and
skipped call. A safe state the config cannot express on this machine's devices
fails the install, with exit 1: the runtime marks such a call `cause: config`
(the zero rung cannot build its arguments, or the call names a device or
function that does not exist, or an argument out of range, or an actuating
function has no setpoint or zero that can be sent and is reported not
driven), and it fails the
same way on every restart and every e-stop. The install logs `health:
safety.safe_state cannot run on this machine's devices: <first refused call>`,
and the summary says the install did not succeed. The install has already
written `<prefix>/config/runtime.yaml`, and a re-run keeps it, so fix
`safety.safe_state` there and run the install again; or fix the project's
config and re-run with `--replace-config` (#616). A runtime before 0.2.0 marks
no call, so against one every failure stays a warning.

When the request for this report fails, or the answer cannot be read, the
install asks up to five times, for 33 s at most, and then warns `health: startup
safe state not checked`. Without `jq` and `python3` it cannot read an answer, so
it warns at once. The exit status stays 0 in both cases, so it does not say
whether the safe state can run: read `startup_safe_state` in
`GET /v0/runtime/status` before you rely on it. The warning says how (#1244).

Every one of these checks is an HTTP request made with `curl`. On a target
without `curl`, which the offline route allows, the install warns `health: not
checked: curl not found`, names the four checks it did not run (runtime status,
run registry, startup safe state, provider liveness), and only asks systemd for
the runtime's process. When that ends within 15 s of the restart, the install
fails, as for a runtime that does not answer (#1254). When it keeps running, the
exit status is 0, which does not say that the runtime is ready. Providers start
one after another: one that does not answer ends the runtime after the start of
all before it, its `hello_timeout_ms` (5 s by default) and up to 3 s to stop it, by default too.
With slow ones before it, or with one that runs into its `ready_timeout_ms` (60 s
by default), that can still come after the 15 s. Nor does the exit status say
whether the startup safe state can run: one the config cannot express, which
fails the install above, goes undetected. The summary's headline says the health
check was not run. Check the runtime by hand with the `systemctl` and
`journalctl` commands above. The install still fails if
`systemctl restart anolis-runtime` itself failed, and the summary then says so
(#536). It is the same with `http.enabled: false` in `runtime.yaml`, where
nothing can answer: `health: not checked: the API is off` (#1250).

> **A provider's stdout is the protocol pipe, not the log.** The runtime `dup2`s
> each provider's stdout onto the ADPP framing channel; only **stderr** is
> inherited and reaches the journal. Provider diagnostics appear in
> `journalctl -u anolis-runtime` because they are written to stderr — anything a
> provider prints to stdout corrupts protocol framing.

### The startup preflight

Since v0.1.41 the runtime dry-runs declared safe-state calls against the live
registry once providers report capabilities, and logs the ones that cannot resolve
or type-check. It reports; it never refuses to start. Read it — but know its
limits:

- It checks `automation.mode_transition_hooks` **only when `automation.enabled` is
  true**. A fresh install is always inert, so on a freshly installed machine that half
  does not run. **Re-check the log after activating automation from Operate** —
  that is the first moment those hooks are examined.
- It runs at the end of provider initialisation, so **a provider that fails to
  start means no preflight at all.** The machine most likely to have a broken safe
  state is the one that reports nothing.
- Passing means *dispatchable*, not *will run*. Runtime gating — IDLE/AUTO mode,
  the actuation latch — is deliberately not simulated.
- Zero calls are derived, not declared. The preflight does not list them, but
  it names every actuating function the plan cannot drive, whether by a
  setpoint or a zero, at ERROR (#640).
- These limits are those of the declared calls. The log lines that start with
  `preflight: automation.behavior_tree`, and `preflight` in
  `GET /v0/automation/status`, are a separate check of the names the behavior
  tree uses ([automation.md](../automation.md#names-checked-against-the-machine)).

## Host requirements

`install.sh` deploys anolis; it does not set up the host's hardware. Enabling a bus
(on a Raspberry Pi, the `config.txt` lines), loading modules, and giving the
`anolis` user access to device nodes belong to the project's host prep for its
platform, run first: host prep, then any reboot it asks for, then `install.sh`.
For a Raspberry Pi, bioreactor-dual-dosing's
[`prep-raspberrypi-os.sh`](https://github.com/anolishq/anolis-projects/blob/main/projects/bioreactor-dual-dosing/host/prep-raspberrypi-os.sh)
is a worked example to start from. The
`anolis` system user is a contract between the two: host prep may create it, and
`install.sh` accepts an existing one. `install.sh` never grants or revokes its
groups, so a user kept by `--uninstall` keeps the ones an earlier install or host
prep gave it, such as `dialout` and `gpio` from before #318. An install over an
existing user names its groups, and how to drop one:
`sudo gpasswd -d anolis <group>`.

Whatever the platform, the tools around host prep rely on it to:

- **Create the user as `install.sh` would, if it creates it:**
  `useradd --system --shell /usr/sbin/nologin --home-dir <prefix> anolis`, where
  `<prefix>` is the install prefix (`/opt/anolis` by default). No
  `--create-home`, which would copy `/etc/skel` into the install tree.
- **Signal a pending reboot with `/run/reboot-required`**, the Debian convention.
  The workbench reports it after a deploy, so an operator knows to reboot before
  relying on hardware. `install.sh` does not read it. `/run` is tmpfs, so the
  reboot clears it.
- **Be safe to run again.** A second run changes nothing, so a guide can always
  say "run host prep" without asking whether it already ran.
- **Optionally, offer a check mode** that changes nothing and exits non-zero when
  something is missing, so the host can be confirmed before installing.

Before anything starts, `install.sh` checks the result. As `anolis`, from the
install prefix, it runs:

- every binary's `--version`. A binary the host cannot load (its glibc or
  libstdc++ is too old) fails here, with the loader's message naming the missing
  version.
- the runtime's `--check-config` on the installed `runtime.yaml`, with the tokens
  from `/etc/anolis/runtime.env`. A file the runtime cannot load stops the
  install, also with `--allow-unmet-host`;
- each provider's `--check-host <its config>` (executable profile v1 §6), and
  prints what the provider reports: each unmet requirement with its fix, and any
  the provider could not determine.

Unmet requirements stop the install. `--allow-unmet-host` installs anyway, for
example before the host-prep reboot; those providers then start up not ready and
report why in `/v0/providers/health`. A provider checks the host only at startup,
so once the host is fixed, restart the service (or reboot, which host prep may
ask for anyway). A binary that cannot
run always stops the install. A provider that gives no answer (one that predates
`--check-host`) is reported and skipped.

The check runs the binaries and configs this install has just put in the
prefix, so by then they have replaced the old ones. Before replacing anything,
the install copies four directories of the prefix, `bin/`, `.prev/`,
`projects/` (every project in it) and `config/`, to `<prefix>/.install-txn/`.
That needs room for two more sets of binaries and the configs while the install
runs. If the check fails, or the install stops before the check passes, on an
error it reports (`✗ ...`), a command that fails, or SIGINT, SIGTERM or SIGHUP
(a dropped ssh session), those four are put back from the copy and the install
says `install: restored <prefix>/bin, config/, projects/ and .prev/ as they
were before this run`. The running service was never restarted, so the next
restart or reboot starts the previous install. The copy is taken after the
install has set the prefix's directories to mode 755 and owner `anolis`, which
it does on every run, so those are not put back. A runtime data directory
under `config/` (a relative `runtime.data_dir` without `../`) is put back to its
state at the copy too. Left in place: the `anolis` user and the empty prefix
directories on a fresh install, and an API token the run generated in
`/etc/anolis/runtime.env`, which the next install reuses.

The copy is taken into `<prefix>/.install-txn.partial/` and renamed to
`.install-txn/` only once all four directories are in it. An install killed
in a way nothing can catch (SIGKILL, a power cut) while it copies leaves the
`.partial` behind. The prefix itself was not yet changed, and the next install
refuses to start, says the copy is incomplete and not to restore from it, and
asks for it to be removed. Should a restore itself fail, or the install be
killed that way after the copy was complete, the install leaves
`<prefix>/.install-txn/` with the copy from before that install of each
directory not yet put back. The next install then refuses to start, before it
changes anything, names the directories the copy holds, and says how to put
each one back or, if the prefix is as you want it, to remove the copy (#535).

Once the check passes, the install commits: it stops treating the copy as one
to restore, renames it to `<prefix>/.install-txn.done/` (one rename), and only
then deletes it. A SIGINT, SIGTERM or SIGHUP during the rename takes effect
once the copy is deleted: the install says so and stops, with the new install
in place and `manifest.json` still describing the previous install until the
next install. The `mv` that renames ignores those signals, so a ^C or a
dropped ssh session cannot kill it part way, and a rename that reports failure
but has happened counts as the commit. A signal while it deletes, or after, leaves the new install in place
and puts nothing back. A
`.install-txn.done/` left behind (SIGKILL or a power cut while it deletes, or a
delete that failed) is the copy of an install that finished: nothing in it is
needed. The next install says so and removes it, or stops, before it changes
anything, if it cannot. A rename that fails is a commit that failed: the
install stops and puts the four directories back, as it does when the check
fails.

The install refuses to start, before it changes anything, when `bin/`,
`config/`, `projects/` or `.prev/` under the prefix is a symlink: the copy
would hold the link, not what it points to, so there would be nothing to put
back. Replace the link with the directory it points to, and run the install
again.

## What a provider release must provide

`install.sh` holds no list of providers. For each entry under
`components.providers` in `machine-profile.yaml` it downloads a release asset
and the release's `SHA256SUMS` from the `repo` that entry names, and the
requirements below are the whole contract. A provider from any organisation installs the same way as one from
anolishq: `repo` may be any `owner/repo` on GitHub.

For an entry with key `<kind>`, `repo` and `version`:

| requirement | detail |
| --- | --- |
| a GitHub release tagged `v<version>` | `version` is written without the `v`, e.g. `version: 0.4.1` downloads tag `v0.4.1`. |
| an asset named `anolis-provider-<kind>-<version>-linux-<arch>.tar.gz` | `<arch>` is `arm64` or `x86_64`: the names `install.sh` derives from the host (it maps `aarch64` to `arm64`) and the values `--arch` documents. Name the asset `arm64`, not `aarch64` or `amd64`. Publish one asset per architecture you support. |
| a `SHA256SUMS` asset listing every tarball | standard `sha256sum` output with bare file names, one line per `.tar.gz` asset, every architecture included. `install.sh` checks each downloaded tarball against it, and stops when the hash does not match, when the release has no `SHA256SUMS` (HTTP 404), when it has no line for the tarball, or when `SHA256SUMS` cannot be fetched (a refused connection, a 5xx). No downloaded tarball is used unverified. |
| the archive holds `bin/anolis-provider-<kind>` | at the archive root, with no top-level directory. It is the only file `install.sh` copies out. |
| `<kind>` uses `a-z`, `0-9` and `-` only | the runtime configs refer to the binary as `<prefix>/bin/anolis-provider-<kind>`, and staging refuses a config whose provider command does not resolve to a pinned kind. |
| `--version` exits `0` | the host preflight runs it as the service user, and a binary that cannot run stops the install. |
| `--check-host <config>` | recommended. Its result is printed and unmet requirements stop the install (see [Host requirements](#host-requirements)). A provider that gives no answer is reported and skipped. |

The flags are those of the
[executable profile](https://github.com/anolishq/anolis-protocol/blob/main/docs/profiles/anolis-executable-profile-v1.md),
which is the contract for the binary itself.

What is **not** required:

- Nothing else in the archive. Other files are ignored.
- No manifest file. `install.sh` does not read the release's
  `manifest.json`; it computes the bundle's own `checksums.sha256` after
  downloading.
- No naming by the runtime. The runtime starts whatever `command` a runtime
  config names; the asset pattern is `install.sh`'s alone.
- No config-schema asset. `install.sh` never fetches one. A composer that
  validates provider config does: the convention is a raw JSON asset
  `anolis-provider-<kind>-<version>-config-schema.json` holding the
  `--config-schema` envelope (executable profile §2), and a
  `anolis-provider-<kind>-<version>-config-schema-manifest.json` sidecar
  recording its sha256. Publish both if your provider's config is to be
  edited in a composer.

## The install walk

The shell suite (`tests/shell/`) stubs `systemctl`, `apt`, `curl` and the
filesystem, so it can't show that a real install works. The **Install walk**
workflow (`.github/workflows/install-walk.yml`) does that. It runs
`tests/e2e/install-walk.sh` as root on fresh GitHub runners, x86_64 and arm64,
with `tests/e2e/e2e-sim`: the simulator provider in place of hardware, pinned
to released runtime and provider binaries. It runs on pull requests that touch
`tools/install.sh` or the walk, and on release tags.

Each scenario asserts on `install.sh`'s exit code, its output and the runtime's
API:

| scenario | what it walks |
| --- | --- |
| `fresh` | `--with-observability`, then a variant switch with `--replace-config`, a restart, and `--uninstall` and a reinstall, with telemetry reaching InfluxDB after each |
| `recover` | an `--uninstall` by v0.1.53, which deleted the InfluxDB credentials, then a current install, which mints new ones |
| `upgrade` | the previous release's `install.sh` and pins, then the current ones |
| `workbench` | `anolis-provision install` from the released workbench, and what its summary shows |
| `safestate` | a safe state the sim fails at run time, which warns and exits 0, then one the runtime cannot plan on the sim, which exits 1 naming the refused call (#616) |

Each scenario ends by breaking what its last check depends on, the runtime's
InfluxDB token or grafana-server, and requires that check to fail; `safestate`
instead installs a plannable safe state and requires exit 0, so its exit 1 is
the safe state's. A check that can't fail fails the walk.

It's the gate the bench follows: a change to `install.sh` walks here before it
walks on a rig. To run one scenario on a disposable host:
`sudo tests/e2e/install-walk.sh fresh`.
